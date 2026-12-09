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
#include <thread>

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
