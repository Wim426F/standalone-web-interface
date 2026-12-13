#include <unity.h>
#include <WString.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <map>
#include <memory>
#include <string>

// ---------- virtual clock ----------
static uint32_t fakeMillis = 0;
static uint64_t fakeMicros = 0;
uint32_t millis() { return fakeMillis; }
uint32_t micros() { return (uint32_t)fakeMicros; }
// The logger's 64-bit session clock (can_raw_logger.cpp declares it for host
// builds): 64-bit here so tests can run past the old 2^32 us wrap point.
uint64_t canLogStampUs() { return fakeMicros; }
void delay(uint32_t ms) { fakeMillis += ms; }

// ---------- fake SD card (defined before the .cpp, which skips its own
// SD_MMC.h include on host builds) ----------
struct FakeNode {
  std::string path; // full path including leading '/'
  std::string bytes;
  bool directory = false;
  unsigned long mtime = 0;
};
static std::map<std::string, std::shared_ptr<FakeNode>> fakeFiles;
static std::shared_ptr<FakeNode> fakeRoot;
static uint64_t fakeTotal = 64000000000ULL;
static uint64_t fakeUsedOffset = 0; // models card usage outside this map
static bool fakeFailWrites = false;
static unsigned long fakeMtimeSeq = 100;

class File {
  std::shared_ptr<FakeNode> node;
  uint32_t entry = 0;

 public:
  File() = default;
  explicit File(std::shared_ptr<FakeNode> n) : node(n) {}
  explicit operator bool() const { return bool(node); }
  bool isDirectory() const { return node && node->directory; }
  const char* name() const {
    if (!node) return "";
    if (node->directory) return "/";
    size_t slash = node->path.find_last_of('/');
    return node->path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
  }
  unsigned long getLastWrite() const { return node ? node->mtime : 0; }
  void flush() {}
  void close() { node.reset(); }
  size_t write(const uint8_t* buf, size_t n) {
    if (!node || fakeFailWrites) return 0;
    node->bytes.append(reinterpret_cast<const char*>(buf), n);
    return n;
  }
  File openNextFile() {
    if (!node || !node->directory) return File();
    uint32_t i = 0;
    for (auto& kv : fakeFiles) {
      if (i++ == entry) {
        entry++;
        return File(kv.second);
      }
    }
    return File();
  }
};

constexpr int FILE_READ = 0;
constexpr int FILE_WRITE = 1;

struct FakeSd {
  uint64_t totalBytes() const { return fakeTotal; }
  uint64_t usedBytes() const {
    uint64_t used = fakeUsedOffset;
    for (auto& kv : fakeFiles) used += kv.second->bytes.size();
    return used;
  }
  bool exists(const String& path) const { return fakeFiles.count(path.std()) != 0; }
  File open(const String& path, int mode = FILE_READ) {
    const std::string p = path.std();
    if (p == "/") return File(fakeRoot);
    auto it = fakeFiles.find(p);
    if (it != fakeFiles.end()) return File(it->second);
    if (mode == FILE_WRITE) {
      auto node = std::make_shared<FakeNode>();
      node->path = p;
      node->mtime = fakeMtimeSeq++;
      fakeFiles[p] = node;
      return File(node);
    }
    return File();
  }
  bool remove(const String& path) { return fakeFiles.erase(path.std()) != 0; }
};
static FakeSd SD_MMC;

// ---------- sketch-provided seams ----------
static bool fakeFwBusy = false;
bool canFwBusy() { return fakeFwBusy; }
volatile bool haveSDCard = true;
int canNodeId = 42;
int canSpeed = 2;
static bool fakeStamp = false;
bool canLogNowStamp(String& stamp, uint64_t& epochMs) {
  if (!fakeStamp) return false;
  stamp = "2026-12-13-10-30-00";
  epochMs = 1797163395000ULL;
  return true;
}

#include "../../src/can_raw_logger.cpp"

// ---------- helpers ----------
static void resetSd() {
  fakeFiles.clear();
  fakeRoot = std::make_shared<FakeNode>();
  fakeRoot->path = "/";
  fakeRoot->directory = true;
  fakeTotal = 64000000000ULL;
  fakeUsedOffset = 0;
  fakeFailWrites = false;
  fakeMtimeSeq = 100;
}

static std::shared_ptr<FakeNode> addFile(const char* path, size_t bytes, unsigned long mtime) {
  auto node = std::make_shared<FakeNode>();
  node->path = path;
  node->bytes = std::string(bytes, 'x');
  node->mtime = mtime;
  fakeFiles[path] = node;
  return node;
}

static void pushRx(uint32_t id, const uint8_t* data, uint8_t len, bool extd = false, bool rtr = false) {
  twai_message_t f = {};
  f.identifier = id;
  f.data_length_code = len;
  if (len && data) memcpy(f.data, data, len > 8 ? 8 : len);
  f.extd = extd;
  f.rtr = rtr;
  canRawLogPushRx(&f);
}

// Shared golden fixture (test/fixtures/canlog_golden.bin), also asserted by
// pyapp/tests/test_canlog.py; tries the project-root and suite-dir cwds.
static std::string readGoldenFixture() {
  const char* candidates[] = {
      "test/fixtures/canlog_golden.bin",
      "../../test/fixtures/canlog_golden.bin",
  };
  for (const char* p : candidates) {
    FILE* f = fopen(p, "rb");
    if (!f) continue;
    std::string data;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, n);
    fclose(f);
    return data;
  }
  return std::string();
}

void setUp(void) {
  canRawLogStop(); // close any file and clear active/fault from a prior test
  resetSd();
  fakeMillis = 0;
  fakeMicros = 0;
  fakeFwBusy = false;
  fakeStamp = false;
  haveSDCard = true;
  canNodeId = 42;
  canSpeed = 2;
}

void tearDown(void) {}

// ---------- tests ----------

void test_header_and_rtc_name(void) {
  fakeStamp = true;
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count("/canlog-2026-12-13-10-30-00_1.bin"));
  const std::string& bytes = fakeFiles["/canlog-2026-12-13-10-30-00_1.bin"]->bytes;
  TEST_ASSERT_EQUAL_UINT(32, (unsigned)bytes.size());
  TEST_ASSERT_EQUAL_MEMORY("OICANLOG", bytes.data(), 8);
  uint64_t epoch;
  memcpy(&epoch, bytes.data() + 8, 8);
  TEST_ASSERT_EQUAL_UINT64(1797163395000ULL, epoch);
  uint32_t bitrate;
  memcpy(&bitrate, bytes.data() + 16, 4);
  TEST_ASSERT_EQUAL_UINT32(500000, bitrate); // canSpeed = 2
  TEST_ASSERT_EQUAL_UINT8(42, (uint8_t)bytes[20]);
  for (int i = 21; i < 24; i++) TEST_ASSERT_EQUAL_UINT8(0, (uint8_t)bytes[i]);
  TEST_ASSERT_EQUAL_UINT8(2, (uint8_t)bytes[24]); // format version: 64-bit timestamps
  for (int i = 25; i < 32; i++) TEST_ASSERT_EQUAL_UINT8(0, (uint8_t)bytes[i]);
  canRawLogStop();

  // Second start picks the next index and maps canSpeed 0 -> 125000.
  canSpeed = 0;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count("/canlog-2026-12-13-10-30-00_2.bin"));
  memcpy(&bitrate, fakeFiles["/canlog-2026-12-13-10-30-00_2.bin"]->bytes.data() + 16, 4);
  TEST_ASSERT_EQUAL_UINT32(125000, bitrate);
  canRawLogStop();
}

void test_record_format(void) {
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  fakeMicros += 1234;
  const uint8_t d1[3] = {0xAA, 0xBB, 0xCC};
  pushRx(0x123, d1, 3);
  const uint8_t d2[1] = {0x11};
  canRawLogPushTx(0x1ABCDEF0, d2, 1, true, true);
  uint8_t big[15];
  for (int i = 0; i < 15; i++) big[i] = (uint8_t)i;
  canRawLogPushTx(0x7FF, big, 15, false, false); // dlc clamped to 8
  fakeMillis += 600;
  canRawLogPump();
  canRawLogStop();

  const std::string& bytes = fakeFiles["/canlog-1.bin"]->bytes;
  TEST_ASSERT_EQUAL_UINT(32 + 72, (unsigned)bytes.size());

  // RX record at offset 32.
  uint64_t ts;
  memcpy(&ts, bytes.data() + 32, 8);
  TEST_ASSERT_EQUAL_UINT64(1234, ts);
  uint32_t idFlags;
  memcpy(&idFlags, bytes.data() + 40, 4);
  TEST_ASSERT_EQUAL_UINT32(0x123, idFlags);
  uint16_t dlc;
  memcpy(&dlc, bytes.data() + 44, 2);
  TEST_ASSERT_EQUAL_UINT16(3, dlc);
  TEST_ASSERT_EQUAL_MEMORY(d1, bytes.data() + 48, 3);
  TEST_ASSERT_EQUAL_UINT8(0, (uint8_t)bytes[51]); // zero padding

  // TX record at offset 56: id | IDE | RTR | TX.
  memcpy(&ts, bytes.data() + 56, 8);
  TEST_ASSERT_EQUAL_UINT64(1234, ts);
  memcpy(&idFlags, bytes.data() + 64, 4);
  TEST_ASSERT_EQUAL_UINT32(0x1ABCDEF0u | (1u << 29) | (1u << 30) | (1u << 31), idFlags);
  memcpy(&dlc, bytes.data() + 68, 2);
  TEST_ASSERT_EQUAL_UINT16(1, dlc);
  TEST_ASSERT_EQUAL_MEMORY(d2, bytes.data() + 72, 1);

  // Clamped record at offset 80: dlc 8, first 8 data bytes.
  memcpy(&dlc, bytes.data() + 80 + 12, 2);
  TEST_ASSERT_EQUAL_UINT16(8, dlc);
  TEST_ASSERT_EQUAL_UINT8(7, (uint8_t)bytes[80 + 16 + 7]);
}

void test_timestamps_cross_u32_boundary(void) {
  // The session clock is 64-bit: a session that starts just below the old
  // 2^32 us wrap point (~71.6 min) keeps increasing timestamps across it.
  fakeMicros = 0xFFFFFFF0;
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err)); // session origin just below the old wrap
  fakeMicros += 100;              // elapsed = 100 us, past the old wrap point
  pushRx(0x777, nullptr, 0);
  fakeMillis += 600;
  canRawLogPump();
  canRawLogStop();
  const std::string& bytes = fakeFiles["/canlog-1.bin"]->bytes;
  TEST_ASSERT_EQUAL_UINT(32 + 24, (unsigned)bytes.size());
  uint64_t ts;
  memcpy(&ts, bytes.data() + 32, 8);
  TEST_ASSERT_EQUAL_UINT64(100, ts);
  uint16_t dlc;
  memcpy(&dlc, bytes.data() + 44, 2);
  TEST_ASSERT_EQUAL_UINT16(0, dlc);
}

void test_golden_fixture_byte_identical(void) {
  // The writer must reproduce test/fixtures/canlog_golden.bin exactly; the
  // same fixture pins the Python side (pyapp/tests/test_canlog.py), so a
  // format-constant drift on either side fails here.
  std::string golden = readGoldenFixture();
  TEST_ASSERT_FALSE(golden.empty()); // fixture missing: check the test cwd
  fakeStamp = true;
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  const uint8_t d1[3] = {1, 2, 3};
  pushRx(0x123, d1, 3); // ts 0
  fakeMicros += 12345;
  uint8_t d2[8];
  for (int i = 0; i < 8; i++) d2[i] = (uint8_t)i;
  canRawLogPushTx(0x1ABCDEF0, d2, 8, true, false); // extended TX, dlc 8
  fakeMicros += 2000000 - 12345;
  pushRx(0x7FF, nullptr, 0, false, true); // RTR, dlc 0
  fakeMillis += 600;
  canRawLogPump();
  canRawLogStop();

  const char* name = "/canlog-2026-12-13-10-30-00_1.bin";
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count(name));
  const std::string& bytes = fakeFiles[name]->bytes;
  TEST_ASSERT_EQUAL_UINT((unsigned)golden.size(), (unsigned)bytes.size());
  TEST_ASSERT_EQUAL_MEMORY(golden.data(), bytes.data(), (unsigned)golden.size());
}

void test_ring_overflow(void) {
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  const uint8_t d[1] = {0x5A};
  for (uint32_t i = 0; i < CAN_LOG_RING_RECORDS - 1; i++) pushRx(0x100 + i, d, 1);
  for (uint32_t i = 0; i < 100; i++) pushRx(0x200 + i, d, 1); // ring full: dropped
  String json = canRawLogStatusJson();
  TEST_ASSERT_TRUE(json.indexOf("\"drops\":100") >= 0);
  fakeMillis += 600;
  canRawLogPump();  // writes the first 256 records
  canRawLogStop();  // final drain writes the rest
  const std::string& bytes = fakeFiles["/canlog-1.bin"]->bytes;
  TEST_ASSERT_EQUAL_UINT(32 + (CAN_LOG_RING_RECORDS - 1) * CANLOG_RECORD_SIZE,
                        (unsigned)bytes.size());
}

void test_fw_busy_fault(void) {
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  fakeFwBusy = true;
  canRawLogPump();
  TEST_ASSERT_FALSE(canRawLogActive());
  TEST_ASSERT_TRUE(canRawLogStatusJson().indexOf("CAN firmware update owns the bus") >= 0);
  // Start is refused while the fault is latched.
  TEST_ASSERT_FALSE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_STRING("raw CAN logger fault latched; run log can stop first", err.c_str());
  // An explicit stop clears it and a fresh session can start.
  canRawLogStop();
  fakeFwBusy = false;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count("/canlog-2.bin"));
  canRawLogStop();
}

void test_write_failure_fault(void) {
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  const uint8_t d[1] = {1};
  pushRx(0x123, d, 1);
  fakeMillis += 600;
  fakeFailWrites = true;
  canRawLogPump();
  TEST_ASSERT_FALSE(canRawLogActive());
  TEST_ASSERT_TRUE(canRawLogStatusJson().indexOf("SD write failed") >= 0);
  canRawLogStop();
}

void test_space_rotation(void) {
  // 10 MB card, 7.5 MB used elsewhere -> ~1.5 MB free before log files.
  fakeTotal = 10000000;
  fakeUsedOffset = 7500000;
  addFile("/canlog-old1.bin", 500000, 10); // oldest deletable
  addFile("/canlog-old2.bin", 400000, 20);
  addFile("/other.bin", 1000000, 5); // not a CAN log: never deleted
  fakeMtimeSeq = 2;                  // active file ends up OLDEST on purpose

  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err)); // below floor, but older logs exist -> proceed
  const uint8_t d[1] = {1};
  pushRx(0x123, d, 1);
  fakeMillis += 5100;
  canRawLogPump(); // write + 5 s space check trigger rotation

  TEST_ASSERT_EQUAL_UINT(0, (unsigned)fakeFiles.count("/canlog-old1.bin"));
  TEST_ASSERT_EQUAL_UINT(0, (unsigned)fakeFiles.count("/canlog-old2.bin"));
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count("/other.bin"));
  TEST_ASSERT_EQUAL_UINT(1, (unsigned)fakeFiles.count("/canlog-1.bin")); // active kept
  TEST_ASSERT_FALSE(canRawLogActive()); // deleting everything still left below floor
  TEST_ASSERT_TRUE(canRawLogStatusJson().indexOf("SD full; no older CAN logs to delete") >= 0);
  canRawLogStop();
}

void test_start_requirements(void) {
  String err;
  haveSDCard = false;
  TEST_ASSERT_FALSE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_STRING("SD card not mounted; see sd status", err.c_str());

  haveSDCard = true;
  fakeFwBusy = true;
  TEST_ASSERT_FALSE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_STRING("CAN firmware update in progress", err.c_str());

  // Below the free-space floor with no older CAN logs to delete: refuse.
  fakeFwBusy = false;
  fakeTotal = 4000000;
  fakeUsedOffset = 3000000; // 1 MB free < 2 MB floor
  TEST_ASSERT_FALSE(canRawLogStart(err));
  TEST_ASSERT_EQUAL_STRING("SD nearly full and no older CAN logs to delete", err.c_str());
}

void test_status_json(void) {
  String err;
  TEST_ASSERT_TRUE(canRawLogStart(err));
  const uint8_t d[2] = {1, 2};
  pushRx(0x123, d, 2);
  canRawLogPushTx(0x456, d, 2, false, false);
  fakeMillis += 600;
  canRawLogPump();
  canRawLogStop();
  TEST_ASSERT_EQUAL_STRING(
      "{\"active\":false,\"path\":\"/canlog-1.bin\",\"frames\":2,\"bytes\":48,\"drops\":0,"
      "\"error\":\"\"}",
      canRawLogStatusJson().c_str());
}

void test_push_inactive_noop(void) {
  // Status keeps last-session info after a stop (like consoleLogStatus), so
  // compare before/after rather than asserting a default shape.
  String before = canRawLogStatusJson();
  const uint8_t d[1] = {9};
  pushRx(0x123, d, 1);
  canRawLogPushTx(0x456, d, 1, false, false);
  TEST_ASSERT_EQUAL_UINT(0, (unsigned)fakeFiles.size());
  TEST_ASSERT_EQUAL_STRING(before.c_str(), canRawLogStatusJson().c_str());
}

int main(int, char**) {
  UNITY_BEGIN();
  RUN_TEST(test_header_and_rtc_name);
  RUN_TEST(test_record_format);
  RUN_TEST(test_timestamps_cross_u32_boundary);
  RUN_TEST(test_golden_fixture_byte_identical);
  RUN_TEST(test_ring_overflow);
  RUN_TEST(test_fw_busy_fault);
  RUN_TEST(test_write_failure_fault);
  RUN_TEST(test_space_rotation);
  RUN_TEST(test_start_requirements);
  RUN_TEST(test_status_json);
  RUN_TEST(test_push_inactive_noop);
  return UNITY_END();
}