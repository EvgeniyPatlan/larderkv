// MigrationService's command entries (M7b D10, D12, D13, D20).
#include <algorithm>
#include <chrono>
#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "cluster/cluster_errors.h"
#include "migrate/migration_service.h"
#include "types/errors.h"

namespace larderkv::migrate {
namespace {

using cluster::SlotRange;

Status Err(std::string_view text) { return Status::UserError(std::string(text)); }

// Kvrocks check 3: the min..max span of the migrated ranges (gocase "Repeat migration ... setslot").
bool OverlapsMigratedSpan(const cluster::SlotStates& s, SlotRange r) {
  if (s.migrated.empty()) return false;
  SlotRange span = s.migrated.front().range;
  for (const cluster::MigratedRange& m : s.migrated) {
    span.start = std::min(span.start, m.range.start);
    span.end = std::max(span.end, m.range.end);
  }
  return cluster::Overlaps(span, r);
}

bool JobInStart(const cluster::SlotStates& s) {
  return s.job.has_value() && s.job->state == cluster::MigrateState::kStart;
}

bool OverlapsFence(const cluster::SlotStates& s, SlotRange r) {  // Kvrocks check 9
  for (uint32_t slot = r.start; slot <= r.end; ++slot) {
    if (s.Fenced(static_cast<uint16_t>(slot))) return true;
  }
  return false;
}

// Kvrocks Cluster::MigrateSlotRange checks 1-7 (cluster.cc:309-346), in order.
Status CheckMigrate(const cluster::Topology& t, const cluster::SlotStates& s, SlotRange r,
                    std::string_view dst_id, bool replica, MigrateJob* job) {
  const cluster::ClusterNode* dst = t.initialized() ? t.Find(dst_id) : nullptr;
  if (dst == nullptr) return Err(cluster::kErrNoDestination);
  if (r.start > r.end || r.end >= kSlotCount) return Err(cluster::kErrSlotRangeInvalid);
  if (OverlapsMigratedSpan(s, r)) return Err(cluster::kErrSlotMigrated);
  const cluster::ClusterNode* me = t.Myself();
  for (uint32_t slot = r.start; slot <= r.end; ++slot) {
    if (me == nullptr || t.OwnerOf(static_cast<uint16_t>(slot)) != me) return Err(cluster::kErrNotMySlot);
  }
  if (me->role != cluster::NodeRole::kMaster || replica) return Err(cluster::kErrSlaveCantMigrate);
  if (dst->role != cluster::NodeRole::kMaster) return Err(cluster::kErrMigrateToSlave);
  if (dst == me) return Err(cluster::kErrMigrateToMyself);
  *job = MigrateJob{r, dst->id, dst->host, dst->port};
  return Status::Ok();
}

bool ImportOverlaps(const cluster::SlotStates& s, const std::vector<SlotRange>& ranges) {
  if (!s.import.has_value() || s.import->state != cluster::ImportState::kStart) return false;
  return std::any_of(ranges.begin(), ranges.end(),
                     [&s](SlotRange r) { return cluster::Overlaps(s.import->range, r); });
}

}  // namespace

Status MigrationService::Migrate(const std::vector<SlotRange>& ranges, std::string_view dst_id,
                                 MigrateDone done) {
  if (ranges.size() != 1) return Err(cluster::kErrMultipleRanges);
  std::lock_guard lock(migrate_mu_);
  const auto t = deps_.cluster.Current();
  auto s = deps_.cluster.States();
  MigrateJob job;
  if (Status st = CheckMigrate(*t, *s, ranges[0], dst_id, deps_.is_replica(), &job); !st.ok()) return st;
  if (migrator_->running() && !JobInStart(*s)) {
    migrator_->WaitIdle(std::chrono::seconds(1));  // the last job published its outcome and is finishing
  }
  if (migrator_->running()) return Err(cluster::kErrAlreadyMigrating);
  if (FlushSlotsRunning()) return Err(cluster::kErrFlushSlotsRunning);
  if (OverlapsFence(*s, ranges[0])) return Err(cluster::kErrSlotMigrated);
  if (Status st = Mutate([&job](cluster::SlotStates& next) {
        next.job = cluster::SourceJob{job.range, job.dst_id, job.dst_host, job.dst_port,
                                      cluster::MigrateState::kStart};
      });
      !st.ok()) {
    return st;
  }
  Status started = migrator_->Start(std::move(job), std::move(done));
  if (!started.ok()) {  // stopping: no job will publish an outcome, so the start block must not stay
    (void)Mutate([](cluster::SlotStates& next) {
      if (JobInStart(next)) next.job->state = cluster::MigrateState::kFail;
    });
  }
  return started;
}

void MigrationService::OnFlush() {
  migrator_->Cancel();
  importer_->FailRunning("the keyspace was flushed");
}

bool MigrationService::MigrationRunning() const {
  const auto s = deps_.cluster.States();
  return migrator_->running() || JobInStart(*s);
}

bool MigrationService::ImportRunning() const {
  const std::optional<cluster::ImportJob> import = deps_.cluster.States()->import;
  return import.has_value() && import->state == cluster::ImportState::kStart;
}

// FLUSHSLOTS vs IMPORT, no check-then-act window: both checks and changes run under flush_import_mu_. An
// IMPORT start counts itself in flight (BeginImportStart) before anything else and stops counting only after
// its start state is published (SlotImporter::Start), so a flush taking the mutex later sees either the
// count or the published start; an import start taking it after a flush was admitted sees flush_running_.
// The flush's mark is set before the task is built, and cleared if posting fails or throws.
// Accepted (ruling 8): CLUSTERX SETNODES/SETSLOT wait at most kTransitionWait (2 s) for the migrate worker,
// so behind a long flush they reply before their transition ran, as they do behind a long cleanup.
Status MigrationService::FlushSlotsAsync(const std::vector<SlotRange>& ranges, MigrateDone done) {
  std::lock_guard lock(migrate_mu_);
  if (MigrationRunning()) return Err(cluster::kErrFlushWhileMigrating);
  if (FlushSlotsRunning()) return Err(cluster::kErrFlushSlotsRunning);
  {
    std::lock_guard imports(flush_import_mu_);
    if (import_starts_ > 0 || ImportOverlaps(*deps_.cluster.States(), ranges)) {
      return Err(cluster::kErrFlushWhileImporting);
    }
    flush_running_.store(true, std::memory_order_release);
  }
  bool posted = false;
  try {
    posted = Post([this, ranges, done = std::move(done)] {
      Status st = Status::Ok();
      try {  // the mark is cleared and `done` called however the erase ends
        for (SlotRange r : ranges) {
          st = EraseWaitingOutBusy(r, /*background=*/true);  // a timed-out script: wait, never half-erase
          if (!st.ok()) break;
        }
      } catch (const std::exception& e) {
        st = Status::IOError(e.what());
      }
      if (!st.ok() && stopping()) st = Err(kErrShuttingDown);
      // Before the reply: the next FLUSHSLOTS is accepted.
      flush_running_.store(false, std::memory_order_release);
      if (done) done(st);
    });
  } catch (...) {  // building the task or queueing it threw: the mark must not stick
    flush_running_.store(false, std::memory_order_release);
    throw;
  }
  if (!posted) {  // Shutdown: the worker takes no more tasks
    flush_running_.store(false, std::memory_order_release);
    return Err(kErrShuttingDown);
  }
  return Status::Ok();
}

bool MigrationService::BeginImportStart() {
  std::lock_guard lock(flush_import_mu_);
  if (FlushSlotsRunning()) return false;
  ++import_starts_;
  return true;
}

void MigrationService::EndImportStart() {
  std::lock_guard lock(flush_import_mu_);
  --import_starts_;
}

Status MigrationService::OnReset() {
  return Mutate([](cluster::SlotStates& s) {
    if (s.job.has_value() && s.job->state == cluster::MigrateState::kSuccess) s.job.reset();
    s.migrated.clear();
    s.cleanup.clear();
    s.imported.clear();
    s.fenced.reset();
  });
}

Status MigrationService::ResetCluster(const std::function<Status()>& reset) {
  std::lock_guard lock(migrate_mu_);
  if (MigrationRunning()) return Err(cluster::kErrResetWhileMigrating);
  if (ImportRunning()) return Err(cluster::kErrResetWhileImporting);
  // The release puts the fence back to the states' set (C11), whoever moved it meanwhile.
  const Engine::FenceHold hold(deps_.engine);
  Status st = reset();
  if (st.ok()) st = OnReset();
  return st;
}

}  // namespace larderkv::migrate
