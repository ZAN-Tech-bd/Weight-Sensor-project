// secrets.example.h  ->  কপি করে নাম দাও "secrets.h" (এই ফাইল git এ যায় না) এবং নিজের মান বসাও.
#pragma once

constexpr char WIFI_SSID[] = "YOUR_WIFI_SSID";
constexpr char WIFI_PASS[] = "YOUR_WIFI_PASSWORD";

// WiFi না পেলে ESP32 নিজেই এই hotspot তৈরি করবে (dashboard: http://192.168.4.1)
constexpr char AP_SSID[]   = "ZAN-Hub";
constexpr char AP_PASS[]   = "change-me-8chars";   // কমপক্ষে ৮ অক্ষর
