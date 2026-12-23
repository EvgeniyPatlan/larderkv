#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "support/it_helpers.h"
#include "support/resp_client.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

TEST(KeyspaceIT, SelectIsPerConnection) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c1 = s.Connect();
  auto c2 = s.Connect();
  ASSERT_NE(c1, nullptr);
  ASSERT_NE(c2, nullptr);
  EXPECT_EQ(c1->Command({"SELECT", "3"}).str, "OK");
  EXPECT_EQ(c1->Command({"SET", "k", "in3"}).str, "OK");
  EXPECT_EQ(c2->Command({"GET", "k"}).type, RespValue::Type::kNull);
  EXPECT_EQ(c2->Command({"SELECT", "3"}).str, "OK");
  EXPECT_EQ(c2->Command({"GET", "k"}).str, "in3");
}

TEST(KeyspaceIT, FlushAllAndDbSize) {
  TestServer s(LARDERKV_SERVER_BIN,
               {.extra_args = {"--dbsize-max-age-ms", "0"}});  // plain DBSIZE always exact
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  for (int i = 0; i < 100; ++i) ASSERT_EQ(c->Command({"SET", "k" + std::to_string(i), "v"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 100);
  EXPECT_EQ(c->Command({"DEL", "k0", "k1", "nope"}).integer, 2);
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 98);
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 98);
  EXPECT_EQ(c->Command({"FLUSHALL"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 0);
  EXPECT_EQ(c->Command({"DBSIZE", "SCAN"}).str, "OK");
}

// With the exact rule off, plain DBSIZE answers the stored count: young after writes, and zeroed at once by a
// flush.
TEST(KeyspaceIT, DbSizeStoredCountWithoutTheExactRule) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-exact-under-ms", "0"}).str, "OK");
  // No auto recount either: the stored count must stay at 100 after the DEL.
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-auto-recount-pct", "0"}).str, "OK");
  for (int i = 0; i < 100; ++i) ASSERT_EQ(c->Command({"SET", "k" + std::to_string(i), "v"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 100);
  EXPECT_EQ(c->Command({"DEL", "k0", "k1", "nope"}).integer, 2);
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 100);  // the stored count, young
  EXPECT_EQ(c->Command({"FLUSHALL"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 0);  // a flush zeroes it at once
}

// Writes `n` keys "k<i>" through `c`.
void SetKeys(RespClient& c, int n) {
  for (int i = 0; i < n; ++i) ASSERT_EQ(c.Command({"SET", "k" + std::to_string(i), "v"}).str, "OK");
}

// The R4 case in small: after a bulk load, a plain DBSIZE catches up without DBSIZE SCAN or FRESH, from the
// background recount (dbsize-auto-recount-pct, default 10); neither of the other rules recounts here.
TEST(KeyspaceIT, PlainDbSizeCatchesUpWithoutScan) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-exact-under-ms", "0"}).str, "OK");
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-max-age-ms", "3600000"}).str, "OK");
  ASSERT_EQ(c->Command({"DBSIZE"}).integer, 0);  // the startup recount's
  SetKeys(*c, 1000);
  EXPECT_TRUE(WaitFor([&] { return c->Command({"DBSIZE"}).integer == 1000; }, std::chrono::seconds(5)))
      << "DBSIZE " << c->Command({"DBSIZE"}).integer;
}

TEST(KeyspaceIT, AutoRecountOffKeepsStoredCount) {
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-exact-under-ms", "0"}).str, "OK");
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-max-age-ms", "3600000"}).str, "OK");
  ASSERT_EQ(c->Command({"CONFIG", "SET", "dbsize-auto-recount-pct", "0"}).str, "OK");
  ASSERT_EQ(c->Command({"DBSIZE"}).integer, 0);  // the startup recount's
  SetKeys(*c, 1000);
  std::this_thread::sleep_for(std::chrono::milliseconds(2500));  // two ticks and more
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 0);
  EXPECT_EQ(c->Command({"DBSIZE", "FRESH"}).integer, 1000);
}

// Issue #2: KEYS and DBSIZE's recount run on the scan pool and hold the engine gate only to open their views,
// so neither the other clients of the worker nor an exclusive EXEC / FLUSHALL (and the clients queued behind
// that) wait for the scan. One server per test process, with 5000 keys and the hidden scan-key-delay-us knob
// at 1 ms: a scan then takes about 5 s, which is how long a client would stall behind it if it blocked. The
// bounds below are 1 s, loose enough for a sanitized build on a slow runner. One worker: every client shares
// the scanning connection's.
class KeysOffloadIT : public ::testing::Test {
 protected:
  static constexpr int kKeys = 5000;

  static void SetUpTestSuite() {
    // No auto recount: the tests count the scan jobs they start (scan_jobs_running).
    server_ = new TestServer(LARDERKV_SERVER_BIN, {.extra_args = {"--workers", "1", "--scan-key-delay-us",
                                                                  "1000", "--dbsize-auto-recount-pct", "0"}});
  }
  static void TearDownTestSuite() {
    delete server_;
    server_ = nullptr;
  }

  // Loads the keys, again after a FLUSHALL test: pipelined MSETs of 1000 keys, 16 in flight.
  void SetUp() override {
    auto c = Client();
    ASSERT_NE(c, nullptr);
    if (c->Command({"GET", "loaded"}).str == "1") return;
    constexpr int kPerMset = 1000;
    constexpr int kInFlight = 16;
    std::string batch;
    int pending = 0;
    for (int base = 0; base < kKeys; base += kPerMset) {
      std::vector<std::string> argv{"MSET"};
      for (int i = base; i < base + kPerMset; ++i) {
        argv.push_back("key:" + std::to_string(i));
        argv.push_back("v");
      }
      batch += EncodeCommand(argv);
      if (++pending < kInFlight && base + kPerMset < kKeys) continue;
      ASSERT_TRUE(c->SendRaw(batch));
      for (; pending > 0; --pending) {
        const std::optional<RespValue> r = c->Read();
        ASSERT_TRUE(r.has_value());
        ASSERT_EQ(r->str, "OK");
      }
      batch.clear();
    }
    ASSERT_EQ(c->Command({"SET", "probe", "p"}).str, "OK");
    ASSERT_EQ(c->Command({"SET", "loaded", "1"}).str, "OK");
  }

 public:
  // A long read timeout: a frozen server's stall is measured, not cut short.
  static std::unique_ptr<RespClient> Client() {
    return RespClient::Connect(server_->port(), std::chrono::seconds(60));
  }

 private:
  static TestServer* server_;
};
TestServer* KeysOffloadIT::server_ = nullptr;

// The longest a reply may take while a scan runs: a scan that blocked the worker or the gate would stall it
// for the scan's whole ~5 s.
constexpr int64_t kStallMs = 1000;

int64_t MsSince(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// Connections looping GET until Stop(), which returns the slowest GET any of them saw, in ms. A GET of the
// flushed key answers nil, which is fine; an error or no reply fails the test.
class GetProbes {
 public:
  explicit GetProbes(int n, std::function<std::unique_ptr<RespClient>()> connect = KeysOffloadIT::Client)
      : max_us_(n) {
    for (int i = 0; i < n; ++i) clients_.push_back(connect());
    for (int i = 0; i < n; ++i) {
      if (clients_[i] == nullptr) {
        failed_ = true;
        continue;
      }
      threads_.emplace_back([this, i] {
        RespClient& c = *clients_[i];
        while (!stop_.load()) {
          const auto t0 = std::chrono::steady_clock::now();
          const std::optional<RespValue> r = c.Send({"GET", "probe"}) ? c.Read() : std::nullopt;
          const int64_t us =
              std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                  .count();
          max_us_[i].store(std::max(max_us_[i].load(), us));
          if (!r || r->type == RespValue::Type::kError) {
            failed_ = true;
            return;
          }
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // every probe is looping
  }
  ~GetProbes() { Stop(); }
  GetProbes(const GetProbes&) = delete;
  GetProbes& operator=(const GetProbes&) = delete;

  int64_t Stop() {
    stop_ = true;
    for (std::thread& t : threads_) {
      if (t.joinable()) t.join();
    }
    EXPECT_FALSE(failed_.load()) << "a probe GET failed";
    int64_t max = 0;
    for (const auto& m : max_us_) max = std::max(max, m.load());
    return max / 1000;
  }

 private:
  std::vector<std::unique_ptr<RespClient>> clients_;
  std::vector<std::thread> threads_;
  std::vector<std::atomic<int64_t>> max_us_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> failed_{false};
};

// KEYS on its own thread; done_ms() is when its (empty) reply arrived, from Start.
class KeysCall {
 public:
  KeysCall() : client_(KeysOffloadIT::Client()) {}
  void Start() {
    ASSERT_NE(client_, nullptr);
    t0_ = std::chrono::steady_clock::now();
    ASSERT_TRUE(client_->Send({"KEYS", "nomatch*"}));
    thread_ = std::thread([this] {
      reply_ = client_->Read();
      done_ms_ = MsSince(t0_);
    });
  }
  int64_t Finish() {
    if (thread_.joinable()) thread_.join();
    EXPECT_TRUE(reply_.has_value());
    if (reply_) {
      EXPECT_EQ(reply_->type, RespValue::Type::kArray) << ToDebugString(*reply_);
      EXPECT_TRUE(reply_->elements.empty());
    }
    return done_ms_;
  }
  int64_t elapsed_ms() const { return MsSince(t0_); }
  ~KeysCall() {
    if (thread_.joinable()) thread_.join();
  }
  KeysCall(const KeysCall&) = delete;
  KeysCall& operator=(const KeysCall&) = delete;

 private:
  std::unique_ptr<RespClient> client_;
  std::chrono::steady_clock::time_point t0_;
  std::thread thread_;
  std::optional<RespValue> reply_;
  std::atomic<int64_t> done_ms_{0};
};

TEST_F(KeysOffloadIT, KeysDoesNotBlockSameWorker) {
  GetProbes probes(8);  // all on the KEYS connection's worker
  KeysCall keys;
  keys.Start();
  const int64_t keys_ms = keys.Finish();
  EXPECT_LT(probes.Stop(), kStallMs) << "KEYS took " << keys_ms << " ms";
}

// A recount takes seconds; DBSIZE meanwhile answers from the previous count.
TEST_F(KeysOffloadIT, DbSizeAnswersFastDuringRecount) {
  auto c = Client();
  ASSERT_NE(c, nullptr);
  const int64_t n = c->Command({"DBSIZE", "FRESH"}).integer;
  EXPECT_GE(n, kKeys);
  // The recount that answered leaves the pool's running set just after its reply: wait, so DBSIZE SCAN starts
  // a new one rather than joining the one that is ending.
  ASSERT_TRUE(
      WaitFor([&] { return InfoField(*c, "stats", "scan_jobs_running") == 0; }, std::chrono::seconds(2)));
  ASSERT_EQ(c->Command({"DBSIZE", "SCAN"}).str, "OK");
  const auto t0 = std::chrono::steady_clock::now();
  const RespValue r = c->Command({"DBSIZE"});
  const int64_t ms = MsSince(t0);
  EXPECT_EQ(r.integer, n) << ToDebugString(r);
  EXPECT_LT(ms, kStallMs);
  // DBSIZE SCAN queues the recount; a loaded host may take a moment to start it. It then runs ~5 s.
  EXPECT_TRUE(
      WaitFor([&] { return InfoField(*c, "stats", "scan_jobs_running") == 1; }, std::chrono::seconds(2)))
      << "no recount running: the scan is too short to test this";
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (c->Command({"INFO", "stats"}).str.find("scan_jobs_running:0\r\n") == std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {  // let it end before the next test
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, n);  // no write since: the recount's count, at once
}

// The R4 scenario in small: an exact DBSIZE parks only its own connection.
TEST_F(KeysOffloadIT, DbSizeDoesNotBlockSameWorker) {
  GetProbes probes(12);  // all on the DBSIZE connection's worker
  auto c = Client();
  ASSERT_NE(c, nullptr);
  const auto t0 = std::chrono::steady_clock::now();
  const RespValue r = c->Command({"DBSIZE", "FRESH"});
  const int64_t dbsize_ms = MsSince(t0);
  EXPECT_GE(r.integer, kKeys) << ToDebugString(r);
  EXPECT_LT(probes.Stop(), kStallMs) << "DBSIZE FRESH took " << dbsize_ms << " ms";
}

TEST_F(KeysOffloadIT, ExecDuringKeysDoesNotFreeze) {
  GetProbes probes(4);
  auto x = Client();
  ASSERT_NE(x, nullptr);
  KeysCall keys;
  keys.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const auto t0 = std::chrono::steady_clock::now();
  const int64_t exec_at = keys.elapsed_ms();
  EXPECT_EQ(x->Command({"MULTI"}).str, "OK");
  EXPECT_EQ(x->Command({"SET", "x", "1"}).str, "QUEUED");
  const RespValue exec = x->Command({"EXEC"});
  const int64_t exec_ms = MsSince(t0);
  EXPECT_EQ(exec.type, RespValue::Type::kArray) << ToDebugString(exec);
  const int64_t keys_ms = keys.Finish();
  EXPECT_GT(keys_ms, exec_at) << "KEYS ended before EXEC: the scan is too short to test this";
  EXPECT_LT(exec_ms, kStallMs) << "KEYS took " << keys_ms << " ms";
  EXPECT_LT(probes.Stop(), kStallMs) << "KEYS took " << keys_ms << " ms";
}

TEST_F(KeysOffloadIT, FlushAllDuringKeysDoesNotFreeze) {
  GetProbes probes(4);
  auto x = Client();
  ASSERT_NE(x, nullptr);
  EXPECT_EQ(x->Command({"SELECT", "15"}).str, "OK");
  KeysCall keys;
  keys.Start();
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const auto t0 = std::chrono::steady_clock::now();
  const int64_t flush_at = keys.elapsed_ms();
  EXPECT_EQ(x->Command({"FLUSHALL"}).str, "OK");  // every db: the next test's SetUp reloads
  const int64_t flush_ms = MsSince(t0);
  const int64_t keys_ms = keys.Finish();
  EXPECT_GT(keys_ms, flush_at) << "KEYS ended before FLUSHALL: the scan is too short to test this";
  EXPECT_LT(flush_ms, kStallMs) << "KEYS took " << keys_ms << " ms";
  EXPECT_LT(probes.Stop(), kStallMs) << "KEYS took " << keys_ms << " ms";
}

// Scan commands that DEBUG and CLUSTER add (Task 6): the same probe as KEYS.
TEST_F(KeysOffloadIT, DebugDigestIndexDoesNotBlockSameWorker) {
  GetProbes probes(8);
  auto c = Client();
  ASSERT_NE(c, nullptr);
  const auto t0 = std::chrono::steady_clock::now();
  const RespValue r = c->Command({"DEBUG", "DIGEST-INDEX"});
  const int64_t scan_ms = MsSince(t0);
  EXPECT_EQ(r.type, RespValue::Type::kArray) << ToDebugString(r);
  EXPECT_LT(probes.Stop(), kStallMs) << "DEBUG DIGEST-INDEX took " << scan_ms << " ms";
}

// A cluster-mode server owning every slot, with kKeys keys in the one slot of the tag {t}.
class SlotScanOffloadIT : public ::testing::Test {
 protected:
  static constexpr int kKeys = 5000;

  static void SetUpTestSuite() {
    server_ = new TestServer(LARDERKV_SERVER_BIN,
                             {.extra_args = {"--workers", "1", "--scan-key-delay-us", "1000",
                                             "--cluster-enabled", "yes", "--dbsize-auto-recount-pct", "0"}});
  }
  static void TearDownTestSuite() {
    delete server_;
    server_ = nullptr;
  }

  void SetUp() override {
    auto c = Client();
    ASSERT_NE(c, nullptr);
    if (c->Command({"GET", "{t}loaded"}).str == "1") return;
    const std::string id(40, 'a');
    ASSERT_EQ(c->Command({"CLUSTERX", "SETNODEID", id}).str, "OK");
    const std::string nodes = id + " 127.0.0.1 " + std::to_string(server_->port()) + " master - 0-16383\n";
    ASSERT_EQ(c->Command({"CLUSTERX", "SETNODES", nodes, "1"}).str, "OK");
    constexpr int kPerMset = 1000;
    for (int base = 0; base < kKeys; base += kPerMset) {
      std::vector<std::string> argv{"MSET"};
      for (int i = base; i < base + kPerMset; ++i) {
        argv.push_back("{t}key:" + std::to_string(i));
        argv.push_back("v");
      }
      ASSERT_EQ(c->Command(argv).str, "OK");
    }
    ASSERT_EQ(c->Command({"SET", "probe", "p"}).str, "OK");
    ASSERT_EQ(c->Command({"SET", "{t}loaded", "1"}).str, "OK");
  }

 public:
  static std::unique_ptr<RespClient> Client() {
    return RespClient::Connect(server_->port(), std::chrono::seconds(60));
  }

 private:
  static TestServer* server_;
};
TestServer* SlotScanOffloadIT::server_ = nullptr;

TEST_F(SlotScanOffloadIT, CountKeysInSlotDoesNotBlockSameWorker) {
  GetProbes probes(8, SlotScanOffloadIT::Client);
  auto c = Client();
  ASSERT_NE(c, nullptr);
  const auto slot = c->Command({"CLUSTER", "KEYSLOT", "{t}"});
  ASSERT_EQ(slot.type, RespValue::Type::kInteger) << ToDebugString(slot);
  const auto t0 = std::chrono::steady_clock::now();
  const RespValue r = c->Command({"CLUSTER", "COUNTKEYSINSLOT", std::to_string(slot.integer)});
  const int64_t scan_ms = MsSince(t0);
  EXPECT_EQ(r.integer, kKeys + 1) << ToDebugString(r);  // + {t}loaded
  EXPECT_LT(probes.Stop(), kStallMs) << "COUNTKEYSINSLOT took " << scan_ms << " ms";
}

}  // namespace
}  // namespace larderkv::test
