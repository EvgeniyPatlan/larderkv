// D1: with concurrent writers and frequent memtable rotations, kill -9 must not lose or tear an
// acknowledged write (TidesDB 10.1.1 split-apply race; notes/m6-research/tidesdb-replication.md §5.2).
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "support/it_helpers.h"
#include "support/test_server.h"

#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

namespace larderkv::test {
namespace {

constexpr int kWriters = 8;
constexpr int kDefaultRounds = 20;
constexpr int kKeysPerTxn = 32;

// LARDERKV_CRASH_ROUNDS shortens the run in CI; anything that is not a positive integer keeps the default.
int Rounds() {
  const char* env = std::getenv("LARDERKV_CRASH_ROUNDS");
  if (env == nullptr) return kDefaultRounds;
  char* end = nullptr;
  const long parsed = std::strtol(env, &end, 10);
  if (end == env || *end != '\0' || parsed < 1 || parsed > 1000) return kDefaultRounds;
  return static_cast<int>(parsed);
}

using AckedIndexes = std::vector<std::vector<int>>;  // per writer: acknowledged indexes, in order

std::string KeyOf(int writer, int txn, int key) {
  return "w:" + std::to_string(writer) + ":" + std::to_string(txn) + ":" + std::to_string(key);
}

// Loops HSET crash:h:<n> f v / DEL crash:h:<n> until the server dies. Each DEL is a collection range delete
// that the compaction scheduler counts; every job it runs checkpoints, i.e. forces a memtable rotation.
void ChurnCollections(RespClient& c) {
  for (int n = 0;; ++n) {
    const std::string key = "crash:h:" + std::to_string(n);
    if (!c.Send({"HSET", key, "f", "v"}) || !c.Read()) return;
    if (!c.Send({"DEL", key}) || !c.Read()) return;
  }
}

struct RoundOptions {
  std::vector<std::string> extra_args;  // added to the first server's arguments
  bool churn = false;                   // a 9th client drives the compaction scheduler (ChurnCollections)
  int64_t* background_compactions = nullptr;  // when set, INFO's count just before the kill is added to it
};

// Each writer commits one MSET of kKeysPerTxn keys per txn, so a torn txn is detectable.
AckedIndexes RunWritersUntilKilled(TestServer& srv, std::chrono::milliseconds run_for,
                                   const RoundOptions& opts) {
  AckedIndexes acked(kWriters);
  std::vector<std::unique_ptr<RespClient>> clients;
  clients.reserve(kWriters);
  for (int w = 0; w < kWriters; ++w) clients.push_back(srv.Connect());
  std::vector<std::thread> threads;
  threads.reserve(kWriters);
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&acked, &clients, w] {
      RespClient& c = *clients[w];
      const std::string value(256, 'x');  // fills the 1 MiB memtable fast: frequent rotations
      for (int i = 0;; ++i) {
        std::vector<std::string> mset = {"MSET"};
        mset.reserve(1 + 2 * kKeysPerTxn);
        for (int j = 0; j < kKeysPerTxn; ++j) {
          mset.push_back(KeyOf(w, i, j));
          mset.push_back(value);
        }
        // not MULTI/EXEC: EXEC runs exclusively, so it would never overlap another commit
        if (!c.Send(mset)) return;
        std::optional<RespValue> reply = c.Read();
        if (!reply || reply->type != RespValue::Type::kSimple) return;  // killed mid-command: not acked
        acked[w].push_back(i);
      }
    });
  }
  std::unique_ptr<RespClient> churner = opts.churn ? srv.Connect() : nullptr;
  if (churner) threads.emplace_back([&churner] { ChurnCollections(*churner); });
  std::unique_ptr<RespClient> info = opts.background_compactions != nullptr ? srv.Connect() : nullptr;
  std::this_thread::sleep_for(run_for);
  if (info) {  // the count dies with the server: read it just before the kill
    // A slow host can reach the kill before the first scheduler pass has finished: wait for one (bounded).
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (InfoField(*info, "persistence", "background_compactions") <= 0 &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    *opts.background_compactions +=
        std::max<int64_t>(0, InfoField(*info, "persistence", "background_compactions"));
  }
  srv.Kill9();
  for (auto& t : threads) t.join();
  return acked;
}

void RunCrashRound(const std::string& sync_mode, int round, const RoundOptions& opts = {}) {
  TempDir dir("larderkv-crash");
  AckedIndexes acked;
  {
    std::vector<std::string> args = {"--sync-mode", sync_mode, "--memtable-size", "1mb", "--workers", "8"};
    args.insert(args.end(), opts.extra_args.begin(), opts.extra_args.end());
    TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = args, .dir = dir.str()});
    acked = RunWritersUntilKilled(srv, std::chrono::milliseconds(400 + 37 * round), opts);
  }
  TestServer again(LARDERKV_SERVER_BIN, {.extra_args = {"--sync-mode", sync_mode}, .dir = dir.str()});
  auto c = again.Connect();
  ASSERT_NE(c, nullptr);
  size_t n_acked = 0;
  for (auto& a : acked) n_acked += a.size();
  ASSERT_GT(n_acked, 0u) << sync_mode << " round " << round << ": no write was acknowledged before the kill";
  for (size_t w = 0; w < acked.size(); ++w) {
    for (int i : acked[w]) {
      std::vector<std::string> exists = {"EXISTS"};
      for (int j = 0; j < kKeysPerTxn; ++j) exists.push_back(KeyOf(static_cast<int>(w), i, j));
      ASSERT_EQ(c->Command(exists).integer, kKeysPerTxn)
          << sync_mode << " round " << round << ": acknowledged txn lost or torn: writer " << w << " txn "
          << i;
    }
  }
}

TEST(CrashDurability, ConcurrentWritersSurviveKill9UnderFull) {
  for (int round = 0; round < Rounds(); ++round) RunCrashRound("full", round);
}

// As the FULL test, with the compaction scheduler checkpointing (forcing a rotation) for every job while
// the writers run. The jobs must actually have run, or the test proves nothing about forced rotations.
TEST(CrashDurability, ConcurrentWritersSurviveKill9UnderFullWithForcedRotations) {
  int64_t background_compactions = 0;
  const RoundOptions opts = {
      .extra_args = {"--compaction-collection-deletes", "1", "--compaction-collection-dead-ratio", "0"},
      .churn = true,
      .background_compactions = &background_compactions};
  for (int round = 0; round < Rounds(); ++round) {
    RunCrashRound("full", round, opts);
    if (HasFatalFailure()) return;
  }
  std::printf("[forced rotations] background_compactions over %d rounds: %lld\n", Rounds(),
              static_cast<long long>(background_compactions));
  EXPECT_GT(background_compactions, 0) << "no compaction scheduler job ran, so no forced rotation was tested";
}

TEST(CrashDurability, ConcurrentWritersSurviveKill9UnderInterval) {
  for (int round = 0; round < Rounds(); ++round) RunCrashRound("interval", round);
}

// FLUSHDB writes range deletes and no key, so the newest sequences a flushed memtable
// holds can belong to range deletes alone.
constexpr int kDatabases = 16;
constexpr int kFlushDbRounds = 6;
constexpr int kLaterCommits = 2 * kDatabases;
constexpr auto kBurstGap = std::chrono::milliseconds(100);
constexpr auto kFlushTimeout = std::chrono::seconds(15);

void Select(RespClient& c, int db) { ASSERT_EQ(c.Command({"SELECT", std::to_string(db)}).str, "OK"); }

// The engine's write-ahead logs, by name (zero-padded, so the first is the oldest).
std::set<std::string> Logs(const std::string& dir) {
  std::set<std::string> logs;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir + "/db", ec)) {
    if (e.path().extension() == ".log") logs.insert(e.path().filename().string());
  }
  return logs;
}

// Empties databases 1..15 over and over until the compaction scheduler's checkpoint (the first FLUSHDB
// queued it) has flushed those deletes and unlinked their log, then kills the server: the tables hold the
// only record of the deletes' sequences. Pauses between bursts, so the memtable after the rotation is empty.
void FlushDbsUntilLogGoneThenKill(TestServer& srv, RespClient& c) {
  Select(c, 0);
  ASSERT_EQ(c.Command({"FLUSHDB"}).str, "OK");
  std::this_thread::sleep_for(kBurstGap);  // its own checkpoint and compactions
  const auto deadline = std::chrono::steady_clock::now() + kFlushTimeout;
  const std::set<std::string> before = Logs(srv.dir());
  ASSERT_FALSE(before.empty());
  bool rotated = false;
  while (!rotated) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "no memtable rotation after the FLUSHDBs";
    for (int db = 1; db < kDatabases; ++db) {
      Select(c, db);
      ASSERT_EQ(c.Command({"FLUSHDB"}).str, "OK");
    }
    const auto next = std::chrono::steady_clock::now() + kBurstGap;
    while (!rotated && std::chrono::steady_clock::now() < next) rotated = Logs(srv.dir()) != before;
  }
  while (Logs(srv.dir()).contains(*before.begin())) {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the flushed log was never unlinked";
  }
  srv.Kill9();
}

TEST(CrashDurability, FlushedFlushDbsSurviveKill9) {
  for (int round = 0; round < kFlushDbRounds; ++round) {
    TestServer srv(LARDERKV_SERVER_BIN, {.extra_args = {"--sync-mode", "interval"}});
    auto c = srv.Connect();
    ASSERT_NE(c, nullptr);
    for (int db = 0; db < kDatabases; ++db) {
      Select(*c, db);
      ASSERT_EQ(c->Command({"SET", "k", "old"}).str, "OK");
      ASSERT_EQ(c->Command({"HSET", "h", "f", "old"}).integer, 1);
    }
    FlushDbsUntilLogGoneThenKill(srv, *c);
    if (HasFatalFailure()) return;

    srv.Restart();
    c = srv.Connect();
    ASSERT_NE(c, nullptr);
    for (int db = 0; db < kDatabases; ++db) {
      Select(*c, db);
      EXPECT_EQ(c->Command({"DBSIZE"}).integer, 0) << "round " << round << ": db " << db << " came back";
      EXPECT_EQ(c->Command({"EXISTS", "k", "h"}).integer, 0) << "round " << round << ": db " << db;
      ASSERT_EQ(c->Command({"SET", "new", "acked"}).str, "OK");
    }
    for (int i = 0; i < kLaterCommits; ++i) ASSERT_EQ(c->Command({"SET", "filler", "x"}).str, "OK");
    srv.Kill9();

    srv.Restart();
    c = srv.Connect();
    ASSERT_NE(c, nullptr);
    for (int db = 0; db < kDatabases; ++db) {
      Select(*c, db);
      EXPECT_EQ(c->Command({"GET", "new"}).str, "acked")
          << "round " << round << ": an acknowledged write of db " << db << " is gone";
    }
    if (HasFailure()) return;
  }
}

}  // namespace
}  // namespace larderkv::test
