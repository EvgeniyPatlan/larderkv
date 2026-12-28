#pragma once
#include <unistd.h>

#include <atomic>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "cluster/cluster_manager.h"
#include "commands/registry.h"
#include "commands/server_services.h"
#include "common/string_util.h"
#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "exec/repl_log.h"
#include "migrate/migration_service.h"
#include "repl/replication.h"
#include "repl/wait_list.h"
#include "script/script_engine.h"
#include "server/blocking.h"
#include "server/client_pause.h"
#include "server/client_registry.h"
#include "server/key_count_cache.h"
#include "server/latency_monitor.h"
#include "server/scan_executor.h"
#include "server/slowlog.h"
#include "server/watch.h"
#include "storage/memory_storage.h"
#include "support/fake_clock.h"
#include "support/faulty_storage.h"
#include "types/cursor_store.h"
#include "types/oid_allocator.h"
#include "types/special_key_filter.h"

namespace larderkv::test {

// A Replication whose role the test sets. PSYNC is decided with the real rule (DecidePsync) over `log`;
// every call is recorded. Not thread-safe beyond role().
class FakeReplication final : public Replication {
 public:
  struct Attached {
    uint64_t pending_id = 0;
    std::string unread;
  };
  struct Waiter {
    std::shared_ptr<BlockedClient> client;
    uint64_t seq = 0;
    int64_t numreplicas = 0;
  };

  std::atomic<bool> good_replicas_ok{true};
  bool GoodReplicasOk() const override { return good_replicas_ok.load(); }
  std::atomic<bool> stale_refusing{false};
  bool StaleRefusing() const override { return stale_refusing.load(); }
  ReplRole role() const override { return role_.load(); }
  void set_role(ReplRole r) { role_.store(r); }
  PsyncResult HandlePsync(const repl::PsyncRequest& req, const ReplicaPeer& peer) override {
    psyncs.push_back(req);
    last_peer = peer;
    if (!psync_error.empty()) {
      PsyncResult refused;
      refused.error = psync_error;
      return refused;
    }
    const repl::LogBounds bounds{log->first_retained(), log->last(), false};
    PsyncResult r{repl::DecidePsync(identity, bounds, req), identity.replid, bounds.last, 0, {}};
    r.pending_id = last_pending_id = ++next_pending_id_;  // both decisions hand the socket over (M6b)
    return r;
  }
  void AttachReplica(uint64_t pending_id, int fd, std::string unread) override {
    ::close(fd);
    attached.push_back({pending_id, std::move(unread)});
  }
  void OnReplconf(Session&, const ReplconfOptions& o) override { replconfs.push_back(o); }
  bool BecomeReplica(const std::string& host, uint16_t port) override {
    if (role() == ReplRole::kReplica && EqualsIgnoreCase(host, role_info.host) && port == role_info.port) {
      return false;
    }
    become_replica.emplace_back(host, port);
    role_info = RoleInfo{ReplRole::kReplica, host, port, ReplicaLinkState::kConnect, 0, -1, {}};
    set_role(ReplRole::kReplica);
    return true;
  }
  Status become_master_status = Status::Ok();  // not OK: BecomeMaster returns it and changes nothing
  Status BecomeMaster() override {
    if (!become_master_status.ok()) return become_master_status;
    ++become_master;
    role_info = RoleInfo{};
    set_role(ReplRole::kMaster);
    return Status::Ok();
  }
  int64_t CountAcked(uint64_t seq) const override { return repl::CountAtLeast(acks, seq); }
  void AddWaiter(std::shared_ptr<BlockedClient> client, uint64_t seq, int64_t numreplicas) override {
    waiters.push_back({std::move(client), seq, numreplicas});
  }
  RoleInfo Role() const override {
    RoleInfo r = role_info;
    r.role = role();
    r.offset = log->last();
    return r;
  }

  std::atomic<ReplRole> role_{ReplRole::kMaster};
  repl::ReplIdentity identity{std::string(repl::kReplIdLength, 'c'), {}};
  const ReplLog* log = nullptr;  // set by FakeServerServices
  std::vector<repl::PsyncRequest> psyncs;
  std::string psync_error;  // non-empty: HandlePsync refuses with it
  ReplicaPeer last_peer;
  uint64_t last_pending_id = 0;
  std::vector<Attached> attached;
  std::vector<ReplconfOptions> replconfs;
  RoleInfo role_info;  // what Role() reports (role and offset are filled in live)
  std::vector<std::pair<std::string, uint16_t>> become_replica;
  int become_master = 0;
  std::vector<uint64_t> acks;   // the online replicas' ACKs CountAcked counts (WAIT)
  std::vector<Waiter> waiters;  // AddWaiter calls

 private:
  uint64_t next_pending_id_ = 0;
};

class FakeServerServices final : public ServerServices {
 public:
  FakeServerServices() {
    // B1: every meta Put of the (empty) storage feeds the filter, so it is complete from the start.
    storage_.SetMetaPutHook(&special_keys_);
    special_keys_.MarkReady();
    config_.SetOnChange([this](const ConfigValues& v) {
      special_keys_.set_enabled(v.blind_set);
      slowlog_.Configure(v.slowlog_log_slower_than, v.slowlog_max_len);
      latency_.SetThresholdMs(v.latency_monitor_threshold);
      key_counts_.SetMaxAgeMs(v.dbsize_max_age_ms);
      key_counts_.SetExactUnderMs(v.dbsize_exact_under_ms);
    });
    replication_.log = &repl_log_;
    engine_.SetScanBarrier(&scans_);
    commit_listener_.SetCounts(&key_counts_);
    if (Status st = repl_log_.Recover(); !st.ok())
      throw std::runtime_error("ReplLog::Recover: " + st.ToString());
    const Status st = oids_.Init();
    if (!st.ok()) throw std::runtime_error("OidAllocator::Init: " + st.ToString());
  }

  Config& config() override { return config_; }
  const CommandRegistry& registry() const override { return registry_; }
  ServerStats Stats() const override { return stats_; }
  void ResetStats() override { ++reset_calls_; }
  void RequestShutdown() override { shutdown_requested_ = true; }
  Engine& engine() override { return engine_; }
  CursorStore& cursors() override { return cursors_; }
  OidAllocator& oids() override { return oids_; }
  BlockingRegistry& blocking() override { return blocking_; }
  WatchRegistry& watches() override { return watches_; }
  ScriptEngine& scripts() override { return scripts_; }
  Replication& replication() override {
    return real_replication != nullptr ? *real_replication : replication_;
  }
  ClientPause& pause() override { return pause_; }
  cluster::ClusterManager* cluster() override { return cluster_manager; }
  migrate::MigrationService* migration() override { return migration_service; }
  SpecialKeyFilter& special_keys() override { return special_keys_; }
  ScanExecutor& scans() override { return scans_; }
  KeyCountCache& key_counts() override { return key_counts_; }
  SlowLog& slowlog() override { return slowlog_; }
  LatencyMonitor& latency() override { return latency_; }
  ClientRegistry& clients() override { return clients_; }
  bool WritesStopped() const override { return writes_stopped; }
  int64_t LastSaveUnix() const override { return last_save_unix; }

  KeyCountCache::Options CountOptions() {
    KeyCountCache::Options o;
    o.seq = [this] { return repl_log_.last(); };
    o.is_replica = [this] { return replication().IsReplica(); };
    o.max_age_ms = config_.Snapshot().dbsize_max_age_ms;
    o.exact_under_ms = config_.Snapshot().dbsize_exact_under_ms;
    o.chunk_entries = kCountChunkEntries;
    o.steady_ms = [this] { return steady_ms_.load(); };
    return o;
  }

  CommandRegistry registry_;
  Config config_;
  ServerStats stats_;
  SlowLog slowlog_;
  LatencyMonitor latency_;
  ClientRegistry clients_;
  int64_t last_save_unix = 0;   // what LastSaveUnix() says (LASTSAVE)
  bool writes_stopped = false;  // what WritesStopped() says (stop-writes-on-flush-error)
  int reset_calls_ = 0;
  bool shutdown_requested_ = false;
  CursorStore cursors_;
  ScriptEngine scripts_;
  FakeReplication replication_;
  Replication* real_replication = nullptr;  // set: replication() returns it instead of the fake
  ClientPause pause_;
  cluster::ClusterManager* cluster_manager = nullptr;      // set by ClusterHarness
  migrate::MigrationService* migration_service = nullptr;  // set by ClusterHarness
  SpecialKeyFilter special_keys_;  // before storage_: its write txns hold the hook pointer
  FaultyStorage storage_;
  LockManager locks_;
  FakeClock clock_;
  // KeyCountCache's monotonic clock: recounts take 0 ms unless a test advances it.
  std::atomic<int64_t> steady_ms_{0};
  // Small recount chunks, so a test can see the cache act between them.
  static constexpr size_t kCountChunkEntries = 256;
  BlockingRegistry blocking_;           // before engine_
  WatchRegistry watches_;               // before engine_
  ReplLog repl_log_{storage_, clock_};  // after storage_ and clock_
  OidAllocator oids_{storage_, {}, [this](const std::vector<encoding::ReplOp>& ops) {
                       return repl_log_.CommitStandalone(ops);
                     }};  // after storage_ and repl_log_
  // Declared after what it references.
  FlushCountListener commit_listener_{nullptr};  // tells key_counts_ about committed flushes
  Engine engine_{storage_, locks_, clock_, &commit_listener_, &watches_, &repl_log_};
  // Before scans_, whose jobs use it: the pool stops (joining them) first.
  KeyCountCache key_counts_{engine_, scans_, clock_, CountOptions()};
  // After engine_ (its barrier, woken through it): stopped, so it holds no job, before engine_ goes.
  ScanExecutor scans_{1, 64, [this] { engine_.WakeWaiters(); }};
};

}  // namespace larderkv::test
