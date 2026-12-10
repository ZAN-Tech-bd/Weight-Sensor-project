# Backend API (event sync)

The firmware can POST every jar event to a backend. Set `API_URL` in `hub_firmware.ino`, for example `"http://192.168.1.10:3000/api/events"`. If `API_URL` is empty, events stay on the serial monitor and dashboard only.

## Event payload

`POST <API_URL>` with `Content-Type: application/json`:

```json
{
  "device": "zan-hub-1",
  "node": 2,
  "event": "PLACED",
  "uid": "26A72507",
  "grams": 71.0,
  "uptime_ms": 92113
}
```

| Field | Description |
|---|---|
| `device` | `DEVICE_ID` of the hub |
| `node` | station number 1–4 |
| `event` | `PLACED`, `UPDATED` or `REMOVED` |
| `uid` | NFC tag UID (hex) latched when the jar was placed |
| `grams` | last stable weight |
| `uptime_ms` | milliseconds since hub boot (the hub has no real-time clock) |

A `2xx` response removes the event from the queue.

## Delivery behaviour

- The hub keeps up to **16** events in RAM; when full, the oldest is dropped.
- One event is sent per scheduler cycle, with a 1.5 s connect/read timeout. After a failure it waits 5 s before retrying.
- Delivery is **at-least-once**: if the server stores an event but the response is lost, the hub resends it. De-duplicate on `(device, node, event, uid, uptime_ms)`.
- The queue is lost on reboot. `uptime_ms` restarts at 0, so assign the event time (`created_at`) on the server when the request arrives.

## Proposed PostgreSQL schema

This is a proposal; the server is not part of this repository yet.

```sql
CREATE TABLE jars (
  uid         text PRIMARY KEY,          -- NFC tag UID
  name        text,
  created_at  timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE jar_events (
  id          bigserial PRIMARY KEY,
  device_id   text        NOT NULL,
  node        smallint    NOT NULL CHECK (node BETWEEN 1 AND 4),
  event       text        NOT NULL CHECK (event IN ('PLACED','UPDATED','REMOVED')),
  jar_uid     text        NOT NULL REFERENCES jars(uid),
  grams       numeric(8,1) NOT NULL,
  uptime_ms   bigint      NOT NULL,
  created_at  timestamptz NOT NULL DEFAULT now(),
  UNIQUE (device_id, node, event, jar_uid, uptime_ms)   -- idempotency
);

CREATE INDEX jar_events_uid_time ON jar_events (jar_uid, created_at DESC);
```

Current state of a station is the latest event for that `(device_id, node)`: `PLACED`/`UPDATED` means a jar is on the scale.

## Reference endpoint sketch (Fastify, untested)

```js
fastify.post('/api/events', async (req, reply) => {
  const { device, node, event, uid, grams, uptime_ms } = req.body;
  await db.query(
    `INSERT INTO jars (uid) VALUES ($1) ON CONFLICT DO NOTHING`, [uid]);
  await db.query(
    `INSERT INTO jar_events (device_id, node, event, jar_uid, grams, uptime_ms)
     VALUES ($1,$2,$3,$4,$5,$6) ON CONFLICT DO NOTHING`,
    [device, node, event, uid, grams, uptime_ms]);
  return { ok: true };
});
```

Add authentication (for example a shared token header) before exposing the endpoint beyond a trusted network; the firmware currently sends plain HTTP without credentials.
