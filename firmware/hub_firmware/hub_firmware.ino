/*
 * ZAN Hub Firmware v1.3  —  ESP32-S3 (N16R8 dev board)
 * ---------------------------------------------------------------
 * Hub:  ESP32-S3 + PCA9548A (0x70) + Hub RGB LED
 * Node: PN532 V3 (I2C 0x24, mux channel 0..3) + HX711 + 5kg load cell + RGB LED  (x4)
 *
 * কোনো external library লাগে না (Wire + Preferences = ESP32 core এর ভেতরেই আছে).
 * Arduino-ESP32 core 2.x / 3.x দুটোতেই চলার কথা।
 *
 * ডিজাইনের মূল আইডিয়া (কেন আগে conflict হতো):
 *   1) সব PN532 এর address একই (0x24) -> mux এ সবসময় ঠিক ১টা channel ON.
 *   2) NFC (13.56MHz RF) আর HX711 (µV analog) একই সময়ে চালালে weight noisy হয়.
 *      তাই Time-Division: [NFC phase: একটা একটা করে node, RF শুধু তখনই ON]
 *                         [WEIGHT phase: সব RF OFF, শুধু HX711 পড়া]
 *   3) কোথাও blocking wait নেই (সব ready-poll এ timeout আছে), কোনো node মরে গেলেও বাকিরা চলে.
 *   4) I2C error হলে bus recovery + PN532 re-init নিজে নিজেই.
 *   5) LED গুলো শুধু digital ON/OFF (PWM নেই) -> HX711/I2C তে PWM noise ঢোকে না.
 *
 * Serial monitor: 115200 baud, "help" লিখে Enter দাও.
 */

#include <Arduino.h>
#include <Wire.h>
#include <Preferences.h>
#include <esp_system.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include "secrets.h"      // WIFI_SSID, WIFI_PASS, AP_SSID, AP_PASS (secrets.example.h দেখো)

// =====================================================================
//                              CONFIG
// =====================================================================
#define FW_VERSION "1.3"

// ---- I2C ----
constexpr int      PIN_SDA        = 8;
constexpr int      PIN_SCL        = 9;
constexpr uint32_t I2C_FREQ_HZ    = 100000;   // 30cm তার + 4 node => 100kHz রাখো, 400kHz না
constexpr uint16_t I2C_TIMEOUT_MS = 30;       // PN532 clock-stretch করে, তাই খুব ছোট করা যাবে না
constexpr uint8_t  MUX_ADDR       = 0x70;
constexpr uint8_t  PN532_ADDR     = 0x24;
constexpr int      PIN_MUX_RESET  = -1;       // PCA9548A RESET পিন ESP32 এর GPIO তে লাগালে এখানে নাম্বার দাও (optional)

// ---- Nodes ----
constexpr int NUM_NODES = 4;
struct NodeHw { uint8_t muxCh, hxDT, hxSCK, ledR, ledG, ledB; };
constexpr NodeHw HW[NUM_NODES] = {
  // muxCh  DT  SCK   R   G   B
  {   0,    4,   5,   6,   7, 15 },   // Node 1
  {   1,   16,  17,  18,  10, 11 },   // Node 2
  {   2,   12,  13,  14,  21, 47 },   // Node 3
  {   3,   39,  40,  41,  42,  1 },   // Node 4
};

// কোন node গুলো এখন আসলে লাগানো আছে. যেগুলো false সেগুলো পুরো স্কিপ হবে (লাল LED/ফেল নয়).
// বাকি দুটো লাগালে শুধু false -> true করো.
constexpr bool NODE_ENABLED[NUM_NODES] = { true, true, false, false };

// ---- Jar logic (জার বসালে tag + ওজন সেভ, তুললে REMOVED) ----
constexpr float    JAR_PLACE_G        = 5.0f;   // এর বেশি + stable + tag => জার বসেছে
constexpr float    JAR_REMOVE_G       = 2.0f;   // এর নিচে নামলে => জার তুলে নেওয়া হয়েছে
constexpr float    JAR_UPDATE_DELTA_G = 3.0f;   // জার থাকা অবস্থায় ওজন এতটা বদলালে UPDATED event
constexpr uint8_t  SESSION_STABLE_CYCLES = 2;   // পরপর এত cycle stable থাকতে হবে
constexpr uint8_t  JAR_REMOVE_CYCLES     = 2;

// ---- Backend (Fastify/PostgreSQL) ----
// ফাঁকা "" রাখলে শুধু Serial/Dashboard এ event দেখাবে. ব্যাকএন্ড তৈরি হলে URL দাও, যেমন "http://192.168.1.10:3000/api/events"
constexpr char API_URL[]   = "";
constexpr char DEVICE_ID[] = "zan-hub-1";

// ---- Hub RGB LED ----
// সতর্কতা: আগে G=GPIO19, B=GPIO20 ছিল. ও দুটো ESP32-S3 এর native USB (D-/D+) পিন!
// USB-CDC/JTAG এর সাথে conflict করে. তাই GPIO38 / GPIO48 তে সরানোর সুপারিশ (শুধু ২টা তার বদলাও).
// যদি আপাতত তার না সরাও, নিচের দুটো সংখ্যা 19 ও 20 করে দাও এবং Arduino IDE তে "USB CDC On Boot: Disabled" রাখো.
constexpr uint8_t HUB_R = 2;
constexpr uint8_t HUB_G = 38;
constexpr uint8_t HUB_B = 48;

constexpr bool LED_COMMON_ANODE = false;      // 4-pin LED এর common পিন GND তে থাকলে false, 3.3V তে থাকলে true

// ---- WiFi / Web dashboard ----
// ব্রাউজারে http://zanhub.local  (না খুললে Serial এ যে IP দেখাবে সেটা)
// WiFi SSID/পাসওয়ার্ড secrets.h ফাইলে থাকে (git এ যায় না). secrets.example.h কপি করে secrets.h বানাও.
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 10000;

// ---- Scheduler (Time-Division) ----
constexpr uint32_t WEIGHT_PHASE_MS  = 450;    // RF OFF অবস্থায় load cell পড়ার সময়
constexpr uint32_t HX_SETTLE_MS     = 120;    // RF বন্ধ হওয়ার পর এই সময়ের HX711 sample ফেলে দেওয়া (10SPS => 100ms conversion)
constexpr uint32_t NFC_ONLY_GAP_MS  = 20;     // শুধু "mode nfc" এ cycle এর ফাঁক
constexpr bool     NFC_RF_GATING    = true;   // true: RF শুধু poll এর সময় ON. false: RF সবসময় ON (weight noisy হবে)
constexpr uint32_t RF_SETTLE_MS     = 6;      // RF ON এর পর tag power-up সময়

// ---- PN532 ----
constexpr uint8_t  NFC_RETRIES          = 0x00;   // InListPassiveTarget retry: 0x00 = একবার চেষ্টা (non-blocking-friendly)
constexpr uint32_t NFC_ACK_TIMEOUT_MS   = 40;
constexpr uint32_t NFC_RESP_TIMEOUT_MS  = 150;
constexpr uint8_t  NFC_MISS_LIMIT       = 2;      // পরপর এতবার না পেলে "tag সরে গেছে"
constexpr uint8_t  NFC_FAILS_BEFORE_RECOVER = 3;
constexpr uint32_t NFC_RETRY_BACKOFF_MS = 3000;   // মরা node কে এত ms পর আবার চেষ্টা

// ---- HX711 / weight ----
constexpr uint8_t  MEDIAN_N         = 5;      // কতগুলো clean sample এর median
constexpr uint32_t HX_FAULT_MS      = 3000;   // এত সময় কোনো valid sample না পেলে HX fault
// load cell উল্টো লাগানো থাকলে (ওজন বাড়লে raw কমে/মাইনাস) সংশ্লিষ্ট node এর জন্য true দাও. তার না বদলেই কাজ হবে.
// বদলালে সেই node এ আবার "tare" ও "cal" করতে হবে (আগের calibration উল্টে যায়).
constexpr bool     HX_INVERT[NUM_NODES] = { true, true, true, true };   // Node 1..4
constexpr float    WEIGHT_PRESENT_G = 5.0f;   // এর বেশি হলে "জিনিস আছে"
constexpr float    STABLE_BAND_G    = 2.0f;   // max-min এর চেয়ে কম হলে "stable"
constexpr int32_t  STABLE_BAND_RAW  = 2000;   // calibrate করা না থাকলে raw count এ band

// =====================================================================
//                              STATE
// =====================================================================
enum Mode : uint8_t { MODE_BOTH = 0, MODE_NFC = 1, MODE_WEIGHT = 2 };
enum : uint8_t { C_OFF = 0, C_R = 1, C_G = 2, C_B = 4, C_Y = 3, C_M = 5, C_C = 6, C_W = 7 };

struct Node {
  // NFC
  bool     nfcOk = false;
  uint8_t  nfcFails = 0;
  uint32_t nfcNextTry = 0;
  bool     tag = false;
  uint8_t  uid[10] = {0};
  uint8_t  uidLen = 0;
  uint8_t  miss = 0;
  uint8_t  fw[4] = {0};
  uint32_t pollOk = 0, pollErr = 0, recoveries = 0;
  // HX711
  bool     hxEverGood = false;
  bool     hxOk = false;
  uint32_t lastHxGood = 0;
  int32_t  ring[MEDIAN_N] = {0};
  uint8_t  ringN = 0, ringI = 0;
  int32_t  offset = 0;
  float    scale = 0;            // counts per gram; 0 = calibrate করা নেই
  int32_t  rawMed = 0;
  float    grams = 0;
  bool     stable = false;
  uint32_t hxReads = 0, hxDropped = 0, hxSat = 0;
  // Jar session
  bool     sess = false;
  uint8_t  sessUid[10] = {0};
  uint8_t  sessLen = 0;
  float    jarG = 0;
  uint8_t  stableCnt = 0, absentCnt = 0;
};

static Node       nodes[NUM_NODES];
static Preferences prefs;
static Mode       mode = MODE_BOTH;
static uint8_t    streamMode = 1;          // 0 off, 1 table, 2 json
static bool       booting = true;
static uint32_t   rfLastOffMs = 0;
static uint32_t   lastCycleMs = 0;
static uint32_t   muxErr = 0, busRecoveries = 0;
static portMUX_TYPE hxMux = portMUX_INITIALIZER_UNLOCKED;
static WebServer   server(80);
static bool       apMode = false;
static char       cmdBuf[64];
static uint8_t    cmdLen = 0;

// =====================================================================
//                              LED
// =====================================================================
static void ledWrite(uint8_t pr, uint8_t pg, uint8_t pb, uint8_t c) {
  digitalWrite(pr, ((c & 1) != 0) != LED_COMMON_ANODE ? HIGH : LOW);
  digitalWrite(pg, ((c & 2) != 0) != LED_COMMON_ANODE ? HIGH : LOW);
  digitalWrite(pb, ((c & 4) != 0) != LED_COMMON_ANODE ? HIGH : LOW);
}
static void nodeLed(int n, uint8_t c) { ledWrite(HW[n].ledR, HW[n].ledG, HW[n].ledB, c); }
static void hubLed(uint8_t c)         { ledWrite(HUB_R, HUB_G, HUB_B, c); }

static void ledInit() {
  for (int n = 0; n < NUM_NODES; n++) {
    pinMode(HW[n].ledR, OUTPUT); pinMode(HW[n].ledG, OUTPUT); pinMode(HW[n].ledB, OUTPUT);
    nodeLed(n, C_OFF);
  }
  pinMode(HUB_R, OUTPUT); pinMode(HUB_G, OUTPUT); pinMode(HUB_B, OUTPUT);
  hubLed(C_B);
}

static void updateLeds() {
  static uint32_t last = 0;
  uint32_t now = millis();
  if (now - last < 50) return;
  last = now;

  const bool needNfc = (mode != MODE_WEIGHT);
  const bool needHx  = (mode != MODE_NFC);
  int good = 0, en = 0;
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n]) { nodeLed(n, C_OFF); continue; }
    en++;
    const Node& nd = nodes[n];
    bool fault = (needNfc && !nd.nfcOk) || (needHx && !nd.hxOk);
    if (!fault) good++;
    const bool wPresent = (nd.scale != 0 && nd.grams >= WEIGHT_PRESENT_G);
    uint8_t c;
    if (booting)                              c = C_B;
    else if (fault)                           c = C_R;   // hardware fault
    else if (nd.tag && wPresent && nd.stable) c = C_G;   // tag + stable weight
    else if (nd.tag)                          c = C_Y;   // tag আছে
    else if (wPresent)                        c = C_M;   // weight আছে, tag নেই
    else                                      c = C_B;   // idle / ready
    nodeLed(n, c);
  }
  uint8_t h = booting ? C_B : (good == en ? C_G : (good > 0 ? C_Y : C_R));
  if (!booting && (now % 1000) < 80) h = C_OFF;          // heartbeat: firmware বেঁচে আছে
  hubLed(h);
}

// =====================================================================
//                         I2C + MUX
// =====================================================================
static void i2cBegin() {
  Wire.begin(PIN_SDA, PIN_SCL, I2C_FREQ_HZ);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
}

// SDA আটকে গেলে (slave মাঝপথে আটকে) 9টা clock দিয়ে ছাড়ানো + STOP
static void i2cRecover() {
  Wire.end();
  pinMode(PIN_SDA, INPUT_PULLUP);
  pinMode(PIN_SCL, OUTPUT_OPEN_DRAIN);
  digitalWrite(PIN_SCL, HIGH);
  delayMicroseconds(10);
  for (int i = 0; i < 9; i++) {
    digitalWrite(PIN_SCL, LOW);  delayMicroseconds(10);
    digitalWrite(PIN_SCL, HIGH); delayMicroseconds(10);
  }
  pinMode(PIN_SDA, OUTPUT_OPEN_DRAIN);
  digitalWrite(PIN_SDA, LOW);  delayMicroseconds(10);
  digitalWrite(PIN_SCL, HIGH); delayMicroseconds(10);
  digitalWrite(PIN_SDA, HIGH); delayMicroseconds(10);
  pinMode(PIN_SDA, INPUT_PULLUP);
  i2cBegin();
  busRecoveries++;
}

static void muxHardReset() {
  if (PIN_MUX_RESET < 0) return;
  pinMode(PIN_MUX_RESET, OUTPUT);
  digitalWrite(PIN_MUX_RESET, LOW);  delay(2);
  digitalWrite(PIN_MUX_RESET, HIGH); delay(2);
}

// ch = 0..7 => ঠিক ওই একটা channel ON. 0xFF => সব OFF. (একাধিক channel কখনো একসাথে ON করা হয় না)
static bool muxSelect(uint8_t ch) {
  const uint8_t v = (ch > 7) ? 0 : (uint8_t)(1u << ch);
  Wire.beginTransmission(MUX_ADDR);
  Wire.write(v);
  if (Wire.endTransmission() != 0) { muxErr++; return false; }
  if (Wire.requestFrom((int)MUX_ADDR, 1) != 1) { muxErr++; return false; }
  if ((uint8_t)Wire.read() != v) { muxErr++; return false; }   // readback verify
  return true;
}

// =====================================================================
//                    PN532 (minimal I2C driver)
// =====================================================================
// সব ফাংশন ধরে নেয় mux এ সঠিক channel আগে থেকেই select করা আছে.

static bool pnWriteCmd(const uint8_t* cmd, uint8_t len) {
  uint8_t buf[24];
  if (len > 14) return false;
  const uint8_t n = len + 1;                       // TFI + cmd bytes
  buf[0] = 0x00; buf[1] = 0x00; buf[2] = 0xFF;
  buf[3] = n;    buf[4] = (uint8_t)(~n + 1);
  buf[5] = 0xD4;
  uint8_t sum = 0xD4;
  for (uint8_t i = 0; i < len; i++) { buf[6 + i] = cmd[i]; sum += cmd[i]; }
  buf[6 + len] = (uint8_t)(~sum + 1);
  buf[7 + len] = 0x00;
  Wire.beginTransmission(PN532_ADDR);
  Wire.write(buf, (size_t)(8 + len));
  return Wire.endTransmission() == 0;
}

static bool pnReady() {
  if (Wire.requestFrom((int)PN532_ADDR, 1) != 1) return false;
  return (Wire.read() & 0x01) != 0;
}

static bool pnWaitReady(uint32_t timeoutMs) {
  const uint32_t t = millis();
  while (millis() - t < timeoutMs) {
    if (pnReady()) return true;
    delay(1);
  }
  return false;
}

static bool pnReadAck(uint32_t timeoutMs) {
  if (!pnWaitReady(timeoutMs)) return false;
  if (Wire.requestFrom((int)PN532_ADDR, 7) != 7) return false;
  uint8_t b[7];
  for (int i = 0; i < 7; i++) b[i] = (uint8_t)Wire.read();
  static const uint8_t ack[6] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};
  return (b[0] & 1) && memcmp(b + 1, ack, 6) == 0;
}

// return: payload length (>=0) অথবা negative error
static int pnReadResponse(uint8_t cmdCode, uint8_t* out, uint8_t maxOut, uint32_t timeoutMs) {
  if (!pnWaitReady(timeoutMs)) return -1;
  const int N = 32;
  int got = Wire.requestFrom((int)PN532_ADDR, N + 1);
  if (got < 10) return -2;
  uint8_t b[N + 1];
  for (int i = 0; i < got && i < N + 1; i++) b[i] = (uint8_t)Wire.read();
  if (!(b[0] & 1)) return -3;
  if (!(b[1] == 0x00 && b[2] == 0x00 && b[3] == 0xFF)) return -4;
  const uint8_t len = b[4], lcs = b[5];
  if ((uint8_t)(len + lcs) != 0) return -5;
  if (len < 2 || len > N - 8) return -6;           // len==1 => PN532 error frame
  if (b[6] != 0xD5 || b[7] != (uint8_t)(cmdCode + 1)) return -7;
  uint8_t sum = 0;
  for (uint8_t i = 0; i < len; i++) sum += b[6 + i];
  if ((uint8_t)(sum + b[6 + len]) != 0) return -8;
  const int plen = len - 2;
  for (int i = 0; i < plen && i < maxOut; i++) out[i] = b[8 + i];
  return plen;
}

static int pnCommand(const uint8_t* cmd, uint8_t len, uint8_t* out, uint8_t maxOut,
                     uint32_t ackMs, uint32_t respMs) {
  if (!pnWriteCmd(cmd, len)) return -10;
  delay(1);                                        // PN532 I2C tuning (Adafruit lib ও 1ms দেয়)
  if (!pnReadAck(ackMs)) return -11;
  delay(1);
  return pnReadResponse(cmd[0], out, maxOut, respMs);
}

static bool pnRf(bool on) {
  const uint8_t cmd[3] = {0x32, 0x01, (uint8_t)(on ? 0x01 : 0x00)};
  uint8_t t[4];
  return pnCommand(cmd, 3, t, sizeof(t), NFC_ACK_TIMEOUT_MS, NFC_ACK_TIMEOUT_MS) >= 0;
}

// FW version + SAM config + retry সেট + RF OFF
static bool pnInit(uint8_t* fwOut) {
  uint8_t resp[16];
  int r = -1;
  for (int a = 0; a < 3; a++) {
    static const uint8_t gfv[1] = {0x02};
    r = pnCommand(gfv, 1, resp, sizeof(resp), 60, 60);
    if (r >= 4) break;
    delay(60);
  }
  if (r < 4 || resp[0] != 0x32) return false;      // 0x32 = PN532 chip
  if (fwOut) { fwOut[0] = resp[0]; fwOut[1] = resp[1]; fwOut[2] = resp[2]; fwOut[3] = resp[3]; }
  static const uint8_t sam[4] = {0x14, 0x01, 0x14, 0x01};          // normal mode, IRQ ব্যবহার হচ্ছে না
  if (pnCommand(sam, 4, resp, sizeof(resp), 60, 60) < 0) return false;
  const uint8_t rty[5] = {0x32, 0x05, 0xFF, 0x01, NFC_RETRIES};     // MxRtyPassiveActivation
  if (pnCommand(rty, 5, resp, sizeof(resp), 60, 60) < 0) return false;
  pnRf(false);
  return true;
}

// 1 = tag পাওয়া গেছে, 0 = নেই, negative = error
static int pnPollOnce(uint8_t* uid, uint8_t& uidLen) {
  uint8_t resp[24];
  if (NFC_RF_GATING) {
    if (!pnRf(true)) return -20;
    delay(RF_SETTLE_MS);
  }
  static const uint8_t inList[3] = {0x4A, 0x01, 0x00};               // max 1 target, 106kbps type A
  const int r = pnCommand(inList, 3, resp, sizeof(resp), NFC_ACK_TIMEOUT_MS, NFC_RESP_TIMEOUT_MS);
  int result;
  if (r < 0) {
    result = r;
  } else if (r >= 6 && resp[0] >= 1 && resp[5] >= 1 && resp[5] <= 10 && (6 + resp[5]) <= r) {
    uidLen = resp[5];
    memcpy(uid, resp + 6, uidLen);
    result = 1;
  } else {
    result = 0;
  }
  if (NFC_RF_GATING) { if (!pnRf(false) && result >= 0) result = -21; }
  return result;
}

// =====================================================================
//                              HX711
// =====================================================================
static void hxInitPins() {
  for (int n = 0; n < NUM_NODES; n++) {
    pinMode(HW[n].hxSCK, OUTPUT);
    digitalWrite(HW[n].hxSCK, LOW);               // SCK HIGH >60µs থাকলে HX711 power-down হয়!
    pinMode(HW[n].hxDT, INPUT_PULLUP);            // HX711 না থাকলে DT HIGH থাকবে => "ready না"
  }
}

// ready থাকলে 24bit পড়ে (non-blocking). gain=128, channel A.
static bool hxReadRaw(uint8_t dt, uint8_t sck, int32_t& out) {
  if (digitalRead(dt) != LOW) return false;
  uint32_t v = 0;
  portENTER_CRITICAL(&hxMux);                     // মাঝপথে interrupt এলে SCK >60µs হয়ে যেতে পারে
  for (int i = 0; i < 24; i++) {
    digitalWrite(sck, HIGH); delayMicroseconds(1);
    v = (v << 1) | (uint32_t)(digitalRead(dt) ? 1 : 0);
    digitalWrite(sck, LOW);  delayMicroseconds(1);
  }
  digitalWrite(sck, HIGH); delayMicroseconds(1);  // 25th pulse => next = ch A, gain 128
  digitalWrite(sck, LOW);
  portEXIT_CRITICAL(&hxMux);
  if (v & 0x800000UL) v |= 0xFF000000UL;
  out = (int32_t)v;
  return true;
}

static inline bool hxSaturated(int32_t v) { return v >= 8388607 || v <= -8388608; }

static int32_t medianOf(const int32_t* a, uint8_t n) {
  int32_t t[MEDIAN_N];
  for (uint8_t i = 0; i < n; i++) t[i] = a[i];
  for (uint8_t i = 1; i < n; i++) {
    int32_t k = t[i]; int j = i - 1;
    while (j >= 0 && t[j] > k) { t[j + 1] = t[j]; j--; }
    t[j + 1] = k;
  }
  return t[n / 2];
}

static void hxRecompute(Node& nd) {
  if (nd.ringN == 0) return;
  nd.rawMed = medianOf(nd.ring, nd.ringN);
  int32_t mn = nd.ring[0], mx = nd.ring[0];
  for (uint8_t i = 1; i < nd.ringN; i++) { if (nd.ring[i] < mn) mn = nd.ring[i]; if (nd.ring[i] > mx) mx = nd.ring[i]; }
  if (nd.scale != 0) {
    nd.grams = (float)(nd.rawMed - nd.offset) / nd.scale;
    nd.stable = (nd.ringN >= MEDIAN_N) && ((float)(mx - mn) <= STABLE_BAND_G * fabsf(nd.scale));
  } else {
    nd.grams = (float)(nd.rawMed - nd.offset);
    nd.stable = (nd.ringN >= MEDIAN_N) && ((mx - mn) <= STABLE_BAND_RAW);
  }
}

static void hxSample(int n) {
  Node& nd = nodes[n];
  int32_t v;
  if (!hxReadRaw(HW[n].hxDT, HW[n].hxSCK, v)) return;
  if (HX_INVERT[n]) v = -v;
  nd.hxReads++;
  if (millis() - rfLastOffMs < HX_SETTLE_MS) { nd.hxDropped++; return; }   // RF এর ছোঁয়া থাকতে পারে
  if (hxSaturated(v)) { nd.hxSat++; return; }
  nd.ring[nd.ringI] = v;
  nd.ringI = (nd.ringI + 1) % MEDIAN_N;
  if (nd.ringN < MEDIAN_N) nd.ringN++;
  nd.lastHxGood = millis();
  nd.hxEverGood = true;
}

// blocking sample সংগ্রহ (tare/cal/diag এর জন্য). skipMs: শুরুর এত ms এর sample ফেলে দাও.
static int collectRaw(int n, int want, uint32_t timeoutMs, uint32_t skipMs, int32_t* out, bool dropSat) {
  const uint32_t t0 = millis();
  int got = 0;
  while (got < want && millis() - t0 < timeoutMs) {
    int32_t v;
    if (hxReadRaw(HW[n].hxDT, HW[n].hxSCK, v)) {
      if (HX_INVERT[n]) v = -v;
      if (millis() - t0 >= skipMs && !(dropSat && hxSaturated(v))) out[got++] = v;
    }
    delay(1);
  }
  return got;
}

static void statsOf(const int32_t* v, int n, double& mean, double& sd, int32_t& mn, int32_t& mx) {
  mean = 0; sd = 0; mn = v[0]; mx = v[0];
  for (int i = 0; i < n; i++) { mean += v[i]; if (v[i] < mn) mn = v[i]; if (v[i] > mx) mx = v[i]; }
  mean /= n;
  for (int i = 0; i < n; i++) sd += (v[i] - mean) * (v[i] - mean);
  sd = (n > 1) ? sqrt(sd / (n - 1)) : 0;
}

static int32_t medianBig(int32_t* a, int n) {          // n <= 40
  for (int i = 1; i < n; i++) { int32_t k = a[i]; int j = i - 1; while (j >= 0 && a[j] > k) { a[j + 1] = a[j]; j--; } a[j + 1] = k; }
  return a[n / 2];
}

// =====================================================================
//                           NFC scheduling
// =====================================================================
static void uidToHex(const uint8_t* u, uint8_t len, char* out) {
  for (uint8_t i = 0; i < len; i++) sprintf(out + 2 * i, "%02X", u[i]);
  out[2 * len] = 0;
}

static void nfcMarkFail(int n) {
  Node& nd = nodes[n];
  nd.pollErr++;
  nd.nfcFails++;
  if (nd.nfcFails < NFC_FAILS_BEFORE_RECOVER) return;
  // recovery: mux reset (optional) -> bus recover (ওই channel ON রেখে) -> PN532 re-init
  muxHardReset();
  muxSelect(HW[n].muxCh);
  i2cRecover();
  bool ok = muxSelect(HW[n].muxCh) && pnInit(nd.fw);
  nd.nfcFails = 0;
  if (ok) { nd.recoveries++; nd.nfcOk = true; }
  else    { nd.nfcOk = false; nd.nfcNextTry = millis() + NFC_RETRY_BACKOFF_MS; }
  if (nd.tag) { nd.tag = false; Serial.printf("[EVT] N%d TAG LOST (nfc error)\n", n + 1); }
}

static void nfcPollNode(int n) {
  Node& nd = nodes[n];
  if (!muxSelect(HW[n].muxCh)) { nfcMarkFail(n); return; }

  if (!nd.nfcOk) {                                  // আগে মরা ছিল -> আবার চেষ্টা
    if (pnInit(nd.fw)) { nd.nfcOk = true; nd.nfcFails = 0; Serial.printf("[EVT] N%d NFC back online\n", n + 1); }
    else { nd.nfcNextTry = millis() + NFC_RETRY_BACKOFF_MS; return; }
  }

  uint8_t uid[10]; uint8_t len = 0;
  const int r = pnPollOnce(uid, len);
  if (r < 0) { nfcMarkFail(n); return; }

  nd.pollOk++;
  nd.nfcFails = 0;
  if (r == 1) {
    nd.miss = 0;
    const bool changed = !nd.tag || nd.uidLen != len || memcmp(nd.uid, uid, len) != 0;
    if (changed) {
      nd.tag = true; nd.uidLen = len; memcpy(nd.uid, uid, len);
      char hex[24]; uidToHex(uid, len, hex);
      Serial.printf("[EVT] N%d TAG %s\n", n + 1, hex);
    }
  } else if (nd.tag && ++nd.miss >= NFC_MISS_LIMIT) {
    nd.tag = false; nd.miss = 0;
    Serial.printf("[EVT] N%d TAG REMOVED\n", n + 1);
  }
}

static void runNfcPhase() {
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n]) continue;
    if ((int32_t)(millis() - nodes[n].nfcNextTry) < 0) continue;     // backoff চলছে
    nfcPollNode(n);
  }
  muxSelect(0xFF);                                  // সব channel OFF = bus এ শুধু mux দেখা যায়
  rfLastOffMs = millis();
}

// =====================================================================
//                         Weight phase / health
// =====================================================================
static void handleSerial();
static void webService();

static void runWeightPhase(uint32_t durMs) {
  const uint32_t t0 = millis();
  while (millis() - t0 < durMs) {
    for (int n = 0; n < NUM_NODES; n++) if (NODE_ENABLED[n]) hxSample(n);
    handleSerial();
    webService();
    updateLeds();
    delay(1);
  }
}


// =====================================================================
//             Jar session: PLACED / UPDATED / REMOVED events
// =====================================================================
struct ApiEvt { uint8_t node; char type[9]; char uid[21]; float g; uint32_t ms; };
static ApiEvt   apiQ[16];
static uint8_t  apiHead = 0, apiCount = 0;
static uint32_t apiNextTry = 0, apiSent = 0, apiFail = 0;
static char     evLog[8][72];
static uint8_t  evN = 0;                                  // 256 % 8 == 0 তাই wrap নিরাপদ
static uint32_t evTotal = 0;

static void pushEvent(int n, const char* type, const char* uid, float g) {
  char line[72];
  snprintf(line, sizeof(line), "%lus N%d %s %s %.1fg", (unsigned long)(millis() / 1000), n + 1, type, uid[0] ? uid : "-", g);
  strncpy(evLog[evN % 8], line, 71); evLog[evN % 8][71] = 0; evN++; evTotal++;
  Serial.printf("[EVT] %s\n", line);
  if (!API_URL[0]) return;
  if (apiCount >= 16) { apiHead = (apiHead + 1) % 16; apiCount--; }      // পুরনোটা ফেলো
  ApiEvt& e = apiQ[(apiHead + apiCount) % 16];
  e.node = (uint8_t)n; e.g = g; e.ms = millis();
  strncpy(e.type, type, 8); e.type[8] = 0;
  strncpy(e.uid, uid, 20); e.uid[20] = 0;
  apiCount++;
}

static void sessionStep(int n) {
  Node& nd = nodes[n];
  if (nd.scale == 0 || !nd.hxEverGood) return;               // আগে tare + cal করো
  const bool present = nd.grams >= (nd.sess ? JAR_REMOVE_G : JAR_PLACE_G);
  char hex[24] = "";
  if (!nd.sess) {
    if (present && nd.tag && nd.stable) {
      if (++nd.stableCnt >= SESSION_STABLE_CYCLES) {
        nd.sess = true; nd.sessLen = nd.uidLen; memcpy(nd.sessUid, nd.uid, nd.uidLen);
        nd.jarG = nd.grams; nd.absentCnt = 0;
        uidToHex(nd.sessUid, nd.sessLen, hex);
        pushEvent(n, "PLACED", hex, nd.jarG);
      }
    } else nd.stableCnt = 0;
  } else {
    uidToHex(nd.sessUid, nd.sessLen, hex);
    if (!present) {
      if (++nd.absentCnt >= JAR_REMOVE_CYCLES) {
        pushEvent(n, "REMOVED", hex, nd.jarG);
        nd.sess = false; nd.stableCnt = 0; nd.absentCnt = 0;
      }
    } else {
      nd.absentCnt = 0;
      if (nd.stable && fabsf(nd.grams - nd.jarG) >= JAR_UPDATE_DELTA_G) {
        nd.jarG = nd.grams;
        pushEvent(n, "UPDATED", hex, nd.jarG);
      }
    }
  }
}

// queue থেকে একটা করে event ব্যাকএন্ডে POST (RF বন্ধ থাকা অবস্থায়, ছোট timeout)
static void apiService() {
  if (!API_URL[0] || apiCount == 0 || WiFi.status() != WL_CONNECTED) return;
  if ((int32_t)(millis() - apiNextTry) < 0) return;
  const ApiEvt& e = apiQ[apiHead];
  char body[220];
  snprintf(body, sizeof(body), "{\"device\":\"%s\",\"node\":%d,\"event\":\"%s\",\"uid\":\"%s\",\"grams\":%.1f,\"uptime_ms\":%lu}",
           DEVICE_ID, e.node + 1, e.type, e.uid, e.g, (unsigned long)e.ms);
  HTTPClient http;
  http.setConnectTimeout(1500);
  http.setTimeout(1500);
  bool ok = false;
  if (http.begin(API_URL)) {
    http.addHeader("Content-Type", "application/json");
    const int code = http.POST((uint8_t*)body, strlen(body));
    ok = (code >= 200 && code < 300);
    http.end();
  }
  if (ok) { apiHead = (apiHead + 1) % 16; apiCount--; apiSent++; apiNextTry = 0; }
  else    { apiFail++; apiNextTry = millis() + 5000; }
}

static void evaluateHealth() {
  const uint32_t now = millis();
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n]) continue;
    Node& nd = nodes[n];
    nd.hxOk = nd.hxEverGood && (now - nd.lastHxGood < HX_FAULT_MS);
    hxRecompute(nd);
    sessionStep(n);
  }
}


// ---- সুন্দর Serial table (প্রতি ২ সেকেন্ডে) ----
static void printTable() {
  static uint32_t last = 0;
  if (millis() - last < 2000) return;
  last = millis();
  const char* mn = (mode == MODE_BOTH) ? "BOTH" : (mode == MODE_NFC ? "NFC" : "WEIGHT");
  Serial.printf("\n--- up %lus | mode %s | cycle %lums | %s | busRec %lu ---\n",
                (unsigned long)(millis() / 1000), mn, (unsigned long)lastCycleMs,
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : (apMode ? "AP 192.168.4.1" : "no WiFi"),
                (unsigned long)busRecoveries);
  Serial.println(" #  NFC   TAG UID               WEIGHT(g)  STABLE  HX    NFC ok/err");
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n]) { Serial.printf(" %d  (not connected)\n", n + 1); continue; }
    const Node& nd = nodes[n];
    char hex[24] = "-";
    if (nd.tag) uidToHex(nd.uid, nd.uidLen, hex);
    char w[16];
    if (nd.hxEverGood) snprintf(w, sizeof(w), "%.1f%s", nd.grams, nd.scale != 0 ? "" : "*");
    else snprintf(w, sizeof(w), "--");
    Serial.printf(" %d  %-4s  %-20s %-10s %-6s  %-4s  %lu/%lu\n", n + 1,
                  nd.nfcOk ? "OK" : "DOWN", hex, w, nd.stable ? "yes" : "no", nd.hxOk ? "OK" : "DOWN",
                  (unsigned long)nd.pollOk, (unsigned long)nd.pollErr);
  }
  Serial.println(" (* = calibrate করা নেই, raw count; 'tare all' ও 'cal <n> <g>' চালাও)");
}

static void printStream() {
  Serial.printf("{\"t\":%lu,\"cyc\":%lu,\"nodes\":[", (unsigned long)millis(), (unsigned long)lastCycleMs);
  for (int n = 0; n < NUM_NODES; n++) {
    const Node& nd = nodes[n];
    char hex[24] = "";
    if (nd.tag) uidToHex(nd.uid, nd.uidLen, hex);
    Serial.printf("%s{\"n\":%d,\"nfc\":%d,\"tag\":\"%s\",\"g\":%.1f,\"raw\":%ld,\"st\":%d,\"hx\":%d,\"cal\":%d}",
                  n ? "," : "", n + 1, nd.nfcOk ? 1 : 0, hex, nd.grams, (long)nd.rawMed,
                  nd.stable ? 1 : 0, nd.hxOk ? 1 : 0, nd.scale != 0 ? 1 : 0);
  }
  Serial.println("]}");
}

// =====================================================================
//                       Persistent calibration
// =====================================================================
static void calLoad() {
  prefs.begin("hub", false);
  for (int n = 0; n < NUM_NODES; n++) {
    char k[4];
    snprintf(k, sizeof(k), "o%d", n); nodes[n].offset = prefs.getInt(k, 0);
    snprintf(k, sizeof(k), "s%d", n); nodes[n].scale  = prefs.getFloat(k, 0.0f);
  }
}
static void calSave(int n) {
  char k[4];
  snprintf(k, sizeof(k), "o%d", n); prefs.putInt(k, nodes[n].offset);
  snprintf(k, sizeof(k), "s%d", n); prefs.putFloat(k, nodes[n].scale);
}

// =====================================================================
//                         Diagnostics / commands
// =====================================================================
static void printHelp() {
  Serial.println(F(
    "\n=== ZAN Hub diag commands ===\n"
    " help                 এই তালিকা\n"
    " status               সব node এর অবস্থা + counter\n"
    " scan                 I2C scan (upstream-এ শুধু 0x70; প্রতি channel-এ 0x24 আসা উচিত)\n"
    " nfc [n]              PN532 firmware version পড়া (init test)\n"
    " hx [n]               HX711 raw: rate, noise, saturation পরীক্ষা (RF OFF)\n"
    " noise <n>            RF OFF বনাম RF ON এ load cell noise তুলনা (RF coupling টেস্ট)\n"
    " tare [n|all]         শূন্য সেট (platform খালি রেখে)\n"
    " cal <n> <grams>      জানা ওজন রেখে scale সেট\n"
    " mode both|nfc|w      scheduler mode (debug এর জন্য আলাদা করে চালাও)\n"
    " stream table|json|off   Serial output ধরণ (default table)\n"
    " led                  সব LED এর R/G/B টেস্ট\n"
    " recover              I2C bus recovery জোর করে\n"
    " reboot\n"));
}

static const char* resetReasonStr(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "POWERON";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC(crash)";
    case ESP_RST_INT_WDT:  return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_BROWNOUT: return "BROWNOUT(power সমস্যা!)";
    default:               return "OTHER";
  }
}

static void cmdStatus() {
  Serial.printf("FW %s | uptime %lus | mode %d | cycle %lums | muxErr %lu | busRecover %lu | heap %u\n",
                FW_VERSION, (unsigned long)(millis() / 1000), (int)mode, (unsigned long)lastCycleMs,
                (unsigned long)muxErr, (unsigned long)busRecoveries, (unsigned)ESP.getFreeHeap());
  for (int n = 0; n < NUM_NODES; n++) {
    const Node& nd = nodes[n];
    char hex[24] = "-";
    if (nd.tag) uidToHex(nd.uid, nd.uidLen, hex);
    Serial.printf(" N%d NFC:%s fw=%u.%u ok=%lu err=%lu rec=%lu tag=%s | HX:%s raw=%ld g=%.2f st=%d reads=%lu drop=%lu sat=%lu | cal=%s\n",
                  n + 1, nd.nfcOk ? "OK " : "DOWN", nd.fw[1], nd.fw[2],
                  (unsigned long)nd.pollOk, (unsigned long)nd.pollErr, (unsigned long)nd.recoveries, hex,
                  nd.hxOk ? "OK " : "DOWN", (long)nd.rawMed, nd.grams, nd.stable ? 1 : 0,
                  (unsigned long)nd.hxReads, (unsigned long)nd.hxDropped, (unsigned long)nd.hxSat,
                  nd.scale != 0 ? "yes" : "NO");
  }
}

static void scanBus() {
  int found = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { Serial.printf(" 0x%02X", a); found++; }
  }
  if (!found) Serial.print(" (কিছু নেই)");
  Serial.println();
}

static void cmdScan() {
  muxSelect(0xFF);
  Serial.print("Upstream (সব channel OFF) [শুধু 0x70 আশা করি]:");
  scanBus();
  for (int n = 0; n < NUM_NODES; n++) {
    const bool ok = muxSelect(HW[n].muxCh);
    Serial.printf("Node %d (ch%d, mux %s) [0x70 + 0x24 আশা করি]:", n + 1, HW[n].muxCh, ok ? "ok" : "FAIL");
    scanBus();
  }
  muxSelect(0xFF);
}

static void cmdNfc(int only) {
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n] || (only >= 0 && only != n)) continue;
    Node& nd = nodes[n];
    if (!muxSelect(HW[n].muxCh)) { Serial.printf("N%d: mux select FAIL\n", n + 1); continue; }
    const bool ok = pnInit(nd.fw);
    nd.nfcOk = ok;
    if (ok) Serial.printf("N%d: PN532 OK  (IC=0x%02X  FW %u.%u  support=0x%02X)\n", n + 1, nd.fw[0], nd.fw[1], nd.fw[2], nd.fw[3]);
    else    Serial.printf("N%d: PN532 FAIL  -> DIP switch (I2C mode), SDA/SCL, 3.3V/5V, মুখোমুখি pull-up দেখো\n", n + 1);
  }
  muxSelect(0xFF);
  rfLastOffMs = millis();
}

static void cmdHx(int only) {
  for (int n = 0; n < NUM_NODES; n++) {
    if (!NODE_ENABLED[n] || (only >= 0 && only != n)) continue;
    int32_t v[40];
    const uint32_t t0 = millis();
    const int got = collectRaw(n, 40, 3000, 0, v, false);
    const float el = (millis() - t0) / 1000.0f;
    Serial.printf("N%d HX711: ", n + 1);
    if (got == 0) {
      Serial.printf("NO DATA (DT=%d). DT সবসময় HIGH => HX711 power/GND, DT-SCK উল্টো, বা তার ঢিলা\n", digitalRead(HW[n].hxDT));
      continue;
    }
    double mean, sd; int32_t mn, mx;
    statsOf(v, got, mean, sd, mn, mx);
    int sat = 0;
    for (int i = 0; i < got; i++) if (hxSaturated(v[i])) sat++;
    const float rate = got / el;
    Serial.printf("%d samples, %.1f SPS, mean=%.0f sd=%.1f min=%ld max=%ld", got, rate, mean, sd, (long)mn, (long)mx);
    if (sat)            Serial.print("  [SATURATED: load cell তার/E+ E- ভুল বা ঢিলা]");
    else if (rate > 20) Serial.print("  [~80SPS: HX711 RATE পিন HIGH, 10SPS এ নামাও]");
    else if (sd > 600)  Serial.print("  [NOISY: power/তার/RF দেখো]");
    else                Serial.print("  [OK]");
    Serial.println();
  }
}

static void cmdNoise(int n) {
  if (n < 0) { Serial.println("ব্যবহার: noise <1-4>"); return; }
  int32_t a[15], b[15];
  Serial.printf("N%d: RF OFF এ ~2s, তারপর RF ON এ ~2.5s ...\n", n + 1);
  muxSelect(HW[n].muxCh); pnRf(false);
  const int na = collectRaw(n, 15, 3500, HX_SETTLE_MS, a, true);
  pnRf(true);
  const int nb = collectRaw(n, 15, 3500, HX_SETTLE_MS + 150, b, true);
  pnRf(false); muxSelect(0xFF);
  rfLastOffMs = millis();
  if (na < 5 || nb < 5) { Serial.printf("যথেষ্ট sample নেই (RF off=%d, on=%d). 'hx %d' দিয়ে আগে HX711 ঠিক করো\n", na, nb, n + 1); return; }
  double ma, sa, mb, sb; int32_t i1, i2;
  statsOf(a, na, ma, sa, i1, i2);
  statsOf(b, nb, mb, sb, i1, i2);
  const double shift = mb - ma;
  Serial.printf("RF OFF: mean=%.0f sd=%.1f\nRF ON : mean=%.0f sd=%.1f\nshift (ON-OFF) = %.0f counts", ma, sa, mb, sb, shift);
  if (nodes[n].scale != 0) Serial.printf(" = %.2f g", shift / nodes[n].scale);
  Serial.println();
  if (fabs(shift) > 3 * (sa + 1) || sb > 2 * (sa + 1))
    Serial.println("=> RF coupling আছে: antenna/ load cell দূরে সরাও, সিগন্যাল তারে ferrite/ shield, TDM (এই firmware) রাখো");
  else
    Serial.println("=> RF এর প্রভাব কম. ভালো.");
}

static void doTare(int n) {
  if (!NODE_ENABLED[n]) { Serial.printf("N%d not connected\n", n + 1); return; }
  int32_t v[16];
  const int got = collectRaw(n, 8, 4000, HX_SETTLE_MS, v, true);
  if (got < 5) { Serial.printf("N%d tare FAIL (sample=%d)\n", n + 1, got); return; }
  nodes[n].offset = medianBig(v, got);
  nodes[n].ringN = 0; nodes[n].ringI = 0;
  calSave(n);
  Serial.printf("N%d tare OK offset=%ld\n", n + 1, (long)nodes[n].offset);
}

static void doCal(int n, float grams) {
  if (!NODE_ENABLED[n]) { Serial.printf("N%d not connected\n", n + 1); return; }
  if (grams <= 0) { Serial.println("ব্যবহার: cal <1-4> <grams>   (ওজন > 0)"); return; }
  int32_t v[16];
  const int got = collectRaw(n, 8, 4000, HX_SETTLE_MS, v, true);
  if (got < 5) { Serial.printf("N%d cal FAIL (sample=%d)\n", n + 1, got); return; }
  const int32_t med = medianBig(v, got);
  const float sc = (float)(med - nodes[n].offset) / grams;
  if (fabsf(sc) < 1.0f) { Serial.printf("N%d cal FAIL: scale খুব ছোট (%.3f). ওজন রাখা হয়েছে? tare করা হয়েছে?\n", n + 1, sc); return; }
  nodes[n].scale = sc;
  nodes[n].ringN = 0; nodes[n].ringI = 0;
  calSave(n);
  Serial.printf("N%d cal OK scale=%.3f counts/g%s\n", n + 1, sc, sc < 0 ? "  (negative: A+/A- উল্টো, সমস্যা নেই)" : "");
}

static void cmdLed() {
  Serial.println("LED test: R, G, B, সাদা — প্রতিটা node ও hub এ রঙ মিলছে কিনা দেখো (রঙ উল্টো হলে R/G/B তার বদলাও)");
  static const uint8_t seq[4] = {C_R, C_G, C_B, C_W};
  static const char* nm[4] = {"RED", "GREEN", "BLUE", "WHITE"};
  for (int s = 0; s < 4; s++) {
    Serial.printf(" %s\n", nm[s]);
    for (int n = 0; n < NUM_NODES; n++) nodeLed(n, seq[s]);
    hubLed(seq[s]);
    delay(700);
  }
}

static int parseNode(const char* s) {                // nullptr/"all" => -1, ভুল => -2
  if (!s || !strcasecmp(s, "all")) return -1;
  const int v = atoi(s);
  return (v >= 1 && v <= NUM_NODES) ? v - 1 : -2;
}

static void handleCommand(char* line) {
  char* sv = nullptr;
  char* cmd = strtok_r(line, " \t\r\n", &sv);
  if (!cmd) return;
  char* a1 = strtok_r(nullptr, " \t\r\n", &sv);
  char* a2 = strtok_r(nullptr, " \t\r\n", &sv);
  for (char* p = cmd; *p; ++p) *p = (char)tolower(*p);

  if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) printHelp();
  else if (!strcmp(cmd, "status")) cmdStatus();
  else if (!strcmp(cmd, "scan"))   cmdScan();
  else if (!strcmp(cmd, "nfc"))    { int n = parseNode(a1); if (n == -2) Serial.println("node 1-4"); else cmdNfc(n); }
  else if (!strcmp(cmd, "hx"))     { int n = parseNode(a1); if (n == -2) Serial.println("node 1-4"); else cmdHx(n); }
  else if (!strcmp(cmd, "noise"))  cmdNoise(a1 ? parseNode(a1) : -2);
  else if (!strcmp(cmd, "tare"))   { int n = parseNode(a1); if (n == -2) Serial.println("node 1-4 বা all"); else for (int i = 0; i < NUM_NODES; i++) if (n < 0 || n == i) doTare(i); }
  else if (!strcmp(cmd, "cal"))    { int n = a1 ? parseNode(a1) : -2; if (n < 0 || !a2) Serial.println("ব্যবহার: cal <1-4> <grams>"); else doCal(n, (float)atof(a2)); }
  else if (!strcmp(cmd, "mode"))   {
    if (a1 && !strcasecmp(a1, "both")) mode = MODE_BOTH;
    else if (a1 && !strcasecmp(a1, "nfc")) mode = MODE_NFC;
    else if (a1 && !strcasecmp(a1, "w")) mode = MODE_WEIGHT;
    else { Serial.println("mode both|nfc|w"); return; }
    Serial.printf("mode = %d\n", (int)mode);
  }
  else if (!strcmp(cmd, "stream")) {
    if (a1 && !strcasecmp(a1, "off")) streamMode = 0;
    else if (a1 && !strcasecmp(a1, "json")) streamMode = 2;
    else streamMode = 1;
    Serial.printf("stream mode = %d (0 off, 1 table, 2 json)\n", (int)streamMode);
  }
  else if (!strcmp(cmd, "led"))    cmdLed();
  else if (!strcmp(cmd, "recover")) { muxSelect(0xFF); i2cRecover(); muxHardReset(); Serial.println("I2C recovered"); }
  else if (!strcmp(cmd, "reboot")) ESP.restart();
  else Serial.println("অচেনা command. 'help' লেখো");
}

static void handleSerial() {
  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (cmdLen > 0) { cmdBuf[cmdLen] = 0; cmdLen = 0; handleCommand(cmdBuf); }
    } else if (cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}


// =====================================================================
//                       WiFi + Web dashboard
// =====================================================================
static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>ZAN Hub</title>
<style>
body{margin:0;font-family:system-ui,sans-serif;background:#0f1419;color:#e6e6e6}
header{padding:12px 16px;background:#161d26;display:flex;justify-content:space-between;flex-wrap:wrap;gap:8px}
h1{font-size:18px;margin:0}#st{font-size:13px;color:#8aa}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(250px,1fr));gap:12px;padding:12px}
.card{background:#161d26;border-radius:10px;padding:14px;border-top:6px solid #444}
.card h2{margin:0 0 8px;font-size:16px;display:flex;justify-content:space-between}
.w{font-size:34px;font-weight:700;margin:6px 0}.w small{font-size:14px;color:#8aa}
.row{display:flex;justify-content:space-between;font-size:13px;padding:2px 0;color:#9ab}
.tag{font-family:monospace;color:#ffd54f}.bad{color:#ff6b6b}.good{color:#6bff95}
button,select{background:#243242;color:#fff;border:0;border-radius:6px;padding:6px 10px;margin:6px 4px 0 0;cursor:pointer}
.bar{padding:0 16px 16px}
</style></head><body>
<header><h1>ZAN Hub</h1><div id="st">connecting...</div></header>
<div class="grid" id="g"></div>
<div class="bar"><b>Events</b><pre id="ev" style="font-size:12px;color:#9ab;margin:4px 0"></pre></div>
<div class="bar">Mode: <select id="m" onchange="cmd('mode&v='+this.value)"><option value="both">NFC + Weight</option><option value="nfc">NFC only</option><option value="w">Weight only</option></select>
<button onclick="cmd('tare&n=0')">Tare all</button></div>
<script>
const col={R:'#e53935',G:'#43a047',B:'#1e88e5',Y:'#fdd835',M:'#d81b60'};
function state(d){const wp=d.cal&&d.g>=5;
 if(!d.nfc||!d.hx)return'R';if(d.tag&&wp&&d.st)return'G';if(d.tag)return'Y';if(wp)return'M';return'B';}
async function cmd(q){try{await fetch('/cmd?c='+q);}catch(e){}}
function cal(n){const g=prompt('Known weight on Node '+n+' (grams)?');if(g)cmd('cal&n='+n+'&g='+g);}
async function tick(){try{const d=await (await fetch('/api')).json();
 document.getElementById('st').textContent='up '+d.up+'s | cycle '+d.cyc+'ms | '+d.mode+' | RSSI '+d.rssi+' | busRec '+d.rec;
 document.getElementById('g').innerHTML=d.nodes.map(x=>{if(!x.en)return '<div class="card" style="opacity:.4"><h2>Node '+x.n+'</h2>not connected</div>';const s=state(x);
 return '<div class="card" style="border-color:'+col[s]+'"><h2>Node '+x.n+'<span style="color:'+col[s]+'">&#9679;</span></h2>'+
 '<div class="w">'+(x.hx?x.g.toFixed(1):'--')+' <small>'+(x.cal?'g':'raw (uncalibrated)')+(x.st?' &#10003;':'')+'</small></div>'+
 '<div class="row"><span>Tag</span><span class="tag">'+(x.tag||'-')+'</span></div>'+
 '<div class="row"><span>Saved jar</span><span class="tag">'+(x.jar?x.jar+' @ '+x.jg.toFixed(1)+'g':'-')+'</span></div>'+
 '<div class="row"><span>NFC</span><span class="'+(x.nfc?'good':'bad')+'">'+(x.nfc?'OK':'DOWN')+' ('+x.ok+'/'+x.err+')</span></div>'+
 '<div class="row"><span>HX711</span><span class="'+(x.hx?'good':'bad')+'">'+(x.hx?'OK':'DOWN')+'</span></div>'+
 '<button onclick="cmd(\'tare&n='+x.n+'\')">Tare</button><button onclick="cal('+x.n+')">Calibrate</button></div>';}).join('');
 document.getElementById('ev').textContent=d.ev.join('\n');
 document.getElementById('m').value=d.mode==='NFC'?'nfc':(d.mode==='WEIGHT'?'w':'both');
}catch(e){document.getElementById('st').textContent='offline';}}
setInterval(tick,700);tick();
</script></body></html>)HTML";

static String buildJson() {
  const char* mn = (mode == MODE_BOTH) ? "BOTH" : (mode == MODE_NFC ? "NFC" : "WEIGHT");
  String j;
  j.reserve(900);
  char b[300];
  snprintf(b, sizeof(b), "{\"up\":%lu,\"cyc\":%lu,\"mode\":\"%s\",\"rssi\":%d,\"rec\":%lu,\"nodes\":[",
           (unsigned long)(millis() / 1000), (unsigned long)lastCycleMs, mn,
           WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0, (unsigned long)busRecoveries);
  j += b;
  for (int n = 0; n < NUM_NODES; n++) {
    const Node& nd = nodes[n];
    char hex[24] = "";
    if (nd.tag) uidToHex(nd.uid, nd.uidLen, hex);
    char jarHex[24] = "";
    if (nd.sess) uidToHex(nd.sessUid, nd.sessLen, jarHex);
    snprintf(b, sizeof(b), "%s{\"n\":%d,\"nfc\":%d,\"tag\":\"%s\",\"g\":%.1f,\"raw\":%ld,\"st\":%d,\"hx\":%d,\"cal\":%d,\"ok\":%lu,\"err\":%lu,\"en\":%d,\"jar\":\"%s\",\"jg\":%.1f}",
             n ? "," : "", n + 1, nd.nfcOk ? 1 : 0, hex, nd.grams, (long)nd.rawMed, nd.stable ? 1 : 0,
             nd.hxOk ? 1 : 0, nd.scale != 0 ? 1 : 0, (unsigned long)nd.pollOk, (unsigned long)nd.pollErr, NODE_ENABLED[n] ? 1 : 0, jarHex, nd.jarG);
    j += b;
  }
  j += "],\"ev\":[";
  const uint8_t cnt = evTotal < 8 ? (uint8_t)evTotal : 8;
  for (uint8_t i = 0; i < cnt; i++) {
    j += (i ? ",\"" : "\"");
    j += evLog[(uint8_t)(evN - 1 - i) % 8];
    j += "\"";
  }
  j += "]}";
  return j;
}

static void webCmd() {
  const String c = server.arg("c");
  const int n = server.arg("n").toInt();                 // 0 = all, 1..4
  if (c == "tare")      { for (int i = 0; i < NUM_NODES; i++) if (n == 0 || n == i + 1) doTare(i); }
  else if (c == "cal")  { if (n >= 1 && n <= NUM_NODES) doCal(n - 1, server.arg("g").toFloat()); }
  else if (c == "mode") {
    const String v = server.arg("v");
    if (v == "nfc") mode = MODE_NFC; else if (v == "w") mode = MODE_WEIGHT; else mode = MODE_BOTH;
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

static void webService() { server.handleClient(); }      // শুধু weight phase / loop মাথায় ডাকা হয় (RF OFF সময়)

static void wifiStart() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("WiFi '%s' এ কানেক্ট হচ্ছে", WIFI_SSID);
  const uint32_t t = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t < WIFI_CONNECT_TIMEOUT_MS) { delay(250); Serial.print("."); }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Dashboard: http://%s  (বা http://zanhub.local)\n", WiFi.localIP().toString().c_str());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
    apMode = true;
    Serial.printf("WiFi পাওয়া যায়নি -> hotspot '%s' (পাস %s), Dashboard: http://192.168.4.1\n", AP_SSID, AP_PASS);
  }
  MDNS.begin("zanhub");
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", INDEX_HTML); });
  server.on("/api", HTTP_GET, []() { server.send(200, "application/json", buildJson()); });
  server.on("/cmd", HTTP_GET, webCmd);
  server.begin();
}

// =====================================================================
//                          setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);
  const uint32_t ts = millis();
  while (!Serial && millis() - ts < 1500) delay(10);   // native-USB হলে একটু অপেক্ষা
  ledInit();
  Serial.printf("\n\n=== ZAN Hub v%s ===\nReset reason: %s\n", FW_VERSION, resetReasonStr(esp_reset_reason()));

  hxInitPins();
  calLoad();
  if (PIN_MUX_RESET >= 0) { pinMode(PIN_MUX_RESET, OUTPUT); digitalWrite(PIN_MUX_RESET, HIGH); }
  i2cBegin();
  delay(500);                                          // PN532 boot + HX711 settle (power-up)

  if (!muxSelect(0xFF)) Serial.println("!! PCA9548A (0x70) সাড়া দিচ্ছে না: SDA/SCL, VCC, A0-A2, RESET পিন দেখো");

  for (int n = 0; n < NUM_NODES; n++) {
    nodes[n].lastHxGood = millis();
    if (!NODE_ENABLED[n]) { Serial.printf("N%d: not connected (NODE_ENABLED=false)\n", n + 1); continue; }
    if (muxSelect(HW[n].muxCh) && pnInit(nodes[n].fw)) {
      nodes[n].nfcOk = true;
      Serial.printf("N%d PN532 OK (FW %u.%u)\n", n + 1, nodes[n].fw[1], nodes[n].fw[2]);
    } else {
      nodes[n].nfcOk = false;
      nodes[n].nfcNextTry = millis() + 1000;
      Serial.printf("N%d PN532 FAIL (পরে আবার চেষ্টা হবে)\n", n + 1);
    }
  }
  muxSelect(0xFF);
  rfLastOffMs = millis();
  wifiStart();
  booting = false;
  Serial.println("Ready. 'help' লিখলে diag command দেখাবে.");
}

void loop() {
  const uint32_t t0 = millis();
  handleSerial();
  webService();
  updateLeds();
  if (mode != MODE_WEIGHT) runNfcPhase();
  if (mode != MODE_NFC)    runWeightPhase(mode == MODE_WEIGHT ? 300 : WEIGHT_PHASE_MS);
  else                     delay(NFC_ONLY_GAP_MS);
  evaluateHealth();
  apiService();
  lastCycleMs = millis() - t0;
  if (streamMode == 2) printStream();
  else if (streamMode == 1) printTable();
}
