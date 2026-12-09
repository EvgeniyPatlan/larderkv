#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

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
  TestServer s(LARDERKV_SERVER_BIN);
  auto c = s.Connect();
  ASSERT_NE(c, nullptr);
  for (int i = 0; i < 100; ++i) ASSERT_EQ(c->Command({"SET", "k" + std::to_string(i), "v"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 100);
  EXPECT_EQ(c->Command({"DEL", "k0", "k1", "nope"}).integer, 2);
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 98);
  EXPECT_EQ(c->Command({"FLUSHALL"}).str, "OK");
  EXPECT_EQ(c->Command({"DBSIZE"}).integer, 0);
}

// Issue #2: KEYS runs on the scan pool and holds the engine gate only to open its view, so neither the other
// clients of its worker nor an exclusive EXEC / FLUSHALL (and the clients queued behind that) wait for the
// scan. One server per test process, with 2M keys: KEYS nomatch* then takes seconds on a debug build.
class KeysOffloadIT : public ::testing::Test {
 protected:
  static constexpr int kKeys = 2'000'000;

  static void SetUpTestSuite() {
    server_ = new TestServer(LARDERKV_SERVER_BIN, {.extra_args = {"--workers", "2"}});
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

int64_t MsSince(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// Connections looping GET until Stop(), which returns the slowest GET any of them saw, in ms. A GET of the
// flushed key answers nil, which is fine; an error or no reply fails the test.
class GetProbes {
 public:
  explicit GetProbes(int n) : max_us_(n) {
    for (int i = 0; i < n; ++i) clients_.push_back(KeysOffloadIT::Client());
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
  GetProbes probes(8);  // with 2 workers, some share the KEYS connection's worker
  KeysCall keys;
  keys.Start();
  const int64_t keys_ms = keys.Finish();
  EXPECT_LT(probes.Stop(), 200) << "KEYS took " << keys_ms << " ms";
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
  EXPECT_LT(exec_ms, 500) << "KEYS took " << keys_ms << " ms";
  EXPECT_LT(probes.Stop(), 500) << "KEYS took " << keys_ms << " ms";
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
  EXPECT_LT(flush_ms, 500) << "KEYS took " << keys_ms << " ms";
  EXPECT_LT(probes.Stop(), 500) << "KEYS took " << keys_ms << " ms";
}

}  // namespace
}  // namespace larderkv::test
