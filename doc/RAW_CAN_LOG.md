# Raw CAN bus logging

Records raw CAN traffic — every frame **received and sent** — to a compact
binary file: `canlog-*.bin` on the SD card (ESP32 firmware) or
`data/canlog/` next to the app data (PC backend). One shared format on both
backends, one converter for both.

Peak cost at 500 kbit/s bus load is ~3800 frames/s × 24 B ≈ 91 KB/s — well
inside what the existing UART binary logger already sustains on the same card.

## Starting and stopping

| Surface | ESP32 firmware | PC backend |
|---|---|---|
| Web UI | Logger tab → **CAN Bus Recording** card (admins; needs CAN mode) | same card, always available |
| Serial CLI | `log can start` / `log can stop` / `log can status` | — |
| HTTP | `GET /canlog` → status; `POST /canlog` with `start=1` or `stop=1` | same |

A refused start (already active, firmware update in progress, no SD card, disk
full) returns HTTP 409 with `{"error": "…"}`; the same strings appear in
`log can start` replies and the card.

Status JSON (identical keys on both backends):

```json
{"active": true, "path": "/canlog-2026-12-13-14-05-32_1.bin",
 "frames": 12345, "bytes": 296280, "drops": 0, "error": ""}
```

`frames`/`bytes` count records actually written to the file and persist after
stop until the next successful start. `drops` counts frames discarded when the
ring buffer overflowed (newest dropped). On the ESP32 the file also appears in
`/sdcard/list` and downloads through the normal SD file handler; the UI card
offers a download link once the file is closed.

## File format (little-endian, shared, format version 2)

**Header — 32 bytes, written (and flushed) at file creation:**

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | magic `OICANLOG` |
| 8 | 8 | `startEpochMs` u64 — epoch ms at start; 0 = relative-only file |
| 16 | 4 | `bitrate` u32 (125000/250000/500000) |
| 20 | 4 | `nodeId` u8 + 3 reserved bytes |
| 24 | 1 | format version (2 = 64-bit timestamps) |
| 25 | 7 | reserved (0) |

Files with any other version byte are rejected with a clear error — format v1
(32-bit timestamps, version byte 0) is no longer written and no longer read.

**Record — 24 bytes, appended per frame:**

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `tsUs` u64 — µs within the session, never wraps |
| 8 | 4 | `idFlags` u32 — bits 0–28 arbitration ID, bit 29 IDE (extended), bit 30 RTR, bit 31 direction (0 = RX, 1 = TX) |
| 12 | 2 | `dlc` u16 (0–8) |
| 14 | 2 | pad (0) |
| 16 | 8 | data, zero-padded to 8 bytes |

**Timestamps.** `tsUs` is a plain u64 count of microseconds since session start
— it grows for ~584 000 years and needs no reconstruction. (Format v1 stored a
u32 that wrapped every ~71.6 min and the converter rebuilt it from consecutive
deltas with a clamp for backward steps; that machinery is gone.) A backward
step — which can only come from the RX/TX taps stamping out of order — stays
visible as-is. Absolute time is `epoch_ms = startEpochMs + tsUs // 1000`; when
`startEpochMs` is 0 (no RTC on the ESP32, or the PC clock is the only source)
only relative time is recorded.

## Storage-full rotation

While recording, free space is checked every 5 s (ESP32) / every 5 s (PC).
When free space drops below the 2 MiB floor, the logger deletes **only its own
oldest `canlog-*` files** (oldest first) until the floor is met, then rotates
to a new file. No other user file is ever touched. If the disk is below the
floor and no older `canlog-*` files exist to delete, recording stops with
`SD full; no older CAN logs to delete` (ESP32) / `disk full; no older CAN logs
to delete` (PC). Starting is refused with the same condition up front.

## Converting to CSV

```
python tools/canlog2csv.py canlog-2026-12-13-14-05-32_1.bin -o out.csv
```

Works from a repo checkout or an installed `openinverter-web` package. Output
columns: `ts_us, epoch_ms, id, direction, extended, rtr, dlc, data_hex`.
Exit code 2 with a message on stderr for a truncated or corrupt file.

## Behaviour under load

- Frames are tapped in the receive path and the send path, copied into a fixed
  ring (4096 records on both backends; 1024 on classic-ESP32 builds with little
  static DRAM) and written by a dedicated task/thread in batches. A full ring
  drops the **newest** frame and increments `drops`.
- The ESP32 logger deactivates itself (latched error `CAN firmware update owns
  the bus` / `CAN firmware update in progress`) while a CAN firmware update
  needs the bus; the PC service does the same when its flasher is busy.
- On the ESP32, S3 builds keep SD_MMC disabled and the feature degrades cleanly
  (`SD not available on this build`).