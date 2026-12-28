#pragma once
#include <asio.hpp>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>

#include "cluster/cluster_manager.h"
#include "commands/registry.h"
#include "commands/server_services.h"
#include "common/clock.h"
#include "exec/engine.h"
#include "exec/lock_manager.h"
#include "exec/repl_log.h"
#include "expire/reaper.h"
#include "migrate/migration_service.h"
#include "net/server.h"
#include "repl/backlog_trimmer.h"
#include "repl/replication_manager.h"
#include "script/script_engine.h"
#include "server/blocking.h"
#include "server/client_pause.h"
#include "server/client_registry.h"
#include "server/compaction_scheduler.h"
#include "server/config.h"
#include "server/flush_error_guard.h"
#include "server/key_count_cache.h"
#include "server/latency_monitor.h"
#include "server/scan_executor.h"
#include "server/slowlog.h"
#include "server/special_key_service.h"
#include "server/watch.h"
#include "storage/tides_storage.h"
#include "types/cursor_store.h"
#include "types/oid_allocator.h"
#include "types/special_key_filter.h"

namespace larderkv {

Status SetupLogging(const ConfigValues& values);

// Owns every long-lived component, implements ServerServices for commands, and observes every client
// command's duration (SLOWLOG, LATENCY).
class App final : public ServerServices, public net::CommandObserver {
 public:
  static Result<std::unique_ptr<App>> Create(std::unique_ptr<Config> config);
  ~App() override;

  Status Start();  // bind + start threads
  void Run();      // blocks until SIGINT/SIGTERM or SHUTDOWN, then calls Stop()
  void Stop();     // idempotent
  uint16_t port() const { return server_->port(); }

  Config& config() override { return *config_; }
  const CommandRegistry& registry() const override { return registry_; }
  ServerStats Stats() const override;
  void ResetStats() override { server_->ResetCounters(); }
  void RequestShutdown() override;
  Engine& engine() override { return *engine_; }
  CursorStore& cursors() override { return cursors_; }
  OidAllocator& oids() override { return *oids_; }
  BlockingRegistry& blocking() override { return blocking_; }
  WatchRegistry& watches() override { return watches_; }
  ScriptEngine& scripts() override { return scripts_; }
  Replication& replication() override { return *replication_; }
  ClientPause& pause() override { return pause_; }
  cluster::ClusterManager* cluster() override { return cluster_.get(); }
  migrate::MigrationService* migration() override { return migration_.get(); }
  SpecialKeyFilter& special_keys() override { return special_keys_; }
  ScanExecutor& scans() override { return *scans_; }
  KeyCountCache& key_counts() override { return *key_counts_; }
  SlowLog& slowlog() override { return slowlog_; }
  LatencyMonitor& latency() override { return latency_; }
  ClientRegistry& clients() override { return clients_; }
  bool WritesStopped() const override { return flush_guard_ && flush_guard_->Refusing(); }
  // net::CommandObserver, on the connections' threads: feeds the slowlog and the latency monitor.
  void OnCommandDone(const Session& session, const std::vector<std::string>& argv,
                     net::CommandTiming t) override;
  int64_t LastSaveUnix() const override {
    return flush_guard_ ? flush_guard_->LastInstallUnix() : started_unix_;
  }

 private:
  App(std::unique_ptr<Config> config, std::unique_ptr<TidesStorage> storage);
  net::ServerOptions MakeServerOptions();
  Status LoadReplState(repl::ReplIdentity* identity, bool* baseline_unknown);
  Status CreateCluster();  // M7a D19: before CreateReplication (the boot role comes from the topology)
  cluster::ClusterManager::Options ClusterOptions(const ConfigValues& v);
  void RefreshRedirect();        // D16, M7b D18: blocked clients follow topology and states
  bool StartsAsReplica() const;  // R12 rotates the replid of a node that starts as a master
  Status CreateReplication();
  Status CreateMigration();  // M7b D8: after the oid lease, before serving
  void FillStorageStats(ServerStats& s) const;
  void FillReplStats(ServerStats& s, const ConfigValues& v) const;
  void ConfigureFlushGuard(const ConfigValues& v);
  void ConfigureMonitors();  // slowlog and latency thresholds, from the config's latest values, under
                             // slowlog_config_mu_
  // DBSIZE's auto-recount tick (issue #2): KeyCountCache::AutoRefresh once a second on main_ctx_.
  void ArmRecountTick();
  Status StartRole();  // the reaper on a master, the replica client when replicaof (or the topology) says so

  std::unique_ptr<Config> config_;
  // latency_, slowlog_ and clients_ come before server_, whose connections report to them until they are
  // gone (a client's registry handle would also survive the registry).
  LatencyMonitor latency_;
  SlowLog slowlog_;
  ClientRegistry clients_;
  std::mutex slowlog_config_mu_;
  // B1: before storage_, which holds it as its meta-put hook (and so do its open write txns): it outlives
  // the storage and every transaction.
  SpecialKeyFilter special_keys_;
  std::unique_ptr<TidesStorage> storage_;
  std::unique_ptr<ReplLog> repl_log_;  // before oids_ and engine_: both commit through it
  std::unique_ptr<OidAllocator> oids_;
  std::unique_ptr<LockManager> locks_ = std::make_unique<LockManager>();
  SystemClock clock_;
  // After storage_ and repl_log_ (it streams the replog); created in Create() once the identity is loaded.
  // Shut down first in Stop(); kept alive until destruction so replication() stays valid.
  std::unique_ptr<repl::ReplicationManager> replication_;
  // D18: trims the replog; its thread on a master, the replica client's applier on a replica. Created
  // with replication_ (each refers to the other); stopped first in Stop(), destroyed before repl_log_.
  std::unique_ptr<repl::BacklogTrimmer> trimmer_;
  // RefreshRedirect's reads of the topology and the states and its SetRedirect, together (final review M1): a
  // leaf below apply_mu_ and record_mu_ (its callers hold one of them), above BlockedClient::mu_ and
  // BlockingRegistry::mu_ (SetRedirect takes those).
  std::mutex redirect_mu_;
  // Its hooks call replication_, which outlives it; commands reach it through server_, destroyed first.
  std::unique_ptr<cluster::ClusterManager> cluster_;
  ScriptEngine scripts_;                            // before engine_: its busy guard refers to it
  WatchRegistry watches_;                           // before engine_ and the reaper: it must outlive them
  std::unique_ptr<CompactionScheduler> scheduler_;  // compacts storage_; the engine feeds it
  // The engine's commit listener: feeds scheduler_ and tells key_counts_ about committed flushes (issue #2).
  // Outlives engine_; its pointers are not used once engine_ is gone.
  std::unique_ptr<FlushCountListener> commit_listener_;
  // stop-writes-on-flush-error; reads storage_ from its thread, stopped in Stop() before storage_ goes.
  std::unique_ptr<FlushErrorGuard> flush_guard_;
  std::unique_ptr<Engine> engine_;
  // Issue #2: runs whole-keyspace scans through engine_ and is its ScanBarrier. Stopped in Stop() before
  // server_ (a job delivers to a connection, which needs the server's io_contexts); destroyed before engine_.
  std::unique_ptr<ScanExecutor> scans_;
  // Issue #2: DBSIZE's counts, recounted on scans_ (stopped, its jobs joined, in Stop()). First recount in
  // Start(), then after loads (engine_'s load hooks), on role changes and as DBSIZE finds it old.
  std::unique_ptr<KeyCountCache> key_counts_;
  // B1: builds and rebuilds special_keys_ through engine_ and storage_; after engine_ (destroyed first) and
  // stopped in Stop() before engine_.reset(). Started in Start().
  std::unique_ptr<SpecialKeyService> special_key_service_;
  ClientPause pause_;  // before reaper_ (its paused hook reads it) and server_ (connections park in it)
  std::unique_ptr<ExpireReaper> reaper_;  // uses engine_; destroyed in Stop() before it; started by role
  // M7b: refers to engine_, repl_log_, storage_, oids_ and cluster_; shut down in Stop() before replication_,
  // destroyed before engine_. Null unless cluster-enabled.
  std::unique_ptr<migrate::MigrationService> migration_;
  CommandRegistry registry_;
  CursorStore cursors_;
  BlockingRegistry blocking_;  // before server_: connections cancel their waiters when destroyed
  std::unique_ptr<net::Server> server_;
  asio::io_context main_ctx_;
  std::optional<asio::signal_set> signals_;  // registered in Start(), before accepting
  // Armed in Run(), cancelled first in Stop(); after main_ctx_ so it goes first. No tick without Run().
  asio::steady_timer recount_tick_{main_ctx_};
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
  int64_t started_unix_ =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count();  // the same instant, on the wall clock (LASTSAVE)
  bool stopped_ = false;
};

}  // namespace larderkv
