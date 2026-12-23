#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "common/clock.h"
#include "common/status.h"
#include "encoding/key_codec.h"
#include "exec/commit_listener.h"

namespace larderkv {

class Engine;
class ScanExecutor;

// DBSIZE's per-db key counts (issue #2, spec §7.3): a background recount on the scan pool walks the meta CF
// in chunks, each over a fresh view (the gate is held only to open it), and publishes all 16 counts at once
// with the time and seq at which it started. At most one recount runs. A replica counts stored keys
// (kCountStoredKeys), a primary live keys at each chunk's clock. Thread-safe.
class KeyCountCache {
 public:
  using Counts = std::array<uint64_t, encoding::kNumDatabases>;
  // Called once, from whichever thread ends the wait, never under the cache's lock. Not ok: the recount
  // failed (ScanCancelledStatus() for a load's cancel, kErrScanQueueFull / kErrShuttingDown when the pool
  // refused it, kInternal when submitting it threw); counts are then all 0.
  using FreshFn = std::function<void(Status, const Counts&)>;
  static constexpr size_t kChunkEntries = 65536;

  struct Options {
    std::function<uint64_t()> seq;         // moves on every committed write (the replog's last seq)
    std::function<bool()> is_replica;      // read as a recount starts
    int64_t max_age_ms = 60000;            // dbsize-max-age-ms
    int64_t exact_under_ms = 100;          // dbsize-exact-under-ms
    int64_t auto_recount_pct = 10;         // dbsize-auto-recount-pct (AutoRefresh); 0 = off
    size_t chunk_entries = kChunkEntries;  // tests shrink it
    std::function<void()> after_chunk;     // tests: runs on the pool between two chunks
    std::function<void()> before_submit;   // tests: runs as a claimed run is submitted; may throw
    // Monotonic milliseconds for recount durations and waiters' deadlines; null = std::chrono::steady_clock.
    std::function<int64_t()> steady_ms;
  };

  KeyCountCache(Engine& engine, ScanExecutor& scans, const Clock& clock, Options options);
  KeyCountCache(const KeyCountCache&) = delete;
  KeyCountCache& operator=(const KeyCountCache&) = delete;

  std::optional<uint64_t> Get(uint8_t db) const;  // nullopt until the first recount completed
  bool HasCounts() const;
  bool running() const;      // a recount is claimed or running
  uint64_t started() const;  // recounts started so far
  // Starts a recount unless one is running.
  void StartRecount();
  // StartRecount if the counts are older than max_age_ms and seq moved since that recount started, or a
  // flush overlapped it (stale).
  void MaybeRefresh();
  // The App's periodic tick: StartRecount if auto_recount_pct > 0, there are counts, none is running, seq
  // moved since the published recount started (or a flush overlapped it: stale), and at least
  // took * (100 - pct) / pct ms passed since the last recount finished, by the monotonic clock (took: that
  // recount's claim-to-finish time, whatever its outcome). pct 10 keeps recounting to ~10% of one scan
  // thread.
  void AutoRefresh();
  // Whether a plain DBSIZE should wait for an exact count (WhenExact) rather than answer from the counts:
  // there are counts, seq moved since their recount started, and either max_age_ms is 0 or that recount took
  // at most exact_under_ms (0 turns that rule off) from claim to publish, by the monotonic clock.
  bool ExactIsCheap() const;
  // ExactIsCheap without the seq test: there are counts, and either max_age_ms is 0 or the published recount
  // took at most exact_under_ms. For a DBSIZE that cannot park (EXEC, Lua): its batch's own writes are not
  // committed, so seq cannot tell whether the stored count includes them; a cheap recount means an inline
  // count is cheap too.
  bool LastRecountCheap() const;
  bool AlwaysExact() const { return max_age_ms_.load(std::memory_order_relaxed) == 0; }
  // cb gets counts that include every write committed before this call: at once if seq has not moved since
  // the published recount started, else from a recount claimed at or after this call's seq (the running one
  // if it qualifies). bounded: if there are counts, cb gets them (as a recount or flush left them) once
  // exact_under_ms has passed without such a recount; checked between chunks, so it may run one chunk late.
  // Starts the recount it needs.
  void WhenExact(bool bounded, FreshFn cb);
  // cb gets the counts once there are some (require_new false: at once if there are), or once a recount
  // that started after this call has finished (require_new true). Starts the recount it needs.
  void WhenFresh(bool require_new, FreshFn cb);
  // A FLUSHDB/FLUSHALL committed (FlushCountListener): those dbs count 0, and a running recount's result for
  // them is dropped.
  void OnFlushed(const std::vector<uint8_t>& dbs);
  // A full-sync load started or ended (under the engine gate): the counts are dropped until a later recount.
  void OnDatasetReplaced();
  // The node's role changed: recount, again after the running one if there is one (it counted the old way).
  void OnRoleChanged();
  void SetMaxAgeMs(int64_t ms) { max_age_ms_.store(ms, std::memory_order_relaxed); }
  void SetExactUnderMs(int64_t ms) { exact_under_ms_.store(ms, std::memory_order_relaxed); }
  void SetAutoRecountPct(int64_t pct) { auto_recount_pct_.store(pct, std::memory_order_relaxed); }

 private:
  // What a recount started from.
  struct Run {
    uint64_t id = 0;
    uint64_t epoch = 0;  // dataset generation (OnDatasetReplaced)
    Counts gens{};       // per-db flush generations
    bool replica = false;
    int64_t started_ms = 0;
    int64_t started_steady_ms = 0;
    uint64_t seq = 0;
  };
  struct Waiter {
    uint64_t min_id = 0;  // served by a recount with id >= min_id
    FreshFn cb;
    std::optional<int64_t> deadline;  // steady ms after which it gets the published counts (WhenExact)
  };
  struct Ready {
    FreshFn cb;
    Status status;
  };

  bool LastRecountCheapLocked() const;  // under mu_
  // Under mu_: claims the next recount (running_ = true).
  Run ClaimLocked();
  // Submits `run`'s job; a refusal ends it as a failure.
  void Submit(const Run& run);
  Status Count(const Run& run, const std::atomic<bool>& cancel, Counts* counts);  // adds to counts
  // Serves the waiters whose deadline passed with the published counts (pool thread, between chunks).
  void ServeOverdue();
  int64_t SteadyMs() const;
  // Publishes or fails `run`, serves its waiters, and starts the next recount if one is owed.
  void Finish(const Run& run, Status status, const Counts& counts);

  Engine& engine_;
  ScanExecutor& scans_;
  const Clock& clock_;
  const Options options_;
  std::atomic<int64_t> max_age_ms_;
  std::atomic<int64_t> exact_under_ms_;
  std::atomic<int64_t> auto_recount_pct_;

  mutable std::mutex mu_;
  bool has_counts_ = false;
  Counts counts_{};
  Counts gens_{};
  uint64_t epoch_ = 0;
  bool running_ = false;
  bool rerun_ = false;  // OnRoleChanged during a recount
  bool stale_ = false;  // a flush overlapped the last published recount
  uint64_t last_id_ = 0;
  uint64_t running_seq_ = 0;  // seq at which the running recount was claimed
  int64_t published_started_ms_ = 0;
  uint64_t published_seq_ = 0;
  int64_t published_took_ms_ = 0;  // how long the published recount ran, claim to publish
  // The last recount to finish, whatever its outcome (AutoRefresh's gap): when, and how long it ran.
  int64_t last_finished_steady_ms_ = 0;
  int64_t last_took_ms_ = 0;
  std::vector<Waiter> waiters_;
};

// The dbs whose whole meta range `deletes` remove: what a committed FLUSHDB or FLUSHALL deletes (also a
// replica's applied one, a batch's, and a load's wipe). Sorted, unique.
std::vector<uint8_t> FlushedDbs(const std::vector<RangeDelete>& deletes);

// The Engine's CommitListener: forwards to `next` (the compaction scheduler; may be null) and tells the
// count cache about flushes as they commit (issue #2). Set the cache before the Engine is shared.
class FlushCountListener final : public CommitListener {
 public:
  explicit FlushCountListener(CommitListener* next) : next_(next) {}
  void SetCounts(KeyCountCache* counts) { counts_ = counts; }
  void OnCommitted(const std::vector<RangeDelete>& deletes) override;

 private:
  CommitListener* const next_;
  KeyCountCache* counts_ = nullptr;
};

}  // namespace larderkv
