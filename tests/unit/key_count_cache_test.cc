// KeyCountCache (issue #2, spec §7.3): DBSIZE's per-db counts, recounted in chunks on the scan pool.
#include "server/key_count_cache.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "encoding/key_codec.h"
#include "exec/commit_listener.h"
#include "exec/scan_barrier.h"
#include "server/scan_executor.h"
#include "support/command_harness.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;
using Counts = KeyCountCache::Counts;

// A one-shot latch the tests open from one thread and wait on from another.
class Latch {
 public:
  void Open() {
    std::lock_guard l(mu_);
    open_ = true;
    cv_.notify_all();
  }
  bool WaitFor(std::chrono::milliseconds d) {
    std::unique_lock l(mu_);
    return cv_.wait_for(l, d, [this] { return open_; });
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_ = false;
};

// A CommitListener that counts its calls.
struct RecordingNext final : CommitListener {
  void OnCommitted(const std::vector<RangeDelete>&) override { ++calls; }
  int calls = 0;
};

struct Fresh {
  Status status;
  Counts counts{};
};

// A cache over the harness's engine with its own one-thread pool; keys are written through commands.
struct KeyCountCacheTest : ::testing::Test {
  static constexpr int64_t kMaxAge = 1000;

  KeyCountCache::Options Opts(size_t chunk = KeyCountCache::kChunkEntries) {
    KeyCountCache::Options o;
    o.seq = [this] { return h.services.repl_log_.last(); };
    o.is_replica = [this] { return replica.load(); };
    o.max_age_ms = kMaxAge;
    o.chunk_entries = chunk;
    o.after_chunk = [this] {
      if (after_chunk) after_chunk();
    };
    o.steady_ms = [this] { return steady.load(); };
    return o;
  }
  void Make(size_t chunk = KeyCountCache::kChunkEntries) {
    cache = std::make_unique<KeyCountCache>(h.services.engine(), pool, h.clock(), Opts(chunk));
  }
  void Set(uint8_t db, const std::string& key, const std::string& extra_px = "") {
    h.session.db = db;
    if (extra_px.empty()) {
      ASSERT_EQ(h.Run({"SET", key, "v"}), kOk);
    } else {
      ASSERT_EQ(h.Run({"SET", key, "v", "PX", extra_px}), kOk);
    }
  }
  std::future<Fresh> WhenFresh(bool require_new) {
    auto done = std::make_shared<std::promise<Fresh>>();
    std::future<Fresh> f = done->get_future();
    cache->WhenFresh(require_new,
                     [done](Status st, const Counts& c) { done->set_value({std::move(st), c}); });
    return f;
  }
  static Fresh Wait(std::future<Fresh>& f) {
    EXPECT_EQ(f.wait_for(10s), std::future_status::ready);
    return f.get();
  }
  bool WaitIdle() {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (cache->running()) {
      if (std::chrono::steady_clock::now() > deadline) return false;
      std::this_thread::sleep_for(1ms);
    }
    return true;
  }

  CommandHarness h;
  std::atomic<bool> replica{false};
  std::atomic<int64_t> steady{0};     // the cache's monotonic clock
  std::function<void()> after_chunk;  // set before the recount starts
  std::unique_ptr<KeyCountCache> cache;
  Latch flags_set;  // CancelAllAndWait set every job's cancel flag
  // After cache: stopped (jobs joined) before the cache goes.
  ScanExecutor pool{1, 64, [this] { flags_set.Open(); }};
};

TEST_F(KeyCountCacheTest, GetEmptyUntilFirstRecount) {
  Set(0, "a");
  Make();
  EXPECT_FALSE(cache->HasCounts());
  EXPECT_EQ(cache->Get(0), std::nullopt);
  cache->StartRecount();
  ASSERT_TRUE(WaitIdle());
  EXPECT_TRUE(cache->HasCounts());
  EXPECT_EQ(cache->Get(0), 1u);
}

TEST_F(KeyCountCacheTest, RecountCountsPerDb) {
  Set(0, "a");
  Set(0, "b");
  Set(3, "c");
  Set(15, "d");
  Make(/*chunk=*/1);  // one key per chunk, a fresh view each
  auto f = WhenFresh(false);
  const Fresh r = Wait(f);
  ASSERT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.counts[0], 2u);
  EXPECT_EQ(r.counts[3], 1u);
  EXPECT_EQ(r.counts[15], 1u);
  EXPECT_EQ(r.counts[1], 0u);
  EXPECT_EQ(cache->Get(3), 1u);
  auto again = WhenFresh(false);  // counts exist: at once, without a recount
  EXPECT_EQ(again.wait_for(0ms), std::future_status::ready);
  EXPECT_EQ(cache->started(), 1u);
}

TEST_F(KeyCountCacheTest, MaybeRefreshOnlyWhenOldAndWritten) {
  Set(0, "a");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  Set(0, "b");
  cache->MaybeRefresh();  // written, but young
  EXPECT_EQ(cache->started(), 1u);
  EXPECT_EQ(cache->Get(0), 1u);
  h.clock().Advance(kMaxAge + 1);
  cache->MaybeRefresh();  // old and written
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 2u);
  h.clock().Advance(kMaxAge + 1);
  cache->MaybeRefresh();  // old, but nothing written since that recount started
  EXPECT_EQ(cache->started(), 2u);
}

// A flush between two chunks: the recount's count of the flushed db predates the flush, so it is dropped and
// the db keeps its flushed 0; the others publish. The cache is then stale: MaybeRefresh recounts at once.
TEST_F(KeyCountCacheTest, FlushDuringRecountDiscardsThatDb) {
  Set(0, "a");
  Set(0, "b");
  Set(3, "c");
  Set(3, "d");
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks == 1) cache->OnFlushed({0});  // db 0's keys stay stored: only the count is told
  };
  Make(/*chunk=*/1);
  auto f = WhenFresh(false);
  const Fresh r = Wait(f);
  ASSERT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.counts[0], 0u);
  EXPECT_EQ(r.counts[3], 2u);
  EXPECT_EQ(cache->Get(0), 0u);
  EXPECT_EQ(cache->Get(3), 2u);
  cache->MaybeRefresh();  // young and unwritten, but stale
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 2u);  // the next recount counts what is stored
}

TEST_F(KeyCountCacheTest, FlushWithoutRecountZeroesAtOnce) {
  Set(0, "a");
  Set(2, "b");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  cache->OnFlushed({0, 1});
  EXPECT_EQ(cache->Get(0), 0u);
  EXPECT_EQ(cache->Get(2), 1u);
  EXPECT_EQ(cache->started(), 1u);
}

TEST_F(KeyCountCacheTest, WhenFreshRequireNewWaitsForLaterRecount) {
  Set(5, "a");
  Set(5, "b");
  Latch paused;
  Latch release;
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks != 1) return;
    paused.Open();
    release.WaitFor(10s);
  };
  Make(/*chunk=*/1);
  cache->StartRecount();
  ASSERT_TRUE(paused.WaitFor(10s));  // the first recount is past db 1
  Set(1, "new");
  auto f = WhenFresh(true);
  EXPECT_EQ(f.wait_for(50ms), std::future_status::timeout);
  release.Open();
  const Fresh r = Wait(f);
  ASSERT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.counts[1], 1u);  // from a recount that started after the call
  EXPECT_EQ(r.counts[5], 2u);
}

// WhenExact (plain DBSIZE) helpers: the future of one waiter.
std::future<Fresh> WhenExactFuture(KeyCountCache& cache, bool bounded) {
  auto done = std::make_shared<std::promise<Fresh>>();
  std::future<Fresh> f = done->get_future();
  cache.WhenExact(bounded, [done](Status st, const Counts& c) { done->set_value({std::move(st), c}); });
  return f;
}

// Re-review #2: the last recount was cheap, then the keyspace grew. A bounded waiter gets the stored counts
// once exact_under_ms passed (checked between chunks); an unbounded one and a FRESH one get the new count.
TEST_F(KeyCountCacheTest, WhenExactBoundedGivesTheStoredCountsAfterTheDeadline) {
  Set(0, "a");
  Make(/*chunk=*/1);
  auto first = WhenFresh(false);
  ASSERT_TRUE(Wait(first).status.ok());  // a quick recount: 0 ms
  for (const char* k : {"b", "c", "d", "e"}) Set(0, k);
  after_chunk = [this] { steady += 60; };  // each chunk now takes 60 ms
  std::atomic<int64_t> served_at{-1};
  auto served = std::make_shared<std::promise<Fresh>>();
  auto bounded = served->get_future();
  cache->WhenExact(/*bounded=*/true, [served, &served_at, this](Status st, const Counts& c) {
    served_at = steady.load();
    served->set_value({std::move(st), c});
  });
  auto exact = WhenExactFuture(*cache, /*bounded=*/false);
  auto fresh = WhenFresh(true);
  const Fresh b = Wait(bounded);
  ASSERT_TRUE(b.status.ok()) << b.status.ToString();
  EXPECT_EQ(b.counts[0], 1u);  // the published count, not a partial one
  EXPECT_GE(served_at.load(), 100);
  EXPECT_LE(served_at.load(), 160);  // at the first chunk boundary past 100 ms
  const Fresh e = Wait(exact);
  ASSERT_TRUE(e.status.ok()) << e.status.ToString();
  EXPECT_EQ(e.counts[0], 5u);
  EXPECT_EQ(Wait(fresh).counts[0], 5u);
}

TEST_F(KeyCountCacheTest, WhenExactWithoutWritesIsImmediate) {
  Set(0, "a");
  Make();
  auto first = WhenFresh(false);
  ASSERT_TRUE(Wait(first).status.ok());
  auto f = WhenExactFuture(*cache, /*bounded=*/true);
  ASSERT_EQ(f.wait_for(0ms), std::future_status::ready);
  EXPECT_EQ(f.get().counts[0], 1u);
  EXPECT_EQ(cache->started(), 1u);
}

// Re-review minor #7: before the first count is published, a waiter whose write came after the running
// recount was claimed waits for a later recount, which sees the write.
TEST_F(KeyCountCacheTest, WhenExactBeforeTheFirstCountNeedsARecountThatSawTheWrites) {
  Set(0, "b");
  Set(0, "c");
  Latch paused;
  Latch release;
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks != 1) return;
    paused.Open();
    release.WaitFor(10s);
  };
  Make(/*chunk=*/1);
  cache->StartRecount();
  ASSERT_TRUE(paused.WaitFor(10s));  // the first recount is past "b"
  Set(0, "a");                       // before "b": that recount never sees it
  auto f = WhenExactFuture(*cache, /*bounded=*/true);
  release.Open();
  const Fresh r = Wait(f);
  ASSERT_TRUE(r.status.ok()) << r.status.ToString();
  EXPECT_EQ(r.counts[0], 3u);
  EXPECT_EQ(cache->started(), 2u);
}

TEST_F(KeyCountCacheTest, ReplicaCountsStoredKeys) {
  Set(0, "gone", "10");
  Set(0, "live");
  h.clock().Advance(100);
  Make();
  auto primary = WhenFresh(false);
  EXPECT_EQ(Wait(primary).counts[0], 1u);  // a primary hides the expired key
  replica = true;
  auto stored = WhenFresh(true);
  EXPECT_EQ(Wait(stored).counts[0], 2u);  // a replica counts it until the master's DEL
}

// The App calls OnRoleChanged from the replication manager's role hooks (next to start/stop_reaper).
TEST_F(KeyCountCacheTest, RoleChangeStartsRecount) {
  Set(0, "gone", "10");
  h.clock().Advance(100);
  Make();
  auto f = WhenFresh(false);
  EXPECT_EQ(Wait(f).counts[0], 0u);
  replica = true;
  cache->OnRoleChanged();
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 1u);
}

TEST_F(KeyCountCacheTest, DatasetReplacedDropsCounts) {
  Set(0, "a");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  cache->OnDatasetReplaced();
  EXPECT_FALSE(cache->HasCounts());
  EXPECT_EQ(cache->Get(0), std::nullopt);
  auto again = WhenFresh(false);  // waits for (and starts) a recount
  EXPECT_EQ(Wait(again).counts[0], 1u);
}

// R12: a cancelled recount (a load's barrier) ends its waiters with the cancel status (DBSIZE: -LOADING).
TEST_F(KeyCountCacheTest, CancelledRecountFailsWaiters) {
  Set(0, "a");
  Set(0, "b");
  Latch paused;
  after_chunk = [&] {
    paused.Open();
    flags_set.WaitFor(10s);  // the next chunk's view sees the flag
  };
  Make(/*chunk=*/1);
  auto f = WhenFresh(false);
  ASSERT_TRUE(paused.WaitFor(10s));
  std::thread barrier([&] { pool.CancelAllAndWait(); });
  const Fresh r = Wait(f);
  barrier.join();
  EXPECT_TRUE(IsScanCancelled(r.status)) << r.status.ToString();
  EXPECT_FALSE(cache->HasCounts());
  EXPECT_FALSE(cache->running());
}

// A load that ends while a recount runs: its end hook's StartRecount is a no-op, and the run, from before the
// dataset was replaced, is discarded. The cache owes and starts another (R13 #2).
TEST_F(KeyCountCacheTest, RunAcrossADatasetReplaceIsRerun) {
  Set(0, "a");
  Set(0, "b");
  Latch paused;
  Latch release;
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks != 1) return;
    paused.Open();
    release.WaitFor(10s);
  };
  Make(/*chunk=*/1);
  cache->StartRecount();
  ASSERT_TRUE(paused.WaitFor(10s));
  cache->OnDatasetReplaced();  // the load's start and end
  cache->StartRecount();       // the end hook: one is running
  EXPECT_EQ(cache->started(), 1u);
  release.Open();
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->started(), 2u);
  EXPECT_EQ(cache->Get(0), 2u);
}

// A role change during a recount that then fails (a load's cancel) still gets its recount (R13 #3).
TEST_F(KeyCountCacheTest, RoleChangeDuringAFailedRunIsRerun) {
  Set(0, "gone", "10");
  h.clock().Advance(100);
  Latch paused;
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks != 1) return;
    paused.Open();
    flags_set.WaitFor(10s);  // the next chunk's view sees the flag
  };
  Make(/*chunk=*/1);
  Set(0, "live");
  cache->StartRecount();
  ASSERT_TRUE(paused.WaitFor(10s));
  replica = true;
  cache->OnRoleChanged();
  pool.CancelAllAndWait();
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->started(), 2u);
  EXPECT_EQ(cache->Get(0), 2u);  // the rerun counted as a replica
}

// FlushCountListener: a committed delete of a db's whole meta range is a flush of that db.
TEST_F(KeyCountCacheTest, ListenerReportsCommittedFlushes) {
  Set(0, "a");
  Set(2, "b");
  Set(3, "c");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  RecordingNext next;
  FlushCountListener listener(&next);
  listener.SetCounts(cache.get());
  const std::vector<RangeDelete> db2{{ColumnFamily::kMeta, encoding::DbPrefix(2), "", true}};
  listener.OnCommitted(db2);  // FLUSHDB of db 2
  EXPECT_EQ(next.calls, 1);
  EXPECT_EQ(cache->Get(2), 0u);
  EXPECT_EQ(cache->Get(0), 1u);
  const std::vector<RangeDelete> part{{ColumnFamily::kMeta, encoding::DbPrefix(3) + "x", "", true},
                                      {ColumnFamily::kSubkey, encoding::DbPrefix(3), "", true}};
  listener.OnCommitted(part);  // part of db 3's keys; another CF's whole db: not a flush
  EXPECT_EQ(cache->Get(3), 1u);
  const std::vector<RangeDelete> all{
      {ColumnFamily::kMeta, encoding::DbPrefix(0), encoding::DbPrefix(encoding::kNumDatabases), false}};
  listener.OnCommitted(all);  // FLUSHALL
  for (uint8_t db : {0, 3}) EXPECT_EQ(cache->Get(db), 0u) << int(db);
  EXPECT_EQ(FlushedDbs({{ColumnFamily::kMeta, std::string(1, '\0'), "", false}}).size(),
            encoding::kNumDatabases);  // a load's wipe
}

// The exact-DBSIZE rule: only after a write, and only when the last recount was quick (claim to publish, by
// the cache's clock) or max_age_ms is 0.
TEST_F(KeyCountCacheTest, ExactIsCheapAfterWritesWhenTheLastRecountWasQuick) {
  Set(0, "a");
  Set(0, "b");
  after_chunk = [this] { steady += 150; };  // two chunks: the recount takes 150 ms
  Make(/*chunk=*/1);
  EXPECT_FALSE(cache->ExactIsCheap());  // no counts yet: DBSIZE parks for the first anyway
  auto slow = WhenFresh(false);
  ASSERT_TRUE(Wait(slow).status.ok());
  EXPECT_FALSE(cache->ExactIsCheap());  // nothing written since
  Set(0, "c");
  EXPECT_FALSE(cache->ExactIsCheap());  // 150 ms > 100 ms
  cache->SetMaxAgeMs(0);
  EXPECT_TRUE(cache->ExactIsCheap());  // max age 0: always exact
  cache->SetMaxAgeMs(kMaxAge);
  cache->SetExactUnderMs(150);
  EXPECT_TRUE(cache->ExactIsCheap());
  cache->SetExactUnderMs(0);
  EXPECT_FALSE(cache->ExactIsCheap());  // the duration rule off
  after_chunk = nullptr;
  cache->SetExactUnderMs(100);
  auto quick = WhenFresh(true);
  ASSERT_TRUE(Wait(quick).status.ok());
  EXPECT_FALSE(cache->ExactIsCheap());  // nothing written since
  Set(0, "d");
  EXPECT_TRUE(cache->ExactIsCheap());  // 0 ms
}

// Final review M2: a throw while submitting a claimed run ends that run, so later recounts still start.
TEST_F(KeyCountCacheTest, ThrowingSubmitEndsTheRun) {
  Set(0, "a");
  KeyCountCache::Options o = Opts();
  bool throw_next = true;
  o.before_submit = [&throw_next] {
    if (std::exchange(throw_next, false)) throw std::runtime_error("no memory");
  };
  cache = std::make_unique<KeyCountCache>(h.services.engine(), pool, h.clock(), std::move(o));
  auto f = WhenFresh(false);
  const Fresh r = Wait(f);
  EXPECT_EQ(r.status.code(), StatusCode::kInternal) << r.status.ToString();
  EXPECT_FALSE(cache->running());
  cache->StartRecount();
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 1u);
}

// Auto-recount (the App's 1 s tick): after writes, a recount starts without a DBSIZE.
TEST_F(KeyCountCacheTest, AutoRefreshRecountsAfterWrites) {
  Set(0, "a");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  Set(0, "b");
  cache->AutoRefresh();  // young (max age is no rule here), but written
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 2u);
}

TEST_F(KeyCountCacheTest, AutoRefreshSkipsWithoutWrites) {
  Set(0, "a");
  Make();
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  steady += 100000;
  h.clock().Advance(kMaxAge + 1);
  cache->AutoRefresh();  // nothing written since that recount started
  EXPECT_EQ(cache->started(), 1u);
}

// pct 10: the next auto recount waits 9x the last one's duration after it finished.
TEST_F(KeyCountCacheTest, AutoRefreshHonoursDutyCycle) {
  Set(0, "a");
  Set(0, "b");
  steady = 1000;
  after_chunk = [this] { steady += 100; };  // two chunks: the recount takes 100 ms
  Make(/*chunk=*/1);
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  after_chunk = nullptr;
  const int64_t finished = steady.load();
  ASSERT_EQ(finished, 1100);
  Set(0, "c");
  steady = finished + 899;
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 1u);
  steady = finished + 900;
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 3u);
  Set(0, "d");
  cache->SetAutoRecountPct(100);  // the last one took 0 ms; pct 100 has no gap anyway
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 3u);
}

TEST_F(KeyCountCacheTest, AutoRefreshOffAtZero) {
  Set(0, "a");
  KeyCountCache::Options o = Opts();
  o.auto_recount_pct = 0;
  cache = std::make_unique<KeyCountCache>(h.services.engine(), pool, h.clock(), std::move(o));
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  Set(0, "b");
  steady += 100000;
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 1u);
  cache->SetAutoRecountPct(10);  // CONFIG SET at runtime
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  Set(0, "c");
  cache->SetAutoRecountPct(0);
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
}

// A full-sync load drops the counts; its end hook recounts, not the tick.
TEST_F(KeyCountCacheTest, AutoRefreshSkipsWithoutCounts) {
  Set(0, "a");
  Make();
  cache->AutoRefresh();  // none yet
  EXPECT_EQ(cache->started(), 0u);
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  cache->OnDatasetReplaced();
  Set(0, "b");
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 1u);
}

TEST_F(KeyCountCacheTest, AutoRefreshSkipsWhileRunning) {
  Set(0, "a");
  Set(0, "b");
  Make(/*chunk=*/1);
  auto first = WhenFresh(false);
  ASSERT_TRUE(Wait(first).status.ok());
  Latch paused;
  Latch release;
  after_chunk = [&] {
    paused.Open();
    release.WaitFor(10s);
  };
  Set(0, "c");
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(paused.WaitFor(10s));
  Set(0, "d");
  cache->AutoRefresh();  // one is running: no second, and none owed afterwards
  EXPECT_EQ(cache->started(), 2u);
  release.Open();
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->started(), 2u);
}

// A flush overlapped the published recount (stale): the tick recounts even without a later write.
TEST_F(KeyCountCacheTest, AutoRefreshRecountsWhenStale) {
  Set(0, "a");
  Set(3, "b");
  std::atomic<int> chunks{0};
  after_chunk = [&] {
    if (++chunks == 1) cache->OnFlushed({0});
  };
  Make(/*chunk=*/1);
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  after_chunk = nullptr;
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 1u);
}

// A refused recount (a full queue) still counts as finished: the gap rule then applies to it (took 0 here).
TEST_F(KeyCountCacheTest, AutoRefreshAfterAFailedRunUsesItsDuration) {
  Set(0, "a");
  KeyCountCache::Options o = Opts();
  bool throw_next = false;
  o.before_submit = [&throw_next, this] {
    if (std::exchange(throw_next, false)) {
      steady += 50;  // the failed run "took" 50 ms
      throw std::runtime_error("no memory");
    }
  };
  cache = std::make_unique<KeyCountCache>(h.services.engine(), pool, h.clock(), std::move(o));
  auto f = WhenFresh(false);
  ASSERT_TRUE(Wait(f).status.ok());
  Set(0, "b");
  throw_next = true;
  cache->AutoRefresh();  // claimed, then failed
  EXPECT_EQ(cache->started(), 2u);
  EXPECT_FALSE(cache->running());
  steady += 449;  // gap 9 x 50 = 450 ms after it finished
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 2u);
  steady += 1;
  cache->AutoRefresh();
  EXPECT_EQ(cache->started(), 3u);
  ASSERT_TRUE(WaitIdle());
  EXPECT_EQ(cache->Get(0), 2u);
}

TEST_F(KeyCountCacheTest, StoppedPoolFailsWaiters) {
  Make();
  pool.Stop();
  auto f = WhenFresh(false);
  const Fresh r = Wait(f);
  EXPECT_EQ(r.status.message(), kErrShuttingDown);
  EXPECT_FALSE(cache->running());
}

}  // namespace
}  // namespace larderkv::test
