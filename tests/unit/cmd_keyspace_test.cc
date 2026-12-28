#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "commands/offload.h"
#include "commands/reply_util.h"
#include "common/crc16.h"
#include "encoding/key_codec.h"
#include "server/key_count_cache.h"
#include "support/command_harness.h"
#include "types/errors.h"
#include "types/format_version.h"
#include "types/scan.h"

namespace larderkv {
namespace {

using test::Bulk;
using test::CommandHarness;
using test::Err;
using test::Int;
using test::kNil;
using test::kOk;

struct KeyspaceCmds : ::testing::Test {
  CommandHarness h;
};

TEST_F(KeyspaceCmds, DelAndUnlink) {
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2", "c", "3"}), kOk);
  EXPECT_EQ(h.Run({"DEL", "a", "a", "nope"}), Int(1));
  EXPECT_EQ(h.Run({"UNLINK", "b", "c"}), Int(2));
  EXPECT_EQ(h.Run({"GET", "b"}), kNil);
  EXPECT_EQ(h.Run({"DEL"}), Err("ERR wrong number of arguments for 'del' command"));
}

TEST_F(KeyspaceCmds, DelDropsCollectionData) {
  h.SeedHash(0, "h", 9, true);
  EXPECT_EQ(h.Run({"DEL", "h"}), Int(1));
  EXPECT_TRUE(h.Cf(ColumnFamily::kSubkey).empty());
}

TEST_F(KeyspaceCmds, TouchCountsExistingKeysWithDuplicates) {
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(h.Run({"SET", "b", "2"}), kOk);
  EXPECT_EQ(h.Run({"TOUCH", "a", "b", "nope", "a"}), Int(3));
  EXPECT_EQ(h.Run({"TOUCH", "nope"}), Int(0));
  EXPECT_EQ(h.Run({"TOUCH"}), Err("ERR wrong number of arguments for 'touch' command"));
}

TEST_F(KeyspaceCmds, ExistsCountsDuplicates) {
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(h.Run({"EXISTS", "a", "a", "b"}), Int(2));
  EXPECT_EQ(h.Run({"EXISTS", "b"}), Int(0));
}

TEST_F(KeyspaceCmds, Type) {
  EXPECT_EQ(h.Run({"SET", "s", "1"}), kOk);
  h.SeedHash(0, "h", 4, true);
  EXPECT_EQ(h.Run({"TYPE", "s"}), "+string\r\n");
  EXPECT_EQ(h.Run({"TYPE", "h"}), "+hash\r\n");
  EXPECT_EQ(h.Run({"TYPE", "nope"}), "+none\r\n");
}

TEST_F(KeyspaceCmds, ExpiredButStoredIsAbsent) {
  EXPECT_EQ(h.Run({"SET", "k", "v", "PX", "10"}), kOk);
  h.clock().Advance(10);
  EXPECT_EQ(h.Run({"EXISTS", "k"}), Int(0));
  EXPECT_EQ(h.Run({"TYPE", "k"}), "+none\r\n");
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"DEL", "k"}), Int(0));
  EXPECT_TRUE(h.Cf(ColumnFamily::kMeta).empty());  // DEL still cleaned it up
  EXPECT_TRUE(h.Cf(ColumnFamily::kExpire).empty());
}

TEST_F(KeyspaceCmds, Select) {
  EXPECT_EQ(h.Run({"SELECT", "15"}), kOk);
  EXPECT_EQ(h.session.db, 15);
  EXPECT_EQ(h.Run({"SELECT", "16"}), Err(kErrDbIndexOutOfRange));
  EXPECT_EQ(h.Run({"SELECT", "-1"}), Err(kErrDbIndexOutOfRange));
  EXPECT_EQ(h.Run({"SELECT", "one"}), Err(kErrNotInteger));
  EXPECT_EQ(h.Run({"SELECT", "99999999999"}), Err(kErrNotInteger));  // does not fit int32
  EXPECT_EQ(h.Run({"SELECT", "2147483647"}), Err(kErrDbIndexOutOfRange));
  EXPECT_EQ(h.session.db, 15);  // unchanged by errors
}

TEST_F(KeyspaceCmds, DbSizeIsPerDb) {
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(2));
  h.session.db = 1;
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), Int(1));
}

// M6a D13: a replica never deletes an expired key itself; DBSIZE counts it until the master's DEL arrives
// (Redis counts stored keys), while reads hide it. A master reaps it, and its DBSIZE hides it meanwhile.
TEST_F(KeyspaceCmds, DbSizeOnAReplicaCountsExpiredKeysThatAreStillStored) {
  EXPECT_EQ(h.Run({"SET", "e", "v", "PX", "10"}), kOk);
  EXPECT_EQ(h.Run({"SET", "live", "v"}), kOk);
  h.clock().Advance(100);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  h.services.replication_.set_role(ReplRole::kReplica);
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), Int(2));
  EXPECT_EQ(h.Run({"EXISTS", "e"}), Int(0));
  EXPECT_EQ(h.Run({"GET", "e"}), kNil);
}

// Issue #2 (spec §7.3): DBSIZE answers from KeyCountCache, a per-db count a background recount publishes.
TEST_F(KeyspaceCmds, DbSizePerDatabase) {
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2"}), kOk);
  h.session.db = 3;
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  h.session.db = 0;
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(2));  // from the counts: no park
  h.session.db = 7;
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));
}

TEST_F(KeyspaceCmds, DbSizeBeforeFirstCountParksThenReplies) {
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2"}), kOk);
  EXPECT_FALSE(h.services.key_counts().HasCounts());
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), "");  // parked until the first recount
  EXPECT_NE(h.session.parked, nullptr);
  EXPECT_EQ(h.TakeParked(CommandHarness::kParkedWait), std::vector<std::string>{Int(2)});
  EXPECT_TRUE(h.services.key_counts().HasCounts());
}

TEST_F(KeyspaceCmds, DbSizeScanRepliesOk) {
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE", "SCAN"}), kOk);  // at once; the recount runs on the pool
  EXPECT_EQ(h.Dispatch({"dbsize", "scan"}), kOk);  // one is running (or done): nothing more
  const auto deadline = std::chrono::steady_clock::now() + CommandHarness::kParkedWait;
  while (!h.services.key_counts().HasCounts() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(1));
}

TEST_F(KeyspaceCmds, DbSizeFreshSeesNewKeys) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());  // the stored count
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));            // the cached count: young, so no recount yet
  EXPECT_EQ(h.Dispatch({"DBSIZE", "FRESH"}), "");  // parked until a recount that starts now
  EXPECT_EQ(h.TakeParked(CommandHarness::kParkedWait), std::vector<std::string>{Int(1)});
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
}

TEST_F(KeyspaceCmds, DbSizeRefreshesWhenOldAndWritten) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());  // the stored count
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  h.clock().Advance(h.services.config().Snapshot().dbsize_max_age_ms + 1);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));  // the old count at once, and a recount starts
  const auto deadline = std::chrono::steady_clock::now() + CommandHarness::kParkedWait;
  while (h.services.key_counts().Get(0) != 1u && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
}

// Plain DBSIZE after writes waits for an exact recount when the last one was cheap (dbsize-exact-under-ms,
// 100 by default; the harness's clock does not move during one, so each takes 0 ms), as Redis's is exact.
TEST_F(KeyspaceCmds, DbSizeIsExactAfterWritesWhenARecountIsCheap) {
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), "");  // parked for a recount started after the call
  EXPECT_EQ(h.TakeParked(CommandHarness::kParkedWait), std::vector<std::string>{Int(1)});
  EXPECT_EQ(h.Run({"DEL", "x"}), Int(1));
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
}

// No write since the last recount: its count is exact, so DBSIZE answers at once without another recount.
TEST_F(KeyspaceCmds, DbSizeWithoutWritesAnswersAtOnce) {
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  const uint64_t started = h.services.key_counts().started();
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(1));
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(1));
  EXPECT_EQ(h.services.key_counts().started(), started);
}

// Re-review #2: the last recount was cheap, then the keyspace grew (here: scans slowed by the hidden knob).
// Plain DBSIZE waits at most dbsize-exact-under-ms (plus one chunk) and then answers the stored count; FRESH
// still waits for the new one.
TEST_F(KeyspaceCmds, DbSizeWaitsAtMostTheExactThreshold) {
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));  // a recount of nothing: 0 ms
  for (int i = 0; i < 1000; ++i) ASSERT_EQ(h.Run({"SET", "k" + std::to_string(i), "v"}), kOk);
  const test::ScopedScanKeyDelay delay(2000);  // 0.5 s per 256-key chunk, 2 s per recount
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), "");       // parked: the last recount was cheap
  h.services.steady_ms_ += 101;                // past the threshold, as the first chunk runs
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Int(0)});  // the stored count
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), Int(1000));
}

// dbsize-max-age-ms 0 is never bounded: plain DBSIZE waits for the exact count, however long it takes.
TEST_F(KeyspaceCmds, DbSizeMaxAgeZeroWaitsPastTheThreshold) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-max-age-ms", "0", true).ok());
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  for (int i = 0; i < 600; ++i) ASSERT_EQ(h.Run({"SET", "k" + std::to_string(i), "v"}), kOk);
  const test::ScopedScanKeyDelay delay(1000);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), "");
  h.services.steady_ms_ += 10'000;
  EXPECT_EQ(h.TakeParked(std::chrono::seconds(10)), std::vector<std::string>{Int(600)});
}

// A plain DBSIZE that would wait for an exact count, with the scan pool's queue full, answers the stored
// count rather than an error; DBSIZE FRESH reports the full queue.
TEST_F(KeyspaceCmds, DbSizeWithAFullScanQueueAnswersTheStoredCount) {
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  test::ScanPoolHold hold(h.services.scans());
  while (h.services.scans().Submit({nullptr, [] {}, {}})) {
  }
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), Err(kErrScanQueueFull));
}

// A recount too slow for the rule (here: the rule off) leaves plain DBSIZE instant and behind.
TEST_F(KeyspaceCmds, DbSizeAfterASlowRecountAnswersAtOnce) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));
}

// dbsize-max-age-ms 0 waits for an exact count after any write, whatever a recount costs.
TEST_F(KeyspaceCmds, DbSizeMaxAgeZeroIsAlwaysExact) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());
  ASSERT_TRUE(h.services.config_.Set("dbsize-max-age-ms", "0", true).ok());
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  for (int i = 1; i <= 3; ++i) {
    EXPECT_EQ(h.Run({"SET", "k" + std::to_string(i), "1"}), kOk);
    EXPECT_EQ(h.Run({"DBSIZE"}), Int(i));
  }
}

// INFO keyspace prints the same cached counts, and refreshes them as DBSIZE does (final review I2); another
// section leaves them alone.
TEST_F(KeyspaceCmds, InfoKeyspaceRefreshesWhenOldAndWritten) {
  KeyCountCache& counts = h.services.key_counts();
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  const int64_t max_age = h.services.config().Snapshot().dbsize_max_age_ms;
  const uint64_t started = counts.started();
  auto wait_count = [&](uint64_t n) {
    const auto deadline = std::chrono::steady_clock::now() + CommandHarness::kParkedWait;
    while (counts.Get(0) != n && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return counts.Get(0) == n;
  };
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  h.clock().Advance(max_age + 1);
  h.Run({"INFO", "stats"});
  EXPECT_EQ(counts.started(), started);  // not a keyspace request
  h.Run({"INFO", "keyspace"});
  EXPECT_EQ(counts.started(), started + 1);
  EXPECT_TRUE(wait_count(1));
  EXPECT_EQ(h.Run({"SET", "y", "1"}), kOk);
  h.clock().Advance(max_age + 1);
  h.Run({"INFO"});  // every section, keyspace included
  EXPECT_TRUE(wait_count(2));
}

// Redis 7.2's DBSIZE takes no argument: anything but SCAN / FRESH gets its arity error, word for word.
TEST_F(KeyspaceCmds, DbSizeBadArgArityError) {
  const std::string arity = Err("ERR wrong number of arguments for 'dbsize' command");
  EXPECT_EQ(h.Run({"DBSIZE", "NOW"}), arity);
  EXPECT_EQ(h.Run({"DBSIZE", "SCAN", "FRESH"}), arity);
  EXPECT_EQ(h.Run({"DBSIZE", ""}), arity);
  EXPECT_EQ(h.Run({"dbsize", "fresh"}), Int(0));
}

TEST_F(KeyspaceCmds, DbSizeInsideMultiExact) {
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*2\r\n" + Int(1) + Int(1));  // counted inline, as before
}

// A transaction's DBSIZE counts what the transaction wrote, also after a recount published counts (final
// review C1: the stored count missed the batch's uncommitted writes).
TEST_F(KeyspaceCmds, DbSizeInExecSeesItsOwnWrites) {
  for (const char* k : {"a", "b", "c"}) ASSERT_EQ(h.Run({"SET", k, "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(3));  // a recount publishes: seq == its seq from here
  ASSERT_TRUE(h.services.key_counts().HasCounts());
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  for (const auto& cmd : std::vector<std::vector<std::string>>{{"FLUSHALL"}, {"SET", "a", "1"}, {"DBSIZE"}}) {
    EXPECT_EQ(h.Run(cmd), "+QUEUED\r\n");
  }
  EXPECT_EQ(h.Run({"EXEC"}), "*3\r\n" + std::string(kOk) + std::string(kOk) + Int(1));
}

// C1: right after a recount (no write since), a transaction that writes then counts sees its own writes.
TEST_F(KeyspaceCmds, DbSizeInExecAfterARecountCountsItsWrites) {
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  for (const auto& cmd :
       std::vector<std::vector<std::string>>{{"SET", "a", "1"}, {"SET", "b", "1"}, {"DBSIZE"}}) {
    EXPECT_EQ(h.Run(cmd), "+QUEUED\r\n");
  }
  EXPECT_EQ(h.Run({"EXEC"}), "*3\r\n" + std::string(kOk) + std::string(kOk) + Int(3));
}

TEST_F(KeyspaceCmds, DbSizeInScriptAfterARecountCountsItsWrites) {
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  EXPECT_EQ(
      h.Run({"EVAL", "redis.call('SET', 'a', '1'); redis.call('SET', 'b', '1'); return redis.call('DBSIZE')",
             "0"}),
      Int(3));
}

// A cancelled inline DBSIZE (a full-sync load set the batch's flag) answers the pool path's error as its
// reply, and the rest of the transaction runs.
TEST_F(KeyspaceCmds, CancelledDbSizeInExecRunsTheRest) {
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  const InlineScanScope outer(h.services);
  h.services.scans().CancelInline();
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"SET", "a", "1"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"DBSIZE"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"SET", "k", "v"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*3\r\n" + std::string(kOk) + Err(kErrLoading) + std::string(kOk));
  EXPECT_EQ(h.Run({"GET", "k"}), Bulk("v"));
}

// Inside EXEC or Lua, plain DBSIZE follows the same rule as outside: with an exact count not cheap it answers
// the stored count (here: the rule off, a write since the recount).
TEST_F(KeyspaceCmds, DbSizeInExecUsesStoredCountWhenExactIsExpensive) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());
  ASSERT_TRUE(h.services.config_.Set("dbsize-auto-recount-pct", "0", true).ok());  // no background recount
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + Int(0));  // the stored count, not the 1 key
  EXPECT_EQ(h.Run({"EVAL", "return redis.call('DBSIZE')", "0"}), Int(0));
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), Int(1));  // FRESH stays exact
  EXPECT_EQ(h.Run({"EVAL", "return redis.call('DBSIZE')", "0"}), Int(1));
}

TEST_F(KeyspaceCmds, DbSizeInExecBeforeFirstCountIsExact) {
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_FALSE(h.services.key_counts().HasCounts());
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + Int(1));
}

TEST_F(KeyspaceCmds, DbSizeFreshInExecIsExact) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());
  ASSERT_TRUE(h.services.config_.Set("dbsize-auto-recount-pct", "0", true).ok());
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_EQ(h.Run({"SET", "x", "1"}), kOk);
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE", "FRESH"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + Int(1));
}

TEST_F(KeyspaceCmds, FlushAllZeroesDbSizeAtOnce) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());  // the stored count
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  h.session.db = 2;
  EXPECT_EQ(h.Run({"SET", "b", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  EXPECT_EQ(h.Run({"FLUSHALL"}), kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));  // no recount needed
  h.session.db = 0;
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));
}

// The count drops when the flush commits (FlushCountListener), not when a queued FLUSHALL runs: an EXEC whose
// commit fails leaves it as it was (R13 #1).
TEST_F(KeyspaceCmds, FlushInAFailedExecKeepsDbSize) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());  // the stored count
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(2));
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHALL"}), "+QUEUED\r\n");
  h.services.storage_.fail_commit_in = 1;
  EXPECT_EQ(h.Run({"EXEC"}).rfind('-', 0), 0u);
  EXPECT_EQ(h.Run({"GET", "a"}), Bulk("1"));
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(2));
  EXPECT_EQ(h.Run({"MULTI"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHALL"}), "+QUEUED\r\n");
  EXPECT_EQ(h.Run({"EXEC"}), "*1\r\n" + kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));
}

TEST_F(KeyspaceCmds, FlushDbZeroesOnlyThatDbsSize) {
  ASSERT_TRUE(h.services.config_.Set("dbsize-exact-under-ms", "0", true).ok());  // the stored count
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  h.session.db = 2;
  EXPECT_EQ(h.Run({"SET", "b", "1"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(1));
  EXPECT_EQ(h.Run({"FLUSHDB"}), kOk);
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(0));
  h.session.db = 0;
  EXPECT_EQ(h.Dispatch({"DBSIZE"}), Int(1));
}

TEST_F(KeyspaceCmds, FlushDbClearsOnlyTheCurrentDb) {
  EXPECT_EQ(h.Run({"SET", "a", "1", "EX", "100"}), kOk);
  h.SeedHash(0, "h", 1, true);
  h.session.db = 1;
  EXPECT_EQ(h.Run({"SET", "a", "one"}), kOk);
  h.SeedHash(1, "h", 2, true);
  h.session.db = 0;
  EXPECT_EQ(h.Run({"FLUSHDB"}), kOk);
  EXPECT_EQ(h.Run({"DBSIZE"}), Int(0));
  EXPECT_TRUE(h.Cf(ColumnFamily::kExpire).empty());
  EXPECT_EQ(h.Cf(ColumnFamily::kSubkey).size(), 1u);  // db 1's field survives
  h.session.db = 1;
  EXPECT_EQ(h.Run({"GET", "a"}), Bulk("one"));
  EXPECT_EQ(h.Run({"FLUSHDB", "ASYNC"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHDB", "sync"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHDB", "LATER"}), Err(kErrSyntax));
}

TEST_F(KeyspaceCmds, FlushAllClearsEveryDbButNotSys) {
  ASSERT_TRUE(OpenFormat(h.services.storage_, /*cluster_enabled=*/false).ok());
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  h.session.db = 15;
  EXPECT_EQ(h.Run({"SET", "z", "1", "PX", "100"}), kOk);
  h.SeedHash(15, "h", 3, true);
  EXPECT_EQ(h.Run({"FLUSHALL"}), kOk);
  for (auto cf : {ColumnFamily::kMeta, ColumnFamily::kSubkey, ColumnFamily::kZScore, ColumnFamily::kExpire}) {
    EXPECT_TRUE(h.Cf(cf).empty()) << ColumnFamilyName(cf);
  }
  EXPECT_EQ(h.Cf(ColumnFamily::kSys).count(std::string(kFormatVersionKey)), 1u);
  EXPECT_EQ(h.Run({"FLUSHALL", "ASYNC"}), kOk);
  EXPECT_EQ(h.Run({"FLUSHALL", "x"}), Err(kErrSyntax));
}

TEST_F(KeyspaceCmds, RenameMovesValueAndTtl) {
  const int64_t now = h.clock().NowMs();
  EXPECT_EQ(h.Run({"SET", "a", "v", "PX", "500"}), kOk);
  EXPECT_EQ(h.Run({"RENAME", "a", "b"}), kOk);
  EXPECT_EQ(h.Run({"GET", "a"}), kNil);
  EXPECT_EQ(h.Run({"GET", "b"}), Bulk("v"));
  const auto& idx = h.Cf(ColumnFamily::kExpire);
  ASSERT_EQ(idx.size(), 1u);
  EXPECT_EQ(idx.begin()->first, encoding::ExpireKeyFor(0, now + 500, "b"));
}

TEST_F(KeyspaceCmds, RenameOverwritesAndRenameNxDoesNot) {
  EXPECT_EQ(h.Run({"MSET", "a", "1", "b", "2"}), kOk);
  EXPECT_EQ(h.Run({"RENAMENX", "a", "b"}), Int(0));
  EXPECT_EQ(h.Run({"GET", "a"}), Bulk("1"));
  h.SeedHash(0, "h", 3, true);
  EXPECT_EQ(h.Run({"RENAME", "a", "h"}), kOk);  // dst hash is replaced, its field dropped
  EXPECT_EQ(h.Run({"GET", "h"}), Bulk("1"));
  EXPECT_TRUE(h.Cf(ColumnFamily::kSubkey).empty());
  EXPECT_EQ(h.Run({"RENAMENX", "h", "fresh"}), Int(1));
}

TEST_F(KeyspaceCmds, RenameEdgeCases) {
  EXPECT_EQ(h.Run({"RENAME", "nope", "x"}), Err(kErrNoSuchKey));
  EXPECT_EQ(h.Run({"RENAMENX", "nope", "x"}), Err(kErrNoSuchKey));
  EXPECT_EQ(h.Run({"SET", "a", "1"}), kOk);
  EXPECT_EQ(h.Run({"RENAME", "a", "a"}), kOk);
  EXPECT_EQ(h.Run({"RENAMENX", "a", "a"}), Int(0));
  EXPECT_EQ(h.Run({"GET", "a"}), Bulk("1"));
  EXPECT_EQ(h.Run({"SET", "e", "v", "PX", "10"}), kOk);
  h.clock().Advance(10);
  EXPECT_EQ(h.Run({"RENAME", "e", "x"}), Err(kErrNoSuchKey));  // Review Focus #1
}

TEST_F(KeyspaceCmds, RenameBinaryAndHashtagKeys) {  // Review Focus #4
  const std::string src("s\0\xff", 3), dst("d\r\n", 3);
  EXPECT_EQ(h.Run({"SET", src, "v"}), kOk);
  EXPECT_EQ(h.Run({"RENAME", src, dst}), kOk);
  EXPECT_EQ(h.Run({"GET", dst}), Bulk("v"));
  EXPECT_EQ(h.Run({"SET", "{t}x", "1"}), kOk);
  EXPECT_EQ(h.Run({"RENAME", "{t}x", "{t}y"}), kOk);
  EXPECT_EQ(h.Run({"GET", "{t}y"}), Bulk("1"));
}

TEST_F(KeyspaceCmds, RenameCollectionWithinSlotKeepsData) {
  h.SeedHash(0, "{u}a", 21, true);
  EXPECT_EQ(h.Run({"RENAME", "{u}a", "{u}b"}), kOk);
  EXPECT_EQ(h.Run({"TYPE", "{u}b"}), "+hash\r\n");
  EXPECT_EQ(h.Cf(ColumnFamily::kSubkey).size(), 1u);  // same oid, data untouched
}

TEST_F(KeyspaceCmds, RenameCollectionAcrossSlotsMovesItsData) {
  ASSERT_NE(KeySlot("h1"), KeySlot("h2"));
  h.SeedHash(0, "h1", 22, true);
  EXPECT_EQ(h.Run({"RENAME", "h1", "h2"}), kOk);
  EXPECT_EQ(h.Run({"TYPE", "h1"}), "+none\r\n");
  EXPECT_EQ(h.Run({"HGET", "h2", "field"}), Bulk("value"));
  EXPECT_EQ(h.Cf(ColumnFamily::kSubkey).size(), 1u);  // moved, not copied
  h.SeedHash(0, "h3", 23, true);
  EXPECT_EQ(h.Run({"SET", "s", "v"}), kOk);
  ASSERT_NE(KeySlot("h3"), KeySlot("s"));
  EXPECT_EQ(h.Run({"RENAME", "h3", "s"}), kOk);  // dst replaced
  EXPECT_EQ(h.Run({"HGET", "s", "field"}), Bulk("value"));
}

}  // namespace
}  // namespace larderkv
