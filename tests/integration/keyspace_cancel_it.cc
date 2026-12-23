#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "support/full_sync.h"
#include "support/it_helpers.h"
#include "support/resp_client.h"
#include "support/test_server.h"

// Issue #2: a replica's full sync, a client's disconnect and SIGTERM each cancel the scans running on the
// scan pool. A few thousand keys and the hidden scan-key-delay-us knob make each scan last 10-20 s, far past
// each test's bound, so a scan that is not cancelled fails the test.
namespace larderkv::test {
namespace {

using namespace std::chrono_literals;

constexpr int kKeys = 5000;

// A server whose scans sleep `delay_us` per key. No auto recount: the tests count the scan jobs they start.
TestServer::Options SlowScans(int delay_us) {
  TestServer::Options o;
  o.extra_args = {"--scan-key-delay-us", std::to_string(delay_us), "--dbsize-auto-recount-pct", "0"};
  return o;
}

// `count` keys "key:<i>" of `value_size` bytes, as pipelined MSETs of 100 keys, 8 in flight.
bool LoadKeys(RespClient& c, int count, size_t value_size) {
  constexpr int kPerMset = 100;
  constexpr int kInFlight = 8;
  const std::string value(value_size, 'x');
  std::string batch;
  int pending = 0;
  for (int base = 0; base < count; base += kPerMset) {
    std::vector<std::string> argv{"MSET"};
    for (int i = base; i < base + kPerMset && i < count; ++i) {
      argv.push_back("key:" + std::to_string(i));
      argv.push_back(value);
    }
    batch += EncodeCommand(argv);
    if (++pending < kInFlight && base + kPerMset < count) continue;
    if (!c.SendRaw(batch)) return false;
    for (; pending > 0; --pending) {
      const std::optional<RespValue> r = c.Read();
      if (!r || r->str != "OK") return false;
    }
    batch.clear();
  }
  return true;
}

int64_t ScanJobsRunning(RespClient& c) { return InfoField(c, "stats", "scan_jobs_running"); }

TEST(KeyspaceCancelIT, FullSyncCancelsRunningKeys) {
  TestServer master(LARDERKV_SERVER_BIN);
  TestServer replica(LARDERKV_SERVER_BIN, SlowScans(2000));  // KEYS: 10 s; the load's recount: 2 s
  auto m = master.Connect();
  ASSERT_TRUE(FillKeys(*m, 1000));
  auto r = RespClient::Connect(replica.port(), 60s);
  ASSERT_NE(r, nullptr);
  ASSERT_TRUE(LoadKeys(*r, kKeys, 1));  // its own history: the master's PSYNC is answered +FULLRESYNC
  auto keys = RespClient::Connect(replica.port(), 60s);
  ASSERT_TRUE(keys->Send({"KEYS", "nomatch*"}));
  ASSERT_TRUE(WaitFor([&] { return ScanJobsRunning(*r) == 1; }, 10s));
  ASSERT_EQ(r->Command({"REPLICAOF", "127.0.0.1", std::to_string(master.port())}).str, "OK");
  const std::optional<RespValue> reply = keys->Read();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->type, RespValue::Type::kError) << ToDebugString(*reply);
  EXPECT_EQ(reply->str.rfind("LOADING", 0), 0u) << ToDebugString(*reply);
  ASSERT_TRUE(WaitFor([&] { return InfoField(*r, "persistence", "loading") == 0; }, 120s));
  ASSERT_TRUE(WaitFor([&] { return r->Command({"GET", "k999"}).str == "v"; }, 60s));  // the load took
  EXPECT_EQ(r->Command({"DBSIZE", "FRESH"}).integer, m->Command({"DBSIZE", "FRESH"}).integer);
  // The recount that answered DBSIZE FRESH leaves the pool's running set just after its reply goes out.
  EXPECT_TRUE(WaitFor([&] { return ScanJobsRunning(*r) == 0; }, 2s));
}

TEST(KeyspaceCancelIT, DisconnectCancelsKeysScan) {
  TestServer server(LARDERKV_SERVER_BIN, SlowScans(2000));  // KEYS: 10 s
  auto c = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(LoadKeys(*c, kKeys, 1));
  {
    auto keys = RespClient::Connect(server.port(), 60s);
    ASSERT_TRUE(keys->Send({"KEYS", "nomatch*"}));
    ASSERT_TRUE(WaitFor([&] { return ScanJobsRunning(*c) == 1; }, 10s)) << "KEYS ended before the disconnect";
  }  // closed with the scan running
  EXPECT_TRUE(WaitFor([&] { return ScanJobsRunning(*c) == 0; }, 2s));
}

TEST(KeyspaceCancelIT, SigtermDuringRecountExitsFast) {
  TestServer server(LARDERKV_SERVER_BIN, SlowScans(4000));  // the recount: 20 s
  auto c = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(LoadKeys(*c, kKeys, 1));
  ASSERT_EQ(c->Command({"DBSIZE", "SCAN"}).str, "OK");
  ASSERT_TRUE(WaitFor([&] { return ScanJobsRunning(*c) == 1; }, 10s)) << "the recount ended already";
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(server.Terminate(), 0);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 10s);
}

// Issue #2 follow-up: a KEYS inside EXEC or Lua runs inline on its worker, with the gate held for the whole
// batch, so it shows in no pool counter. Sends the transaction or script, reads what comes before its
// reply, and gives the scan a moment to be well under way (it lasts 10-20 s uncancelled).
void StartInlineKeys(RespClient& c, bool in_exec) {
  if (in_exec) {
    // One at a time: a pipeline's replies leave together, after EXEC.
    ASSERT_EQ(c.Command({"MULTI"}).str, "OK");
    ASSERT_EQ(c.Command({"KEYS", "nomatch*"}).str, "QUEUED");
    ASSERT_TRUE(c.Send({"EXEC"}));
  } else {
    ASSERT_TRUE(c.Send({"EVAL", "return redis.call('KEYS', 'nomatch*')", "0"}));
  }
  std::this_thread::sleep_for(1s);
}

void SigtermDuringInlineKeysExitsFast(bool in_exec) {
  TestServer server(LARDERKV_SERVER_BIN, SlowScans(4000));  // KEYS: 20 s
  auto c = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(c, nullptr);
  ASSERT_TRUE(LoadKeys(*c, kKeys, 1));
  auto keys = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(keys, nullptr);
  StartInlineKeys(*keys, in_exec);
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(server.Terminate(), 0);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
}

// DEBUG DIGEST of one huge hash: the walk sits inside a single key, so only a per-element poll can stop it.
TEST(KeyspaceCancelIT, SigtermDuringDigestOfOneHugeKeyExitsFast) {
  TestServer server(LARDERKV_SERVER_BIN, SlowScans(4000));  // 5000 fields: the digest takes 20 s
  auto c = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(c, nullptr);
  constexpr int kPerCommand = 500;
  for (int base = 0; base < kKeys; base += kPerCommand) {
    std::vector<std::string> argv{"HSET", "big"};
    for (int i = base; i < base + kPerCommand; ++i) {
      argv.push_back("f" + std::to_string(i));
      argv.push_back("v");
    }
    ASSERT_EQ(c->Command(argv).integer, kPerCommand);
  }
  auto digest = RespClient::Connect(server.port(), 60s);
  ASSERT_NE(digest, nullptr);
  ASSERT_TRUE(digest->Send({"DEBUG", "DIGEST"}));
  ASSERT_TRUE(WaitFor([&] { return ScanJobsRunning(*c) == 1; }, 10s));
  std::this_thread::sleep_for(1s);
  ASSERT_EQ(ScanJobsRunning(*c), 1) << "the digest ended before SIGTERM";
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(server.Terminate(), 0);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
}

TEST(KeyspaceCancelIT, SigtermDuringExecKeysExitsFast) { SigtermDuringInlineKeysExitsFast(true); }

TEST(KeyspaceCancelIT, SigtermDuringEvalKeysExitsFast) { SigtermDuringInlineKeysExitsFast(false); }

// The load cancels the inline scan before it waits for the gate EXEC holds: EXEC answers at once, its KEYS
// a -LOADING element, and the sync completes. REPLICAOF itself waits for a batch holding the gate, so it
// comes first, with the master frozen; thawing it lets the full sync (and its load) start mid-scan.
TEST(KeyspaceCancelIT, FullSyncCancelsExecKeys) {
  TestServer master(LARDERKV_SERVER_BIN);
  TestServer replica(LARDERKV_SERVER_BIN, SlowScans(2000));  // KEYS: 10 s; the load's recount: 2 s
  auto m = master.Connect();
  ASSERT_TRUE(FillKeys(*m, 1000));
  auto r = RespClient::Connect(replica.port(), 60s);
  ASSERT_NE(r, nullptr);
  ASSERT_TRUE(LoadKeys(*r, kKeys, 1));  // its own history: the master's PSYNC is answered +FULLRESYNC
  auto keys = RespClient::Connect(replica.port(), 60s);
  ASSERT_NE(keys, nullptr);
  master.Pause();
  ASSERT_EQ(r->Command({"REPLICAOF", "127.0.0.1", std::to_string(master.port())}).str, "OK");
  StartInlineKeys(*keys, /*in_exec=*/true);
  const auto t0 = std::chrono::steady_clock::now();
  master.Resume();
  const std::optional<RespValue> reply = keys->Read();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 5s);
  ASSERT_TRUE(reply.has_value());
  ASSERT_EQ(reply->type, RespValue::Type::kArray) << ToDebugString(*reply);
  ASSERT_EQ(reply->elements.size(), 1u) << ToDebugString(*reply);
  EXPECT_EQ(reply->elements[0].type, RespValue::Type::kError) << ToDebugString(*reply);
  EXPECT_EQ(reply->elements[0].str.rfind("LOADING", 0), 0u) << ToDebugString(*reply);
  ASSERT_TRUE(WaitFor([&] { return InfoField(*r, "persistence", "loading") == 0; }, 120s));
  ASSERT_TRUE(WaitFor([&] { return r->Command({"GET", "k999"}).str == "v"; }, 60s));  // the load took
  EXPECT_EQ(r->Command({"DBSIZE", "FRESH"}).integer, m->Command({"DBSIZE", "FRESH"}).integer);
}

// Fix round 1: on a replica with a live stream the applier waits for the gate an EXEC scanning inline holds,
// and shutdown joins the applier: the inline scan must be cancelled before that.
TEST(KeyspaceCancelIT, SigtermOnReplicaDuringExecKeysExitsFast) {
  TestServer master(LARDERKV_SERVER_BIN);
  TestServer replica(LARDERKV_SERVER_BIN, SlowScans(4000));  // KEYS: 20 s
  auto m = RespClient::Connect(master.port(), 60s);
  ASSERT_NE(m, nullptr);
  ASSERT_TRUE(LoadKeys(*m, kKeys, 1));
  auto r = RespClient::Connect(replica.port(), 60s);
  ASSERT_NE(r, nullptr);
  ASSERT_EQ(r->Command({"REPLICAOF", "127.0.0.1", std::to_string(master.port())}).str, "OK");
  ASSERT_TRUE(WaitFor(
      [&] {
        return InfoString(*r, "replication", "master_link_status") == "up" &&
               InfoField(*r, "persistence", "loading") == 0 &&
               r->Command({"EXISTS", "key:4999"}).integer == 1;
      },
      120s));
  auto keys = RespClient::Connect(replica.port(), 60s);
  ASSERT_NE(keys, nullptr);
  StartInlineKeys(*keys, /*in_exec=*/true);
  std::atomic<bool> stop_writes{false};
  std::thread writer([&] {  // the live stream: the applier soon waits for the gate EXEC holds
    auto w = RespClient::Connect(master.port(), 60s);
    for (int i = 0; w != nullptr && !stop_writes.load(); ++i) {
      if (w->Command({"SET", "live", std::to_string(i)}).str != "OK") break;
      std::this_thread::sleep_for(10ms);
    }
  });
  std::this_thread::sleep_for(500ms);
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(replica.Terminate(), 0);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
  stop_writes = true;
  writer.join();
}

}  // namespace
}  // namespace larderkv::test
