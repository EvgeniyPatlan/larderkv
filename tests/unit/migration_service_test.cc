#include "migrate/migration_service.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cluster/migration_record.h"
#include "support/cluster_harness.h"
#include "support/key_layout_skip.h"
#include "types/errors.h"

namespace larderkv::test {
namespace {

using namespace std::chrono_literals;
using cluster::MigrateState;

struct ServiceTest : ::testing::Test {
  // Node A owns 0-8191 ("b" 3300, "bar" 5061). The push posts work to the harness's own MigrationService
  // (its promotion restore and transition): let it finish, or it can publish states over the ones a test's
  // service publishes on the same ClusterManager.
  ServiceTest() {
    c.Push(kThreeNodes, 1);
    EXPECT_TRUE(c.migration->AwaitIdle(5s));
  }
  std::unique_ptr<migrate::MigrationService> Make() {
    return std::make_unique<migrate::MigrationService>(MigrationDepsOf(h, *c.manager, {}));
  }
  std::optional<cluster::MigrationRecord> Record() {
    auto r = cluster::LoadMigrationRecord(h.services.storage_);
    EXPECT_TRUE(r.ok());
    return r.ok() ? *r : std::nullopt;
  }
  void Persist(const cluster::MigrationRecord& r) {
    ASSERT_TRUE(h.services.repl_log_.CommitStandalone({cluster::MigrationRecordPut(r)}).ok());
  }
  // A key of slot 12182 (B's) imported here, and a record whose import of it is still in start.
  void HalfImport() {
    ASSERT_TRUE(h.services.engine_
                    .ApplyImport({{encoding::ReplOpType::kPut, ColumnFamily::kMeta,
                                   encoding::MetaKeyFor(0, "foo"), encoding::EncodeMetadata({}, "partial")}})
                    .ok());
    cluster::MigrationRecord r;
    r.import = cluster::ImportJob{{12182, 12182}, cluster::ImportState::kStart};
    Persist(r);
  }
  // Blocks the worker until the returned flag is set (or Shutdown, so a failed ASSERT never hangs the test).
  std::shared_ptr<std::atomic<bool>> BlockWorker(migrate::MigrationService& svc) {
    auto release = std::make_shared<std::atomic<bool>>(false);
    svc.Post([release, &svc] {
      while (!release->load() && !svc.stopping()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    return release;
  }
  static void StartJob(cluster::SlotStates& s) {
    s.job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, MigrateState::kStart};
  }
  CommandHarness h;
  ClusterHarness c{h};
};

TEST_F(ServiceTest, MutateFencesPersistsThePersistedPartAndPublishes) {  // D8
  LARDERKV_SKIP_IF_SLOTLESS();
  auto svc = Make();
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {
                   s.job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, MigrateState::kStart};
                 })
                  .ok());
  EXPECT_EQ(c.manager->States()->job->state, MigrateState::kStart);
  EXPECT_FALSE(Record().has_value()) << "a running job is never persisted";
  const uint64_t before = h.services.repl_log_.last();
  uint64_t fence_seq = 0;
  ASSERT_TRUE(svc->Mutate(
                     [](cluster::SlotStates& s) {
                       s.job->state = MigrateState::kSuccess;
                       s.migrated.push_back({{3300, 3300}, kNodeB, "127.0.0.1", 7001});
                       cluster::SetFenced(s, {3300, 3300}, true);
                     },
                     true, &fence_seq)
                  .ok());
  EXPECT_EQ(fence_seq, before);  // read inside the barrier, before the record write
  EXPECT_TRUE(h.services.engine_.SlotFenced(3300));
  EXPECT_EQ(h.services.repl_log_.last(), before + 1) << "the record is replicated";
  ASSERT_TRUE(Record().has_value());
  EXPECT_EQ(Record()->migrated.size(), 1u);
  EXPECT_EQ(h.Run({"GET", "b"}), Err("MOVED 3300 127.0.0.1:7001"));
}

TEST_F(ServiceTest, APersistFailureLeavesTheStatesAndTheFenceUnchanged) {
  LARDERKV_SKIP_IF_SLOTLESS();
  auto svc = Make();
  h.services.storage_.fail_commit_in = 1;
  const Status st = svc->Mutate([](cluster::SlotStates& s) {
    s.migrated.push_back({{3300, 3300}, kNodeB, "127.0.0.1", 7001});
    cluster::SetFenced(s, {3300, 3300}, true);
  });
  EXPECT_FALSE(st.ok());
  EXPECT_TRUE(c.manager->States()->migrated.empty());
  EXPECT_FALSE(h.services.engine_.SlotFenced(3300));
}

TEST_F(ServiceTest, RestoreFencesMigratedRangesAndResumesTheCleanup) {  // D8 boot
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_EQ(h.Run({"SET", "bar", "stale"}), kOk);   // 5061: cleanup pending
  ASSERT_EQ(h.Run({"SET", "b", "migrated"}), kOk);  // 3300: migrated, not yet pushed away
  cluster::MigrationRecord r;
  r.job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, MigrateState::kSuccess};
  r.migrated = {{{3300, 3300}, kNodeB, "127.0.0.1", 7001}};
  r.cleanup = {{5061, 5061}};
  Persist(r);
  auto svc = Make();
  ASSERT_TRUE(svc->Restore().ok());
  EXPECT_TRUE(h.services.engine_.SlotFenced(3300));
  EXPECT_EQ(h.Run({"GET", "b"}), Err("MOVED 3300 127.0.0.1:7001"));
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "5061"}), Int(0));
  EXPECT_FALSE(h.services.engine_.SlotFenced(5061));
  EXPECT_TRUE(c.manager->States()->cleanup.empty());
  EXPECT_TRUE(Record()->cleanup.empty());
  EXPECT_EQ(Record()->migrated.size(), 1u);  // 3300 stays until a push moves it away (D7)
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "3300"}), Int(1));
}

// Controller ruling S4: a migrated range the persisted topology already moved away (the push landed before
// a restart) is cleaned up after the boot restore, as a push would have done.
TEST_F(ServiceTest, RestoreCleansUpAMigratedRangeThePersistedTopologyMovedAway) {  // D7, D8
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_EQ(h.Run({"SET", "b", "migrated"}), kOk);  // 3300
  cluster::MigrationRecord r;
  r.job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, MigrateState::kSuccess};
  r.migrated = {{{3300, 3300}, kNodeB, "127.0.0.1", 7001}};
  Persist(r);
  c.Push(kNodeA + " 127.0.0.1 7000 master - 0-3299 3301-8191\n" + kNodeB +
             " 127.0.0.1 7001 master - 3300 8192-16383\n",
         2);
  ASSERT_TRUE(c.migration->AwaitIdle(5s));  // the harness's own service: no states, nothing to do
  auto svc = Make();
  ASSERT_TRUE(svc->Restore().ok());
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "3300"}), Int(0));
  EXPECT_FALSE(h.services.engine_.SlotFenced(3300));
  EXPECT_TRUE(c.manager->States()->migrated.empty());
  EXPECT_TRUE(c.manager->States()->cleanup.empty());
  ASSERT_TRUE(Record().has_value());
  EXPECT_TRUE(Record()->migrated.empty());
  EXPECT_EQ(Record()->job->state, MigrateState::kSuccess);  // D15: the block stays
}

TEST_F(ServiceTest, RestoreErasesAHalfImport) {  // D8: importing start -> erase + error
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_EQ(h.services.engine_
                .ApplyImport({{encoding::ReplOpType::kPut, ColumnFamily::kMeta,
                               encoding::MetaKeyFor(0, "foo"), encoding::EncodeMetadata({}, "partial")}})
                .ok(),
            true);  // slot 12182 is B's: half imported here
  cluster::MigrationRecord r;
  r.import = cluster::ImportJob{{12182, 12182}, cluster::ImportState::kStart};
  Persist(r);
  auto svc = Make();
  ASSERT_TRUE(svc->Restore().ok());
  ASSERT_TRUE(svc->AwaitIdle(5s));  // the erase runs on the worker (fix round 1)
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(0));
  EXPECT_EQ(c.manager->States()->import->state, cluster::ImportState::kError);
  EXPECT_EQ(Record()->import->state, cluster::ImportState::kError);
}

TEST_F(ServiceTest, ARecordThatFailsToDecodeStopsTheRestore) {
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_TRUE(h.services.repl_log_
                  .CommitStandalone({{encoding::ReplOpType::kPut, ColumnFamily::kSys,
                                      std::string(cluster::kSysMigration), "garbage"}})
                  .ok());
  EXPECT_EQ(Make()->Restore().code(), StatusCode::kCorruption);
}

TEST_F(ServiceTest, OnPromotedRestoresOnTheWorker) {
  LARDERKV_SKIP_IF_SLOTLESS();
  cluster::MigrationRecord r;
  r.imported = {{12182, 12182}};
  Persist(r);
  auto svc = Make();
  EXPECT_EQ(h.Run({"SET", "foo", "1"}), Err("MOVED 12182 127.0.0.1:7001"));
  svc->OnPromoted();
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"SET", "foo", "1"}), kOk) << "an imported range is served after the promotion";
}

TEST_F(ServiceTest, TheWorkerRunsTasksInOrderAndShutdownDropsLatePosts) {
  LARDERKV_SKIP_IF_SLOTLESS();
  auto svc = Make();
  std::vector<int> ran;
  for (int i = 0; i < 5; ++i) svc->Post([&ran, i] { ran.push_back(i); });
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(ran, (std::vector<int>{0, 1, 2, 3, 4}));
  svc->Shutdown();
  svc->Post([&ran] { ran.push_back(99); });
  EXPECT_TRUE(svc->AwaitIdle(1s));
  EXPECT_EQ(ran.size(), 5u);
  EXPECT_TRUE(svc->stopping());
}

TEST_F(ServiceTest, ARestoreRewritesTheRecordOnlyWhenItChanges) {  // no replog write per boot
  LARDERKV_SKIP_IF_SLOTLESS();
  cluster::MigrationRecord r;
  r.imported = {{12182, 12182}};
  Persist(r);
  const uint64_t before = h.services.repl_log_.last();
  ASSERT_TRUE(Make()->Restore().ok());
  EXPECT_EQ(h.services.repl_log_.last(), before);
  r.import = cluster::ImportJob{{12539, 12539}, cluster::ImportState::kStart};
  Persist(r);
  ASSERT_TRUE(Make()->Restore().ok());
  EXPECT_EQ(Record()->import->state, cluster::ImportState::kError) << "the half import is rewritten";
}

TEST_F(ServiceTest, AFailingEditChangesNothing) {  // the fallible overload Restore uses
  LARDERKV_SKIP_IF_SLOTLESS();
  auto svc = Make();
  const Status st = svc->Mutate([](cluster::SlotStates& s) -> Status {
    s.migrated.push_back({{3300, 3300}, kNodeB, "127.0.0.1", 7001});
    cluster::SetFenced(s, {3300, 3300}, true);
    return Status::Corruption("refused");
  });
  EXPECT_EQ(st.code(), StatusCode::kCorruption);
  EXPECT_TRUE(c.manager->States()->migrated.empty());
  EXPECT_FALSE(h.services.engine_.SlotFenced(3300));
  EXPECT_FALSE(Record().has_value());
}

// Controller ruling S3: Restore loads the record inside one Mutate, so a MIGRATE or an IMPORT that lands
// between OnPromoted's post and the restore is neither overwritten nor taken for a half import.
TEST_F(ServiceTest, AMutateBetweenThePromotionAndTheRestoreIsKept) {
  LARDERKV_SKIP_IF_SLOTLESS();
  cluster::MigrationRecord r;
  r.imported = {{12182, 12182}};
  Persist(r);
  auto svc = Make();
  std::atomic<bool> release{false};
  svc->Post([&release] {
    while (!release.load()) std::this_thread::sleep_for(1ms);
  });
  svc->OnPromoted();  // queued behind the blocker
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {
                   s.job = cluster::SourceJob{{3300, 3300}, kNodeB, "127.0.0.1", 7001, MigrateState::kStart};
                   cluster::SetFenced(s, {3300, 3300}, true);
                   s.import = cluster::ImportJob{{12539, 12539}, cluster::ImportState::kStart};
                 })
                  .ok());
  release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  const std::shared_ptr<const cluster::SlotStates> s = c.manager->States();
  ASSERT_TRUE(s->job.has_value());
  EXPECT_EQ(s->job->state, MigrateState::kStart) << "the running job survives the restore";
  EXPECT_TRUE(h.services.engine_.SlotFenced(3300));
  ASSERT_TRUE(s->import.has_value());
  EXPECT_EQ(s->import->state, cluster::ImportState::kStart) << "a live import is not a half import";
  EXPECT_EQ(s->imported, (std::vector<cluster::SlotRange>{{12182, 12182}}));
  EXPECT_EQ(Record()->import->state, cluster::ImportState::kStart);
}

// Captures what is logged while alive.
class LogCapture {
 public:
  LogCapture()
      : sink_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(64)), saved_(spdlog::default_logger()) {
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("capture", sink_));
  }
  ~LogCapture() { spdlog::set_default_logger(saved_); }
  LogCapture(const LogCapture&) = delete;
  LogCapture& operator=(const LogCapture&) = delete;
  bool Contains(std::string_view text) const {
    for (const std::string& line : sink_->last_formatted()) {
      if (line.find(text) != std::string::npos) return true;
    }
    return false;
  }

 private:
  std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink_;
  std::shared_ptr<spdlog::logger> saved_;
};

TEST_F(ServiceTest, ACleanupWaitsOutABusyScriptWithoutFailing) {  // controller ruling: BUSY is retried
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_EQ(h.Run({"SET", "bar", "stale"}), kOk);  // 5061
  auto svc = Make();
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {
                   s.cleanup.push_back({5061, 5061});
                   cluster::SetFenced(s, {5061, 5061}, true);
                 })
                  .ok());
  Engine& engine = h.services.engine_;
  engine.SetBusyGuard([] { return true; }, std::string(kErrBusyScript));
  std::atomic<int> held{0};
  std::atomic<bool> release{false};
  std::thread script([&] {  // a timed-out script holds the gate
    auto batch = engine.BeginBatch();
    held = batch.ok() ? 1 : 2;
    while (!release.load()) std::this_thread::sleep_for(1ms);
  });
  while (held.load() == 0) std::this_thread::yield();
  LogCapture log;
  svc->Post([&svc] { svc->RunCleanup({5061, 5061}); });
  std::this_thread::sleep_for(50ms);  // the eraser meets BUSY
  release = true;
  script.join();
  ASSERT_EQ(held.load(), 1);
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_FALSE(log.Contains("cleanup of slot")) << "BUSY is waited out, not a failure";
  EXPECT_TRUE(c.manager->States()->cleanup.empty());
  EXPECT_FALSE(engine.SlotFenced(5061));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "5061"}), Int(0));
}

// Task 7 fix round 1 (ruling 9): a timed-out script holding the gate mid-flush is waited out; FLUSHSLOTS
// ends +OK with the whole range erased, not "storage busy" after a partial erase.
TEST_F(ServiceTest, AFlushWaitsOutABusyScript) {
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_EQ(h.Run({"SET", "bar", "1"}), kOk);  // 5061
  auto svc = Make();
  Engine& engine = h.services.engine_;
  engine.SetBusyGuard([] { return true; }, std::string(kErrBusyScript));
  std::atomic<int> held{0};
  std::atomic<bool> release{false};
  std::thread script([&] {  // a timed-out script holds the gate
    auto batch = engine.BeginBatch();
    held = batch.ok() ? 1 : 2;
    while (!release.load()) std::this_thread::sleep_for(1ms);
  });
  while (held.load() == 0) std::this_thread::yield();
  std::promise<Status> outcome;
  ASSERT_TRUE(
      svc->FlushSlotsAsync({{5061, 5061}}, [&outcome](const Status& st) { outcome.set_value(st); }).ok());
  std::this_thread::sleep_for(50ms);  // the eraser meets BUSY
  release = true;
  script.join();
  ASSERT_EQ(held.load(), 1);
  EXPECT_TRUE(outcome.get_future().get().ok());
  EXPECT_FALSE(svc->FlushSlotsRunning());
  EXPECT_EQ(h.Run({"GET", "bar"}), kNil);
}

// Fix round 1 (a): the first Mutate after a promotion only rebuilds the states; the half import's erase runs
// on the worker, so a command thread is never held for it.
TEST_F(ServiceTest, AMutateAfterAPromotionLeavesTheHalfImportEraseToTheWorker) {
  LARDERKV_SKIP_IF_SLOTLESS();
  HalfImport();
  auto svc = Make();
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  ASSERT_TRUE(svc->Mutate(StartJob).ok());
  EXPECT_EQ(c.manager->States()->import->state, cluster::ImportState::kError);
  EXPECT_EQ(Record()->import->state, cluster::ImportState::kError);
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(1)) << "not erased on the caller's thread";
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(0));
  EXPECT_EQ(c.manager->States()->job->state, MigrateState::kStart);
}

// Fix round 1 (b): a node demoted again before its restore ran skips it; later Mutates keep working.
TEST_F(ServiceTest, APromotionUndoneBeforeTheRestoreLeavesLaterMutatesWorking) {
  LARDERKV_SKIP_IF_SLOTLESS();
  HalfImport();
  auto svc = Make();
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  h.services.replication_.set_role(ReplRole::kReplica);
  h.services.repl_log_.FenceLocalWrites(true);  // what a real demotion does
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  ASSERT_TRUE(svc->Mutate(StartJob).ok());
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) { s.job->state = MigrateState::kFail; }).ok());
  EXPECT_FALSE(c.manager->States()->import.has_value()) << "a replica restores nothing";
  EXPECT_EQ(Record()->import->state, cluster::ImportState::kStart) << "and writes nothing";
  h.services.repl_log_.FenceLocalWrites(false);
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(1));
}

// Fix round 1 (c) as refined in round 2: a damaged record at promotion is logged, leaves empty states and
// never fails an edit, not even one that reaches the restore before the worker does.
TEST_F(ServiceTest, ADamagedRecordAtPromotionKeepsEmptyStatesAndLaterMutatesProceed) {
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_TRUE(h.services.repl_log_
                  .CommitStandalone({{encoding::ReplOpType::kPut, ColumnFamily::kSys,
                                      std::string(cluster::kSysMigration), "garbage"}})
                  .ok());
  auto svc = Make();
  LogCapture log;
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  ASSERT_TRUE(svc->Mutate(StartJob).ok()) << "a command's edit is not answered with the restore's error";
  EXPECT_TRUE(log.Contains("cannot restore the slot migration states"));
  EXPECT_TRUE(c.manager->States()->migrated.empty());
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) { s.job->state = MigrateState::kFail; }).ok());
  EXPECT_EQ(Record()->job->state, MigrateState::kFail) << "the next edit replaces the damaged record";
}

// Fix round 2: a transient load error fails that edit and keeps the restore pending, so the valid record is
// neither lost nor overwritten; the next Mutate restores it.
TEST_F(ServiceTest, ATransientLoadErrorAtPromotionFailsTheEditAndTheRestoreIsRetried) {
  LARDERKV_SKIP_IF_SLOTLESS();
  cluster::MigrationRecord r;
  r.migrated = {{{3300, 3300}, kNodeB, "127.0.0.1", 7001}};
  Persist(r);
  auto svc = Make();
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  h.services.storage_.fail_begin_read_in = 1;  // the record load
  EXPECT_EQ(svc->Mutate(StartJob).code(), StatusCode::kIOError);
  EXPECT_FALSE(c.manager->States()->job.has_value());
  EXPECT_EQ(Record()->migrated.size(), 1u) << "the record is untouched";
  ASSERT_TRUE(svc->Mutate(StartJob).ok());
  const std::shared_ptr<const cluster::SlotStates> s = c.manager->States();
  EXPECT_EQ(s->migrated, r.migrated) << "restored once the error cleared";
  EXPECT_TRUE(h.services.engine_.SlotFenced(3300));
  EXPECT_EQ(s->job->state, MigrateState::kStart);
  EXPECT_EQ(Record()->migrated, r.migrated);
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
}

// Final review M5: a transient load error in the restore a promotion posts is retried on the worker, so the
// migrated range is fenced and MOVEd again without waiting for an unrelated Mutate.
TEST_F(ServiceTest, ATransientLoadErrorInThePostedRestoreIsRetriedOnTheWorker) {
  LARDERKV_SKIP_IF_SLOTLESS();
  cluster::MigrationRecord r;
  r.migrated = {{{3300, 3300}, kNodeB, "127.0.0.1", 7001}};
  Persist(r);
  migrate::MigrationDeps deps = MigrationDepsOf(h, *c.manager, {});
  deps.failure_retry = 10ms;
  auto svc = std::make_unique<migrate::MigrationService>(std::move(deps));
  h.services.storage_.fail_begin_read_in = 1;  // the posted restore's record load
  svc->OnPromoted();
  // Wait for the publish, Commit's last step: the fence is assigned before the record save and the publish,
  // so a test that waits for the fence alone can read the states before the retried restore published them.
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (c.manager->States()->migrated != r.migrated && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_EQ(h.services.storage_.fail_begin_read_in.load(), -1) << "the injected failure was hit";
  EXPECT_TRUE(h.services.engine_.SlotFenced(3300));
  EXPECT_EQ(c.manager->States()->migrated, r.migrated);
  EXPECT_EQ(h.Run({"SET", "b", "x"}), Err("MOVED 3300 127.0.0.1:7001"));
}

// Final review M2: CLUSTER RESET's fence hold is a scope guard, so a reset that throws (std::bad_alloc, which
// Connection::Execute catches) never leaves every slot fenced.
TEST_F(ServiceTest, AResetThatThrowsReleasesTheFenceHold) {
  LARDERKV_SKIP_IF_SLOTLESS();
  auto svc = Make();
  EXPECT_THROW((void)svc->ResetCluster([]() -> Status { throw std::runtime_error("injected"); }),
               std::runtime_error);
  EXPECT_FALSE(h.services.engine_.SlotFenced(3300));
  EXPECT_EQ(h.Run({"SET", "b", "1"}), kOk);
}

// Fix round 2: an overlapping import that reached success before the posted erase ran supersedes it.
TEST_F(ServiceTest, AHalfImportEraseNeverDeletesALaterImportsData) {
  LARDERKV_SKIP_IF_SLOTLESS();
  HalfImport();
  auto svc = Make();
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {  // the new IMPORT start (it erased its range itself)
                   s.import = cluster::ImportJob{{12182, 12182}, cluster::ImportState::kStart};
                 })
                  .ok());
  ASSERT_TRUE(h.services.engine_
                  .ApplyImport({{encoding::ReplOpType::kPut, ColumnFamily::kMeta,
                                 encoding::MetaKeyFor(0, "foo"), encoding::EncodeMetadata({}, "imported")}})
                  .ok());
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {  // IMPORT success
                   s.import->state = cluster::ImportState::kSuccess;
                   s.imported.push_back({12182, 12182});
                 })
                  .ok());
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(1)) << "the imported data survives";
}

// Controller ruling (Task 9): a range imported after the restore stays superseding once a later, disjoint
// import replaces the importing block.
TEST_F(ServiceTest, AHalfImportEraseNeverDeletesARangeImportedSinceTheRestore) {
  LARDERKV_SKIP_IF_SLOTLESS();
  HalfImport();
  auto svc = Make();
  auto release = BlockWorker(*svc);
  svc->OnPromoted();
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {  // IMPORT start of 12182 (it erased its range itself)
                   s.import = cluster::ImportJob{{12182, 12182}, cluster::ImportState::kStart};
                 })
                  .ok());
  ASSERT_TRUE(h.services.engine_
                  .ApplyImport({{encoding::ReplOpType::kPut, ColumnFamily::kMeta,
                                 encoding::MetaKeyFor(0, "foo"), encoding::EncodeMetadata({}, "imported")}})
                  .ok());
  ASSERT_TRUE(svc->Mutate([](cluster::SlotStates& s) {  // IMPORT success, then a disjoint IMPORT start
                   s.import->state = cluster::ImportState::kSuccess;
                   s.imported.push_back({12182, 12182});
                   s.import = cluster::ImportJob{{12539, 12539}, cluster::ImportState::kStart};
                 })
                  .ok());
  *release = true;
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(1)) << "the imported data survives";
}

// The other side: a range the record already listed as imported does not stop the erase of the half import.
TEST_F(ServiceTest, AnImportedRangeFromTheRecordDoesNotSupersedeTheHalfImportErase) {
  LARDERKV_SKIP_IF_SLOTLESS();
  HalfImport();
  cluster::MigrationRecord r = *Record();
  r.imported = {{12182, 12182}};
  Persist(r);
  auto svc = Make();
  svc->OnPromoted();
  ASSERT_TRUE(svc->AwaitIdle(5s));
  ASSERT_TRUE(svc->AwaitIdle(5s));  // the erase the restore task posted
  EXPECT_EQ(h.Run({"CLUSTER", "COUNTKEYSINSLOT", "12182"}), Int(0));
}

// Fix round 1 (c), on the worker alone.
TEST_F(ServiceTest, ARestoreFailureOnTheWorkerIsLoggedAndClearsThePromotion) {
  LARDERKV_SKIP_IF_SLOTLESS();
  ASSERT_TRUE(h.services.repl_log_
                  .CommitStandalone({{encoding::ReplOpType::kPut, ColumnFamily::kSys,
                                      std::string(cluster::kSysMigration), "garbage"}})
                  .ok());
  auto svc = Make();
  LogCapture log;
  svc->OnPromoted();
  ASSERT_TRUE(svc->AwaitIdle(5s));
  EXPECT_TRUE(log.Contains("cannot restore the slot migration states"));
  EXPECT_FALSE(c.manager->States()->job.has_value());
  ASSERT_TRUE(svc->Mutate(StartJob).ok());
}

}  // namespace
}  // namespace larderkv::test
