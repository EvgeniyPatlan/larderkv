#include "server/app.h"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include "commands/all_commands.h"
#include "commands/blocking_serve.h"
#include "commands/cluster_routing.h"
#include "common/string_util.h"
#include "common/version.h"
#include "encoding/key_layout.h"
#include "server/connection_block_handler.h"
#include "server/redact.h"
#include "types/errors.h"
#include "types/format_version.h"
#include "types/scan.h"
#include "types/slot_keys.h"

namespace larderkv {
namespace {

SyncMode ToSyncMode(const std::string& s) {
  if (s == "full") return SyncMode::kFull;
  if (s == "none") return SyncMode::kNone;
  return SyncMode::kInterval;
}

spdlog::level::level_enum ToLevel(const std::string& s) {
  if (s == "debug") return spdlog::level::debug;
  if (s == "warning") return spdlog::level::warn;
  return spdlog::level::info;  // verbose, notice
}

int EffectiveWorkers(int configured) {
  return configured > 0 ? configured : static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
}

// The data dir's key layout (format_version), set for the whole process before anything encodes a key.
Status OpenKeyLayout(Storage& storage, bool cluster_enabled) {
  auto format = OpenFormat(storage, cluster_enabled);
  if (!format.ok()) return format.status();
  const std::string_view name = encoding::KeyLayoutName(format->layout);
  if (format->outcome == FormatOutcome::kSwitched) {
    spdlog::info("the data directory holds no key: it now uses the {} key layout (format {})", name,
                 FormatVersionFor(format->layout));
  } else if (format->outcome == FormatOutcome::kLegacy) {
    spdlog::info(
        "this data directory uses the slotted key layout (format 1): it is served as before, without the "
        "standalone layout's locality, which a new or empty data directory gets");
  }
  if (!encoding::InitKeyLayout(format->layout)) return Status::Internal("the key layout was already chosen");
  return Status::Ok();
}

}  // namespace

Status SetupLogging(const ConfigValues& v) {
  try {
    auto logger = v.logfile.empty() ? spdlog::stderr_color_mt("larderkv")
                                    : spdlog::basic_logger_mt("larderkv", v.logfile, /*truncate=*/false);
    logger->set_level(ToLevel(v.loglevel));
    logger->flush_on(spdlog::level::warn);
    spdlog::set_default_logger(logger);
    return Status::Ok();
  } catch (const spdlog::spdlog_ex& e) {
    return Status::IOError(std::string("cannot set up logging: ") + e.what());
  }
}

Result<std::unique_ptr<App>> App::Create(std::unique_ptr<Config> config) {
  const ConfigValues v = config->Snapshot();
  std::error_code ec;
  std::filesystem::create_directories(v.dir, ec);
  if (ec) return Status::IOError("cannot create dir " + v.dir + ": " + ec.message());
  StorageOptions so;
  so.path = (std::filesystem::path(v.dir) / "db").string();
  so.sync_mode = ToSyncMode(v.sync_mode);
  so.sync_interval_us = v.sync_interval_us;
  so.block_cache_size = v.block_cache_size;
  so.memtable_size = v.memtable_size;
  so.l1_file_count_trigger = v.l1_file_count_trigger;
  so.l0_stall_threshold = v.l0_stall_threshold;
  so.btree_block_size = v.btree_block_size;
  so.compression_start_level = v.compression_start_level;
  so.memtable_bloom = v.memtable_bloom;
  so.memtable_queue_max_bytes = v.memtable_queue_max_memory;
  so.compression = v.compression == "zstd" ? Compression::kZstd
                   : v.compression == "no" ? Compression::kNone
                                           : Compression::kLz4;
  auto storage = TidesStorage::Open(so);
  if (!storage.ok()) return storage.status();
  if (Status st = OpenKeyLayout(**storage, v.cluster_enabled); !st.ok()) return st;  // before the Engine
  std::unique_ptr<App> app(new App(std::move(config), std::move(storage).value()));
  if (Status st = app->repl_log_->Recover(); !st.ok()) return st;  // before any commit (the oid lease)
  if (app->repl_log_->load_incomplete()) {  // M6b D5: never serve a half-loaded keyspace
    spdlog::warn("an interrupted full synchronisation left a partial dataset; it is discarded");
    if (Status st = app->engine_->AbortLoad(); !st.ok()) return st;  // before the identity and baseline
  }
  if (Status st = app->CreateCluster(); !st.ok()) return st;      // the boot role (D19), before the identity
  if (Status st = app->CreateReplication(); !st.ok()) return st;  // before any commit, like Recover
  if (Status st = app->oids_->Init(); !st.ok()) return st;
  if (Status st = app->CreateMigration(); !st.ok()) return st;  // M7b D8: a damaged record stops the boot
  return app;
}

App::App(std::unique_ptr<Config> config, std::unique_ptr<TidesStorage> storage)
    : config_(std::move(config)), storage_(std::move(storage)) {
  // B1: before the first commit (Recover, AbortLoad, the oid lease): every meta Put from here on feeds the
  // filter; what was committed before is found by the startup scan.
  storage_->SetMetaPutHook(&special_keys_);
  special_keys_.set_enabled(config_->Snapshot().blind_set);
  ConfigureMonitors();
  repl_log_ = std::make_unique<ReplLog>(*storage_, clock_, config_->Snapshot().repl_backlog_lazy);
  oids_ = std::make_unique<OidAllocator>(
      *storage_, [this] { return storage_->Checkpoint(); },
      [this](const std::vector<encoding::ReplOp>& ops) { return repl_log_->CommitStandalone(ops); });
  CompactionScheduler::Options co;
  co.collection_delete_threshold = [this] { return config_->Snapshot().compaction_collection_deletes; };
  co.dead_ratio = [this] { return config_->Snapshot().compaction_collection_dead_ratio; };
  co.subkey_keys = [this]() -> uint64_t {
    const auto st = storage_->Stats();
    return st.ok() ? st->cf[CfIndex(ColumnFamily::kSubkey)].total_keys : 0;
  };
  scheduler_ = std::make_unique<CompactionScheduler>(*storage_, std::move(co));
  FlushErrorGuard::Options fo;
  fo.read = [this]() -> std::optional<FlushReading> {
    const auto h = storage_->ReadFlushHealth();
    if (!h.ok()) return std::nullopt;
    return FlushReading{h->failing, std::chrono::microseconds(h->failing_us), h->failures, h->last_error,
                        h->installs};
  };
  fo.start_unix = started_unix_;
  flush_guard_ = std::make_unique<FlushErrorGuard>(std::move(fo));
  ConfigureFlushGuard(config_->Snapshot());
  commit_listener_ = std::make_unique<FlushCountListener>(scheduler_.get());
  engine_ = std::make_unique<Engine>(*storage_, *locks_, clock_, commit_listener_.get(), &watches_,
                                     repl_log_.get());
  special_key_service_ = std::make_unique<SpecialKeyService>(special_keys_, *storage_, *engine_);
  engine_->SetBusyGuard([this] { return scripts_.TimedOut(); }, std::string(kErrBusyScript));  // H6
  scripts_.SetOnTimeout([this] { engine_->WakeWaiters(); });  // the script thread holds the gate: no lock
  const ConfigValues startup = config_->Snapshot();
  scans_ = std::make_unique<ScanExecutor>(startup.scan_threads, startup.scan_queue_max,
                                          [this] { engine_->WakeWaiters(); });  // never takes the gate (R6)
  engine_->SetScanBarrier(scans_.get());
  if (startup.scan_key_delay_us > 0) SetScanKeyDelayUs(startup.scan_key_delay_us);  // hidden test knob
  KeyCountCache::Options count_options;
  count_options.seq = [this] { return repl_log_->last(); };  // every commit, a replica's applied ones too
  count_options.is_replica = [this] { return replication_->IsReplica(); };  // recounts start from Start()
  count_options.max_age_ms = startup.dbsize_max_age_ms;
  count_options.exact_under_ms = startup.dbsize_exact_under_ms;
  count_options.auto_recount_pct = startup.dbsize_auto_recount_pct;
  key_counts_ = std::make_unique<KeyCountCache>(*engine_, *scans_, clock_, std::move(count_options));
  commit_listener_->SetCounts(key_counts_.get());  // before any commit: Create's Recover comes later
  ExpireReaper::Options reaper_options;
  reaper_options.begin_write = [this] { return pause_.BeginBackgroundWrite(); };  // D21: CLIENT PAUSE waits
  reaper_options.end_write = [this] { pause_.EndWrite(); };
  reaper_options.skip_slot = [this](uint16_t slot) {  // M7b D20; migration_ exists before the reaper starts
    return migration_ != nullptr && migration_->ReaperSkips(slot);
  };
  reaper_ = std::make_unique<ExpireReaper>(*engine_, std::move(reaper_options));
  RegisterAllCommands(registry_);
  server_ = std::make_unique<net::Server>(
      MakeServerOptions(),
      [this](Session& session, const std::vector<std::string>& argv, resp::ReplyBuilder& reply) {
        ReadyKeys ready;
        ConnectionBlockHandler block(blocking_, session, argv, ready);
        ExecContext ctx{session, reply, *this, &block, &ready};
        DispatchAndServe(registry_, ctx, argv);  // serves waiters before this command's reply leaves (F6)
      });
}

App::~App() { Stop(); }

void App::ConfigureMonitors() {
  std::lock_guard lock(slowlog_config_mu_);
  const ConfigValues v = config_->Snapshot();
  slowlog_.Configure(v.slowlog_log_slower_than, v.slowlog_max_len);
  latency_.SetThresholdMs(v.latency_monitor_threshold);
}

void App::OnCommandDone(const Session& session, const std::vector<std::string>& argv, net::CommandTiming t) {
  // Both checks are lock-free; a command neither wants costs two relaxed loads.
  const bool slow = slowlog_.Wants(t.total_us);
  const bool latent_total = latency_.Wants(t.total_us / 1000);
  const bool latent_worker = latency_.Wants(t.worker_us / 1000);
  if (!slow && !latent_total && !latent_worker) return;
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
          .count();
  if (slow) slowlog_.Add(now, t.total_us, argv, SecretArgIndexes(argv), session.peer, session.name);
  if (latent_total || latent_worker) {
    // The registry is only looked up here, for a command over the threshold.
    const CommandSpec* spec = latent_total && !argv.empty() ? registry_.Find(argv[0]) : nullptr;
    const LatencyEvents ev = RouteLatencyEvents(spec != nullptr && (spec->flags & kCmdFast) != 0, t);
    latency_.Record(ev.command_event, now, ev.command_ms);
    latency_.Record(LatencyMonitor::kNetworkWorkerEvent, now, ev.worker_ms);
  }
}

// The node's replication identity and whether its log describes its data; both persisted before any
// connection is accepted. R12: a node that starts as a master takes a fresh replid. F5: a directory that
// predates the replication log is flagged once and logged at every start.
Status App::LoadReplState(repl::ReplIdentity* identity, bool* baseline_unknown) {
  const uint64_t last = repl_log_->last();
  auto unknown = repl::LoadOrDetectBaselineUnknown(*storage_, last);
  if (!unknown.ok()) return unknown.status();
  *baseline_unknown = *unknown;
  if (*baseline_unknown) {
    spdlog::warn(
        "this data directory predates the replication log: its keys are not in it, so it neither serves nor "
        "takes a partial resynchronisation from an empty log (a full resynchronisation, M6b, clears this)");
  }
  auto loaded = repl::LoadOrCreateIdentity(*storage_);
  if (!loaded.ok()) return loaded.status();
  if (StartsAsReplica()) return MoveInto(std::move(loaded), identity);
  const std::string previous = loaded->replid;
  auto rotated = repl::RotateForMasterStart(*storage_, *loaded, last);
  if (!rotated.ok()) return rotated.status();
  spdlog::info("starting as a master with replication id {}; {} is valid through seq {}", rotated->replid,
               previous, last);
  return MoveInto(std::move(rotated), identity);
}

// M7a D19: cluster mode serves db 0 only and takes its roles from the controller; the persisted topology
// gives the boot role, which CreateReplication needs (a cluster replica keeps its replid).
Status App::CreateCluster() {
  const ConfigValues v = config_->Snapshot();
  if (!v.cluster_enabled) return Status::Ok();
  if (!v.replicaof.empty()) {
    return Status::InvalidArgument(
        "replicaof cannot be set with cluster-enabled yes: the cluster controller assigns roles");
  }
  bool outside = false;
  {
    auto view = storage_->BeginRead();
    if (!view.ok()) return view.status();
    if (Status st = MoveInto(HasKeysOutsideDb0(**view), &outside); !st.ok()) return st;
  }
  if (outside) {
    return Status::InvalidArgument(
        "cluster-enabled yes, but databases 1-15 hold keys: cluster mode serves db 0 only; "
        "move or flush them in standalone mode first");
  }
  cluster_ = std::make_unique<cluster::ClusterManager>(*storage_, ClusterOptions(v));
  return cluster_->Load();
}

// The role hooks run on the CLUSTERX thread, never under the Engine gate (D8); replication_ exists from
// CreateReplication on, before any client can send CLUSTERX. BecomeReplica cannot fail (false = already
// replicating that master, a no-op), so the hook passes its result through.
cluster::ClusterManager::Options App::ClusterOptions(const ConfigValues& v) {
  cluster::ClusterManager::Options o;
  o.port = v.port;
  o.bind = v.bind;
  o.is_replica = [this] { return replication_->IsReplica(); };
  o.become_replica = [this](const std::string& host, uint16_t port) {
    return replication_->BecomeReplica(host, port);
  };
  o.become_master = [this] {
    const Status st = replication_->BecomeMaster();
    if (st.ok() && migration_) migration_->OnPromoted();  // M7b D8: posts Restore, never under apply_mu_
    return st;
  };
  o.make_durable = [this] { return storage_->Checkpoint(); };  // D20
  // D16, M7b D18, under apply_mu_ or record_mu_: SetRedirect only takes the registry's and the ended clients'
  // mutexes and posts the replies, so it never waits for a thread that waits for either.
  o.on_publish = [this](const std::shared_ptr<const cluster::Topology>&) { RefreshRedirect(); };
  o.on_states_publish = [this](const std::shared_ptr<const cluster::SlotStates>&) { RefreshRedirect(); };
  // M7b D7: the migration follows the topology; both hooks only set flags or post (under apply_mu_).
  o.stop_migration = [this] {
    if (migration_) migration_->OnDemoted();
  };
  o.on_transition = [this](const std::shared_ptr<const cluster::Topology>&,
                           const std::shared_ptr<const cluster::Topology>&) {
    if (migration_) migration_->OnTopology();
  };
  return o;
}

// on_publish (under apply_mu_) and on_states_publish (under record_mu_) can run at once: without
// redirect_mu_, one could read (t0, s1), the other publish t1 and install (t1, s1), and the first then
// install its stale pair last, so a blocked client of a slot t1 moved away is never MOVEd (final review M1).
void App::RefreshRedirect() {
  const std::lock_guard lock(redirect_mu_);
  const std::shared_ptr<const cluster::Topology> t = cluster_->Current();
  const std::shared_ptr<const cluster::SlotStates> s = cluster_->States();
  blocking_.SetRedirect([t, s](const BlockedClient& c) { return BlockedRedirect(*t, *s, c); });
}

void App::ConfigureFlushGuard(const ConfigValues& v) {
  flush_guard_->Configure(v.stop_writes_on_flush_error,
                          std::chrono::seconds(v.stop_writes_on_flush_error_after));
}

bool App::StartsAsReplica() const {
  if (cluster_) return cluster_->BootMaster().has_value();  // D19: the topology's role
  return !config_->Snapshot().replicaof.empty();
}

Status App::CreateReplication() {
  repl::ReplIdentity identity;
  repl::ReplicationManager::Options o;
  if (Status st = LoadReplState(&identity, &o.baseline_unknown); !st.ok()) return st;
  if (cluster_) o.client.backoff_max = std::chrono::milliseconds(2000);  // D19: a refused PSYNC retries soon
  o.repl_timeout = [this] { return std::chrono::milliseconds(config_->Snapshot().repl_timeout * 1000); };
  o.maxclients = [this] { return static_cast<uint64_t>(config_->Snapshot().maxclients); };
  o.connected_clients = [this] { return server_->counters().connected; };
  repl::ReplicationManager::RoleHooks& h = o.role;
  h.engine = engine_.get();
  h.config = [this] { return config_->Snapshot(); };
  h.stop_reaper = [this] {  // role changes are serialised by the manager
    reaper_->Stop();
    key_counts_->OnRoleChanged();  // a replica counts stored keys (issue #2)
  };
  h.start_reaper = [this] {  // D13: the reaper runs only on a master
    reaper_->Start();
    key_counts_->OnRoleChanged();  // a master counts live ones
  };
  h.disconnect_blocked = [this](std::string_view error) { blocking_.DisconnectAll(error); };
  h.reinit_oids = [this] { return oids_->Init(); };
  h.set_replicaof = [this](const std::string& value) {
    if (cluster_) return;  // D19: CONFIG REWRITE never persists a cluster role
    if (Status st = config_->Set("replicaof", value.empty() ? "no one" : value, /*at_runtime=*/false);
        !st.ok()) {
      spdlog::warn("cannot record replicaof in the config: {}", st.ToString());
    }
  };
  h.trim_backlog = [this] { return trimmer_->RunOnReplica(); };  // the client starts after trimmer_ exists
  replication_ =
      std::make_unique<repl::ReplicationManager>(*storage_, *repl_log_, std::move(identity), std::move(o));
  repl::BacklogTrimmer::Hooks th;
  th.config = [this] { return config_->Snapshot(); };
  th.oldest_needed = [this] {  // M7b D19: a running migration pins the age trim too
    const uint64_t replicas = replication_->OldestNeeded();
    return migration_ ? std::min(replicas, migration_->OldestNeeded()) : replicas;
  };
  th.drop_replicas_needing = [this](uint64_t up_to) { replication_->DropReplicasNeeding(up_to); };
  trimmer_ = std::make_unique<repl::BacklogTrimmer>(*storage_, *repl_log_, storage_.get(), clock_,
                                                    std::move(th), repl::BacklogTrimmer::Options{});
  replication_->OnConfig(config_->Snapshot());
  // Hook calls from concurrent SetMany are not ordered (CF-M6b-1): RefreshConfig snapshots and stores
  // under one mutex. replication_ outlives every CONFIG SET: it is destroyed with the App, after
  // server_ stopped.
  config_->SetOnChange([this](const ConfigValues& v) {
    special_keys_.set_enabled(v.blind_set);
    ConfigureMonitors();  // re-reads the config: concurrent SetMany hooks run unordered (CF-M6b-1)
    key_counts_->SetMaxAgeMs(v.dbsize_max_age_ms);
    key_counts_->SetExactUnderMs(v.dbsize_exact_under_ms);
    key_counts_->SetAutoRecountPct(v.dbsize_auto_recount_pct);
    ConfigureFlushGuard(v);
    replication_->RefreshConfig([this] { return config_->Snapshot(); });
  });
  return Status::Ok();
}

// `replicaof` from the config file or --replicaof: "<host> <port>" (validated when it was set); in cluster
// mode the persisted topology's role instead (D19).
Status App::StartRole() {
  if (cluster_) {
    if (const auto m = cluster_->BootMaster()) {
      replication_->BecomeReplica(m->host, m->port);
    } else {
      reaper_->Start();
    }
    return Status::Ok();
  }
  const std::string replicaof = config_->Snapshot().replicaof;
  if (replicaof.empty()) {
    reaper_->Start();
    return Status::Ok();
  }
  const size_t space = replicaof.rfind(' ');
  uint64_t port = 0;
  if (space == std::string::npos || !ParseUint64(replicaof.substr(space + 1), &port) || port > 65535) {
    return Status::InvalidArgument("replicaof must be '<host> <port>'");
  }
  replication_->BecomeReplica(replicaof.substr(0, space), static_cast<uint16_t>(port));
  return Status::Ok();
}

net::ServerOptions App::MakeServerOptions() {
  const ConfigValues v = config_->Snapshot();
  net::ServerOptions o;
  o.bind = v.bind;
  o.port = v.port;
  o.workers = EffectiveWorkers(v.workers);
  o.maxclients = [this] { return config_->Snapshot().maxclients; };
  o.query_buffer_limit = [this] {
    return static_cast<size_t>(config_->Snapshot().client_query_buffer_limit);
  };
  o.init_session = [this](Session& s) { s.authenticated = config_->Snapshot().requirepass.empty(); };
  o.observer = this;
  o.clients = &clients_;
  o.on_disconnect = [this](Session& s) {
    if (s.watch) watches_.UnwatchAll(*s.watch);
    if (s.on_close) s.on_close();  // M7b D14: an import link's loss (posts to the migrate worker)
  };
  return o;
}

Status App::Start() {
  // Handle signals before any socket is bound: a SIGTERM arriving while starting up is
  // queued by asio and delivered once Run() arms the wait.
  signals_.emplace(main_ctx_, SIGINT, SIGTERM);
  // Issue #2 (spec §7.6): a full-sync load drops DBSIZE's counts; its end recounts. Before the role starts
  // the replica client, the only loader.
  Engine::LoadHooks load_hooks;
  load_hooks.replaced = [this] { key_counts_->OnDatasetReplaced(); };
  load_hooks.ended = [this] { key_counts_->StartRecount(); };
  engine_->SetLoadHooks(std::move(load_hooks));
  // A configured replica is fenced before the first client connects, so no write lands as a master.
  if (Status st = StartRole(); !st.ok()) return st;
  // The keyspace is ready (Create discarded a half-loaded one); a no-op while the role hook's recount runs.
  key_counts_->StartRecount();
  special_key_service_->Start();  // SETs read until its startup scan marks the filter ready
  if (Status st = server_->Start(); !st.ok()) return st;
  scheduler_->Start();
  flush_guard_->Start();
  replication_->Start();
  trimmer_->Start();  // it does nothing while this node is a (fenced) replica
  return Status::Ok();
}

void App::Run() {
  if (!signals_) signals_.emplace(main_ctx_, SIGINT, SIGTERM);
  signals_->async_wait([this](std::error_code ec, int sig) {
    if (!ec) spdlog::info("received signal {}, shutting down", sig);
    main_ctx_.stop();
  });
  ArmRecountTick();
  main_ctx_.run();
  Stop();
}

namespace {
constexpr auto kRecountTickMs = std::chrono::milliseconds(1000);  // at most one auto recount start a second
}  // namespace

// The handler runs on Run()'s thread inside main_ctx_.run(), which has returned before Stop() tears anything
// down; the cancel and the stopped_ check keep a late tick from starting a recount.
void App::ArmRecountTick() {
  recount_tick_.expires_after(kRecountTickMs);
  recount_tick_.async_wait([this](std::error_code ec) {
    if (ec || stopped_) return;
    key_counts_->AutoRefresh();
    ArmRecountTick();
  });
}

void App::RequestShutdown() {
  asio::post(main_ctx_, [this] {
    spdlog::info("SHUTDOWN requested by client");
    main_ctx_.stop();
  });
}

void App::Stop() {
  if (stopped_) return;
  stopped_ = true;
  try {  // before anything stops: no auto recount from here on
    recount_tick_.cancel();
  } catch (const std::system_error& e) {  // asio reports a failed cancel by throwing; ~App must not
    spdlog::warn("cannot cancel the DBSIZE recount tick: {}", e.what());
  }
  // First: a running script holds the gate, and a replica's applier waits for it (F3), as do workers.
  scripts_.KillForShutdown();
  // Likewise an EXEC or script scanning inline (KEYS) holds the gate until its scan ends: cancel it before
  // anything below joins a thread that waits for the gate (a replica's applier, the migration worker).
  scans_->RefuseInline();
  pause_.Shutdown();                           // parked connections die with the server
  if (trimmer_) trimmer_->Stop();              // it calls into replication_ and trims the replog
  if (migration_) migration_->Shutdown();      // M7b: its threads write and talk to peers
  if (replication_) replication_->Shutdown();  // replica links first: senders read the replog (M6a)
  scans_->Stop();                              // before server_: jobs deliver through its io_contexts (R9)
  server_->Stop();                             // no command can touch storage after this
  flush_guard_->Stop();                        // reads storage_
  reaper_.reset();                             // joins the reaper thread; it writes through engine_
  migration_.reset();                          // the connections' close hooks used it until server_->Stop()
  special_key_service_.reset();                // joins its thread; it quiesces engine_ and scans storage_
  engine_.reset();                             // references storage_, so it goes first
  scheduler_.reset();  // compacts storage_; nothing commits (feeds it) once the engine is gone
  oids_.reset();       // likewise (its persist hook checkpoints storage_)
  trimmer_.reset();    // its thread and the replica client (its other caller) are stopped
  if (repl_log_) {     // nothing writes any more: a dormant log's final last and cum (repl-backlog-lazy)
    if (Status st = repl_log_->PersistHead(); !st.ok()) {
      spdlog::warn("cannot persist the replication head: {}", st.ToString());
    }
  }
  repl_log_.reset();  // engine_ and oids_ committed through it
  storage_.reset();   // closes TidesDB: the memtables stay in their logs (synced unless --sync-mode none)
}

namespace {

int64_t NowUnixMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

}  // namespace

ServerStats App::Stats() const {
  const ConfigValues v = config_->Snapshot();
  const net::ServerCounters k = server_->counters();
  ServerStats s;
  s.version = std::string(Version());
  s.pid = static_cast<int64_t>(::getpid());
  s.tcp_port = server_->port();
  s.uptime_seconds =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started_).count();
  s.workers = EffectiveWorkers(v.workers);
  s.maxclients = v.maxclients;
  s.connected_clients = k.connected;
  s.total_connections = k.total_connections;
  s.total_commands = k.total_commands;
  s.data_dir = v.dir;
  s.sync_mode = v.sync_mode;
  s.cluster_enabled = v.cluster_enabled;
  s.storage_compression = std::string(CompressionName(storage_->compression()));
  FillStorageStats(s);
  s.background_compactions = scheduler_ ? scheduler_->completed() : 0;
  s.background_compaction_failures = scheduler_ ? scheduler_->failed() : 0;
  s.expired_keys = reaper_ ? reaper_->expired_total() : 0;
  s.blind_set_filter_state = std::string(special_keys_.state_name());
  s.blind_set_filter_keys = special_keys_.Count();
  s.blind_set_filter_bytes = special_keys_.Bytes();
  s.blind_set_filter_rebuilds = special_key_service_ ? special_key_service_->rebuilds() : 0;
  s.blind_set_skipped_reads = special_keys_.skipped_reads();
  const FlushErrorGuard::State flushes = flush_guard_->state();
  s.flush_failing = flushes.reading.failing;
  s.flush_failing_seconds =
      std::chrono::duration_cast<std::chrono::seconds>(flushes.reading.failing_for).count();
  s.flush_failures = flushes.reading.failures;
  s.flush_last_error = flushes.reading.last_error;
  s.flush_writes_stopped = flushes.refusing;
  s.last_save_unix = LastSaveUnix();
  s.blocked_clients = blocking_.blocked_clients() + pause_.parked();  // Redis counts postponed clients
  s.blocking_keys = blocking_.blocking_keys();
  s.scan_jobs_running = scans_ ? scans_->running() : 0;
  for (uint8_t db = 0; db < encoding::kNumDatabases; ++db) s.db_keys[db] = key_counts_->Get(db).value_or(0);
  s.lua_memory = scripts_.lua_memory();
  s.cached_scripts = scripts_.cached_scripts();
  FillReplStats(s, v);
  s.loading = engine_->loading();
  if (s.loading) {
    const auto sync = replication_->Sync();
    const int64_t now_s = NowUnixMs() / 1000;
    s.loading_start_time = sync.loading_start_ms / 1000;
    s.loading_loaded_bytes = sync.loaded_bytes;
    const int64_t elapsed = now_s - s.loading_start_time;  // server.c:5850: remaining_bytes is 1
    s.loading_eta_seconds = elapsed == 0 ? 1 : elapsed / static_cast<int64_t>(s.loading_loaded_bytes + 1);
  }
  return s;
}

void App::FillStorageStats(ServerStats& s) const {
  if (auto st = storage_->Stats(); st.ok()) {  // stats are best-effort; never fail INFO
    for (ColumnFamily cf : kAllColumnFamilies) {
      if (cf == ColumnFamily::kReplog) continue;  // the backlog has its own retention (M6a), not compaction's
      s.storage_keys += st->cf[CfIndex(cf)].total_keys;
      s.storage_tombstones += st->cf[CfIndex(cf)].total_tombstones;
    }
    for (ColumnFamily cf : kAllColumnFamilies) {
      const CfStats& c = st->cf[CfIndex(cf)];
      ServerStats::CfIo io{std::string(ColumnFamilyName(cf)),
                           c.flush_bytes_written,
                           c.compaction_bytes_read,
                           c.compaction_bytes_written,
                           c.user_bytes_written,
                           {},
                           c.sched};
      for (size_t l = 0; l < c.levels.size(); ++l) {
        if (l > 0) io.levels += ',';
        io.levels += "L" + std::to_string(l + 1) + "=" + std::to_string(c.levels[l].first) + "/" +
                     std::to_string(c.levels[l].second);
      }
      s.storage_cf_io.push_back(std::move(io));
    }
    s.storage_flushes = st->flush_count;
    s.storage_compactions = st->compaction_count;
    s.storage_compaction_pending = st->compaction_pending;
    s.storage_memtable_queue_bytes = st->immutable_memtable_bytes;
    s.storage_writes_throttled = st->writes_throttled;
    s.storage_writes_blocked = st->writes_blocked;
    s.storage_write_stall_us = st->write_stall_us;
    s.storage_block_cache_bytes = st->block_cache_bytes;
    s.storage_block_cache_entries = st->block_cache_entries;
    s.storage_block_cache_hits = st->block_cache_hits;
    s.storage_block_cache_misses = st->block_cache_misses;
    const VlogStats& v = st->vlog;
    s.storage_vlog = {{"file_size", v.file_size},
                      {"value_count", v.value_count},
                      {"stored_bytes", v.stored_bytes},
                      {"live_bytes", v.live_bytes},
                      {"dead_bytes", v.dead_bytes},
                      {"segment_count", v.segment_count},
                      {"segments_retired", v.segments_retired},
                      {"index_capacity", v.index_capacity},
                      {"index_tombstones", v.index_tombstones},
                      {"index_resizes", v.index_resizes},
                      {"index_resize_us_max", v.index_resize_us_max},
                      {"purge_passes", v.purge_passes},
                      {"purge_us_max", v.purge_us_max},
                      {"purge_hold_us_max", v.purge_hold_us_max},
                      {"gc_active", v.gc_active},
                      {"gc_queued", v.gc_queued},
                      {"gc_finished", v.gc_finished},
                      {"gc_running_us", v.gc_running_us},
                      {"gc_us_last", v.gc_us_last},
                      {"gc_us_max", v.gc_us_max},
                      {"bytes_written", v.bytes_written},
                      {"segments_drainable", v.segments_drainable},
                      {"drainable_live_bytes", v.drainable_live_bytes},
                      {"respill_values", v.respill_values},
                      {"respill_bytes", v.respill_bytes},
                      {"respill_us", v.respill_us},
                      {"respill_read_us", v.respill_read_us},
                      {"respill_append_us", v.respill_append_us},
                      {"respill_lock_us", v.respill_lock_us}};
  }
}

namespace {

// Whole seconds since a unix-ms stamp; -1 when the stamp is unset (<= 0).
int64_t SecondsSince(int64_t unix_ms, int64_t now_ms) {
  return unix_ms > 0 ? std::max<int64_t>(0, (now_ms - unix_ms) / 1000) : -1;
}

}  // namespace

// Reads only atomics and short-lived manager locks: never ReplLog::mu_, so INFO does not wait behind a
// commit's fsync (CF4).
void App::FillReplStats(ServerStats& s, const ConfigValues& v) const {
  ReplicationStats& r = s.repl;
  const int64_t now = NowUnixMs();
  const RoleInfo role = replication_->Role();
  r.replica = role.role == ReplRole::kReplica;
  r.master_host = role.host;
  r.master_port = role.port;
  r.link_up = r.replica && role.state == ReplicaLinkState::kConnected;
  if (r.replica) {
    const auto link = replication_->Link();
    r.last_io_seconds_ago = r.link_up ? SecondsSince(link.last_io_ms, now) : -1;
    r.link_down_since_seconds =
        link.link_down_since_ms > 0 ? SecondsSince(link.link_down_since_ms, now) : link.link_down_since_ms;
    const auto sync = replication_->Sync();
    r.sync_in_progress = sync.in_progress;
    r.sync_read_bytes = static_cast<int64_t>(sync.read_bytes);
    r.sync_last_io_seconds_ago = std::max<int64_t>(0, SecondsSince(sync.last_io_ms, now));
  }
  r.min_replicas_enabled = v.min_replicas_to_write != 0 && v.min_replicas_max_lag != 0;
  if (r.min_replicas_enabled) r.good_replicas = replication_->GoodReplicaCount();
  for (const ReplicaInfo& i : role.replicas) {
    if (!i.alive) continue;  // F9: as ROLE, a link that dropped is not listed while it awaits the reaper
    r.replicas.push_back({i.ip, i.listening_port, i.online ? i.acked : 0,
                          i.online ? std::max<int64_t>(0, SecondsSince(i.last_ack_ms, now)) : 0,
                          i.online ? "online" : "send_bulk"});
  }
  const repl::ReplIdentity id = replication_->identity();
  r.replid = id.replid;
  if (!id.history.empty()) {
    r.replid2 = id.history.front().replid;
    r.second_offset = static_cast<int64_t>(id.history.front().end_seq) + 1;
  }
  r.master_offset = r.applied_seq = r.read_seq = repl_log_->last();
  r.backlog_active = repl_log_->active();
  r.first_retained = repl_log_->first_retained();
  r.histlen = r.master_offset >= r.first_retained ? r.master_offset - r.first_retained + 1 : 0;
  r.backlog_size_config = v.repl_backlog_size;
  r.replica_priority = v.replica_priority;
  r.read_only = v.replica_read_only;
  const auto c = replication_->counters();
  r.sync_full = c.sync_full;
  r.sync_partial_ok = c.sync_partial_ok;
  r.sync_partial_err = c.sync_partial_err;
}

}  // namespace larderkv
