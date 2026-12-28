#include "server/key_count_cache.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <exception>
#include <limits>
#include <string>
#include <utility>

#include "exec/engine.h"
#include "exec/scan_barrier.h"
#include "server/scan_executor.h"
#include "types/errors.h"
#include "types/keyspace.h"

namespace larderkv {

KeyCountCache::KeyCountCache(Engine& engine, ScanExecutor& scans, const Clock& clock, Options options)
    : engine_(engine),
      scans_(scans),
      clock_(clock),
      options_(std::move(options)),
      max_age_ms_(options_.max_age_ms),
      exact_under_ms_(options_.exact_under_ms),
      auto_recount_pct_(options_.auto_recount_pct) {}

std::optional<uint64_t> KeyCountCache::Get(uint8_t db) const {
  const std::lock_guard lock(mu_);
  if (!has_counts_ || db >= counts_.size()) return std::nullopt;
  return counts_[db];
}

bool KeyCountCache::HasCounts() const {
  const std::lock_guard lock(mu_);
  return has_counts_;
}

bool KeyCountCache::running() const {
  const std::lock_guard lock(mu_);
  return running_;
}

uint64_t KeyCountCache::started() const {
  const std::lock_guard lock(mu_);
  return last_id_;
}

int64_t KeyCountCache::SteadyMs() const {
  if (options_.steady_ms) return options_.steady_ms();
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

KeyCountCache::Run KeyCountCache::ClaimLocked() {
  running_ = true;
  rerun_ = false;
  Run run;
  run.id = ++last_id_;
  run.epoch = epoch_;
  run.gens = gens_;
  run.replica = options_.is_replica();
  run.started_ms = clock_.NowMs();
  run.started_steady_ms = SteadyMs();
  run.seq = options_.seq();
  running_seq_ = run.seq;
  return run;
}

void KeyCountCache::StartRecount() {
  Run run;
  {
    const std::lock_guard lock(mu_);
    if (running_) return;
    run = ClaimLocked();
  }
  Submit(run);
}

void KeyCountCache::MaybeRefresh() {
  Run run;
  {
    const std::lock_guard lock(mu_);
    if (running_ || !has_counts_) return;
    const bool old = clock_.NowMs() - published_started_ms_ > max_age_ms_.load(std::memory_order_relaxed);
    if (!stale_ && !(old && options_.seq() != published_seq_)) return;
    run = ClaimLocked();
  }
  Submit(run);
}

void KeyCountCache::AutoRefresh() {
  const int64_t pct = auto_recount_pct_.load(std::memory_order_relaxed);
  if (pct <= 0) return;
  Run run;
  {
    const std::lock_guard lock(mu_);
    if (running_ || !has_counts_) return;
    if (!stale_ && options_.seq() == published_seq_) return;
    const int64_t gap = last_took_ms_ * (100 - pct) / pct;
    if (SteadyMs() - last_finished_steady_ms_ < gap) return;
    run = ClaimLocked();
  }
  Submit(run);
}

bool KeyCountCache::LastRecountCheapLocked() const {
  if (!has_counts_) return false;
  if (max_age_ms_.load(std::memory_order_relaxed) == 0) return true;
  const int64_t under = exact_under_ms_.load(std::memory_order_relaxed);
  return under > 0 && published_took_ms_ <= under;
}

bool KeyCountCache::ExactIsCheap() const {
  const std::lock_guard lock(mu_);
  if (options_.seq() == published_seq_) return false;  // exact already
  return LastRecountCheapLocked();
}

bool KeyCountCache::LastRecountCheap() const {
  const std::lock_guard lock(mu_);
  return LastRecountCheapLocked();
}

void KeyCountCache::WhenExact(bool bounded, FreshFn cb) {
  FreshFn now_cb;
  Counts now{};
  Run run;
  {
    const std::lock_guard lock(mu_);
    const uint64_t seq = options_.seq();
    if (has_counts_ && seq == published_seq_) {
      now_cb = std::move(cb);
      now = counts_;
    } else {
      Waiter w;
      w.min_id = running_ && running_seq_ == seq ? last_id_ : last_id_ + 1;  // a run that saw every write
      w.cb = std::move(cb);
      if (bounded && has_counts_) w.deadline = SteadyMs() + exact_under_ms_.load(std::memory_order_relaxed);
      waiters_.push_back(std::move(w));
      if (running_) return;  // the next run starts when this one ends (Finish), if it is owed
      run = ClaimLocked();
    }
  }
  if (now_cb) return now_cb(Status::Ok(), now);
  Submit(run);
}

void KeyCountCache::ServeOverdue() {
  std::vector<FreshFn> overdue;
  Counts now{};
  {
    const std::lock_guard lock(mu_);
    if (!has_counts_) return;
    const int64_t t = SteadyMs();
    for (auto it = waiters_.begin(); it != waiters_.end();) {
      if (t < it->deadline.value_or(std::numeric_limits<int64_t>::max())) {  // none: unbounded
        ++it;
        continue;
      }
      overdue.push_back(std::move(it->cb));
      it = waiters_.erase(it);
    }
    now = counts_;
  }
  for (FreshFn& cb : overdue) {
    try {
      cb(Status::Ok(), now);
    } catch (const std::exception& e) {
      spdlog::error("serving a key count waiter failed: {}", e.what());
    } catch (...) {
      spdlog::error("serving a key count waiter failed with an unknown exception");
    }
  }
}

void KeyCountCache::WhenFresh(bool require_new, FreshFn cb) {
  FreshFn now_cb;
  Counts now{};
  Run run;
  {
    const std::lock_guard lock(mu_);
    if (!require_new && has_counts_) {
      now_cb = std::move(cb);
      now = counts_;
    } else {
      waiters_.push_back({require_new ? last_id_ + 1 : 0, std::move(cb), std::nullopt});
      if (running_) return;  // the next run starts when this one ends (Finish)
      run = ClaimLocked();
    }
  }
  if (now_cb) return now_cb(Status::Ok(), now);
  Submit(run);
}

void KeyCountCache::OnFlushed(const std::vector<uint8_t>& dbs) {
  const std::lock_guard lock(mu_);
  for (uint8_t db : dbs) {
    if (db >= counts_.size()) continue;
    counts_[db] = 0;
    ++gens_[db];
  }
}

void KeyCountCache::OnDatasetReplaced() {
  const std::lock_guard lock(mu_);
  has_counts_ = false;
  counts_ = {};
  stale_ = false;
  ++epoch_;
}

void KeyCountCache::OnRoleChanged() {
  {
    const std::lock_guard lock(mu_);
    if (running_) {
      rerun_ = true;
      return;
    }
  }
  StartRecount();
}

// The run is claimed (running_ set): every path out ends it with Finish, a throw building the job too.
void KeyCountCache::Submit(const Run& run) {
  Status refused;
  try {
    if (options_.before_submit) options_.before_submit();
    auto cancel = std::make_shared<std::atomic<bool>>(false);  // set by a load's barrier and Stop (R1)
    ScanExecutor::Job job;
    job.cancel = cancel;
    job.run = [this, run, cancel] {
      Status st;
      Counts counts{};
      try {
        st = Count(run, *cancel, &counts);
      } catch (const std::exception& e) {
        st = Status::Internal(std::string("key recount: ") + e.what());
      } catch (...) {
        st = Status::Internal("key recount: unknown exception");
      }
      Finish(run, std::move(st), counts);
    };
    job.on_dropped = [this, run] { Finish(run, ScanCancelledStatus(), {}); };
    if (scans_.Submit(std::move(job))) return;
    refused = Status::UserError(std::string(scans_.stopped() ? kErrShuttingDown : kErrScanQueueFull));
  } catch (const std::exception& e) {
    refused = Status::Internal(std::string("submitting a key recount: ") + e.what());
  } catch (...) {
    refused = Status::Internal("submitting a key recount: unknown exception");
  }
  Finish(run, std::move(refused), {});
}

// R12: on a pool thread; each chunk over a fresh view opened with the job's cancel flag, and nothing else
// that takes the gate.
Status KeyCountCache::Count(const Run& run, const std::atomic<bool>& cancel, Counts* counts) {
  std::string after;
  for (bool first = true;; first = false) {
    if (!first && options_.after_chunk) options_.after_chunk();
    ServeOverdue();
    Result<ScanView> scan = engine_.OpenScanView(/*allow_while_loading=*/false, &cancel);
    if (!scan.ok()) return scan.status();
    CountChunk chunk;
    const int64_t now_ms = run.replica ? kCountStoredKeys : scan->now_ms;
    if (Status st = CountKeysChunk(*scan->view, after, options_.chunk_entries, now_ms, &cancel, &chunk);
        !st.ok()) {
      return st;
    }
    for (size_t db = 0; db < counts->size(); ++db) (*counts)[db] += chunk.counts[db];
    if (chunk.done) return Status::Ok();
    after = std::move(chunk.last_key);
  }
}

void KeyCountCache::Finish(const Run& run, Status status, const Counts& counts) {
  // A recount cancelled by Stop is shutdown, not a load.
  if (IsScanCancelled(status) && scans_.stopped()) status = Status::UserError(std::string(kErrShuttingDown));
  std::vector<Ready> ready;
  Counts published{};
  bool next = false;
  Run next_run;
  {
    const std::lock_guard lock(mu_);
    running_ = false;
    const int64_t finished_steady_ms = SteadyMs();
    last_finished_steady_ms_ = finished_steady_ms;
    last_took_ms_ = finished_steady_ms - run.started_steady_ms;
    // A load replaced the dataset during the run: discard it, and recount (the load's end hook found this
    // run going and did not start one).
    const bool replaced = run.epoch != epoch_;
    if (status.ok() && replaced) status = ScanCancelledStatus();
    if (status.ok()) {
      bool overlapped = false;
      for (size_t db = 0; db < counts_.size(); ++db) {
        if (gens_[db] != run.gens[db]) {
          overlapped = true;  // flushed meanwhile: it keeps the flush's 0 (OnFlushed)
        } else {
          counts_[db] = counts[db];
        }
      }
      has_counts_ = true;
      stale_ = overlapped;
      published_started_ms_ = run.started_ms;
      published_seq_ = run.seq;
      published_took_ms_ = last_took_ms_;
      published = counts_;
    } else if (!IsScanCancelled(status) && status.code() != StatusCode::kUserError) {
      spdlog::warn("key recount failed: {}", status.ToString());  // a load or a full pool is no failure
    }
    for (auto it = waiters_.begin(); it != waiters_.end();) {
      if (it->min_id > run.id) {
        ++it;
        continue;
      }
      ready.push_back({std::move(it->cb), status});
      it = waiters_.erase(it);
    }
    // Owed: a later run for a waiter that came during this one, a role change during it, or a dataset
    // replaced under it. None once the pool stopped.
    next = !waiters_.empty() || (!scans_.stopped() && (rerun_ || replaced));
    if (next) next_run = ClaimLocked();
  }
  for (Ready& r : ready) {
    try {
      r.cb(r.status, r.status.ok() ? published : Counts{});
    } catch (const std::exception& e) {
      spdlog::error("serving a key count waiter failed: {}", e.what());
    } catch (...) {
      spdlog::error("serving a key count waiter failed with an unknown exception");
    }
  }
  if (next) Submit(next_run);
}

std::vector<uint8_t> FlushedDbs(const std::vector<RangeDelete>& deletes) {
  std::vector<uint8_t> out;
  for (uint8_t db = 0; db < encoding::kNumDatabases; ++db) {
    const std::string lo = encoding::DbPrefix(db);
    const std::string hi = encoding::DbPrefix(static_cast<uint8_t>(db + 1));
    for (const RangeDelete& d : deletes) {
      if (d.cf != ColumnFamily::kMeta) continue;
      const bool whole = d.is_prefix ? lo.starts_with(d.lo) : d.lo <= lo && (d.hi.empty() || hi <= d.hi);
      if (whole) {
        out.push_back(db);
        break;
      }
    }
  }
  return out;
}

void FlushCountListener::OnCommitted(const std::vector<RangeDelete>& deletes) {
  if (next_ != nullptr) next_->OnCommitted(deletes);
  if (counts_ == nullptr) return;
  if (const std::vector<uint8_t> dbs = FlushedDbs(deletes); !dbs.empty()) counts_->OnFlushed(dbs);
}

}  // namespace larderkv
