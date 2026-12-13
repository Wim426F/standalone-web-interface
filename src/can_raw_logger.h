#pragma once

#include <driver/twai.h>
#include <WString.h>
#include <stddef.h>
#include <stdint.h>

// Raw CAN bus logger: ring-buffered binary capture of RX and TX frames,
// written to /canlog-*.bin on the SD card. The on-card binary format is
// byte-identical to pyapp/openinverter_web/canlog.py and tools/canlog2csv.py
// (see doc/RAW_CAN_LOG.md). Format constants (magic, id/flag bit masks) live
// in can_raw_logger.cpp; only sizing and session constants are public here.

// Ring capacity in records. Override with -D CAN_LOG_RING_RECORDS=N.
// Classic ESP32 targets keep the static DRAM region tiny (~124 KB total,
// the WiFi/BT stacks reserve most of it), so the ring shrinks to 1024
// records (20 KiB, ~270 ms at the 3800 fps peak). S3 and host builds keep
// the full 4096 (80 KiB).
#ifndef CAN_LOG_RING_RECORDS
#if defined(ARDUINO_ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S3) && !defined(BOARD_HAS_PSRAM)
#define CAN_LOG_RING_RECORDS 1024
#else
#define CAN_LOG_RING_RECORDS 4096
#endif
#endif

#define CANLOG_HEADER_SIZE 32
#define CANLOG_RECORD_SIZE 20
#define CANLOG_FLOOR_BYTES (2 * 1024 * 1024)

// Sketch-provided seams (implemented in the .ino so this module stays
// independent of the sketch's RTC / SD-mount / CAN-firmware state):

// True while the CAN firmware-update task owns the TWAI driver.
bool canFwBusy();

// True once the SD card is mounted (volatile: set from the sdinit task).
extern volatile bool haveSDCard;

// Configured CAN node id and bus speed index (0=125k, 1=250k, 2=500k).
extern int canNodeId;
extern int canSpeed;

// Fills stamp with "YYYY-MM-DD-HH-MM-SS" and epochMs with unix time * 1000
// when a real clock (RTC or NTP-synced) is available; returns false and
// leaves stamp untouched otherwise (log filenames then carry no timestamp).
bool canLogNowStamp(String& stamp, uint64_t& epochMs);

// Push one frame into the capture ring. No-op while the logger is inactive.
// Safe from any context: the RX hook runs in loop() context, the TX hook can
// run from the flasher task; the ring head is updated under a spinlock.
void canRawLogPushRx(const twai_message_t* frame);
void canRawLogPushTx(uint32_t canId, const uint8_t* data, uint8_t len, bool extended, bool rtr);

// Session control. start() returns false with a human-readable reason in err
// when the logger cannot run (SD missing/unmounted, firmware update in
// progress, fault latched, name space exhausted, ...). stop() is
// asynchronous: the writer task performs the final drain, flush and close,
// so callers must not touch the log file themselves.
bool canRawLogStart(String& err);
void canRawLogStop();
bool canRawLogActive();

// Advance the logger one step (drain ring -> write buffer -> file, periodic
// flush, periodic free-space rotation). The ESP32 writer task calls this in
// its loop; host test builds drive it directly.
void canRawLogPump();

// JSON object: {"active":bool,"path":"...","frames":n,"bytes":n,"drops":n,
// "error":"..."} — mirrors consoleLogStatus() in serial_sd_console.h.
String canRawLogStatusJson();