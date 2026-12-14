#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include "support/it_helpers.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

// stop-writes-on-flush-error, against real flush failures: the key logs the next flushes would create are
// taken by directories of the same names, so creating them fails (EISDIR, whatever the user), and taking the
// directories away lets the retry install.
namespace larderkv::test {
namespace {

namespace fs = std::filesystem;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr uint64_t kBlockedIds = 1000;  // table ids ahead of the highest on disk; each failed try uses some
constexpr int kFamilyIds = 16;          // family ids to cover; LarderKV has 6
constexpr size_t kValueBytes = 1000;
constexpr int kFillKeys = 3000;  // 3 MB: several 1 MB memtables
const std::string kSmallMemtable = "1048576";

// TidesDB names a table <family id>.<table id>.klog, both 12 digits, in the database directory.
std::vector<fs::path> BlockNextFlushes(const fs::path& db) {
  static const std::regex kKlog(R"(^\d{12}\.(\d{12})\.klog$)");
  uint64_t highest = 0;
  for (const auto& e : fs::directory_iterator(db)) {
    std::smatch m;
    const std::string name = e.path().filename().string();
    if (std::regex_match(name, m, kKlog)) highest = std::max<uint64_t>(highest, std::stoull(m[1].str()));
  }
  std::vector<fs::path> made;
  for (int cf = 0; cf < kFamilyIds; ++cf) {
    for (uint64_t id = highest + 1; id <= highest + kBlockedIds; ++id) {
      char name[64];
      std::snprintf(name, sizeof(name), "%012d.%012llu.klog", cf, static_cast<unsigned long long>(id));
      fs::create_directory(db / name);
      made.push_back(db / name);
    }
  }
  return made;
}

void Unblock(const std::vector<fs::path>& made) {
  for (const auto& p : made) {
    std::error_code ec;
    fs::remove(p, ec);
  }
}

// Enough writes to fill and seal several memtables.
void Fill(RespClient& c, const std::string& prefix) {
  const std::string value(kValueBytes, 'v');
  for (int i = 0; i < kFillKeys; ++i) {
    ASSERT_EQ(c.Command({"SET", prefix + std::to_string(i), value}).str, "OK") << i;
  }
}

std::string FlushInfo(RespClient& c) {
  const std::string info = c.Command({"INFO", "persistence"}).str;
  std::string out;
  for (const char* f : {"flushes:", "flush_status:", "flush_failing_seconds:", "flush_failures:",
                        "flush_last_error:", "flush_writes_stopped:", "storage_memtable_queue_bytes:"}) {
    const size_t at = info.find(f);
    if (at != std::string::npos) out += info.substr(at, info.find("\r\n", at) - at) + " ";
  }
  return out;
}

// Writes a small key every 100 ms until one is refused; the refusal, or "" when none came in `timeout`.
std::string FirstRefusal(RespClient& c, milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    const RespValue r = c.Command({"SET", "probe", "1"});
    if (r.type == RespValue::Type::kError) return r.str;
    std::this_thread::sleep_for(milliseconds(100));
  }
  return "";
}

TEST(FlushErrorIT, WritesAreRefusedWhileFlushesFailAndAcceptedOnceOneInstalls) {
  // the bound is lowered once the fill is in, which a slow build may take seconds over
  TestServer s(LARDERKV_SERVER_BIN, {.extra_args = {"--memtable-size", kSmallMemtable,
                                                    "--stop-writes-on-flush-error-after", "3600"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  for (int i = 0; i < 3; ++i) ASSERT_EQ(c->Command({"SET", "k" + std::to_string(i), "old"}).str, "OK");
  ASSERT_EQ(c->Command({"SET", "probe", "0"}).str, "OK");
  EXPECT_EQ(InfoString(*c, "persistence", "flush_status"), "ok");
  EXPECT_EQ(InfoString(*c, "persistence", "flush_last_error"), "none");

  const std::vector<fs::path> blocked = BlockNextFlushes(fs::path(s.dir()) / "db");
  Fill(*c, "f");
  EXPECT_TRUE(WaitFor([&] { return InfoString(*c, "persistence", "flush_status") == "err"; }, seconds(15)))
      << FlushInfo(*c);
  EXPECT_EQ(c->Command({"SET", "probe", "1"}).str, "OK");  // not refused within the bound
  EXPECT_EQ(c->Command({"CONFIG", "SET", "stop-writes-on-flush-error-after", "1"}).str, "OK");
  const std::string refusal = FirstRefusal(*c, seconds(15));
  ASSERT_TRUE(refusal.starts_with("MISCONF "))
      << "writes accepted for 15 s while flushes failed: " << FlushInfo(*c);
  EXPECT_EQ(InfoString(*c, "persistence", "flush_status"), "err");
  EXPECT_EQ(InfoField(*c, "persistence", "flush_writes_stopped"), 1);
  EXPECT_GE(InfoField(*c, "persistence", "flush_failing_seconds"), 1);
  EXPECT_GE(InfoField(*c, "persistence", "flush_failures"), 1);
  EXPECT_NE(InfoString(*c, "persistence", "flush_last_error").find("(-4)"), std::string::npos)
      << FlushInfo(*c);

  // reads, the removals and admin commands go on
  EXPECT_EQ(c->Command({"GET", "k0"}).str, "old");
  EXPECT_EQ(c->Command({"GET", "f7"}).str, std::string(kValueBytes, 'v'));
  EXPECT_EQ(c->Command({"DEL", "k1"}).integer, 1);
  EXPECT_EQ(c->Command({"UNLINK", "f0"}).integer, 1);
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, kFillKeys - 1 + 3);  // f* less f0; k0, k2, probe
  EXPECT_EQ(c->Command({"INCR", "n"}).str, refusal);
  EXPECT_EQ(c->Command({"HSET", "h", "a", "1"}).str, refusal);
  // a write that adds data is refused when queued, which dooms the transaction; one that only removes runs
  EXPECT_EQ(c->Command({"MULTI"}).str, "OK");
  EXPECT_EQ(c->Command({"SET", "k2", "new"}).str, refusal);
  EXPECT_EQ(c->Command({"EXEC"}).str, "EXECABORT Transaction discarded because of previous errors.");
  EXPECT_EQ(c->Command({"MULTI"}).str, "OK");
  EXPECT_EQ(c->Command({"DEL", "k2"}).str, "QUEUED");
  const RespValue exec = c->Command({"EXEC"});
  ASSERT_EQ(exec.elements.size(), 1u) << ToDebugString(exec);
  EXPECT_EQ(exec.elements[0].integer, 1);
  // a script is refused before its first write
  EXPECT_TRUE(c->Command({"EVAL", "return redis.call('set', 'e', '1')", "0"}).str.starts_with("MISCONF "));
  EXPECT_EQ(c->Command({"EVAL", "return redis.call('del', 'f1')", "0"}).integer, 1);

  // switched off, writes are accepted at once; on again, refused at once
  EXPECT_EQ(c->Command({"CONFIG", "SET", "stop-writes-on-flush-error", "no"}).str, "OK");
  EXPECT_EQ(c->Command({"SET", "k2", "while-off"}).str, "OK");
  EXPECT_EQ(InfoField(*c, "persistence", "flush_writes_stopped"), 0);
  EXPECT_EQ(InfoString(*c, "persistence", "flush_status"), "err");
  EXPECT_EQ(c->Command({"CONFIG", "SET", "stop-writes-on-flush-error", "yes"}).str, "OK");
  EXPECT_TRUE(c->Command({"SET", "k2", "x"}).str.starts_with("MISCONF "));

  // once a flush installs, it clears by itself
  Unblock(blocked);
  ASSERT_TRUE(WaitFor([&] { return InfoField(*c, "persistence", "flush_writes_stopped") == 0; }, seconds(45)))
      << FlushInfo(*c);
  EXPECT_EQ(InfoString(*c, "persistence", "flush_status"), "ok");
  EXPECT_EQ(InfoField(*c, "persistence", "flush_failing_seconds"), 0);
  EXPECT_NE(InfoString(*c, "persistence", "flush_last_error"), "none");  // the last error stays
  EXPECT_EQ(c->Command({"SET", "k2", "after"}).str, "OK");
  ASSERT_TRUE(
      WaitFor([&] { return InfoField(*c, "persistence", "storage_memtable_queue_bytes") == 0; }, seconds(45)))
      << FlushInfo(*c);

  // nothing acknowledged was lost, nothing removed came back
  EXPECT_EQ(s.Terminate(), 0);
  s.Restart();
  c = s.Connect();
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->Command({"GET", "k0"}).str, "old");
  EXPECT_EQ(c->Command({"EXISTS", "k1", "f0", "f1"}).integer, 0);
  EXPECT_EQ(c->Command({"GET", "k2"}).str, "after");
  EXPECT_EQ(c->Command({"GET", "probe"}).str, "1");
  EXPECT_EQ(c->Command({"GET", "f2999"}).str, std::string(kValueBytes, 'v'));
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, kFillKeys - 2 + 3);  // f* less f0 and f1; k0, k2, probe
}

TEST(FlushErrorIT, SwitchedOffWritesGoOnWhileFlushesFail) {
  TestServer s(LARDERKV_SERVER_BIN,
               {.extra_args = {"--memtable-size", kSmallMemtable, "--stop-writes-on-flush-error", "no",
                               "--stop-writes-on-flush-error-after", "0"}});
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  const std::vector<fs::path> blocked = BlockNextFlushes(fs::path(s.dir()) / "db");
  Fill(*c, "a");
  ASSERT_TRUE(
      WaitFor([&] { return InfoField(*c, "persistence", "flush_failing_seconds") >= 2; }, seconds(15)))
      << FlushInfo(*c);
  // the memtables wait, and more writes add to them
  const int64_t queued = InfoField(*c, "persistence", "storage_memtable_queue_bytes");
  EXPECT_GT(queued, 0);
  Fill(*c, "b");
  EXPECT_GT(InfoField(*c, "persistence", "storage_memtable_queue_bytes"), queued) << FlushInfo(*c);
  EXPECT_EQ(InfoField(*c, "persistence", "flush_writes_stopped"), 0);
  EXPECT_EQ(InfoString(*c, "persistence", "flush_status"), "err");
  Unblock(blocked);
  ASSERT_TRUE(
      WaitFor([&] { return InfoField(*c, "persistence", "storage_memtable_queue_bytes") == 0; }, seconds(45)))
      << FlushInfo(*c);
  // INFO shows the guard's reading, taken once a second
  EXPECT_TRUE(WaitFor([&] { return InfoString(*c, "persistence", "flush_status") == "ok"; }, seconds(5)));
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 2 * kFillKeys);
}

}  // namespace
}  // namespace larderkv::test
