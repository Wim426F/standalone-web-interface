#include "can_raw_logger.h"

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#if defined(ARDUINO_ARCH_ESP32)
#include <SD_MMC.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

// Separate translation unit: mirror the sketch's SD availability decision
// (esp32-web-interface.ino) since its #defines do not propagate here. An
// undefined ENABLE_SDCARD means "enabled", exactly like the sketch's default.
#if !defined(SD_AVAILABLE)
#if (!defined(ENABLE_SDCARD) || (ENABLE_SDCARD)) && !defined(S3_SKIP_SD_MMC)
#define SD_AVAILABLE 1
#else
#define SD_AVAILABLE 0
#endif
#endif

static_assert((CAN_LOG_RING_RECORDS & (CAN_LOG_RING_RECORDS - 1)) == 0,
              "CAN_LOG_RING_RECORDS must be a power of two");

// On-card binary format v2 (little-endian; both targets are LE hosts):
//   header (CANLOG_HEADER_SIZE bytes):
//     0:8  magic "OICANLOG"
//     8:8  session start epoch, unix ms (0 = relative timestamps only)
//     16:4 bus bitrate (Hz)
//     20:1 CAN node id, 21:3 reserved zero
//     24:1 format version (2 = 64-bit timestamps), 25:7 reserved zero
//   record (CANLOG_RECORD_SIZE bytes):
//     0:8  tsUs, microseconds within the session (u64, never wraps)
//     8:4  idFlags: bits 0-28 CAN id, 29 IDE, 30 RTR, 31 TX direction
//     12:2 dlc (u16), 14:2 reserved zero
//     16:8 frame data, zero-padded
// The v1 format (32-bit timestamps, wraps at ~71.6 min) is not written any
// more; the Python reader rejects it via the version byte.
static const char CANLOG_MAGIC[8] = {'O', 'I', 'C', 'A', 'N', 'L', 'O', 'G'};
#define CANLOG_FORMAT_VERSION 2

// Session clock in microseconds. ESP32: esp_timer_get_time() is an int64
// counter (~292 years to wrap) and safe from any context. Host test builds
// provide canLogStampUs() from their 64-bit fake clock.
#if defined(ARDUINO_ARCH_ESP32)
static inline uint64_t canLogStampUs() { return (uint64_t)esp_timer_get_time(); }
#else
uint64_t canLogStampUs();
#endif
#define CANLOG_ID_MASK 0x1FFFFFFFu
#define CANLOG_FLAG_IDE (1u << 29)
#define CANLOG_FLAG_RTR (1u << 30)
#define CANLOG_FLAG_TX (1u << 31)

#if defined(ARDUINO_ARCH_ESP32)
static portMUX_TYPE canLogRingMux = portMUX_INITIALIZER_UNLOCKED;
#define CANLOG_LOCK() portENTER_CRITICAL(&canLogRingMux)
#define CANLOG_UNLOCK() portEXIT_CRITICAL(&canLogRingMux)
#else
#define CANLOG_LOCK() ((void)0)
#define CANLOG_UNLOCK() ((void)0)
#endif

// SPSC ring of raw wire records: producers (RX hook in loop(), TX hook possibly
// from the flasher task) push under the spinlock; the single consumer (writer
// task, or the test harness on host builds) pops without locking.
static uint8_t canLogRing[CAN_LOG_RING_RECORDS][CANLOG_RECORD_SIZE];
static volatile uint32_t canLogRingHead = 0;
static volatile uint32_t canLogRingTail = 0;
static volatile uint32_t canLogDrops = 0;

static bool canLogActive = false;
static bool canLogFault = false;
static String canLogPath = "";
static char canLogBaseName[40] = "";
static String canLogError = "";
static uint64_t canLogSessionUs = 0;
static uint32_t canLogFrames = 0;
static uint32_t canLogBytes = 0;
static File canLogFile;
static bool canLogFileOpen = false;
static uint8_t canLogBuf[8192];
static uint32_t canLogBufLen = 0;
static uint32_t canLogLastWrite = 0;
static uint32_t canLogLastFlush = 0;
static uint32_t canLogLastSpace = 0;
#if defined(ARDUINO_ARCH_ESP32)
static TaskHandle_t canLogTask = nullptr;
#endif

static void canLogDeactivate(const char* msg) {
  canLogActive = false;
  canLogFault = true;
  canLogError = msg;
}

static bool canLogWriteBuf() {
  if (!canLogBufLen) return true;
  uint32_t wanted = canLogBufLen;
  size_t n = canLogFile.write(canLogBuf, wanted);
  canLogBufLen = 0;
  canLogLastWrite = millis();
  if (n != wanted) return false;
  canLogFrames += wanted / CANLOG_RECORD_SIZE;
  canLogBytes += wanted;
  return true;
}

// Move up to maxRecords ring entries into the write buffer, flushing the
// buffer to the file whenever it would overflow. Returns false on write error.
static bool canLogDrainToBuf(uint32_t maxRecords) {
  for (uint32_t moved = 0; moved < maxRecords; ) {
    uint32_t tail = canLogRingTail;
    if (tail == canLogRingHead) break;
    if (canLogBufLen + CANLOG_RECORD_SIZE > sizeof(canLogBuf)) {
      if (!canLogWriteBuf()) return false;
    }
    memcpy(canLogBuf + canLogBufLen, canLogRing[tail], CANLOG_RECORD_SIZE);
    canLogBufLen += CANLOG_RECORD_SIZE;
    canLogRingTail = (tail + 1) & (CAN_LOG_RING_RECORDS - 1);
    moved++;
  }
  return true;
}

// End-of-session: best-effort drain of everything still buffered (ring +
// write buffer), then flush and close. Called by the writer task on ESP32
// and directly by stop() on host builds.
static void canLogFinalize() {
  if (!canLogFileOpen) return;
  for (uint32_t guard = 0; guard < 64; guard++) {
    if (!canLogDrainToBuf(256)) break;
    if (!canLogBufLen) break;
    if (!canLogWriteBuf()) break;
  }
  canLogFile.flush();
  canLogFile.close();
  canLogFileOpen = false;
}

// Scan the card root for any canlog-* file. At start() time no logger file is
// open yet, so every match counts as "older" and deletable.
static bool canLogAnyOldFiles() {
  File root = SD_MMC.open("/");
  if (!root) return false;
  bool found = false;
  if (root.isDirectory()) {
    while (File f = root.openNextFile()) {
      if (!f.isDirectory() && !strncmp(f.name(), "canlog-", 7)) {
        found = true;
        f.close();
        break;
      }
      f.close();
    }
  }
  root.close();
  return found;
}

// Delete the single oldest canlog-* file (by mtime; name breaks ties), never
// the active one. Returns false when nothing older exists or removal failed.
static bool canLogDeleteOldest() {
  unsigned long oldest = 0;
  char oldestName[40] = "";
  File root = SD_MMC.open("/");
  if (!root) return false;
  if (root.isDirectory()) {
    while (File f = root.openNextFile()) {
      if (!f.isDirectory()) {
        const char* name = f.name();
        if (!strncmp(name, "canlog-", 7) && strcmp(name, canLogBaseName) != 0) {
          unsigned long t = f.getLastWrite();
          if (!oldest || t < oldest || (t == oldest && strcmp(name, oldestName) < 0)) {
            oldest = t;
            snprintf(oldestName, sizeof(oldestName), "%s", name);
          }
        }
      }
      f.close();
    }
  }
  root.close();
  if (!oldestName[0]) return false;
  char path[44];
  snprintf(path, sizeof(path), "/%s", oldestName);
  return SD_MMC.remove(path);
}

static void canLogCheckSpace() {
  while (SD_MMC.totalBytes() - SD_MMC.usedBytes() < CANLOG_FLOOR_BYTES) {
    if (!canLogDeleteOldest()) break;
  }
  if (SD_MMC.totalBytes() - SD_MMC.usedBytes() < CANLOG_FLOOR_BYTES) {
    canLogDeactivate("SD full; no older CAN logs to delete");
  }
}

// One pump iteration: refuse while the firmware updater owns the bus, drain
// the ring into the write buffer, write on a cadence, flush periodically and
// check free space periodically. Fatal conditions latch a fault and deactivate
// the session (the writer task then closes the file).
void canRawLogPump() {
  if (!canLogActive) return;
  if (canFwBusy()) {
    canLogDeactivate("CAN firmware update owns the bus");
    return;
  }
  uint32_t now = millis();
  if (!canLogDrainToBuf(256)) {
    canLogDeactivate("SD write failed");
    return;
  }
  if (canLogBufLen &&
      (canLogBufLen >= sizeof(canLogBuf) || now - canLogLastWrite >= 500)) {
    if (!canLogWriteBuf()) {
      canLogDeactivate("SD write failed");
      return;
    }
  }
  if (now - canLogLastFlush >= 2000) {
    canLogFile.flush();
    canLogLastFlush = now;
  }
  if (now - canLogLastSpace >= 5000) {
    canLogLastSpace = now;
    canLogCheckSpace();
  }
}

#if defined(ARDUINO_ARCH_ESP32)
// Writer task: pumps while frames are pending (peak ~3800 fps needs
// continuous draining, not a fixed cadence), blocks on the notification when
// idle, and on stop() performs the final drain + flush + close so callers
// never touch the file mid-session.
static void canRawLogTask(void* arg) {
  (void)arg;
  for (;;) {
    if (canLogActive) {
      canRawLogPump();
      if (!canLogActive) continue; // fatal: close the file on the next pass
      if (canLogRingTail != canLogRingHead) continue;
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
      continue;
    }
    if (canLogFileOpen) {
      canLogFinalize();
    }
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
  }
}
#endif

static void canLogPush(const twai_message_t* frame, bool tx) {
  if (!canLogActive || !frame) return;
  uint8_t rec[CANLOG_RECORD_SIZE];
  uint64_t ts = canLogStampUs() - canLogSessionUs;
  uint16_t dlc = frame->data_length_code > 8 ? 8 : frame->data_length_code;
  uint32_t idFlags = (frame->identifier & CANLOG_ID_MASK) |
                     (frame->extd ? CANLOG_FLAG_IDE : 0) |
                     (frame->rtr ? CANLOG_FLAG_RTR : 0) |
                     (tx ? CANLOG_FLAG_TX : 0);
  memcpy(rec, &ts, 8);
  memcpy(rec + 8, &idFlags, 4);
  memcpy(rec + 12, &dlc, 2);
  memset(rec + 14, 0, 10); // pad + data area, then fill the data bytes
  if (dlc) memcpy(rec + 16, frame->data, dlc);
  CANLOG_LOCK();
  uint32_t head = canLogRingHead;
  uint32_t next = (head + 1) & (CAN_LOG_RING_RECORDS - 1);
  if (next == canLogRingTail) { // ring full: drop newest, keep counting
    CANLOG_UNLOCK();
    canLogDrops++;
    return;
  }
  memcpy(canLogRing[head], rec, CANLOG_RECORD_SIZE);
  canLogRingHead = next;
  CANLOG_UNLOCK();
}

void canRawLogPushRx(const twai_message_t* frame) {
  canLogPush(frame, false);
}

void canRawLogPushTx(uint32_t canId, const uint8_t* data, uint8_t len, bool extended, bool rtr) {
  twai_message_t frame = {};
  frame.identifier = canId;
  frame.data_length_code = len > 8 ? 8 : len;
  if (data && frame.data_length_code) memcpy(frame.data, data, frame.data_length_code);
  frame.extd = extended;
  frame.rtr = rtr;
  canLogPush(&frame, true);
}

bool canRawLogStart(String& err) {
  if (canLogActive) {
    err = "raw CAN logger already active";
    return false;
  }
  if (canLogFault) {
    err = "raw CAN logger fault latched; run log can stop first";
    return false;
  }
  if (!SD_AVAILABLE) {
    err = "SD not available on this build";
    return false;
  }
  if (!haveSDCard) {
    err = "SD card not mounted; see sd status";
    return false;
  }
  if (canFwBusy()) {
    err = "CAN firmware update in progress";
    return false;
  }

  // The writer task closes the previous file asynchronously after stop();
  // wait (bounded) for it before opening a new one.
  uint32_t t0 = millis();
  while (canLogFileOpen && millis() - t0 < 500) delay(1);
  if (canLogFileOpen) {
    err = "previous log file still closing";
    return false;
  }

  if (SD_MMC.totalBytes() - SD_MMC.usedBytes() < CANLOG_FLOOR_BYTES &&
      !canLogAnyOldFiles()) {
    err = "SD nearly full and no older CAN logs to delete";
    return false;
  }

  String stamp;
  uint64_t epochMs = 0;
  bool haveStamp = canLogNowStamp(stamp, epochMs);
  char pathBuf[56];
  bool created = false;
  for (uint32_t n = 1; n < 1000 && !created; n++) {
    if (haveStamp) {
      snprintf(pathBuf, sizeof(pathBuf), "/canlog-%s_%u.bin", stamp.c_str(), n);
    } else {
      snprintf(pathBuf, sizeof(pathBuf), "/canlog-%u.bin", n);
    }
    if (SD_MMC.exists(pathBuf)) continue;
    File f = SD_MMC.open(pathBuf, FILE_WRITE);
    if (!f) continue;
    uint8_t header[CANLOG_HEADER_SIZE];
    memset(header, 0, sizeof(header));
    memcpy(header, CANLOG_MAGIC, 8);
    uint64_t epochLe = epochMs;
    memcpy(header + 8, &epochLe, 8);
    uint32_t bitrate = canSpeed == 0 ? 125000 : (canSpeed == 1 ? 250000 : 500000);
    memcpy(header + 16, &bitrate, 4);
    header[20] = (uint8_t)canNodeId; // 21:3 stay zero
    header[24] = CANLOG_FORMAT_VERSION; // 25:7 stay zero
    if (f.write(header, CANLOG_HEADER_SIZE) != CANLOG_HEADER_SIZE) {
      f.close();
      err = "SD header write failed";
      return false;
    }
    f.flush(); // make the file visible on the card immediately
    canLogFile = f;
    canLogFileOpen = true;
    canLogPath = pathBuf;
    snprintf(canLogBaseName, sizeof(canLogBaseName), "%s", pathBuf + 1);
    created = true;
  }
  if (!created) {
    err = "could not create CAN log file";
    return false;
  }

  // Fresh session state.
  canLogSessionUs = canLogStampUs();
  canLogFrames = 0;
  canLogBytes = 0;
  canLogDrops = 0;
  canLogRingHead = 0;
  canLogRingTail = 0;
  canLogBufLen = 0;
  canLogLastWrite = millis();
  canLogLastFlush = canLogLastWrite;
  canLogLastSpace = canLogLastWrite;
  canLogActive = true;
#if defined(ARDUINO_ARCH_ESP32)
  if (!canLogTask) {
    if (xTaskCreate(canRawLogTask, "canlog", 8192, nullptr, 1, &canLogTask) != pdPASS) {
      canLogFile.flush();
      canLogFile.close();
      canLogFileOpen = false;
      // Roll the session state back: leaving canLogActive set would make the
      // logger look active with a closed file (status lies, later starts are
      // refused, and taps keep filling an undrained ring).
      canLogActive = false;
      canLogPath = "";
      snprintf(canLogBaseName, sizeof(canLogBaseName), "");
      err = "could not start the CAN logger task (low memory)";
      return false;
    }
  }
  xTaskNotifyGive(canLogTask);
#endif
  return true;
}

void canRawLogStop() {
  if (!canLogActive && !canLogFault) return;
  canLogActive = false;
  canLogFault = false;
  canLogError = "";
#if defined(ARDUINO_ARCH_ESP32)
  if (canLogTask) {
    xTaskNotifyGive(canLogTask); // task: final drain + flush + close
  } else if (canLogFileOpen) {
    canLogFinalize(); // task never started: defensive direct close
  }
#else
  canLogFinalize(); // host build: no task, drain + close directly
#endif
}

bool canRawLogActive() {
  return canLogActive;
}

static String canLogJsonEscape(const String& s) {
  String out;
  out.reserve(s.length());
  for (const char* p = s.c_str(); *p; p++) {
    if (*p == '"' || *p == '\\') out += '\\';
    out += *p;
  }
  return out;
}

String canRawLogStatusJson() {
  return String("{\"active\":") + (canLogActive ? "true" : "false") +
         ",\"path\":\"" + canLogJsonEscape(canLogPath) + "\"" +
         ",\"frames\":" + String(canLogFrames) +
         ",\"bytes\":" + String(canLogBytes) +
         ",\"drops\":" + String(canLogDrops) +
         ",\"error\":\"" + canLogJsonEscape(canLogError) + "\"}";
}