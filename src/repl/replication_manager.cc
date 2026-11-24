#include "repl/replication_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

#include "common/string_util.h"
#include "encoding/key_layout.h"
#include "repl/repl_errors.h"
#include "types/errors.h"

namespace larderkv::repl {
namespace {

using namespace std::chrono_literals;

constexpr auto kTick = 1s;
constexpr auto kDefaultTimeout = 60s;

}  // namespace

ReplicationManager::ReplicationManager(Storage& storage, ReplLog& log, ReplIdentity identity)
    : ReplicationManager(storage, log, std::move(identity), Options{}) {}

ReplicationManager::ReplicationManager(Storage& storage, ReplLog& log, ReplIdentity identity, Options options)
    : storage_(storage),
      log_(log),
      options_(std::move(options)),
      identity_(std::move(identity)),
      baseline_unknown_(options_.baseline_unknown) {}

ReplicationManager::~ReplicationManager() { Shutdown(); }

void ReplicationManager::Start() {
  std::lock_guard lock(mu_);
  if (shut_down_ || tick_.joinable()) return;
  tick_ = std::thread([this] { TickLoop(); });
}

void ReplicationManager::Shutdown() {
  std::vector<Pending> forgotten;  // dropped outside mu_: they may hold a storage snapshot
  {
    std::lock_guard lock(mu_);
    shut_down_ = true;
    forgotten = TakePendingLocked([](const Pending&) { return true; });
  }
  tick_cv_.notify_all();
  {
    std::lock_guard lock(shutdown_mu_);
    if (tick_.joinable()) tick_.join();
  }
  {
    std::lock_guard role_lock(role_mu_);  // waits out a role change in progress, which then starts nothing
    if (auto client = TakeClient()) client->Stop();
  }
  DropAllReplicas();
}

std::chrono::milliseconds ReplicationManager::Timeout() const {
  return options_.repl_timeout ? options_.repl_timeout() : std::chrono::milliseconds(kDefaultTimeout);
}

// D8 under mu_, then (FULLRESYNC) the snapshot outside it (D2, CF-M6b-3), then the hand-off registered.
PsyncResult ReplicationManager::HandlePsync(const PsyncRequest& req, const ReplicaPeer& peer) {
  {
    // repl-backlog-lazy: a dormant log is activated before Decide reads the bounds, so a CONTINUE never
    // crosses its unlogged commits and the commits after it are all recorded for the sender. Not for a
    // PSYNC that is refused anyway (a refusal that only arises meanwhile costs an early activation).
    PsyncResult refused;
    refused.error = Refusal();
    if (refused.error.empty() && req.pre_layout && encoding::Slotless()) {
      refused.error = std::string(kErrPsyncLayoutUnknown);  // it would load our keys in its slotted layout
    }
    if (refused.error.empty() && req.announced_layout &&
        *req.announced_layout != encoding::CurrentKeyLayout()) {
      refused.error = std::string(kErrPsyncLayoutChanged);  // the replica would adopt the wrong layout
    }
    if (!refused.error.empty()) return refused;
    if (Status st = log_.Activate(); !st.ok()) {
      spdlog::error("activating the replication log failed: {}", st.ToString());
      refused.error = std::string(kErrStorage);
      return refused;
    }
  }
  PsyncResult r = Decide(req, peer);  // refusals; a CONTINUE is registered and counted here
  if (!r.error.empty() || r.decision == PsyncDecision::kContinue) return r;
  auto snap = log_.ActivateAndSnapshot();  // S and the view together
  if (!snap.ok()) {
    spdlog::error("full resynchronisation snapshot failed: {}", snap.status().ToString());
    r.error = std::string(kErrStorage);  // no engine detail in the reply
    return r;
  }
  return RegisterFullSync(std::move(r), std::move(snap).value(), req, peer);
}

std::string ReplicationManager::Refusal() {
  const uint64_t maxclients = options_.maxclients ? options_.maxclients() : UINT64_MAX;
  std::lock_guard lock(mu_);
  return RefusalLocked(maxclients);
}

std::string ReplicationManager::RefusalLocked(uint64_t maxclients) const {
  // Read under mu_ with the senders: a hand-off attaching meanwhile is then seen as a connection, not
  // yet a sender (or, for the instant before its connection uncounts itself, as both: never neither).
  const uint64_t clients = options_.connected_clients ? options_.connected_clients() : 0;
  // R18-a: refuse before HandlePsync takes a snapshot, and register no CONTINUE
  if (shut_down_) return std::string(kErrPsyncShuttingDown);
  // F8: no chained replication (checked under mu_, as BecomeReplica)
  if (role() == ReplRole::kReplica) return std::string(kErrPsyncOnReplica);
  // F4: this caller's link would exceed maxclients
  if (clients + LiveSendersLocked() > maxclients) return std::string(kErrMaxClients);
  return {};
}

PsyncResult ReplicationManager::Decide(const PsyncRequest& req, const ReplicaPeer& peer) {
  const LogBounds bounds{log_.first_retained(), log_.last(),
                         baseline_unknown_.load(std::memory_order_acquire)};
  const uint64_t maxclients = options_.maxclients ? options_.maxclients() : UINT64_MAX;
  std::lock_guard lock(mu_);
  PsyncResult r;
  r.error = RefusalLocked(maxclients);  // again: the role or the links may have changed since HandlePsync
  if (!r.error.empty()) return r;
  r.replid = identity_.replid;
  r.seq = bounds.last;
  r.decision = DecidePsync(identity_, bounds, req);
  if (r.decision == PsyncDecision::kContinue) {
    sync_partial_ok_.fetch_add(1, std::memory_order_relaxed);
    r.pending_id = next_pending_id_++;
    pending_[r.pending_id] = Pending{req.next_seq, peer, std::chrono::steady_clock::now(), nullptr};
  }
  return r;
}

// The snapshot was taken without mu_, so the role may have changed meanwhile: a demoted node refuses
// (F8), and so does a shut-down one (G5): it would register no hand-off, and a +FULLRESYNC with no
// snapshot behind it would only make the replica wipe its data. The refused replica's link closes.
PsyncResult ReplicationManager::RegisterFullSync(PsyncResult r, SyncSnapshot snap, const PsyncRequest& req,
                                                 const ReplicaPeer& peer) {
  std::lock_guard lock(mu_);
  if (role() == ReplRole::kReplica) {
    r.error = std::string(kErrPsyncOnReplica);
    return r;
  }
  if (shut_down_) {
    r.error = std::string(kErrPsyncShuttingDown);
    return r;
  }
  r.seq = snap.seq;
  r.pending_id = next_pending_id_++;
  const uint64_t next_seq = snap.seq + 1;
  pending_[r.pending_id] = Pending{next_seq, peer, std::chrono::steady_clock::now(),
                                   std::make_unique<SyncSnapshot>(std::move(snap))};
  sync_full_.fetch_add(1, std::memory_order_relaxed);
  if (req.replid != "?") sync_partial_err_.fetch_add(1, std::memory_order_relaxed);
  return r;
}

void ReplicationManager::AttachReplica(uint64_t pending_id, int fd, std::string unread) {
  Fd owned(fd);  // closed on every refusal below
  std::lock_guard lock(mu_);
  if (shut_down_) return;
  const auto it = pending_.find(pending_id);
  if (it == pending_.end()) {
    spdlog::warn("replica hand-off {} refused: no pending PSYNC (expired?)", pending_id);
    return;
  }
  Pending p = std::move(it->second);
  pending_.erase(it);
  ReplSender::Callbacks cb;
  cb.repl_timeout = [this] { return Timeout(); };
  cb.key_save_delay_us = [this] { return key_save_delay_us_.load(std::memory_order_relaxed); };
  cb.on_ack = [this] { OnAck(); };  // WAIT (D9)
  auto sender = std::make_unique<ReplSender>(storage_, log_, std::move(owned), p.next_seq, std::move(cb));
  sender->SetPeer(p.peer.ip, p.peer.listening_port);
  sender->SetUnread(std::move(unread));
  if (p.snapshot) {
    sender->SetSnapshot(std::move(*p.snapshot));
    spdlog::info("replica {}:{} attached, full synchronisation from seq {}", p.peer.ip, p.peer.listening_port,
                 p.next_seq - 1);
  } else {
    spdlog::info("replica {}:{} attached, streaming from seq {}", p.peer.ip, p.peer.listening_port,
                 p.next_seq);
  }
  sender->Start();  // spawns the thread; never blocks
  senders_.push_back(std::move(sender));
}

void ReplicationManager::OnReplconf(Session& /*s*/, const ReplconfOptions& /*o*/) {
  // Master half: the command already recorded listening-port / ip-address in the session, and PSYNC
  // copies them into the pending entry. GETACK on a replica arrives with Task 12.
}

// D7, D13, D14: fence, stop the reaper, unblock and close blocked clients, drop sub-replicas, swap the
// client. Joins threads (reaper, old client, senders) but never waits for the network.
bool ReplicationManager::BecomeReplica(const std::string& host, uint16_t port) {
  std::lock_guard role_lock(role_mu_);
  if (SameMaster(host, port)) return false;
  {
    std::lock_guard lock(mu_);
    if (shut_down_) return true;
  }
  const RoleHooks& hooks = options_.role;
  log_.FenceLocalWrites(true);  // a barrier: once it returns no local commit can take a seq (CF1)
  std::shared_ptr<ReplClient> old;
  std::vector<Pending> forgotten;  // dropped outside mu_: they may hold a storage snapshot
  {
    std::lock_guard lock(mu_);  // Role() sees the role, the master and (no) client change together
    old = std::exchange(client_, nullptr);
    master_host_ = host;
    master_port_ = port;
    role_.store(ReplRole::kReplica, std::memory_order_release);
    // F8: a replica serves no replica; a hand-off still in flight is refused
    forgotten = TakePendingLocked([](const Pending&) { return true; });
  }
  forgotten.clear();
  if (hooks.stop_reaper) hooks.stop_reaper();
  // A blocking command dispatched before this point either registered already (and is ended here) or
  // registers later and is refused: DisconnectAll moves the registry to a new epoch (fix round 1).
  if (hooks.disconnect_blocked) hooks.disconnect_blocked(kErrUnblockedRoleChange);
  DropAllReplicas();
  if (old) old->Stop();  // shutdown + join: the only committer is gone
  // After the old client's last on_state, so a final callback of it cannot hide a down link.
  link_state_.store(ReplicaLinkState::kConnect, std::memory_order_release);
  SetReplicaOf(host + " " + std::to_string(port));
  StartClient(host, port);
  spdlog::info("REPLICAOF {}:{}: this node is now a replica", host, port);
  return true;
}

void ReplicationManager::StartClient(const std::string& host, uint16_t port) {
  std::shared_ptr<ReplClient> client = MakeClient();
  if (!client) return;
  {
    std::lock_guard lock(mu_);
    client_ = client;
  }
  client->Start(host, port);
}

// REPLICAOF NO ONE (D7): stop the client, then reload the oid hwm and persist the promoted identity on
// this thread. With the client joined nothing applies concurrently, so this thread is the replica's only
// committer, and the fence is still up. If either step fails the node stays a fenced replica of the same
// master (its client restarted) and the error is returned; only then does it unfence and act as a master.
Status ReplicationManager::BecomeMaster() {
  std::lock_guard role_lock(role_mu_);
  if (role() == ReplRole::kMaster) return Status::Ok();
  std::string host;
  uint16_t port = 0;
  {
    std::lock_guard lock(mu_);
    if (shut_down_) return Status::Ok();
    host = master_host_;
    port = master_port_;
  }
  bool mid_load = false;
  if (auto old = TakeClient()) {
    old->Stop();
    mid_load = old->stopped_mid_load();
  }
  if (Status st = RefuseHalfLoaded(mid_load); !st.ok()) {
    spdlog::warn("REPLICAOF NO ONE refused: a full synchronisation from {}:{} was loading", host, port);
    StartClient(host, port);  // its loop discards what is left of the load first (G1), then resyncs
    return st;
  }
  const uint64_t last = log_.last();
  const ReplIdentity promoted = Promote(identity(), last);
  Status st = options_.role.reinit_oids ? options_.role.reinit_oids() : Status::Ok();  // CF7
  if (st.ok()) st = PersistIdentity(storage_, promoted);
  if (!st.ok()) {
    spdlog::error("REPLICAOF NO ONE failed, still a replica of {}:{}: {}", host, port, st.ToString());
    StartClient(host, port);
    return st;
  }
  log_.FenceLocalWrites(false);
  {
    std::lock_guard lock(mu_);
    identity_ = promoted;
    master_host_.clear();
    master_port_ = 0;
    role_.store(ReplRole::kMaster, std::memory_order_release);
  }
  if (options_.role.start_reaper) options_.role.start_reaper();
  DropAllReplicas();  // sub-replicas must learn the new replid (Redis disconnectSlaves)
  SetReplicaOf("");
  spdlog::info("REPLICAOF NO ONE: this node is now a master, replication id {} from seq {}", promoted.replid,
               last + 1);
  return Status::Ok();
}

RoleInfo ReplicationManager::Role() const {
  RoleInfo r;
  r.offset = log_.last();
  std::shared_ptr<ReplClient> client;
  {
    std::lock_guard lock(mu_);
    r.role = role();
    r.host = master_host_;
    r.port = master_port_;
    client = client_;
  }
  if (r.role == ReplRole::kMaster) {
    r.replicas = Replicas();
    return r;
  }
  r.state = client ? client->state() : ReplicaLinkState::kConnect;
  r.offset_or_minus1 = r.state == ReplicaLinkState::kConnected ? static_cast<int64_t>(r.offset) : -1;
  return r;
}

ReplicationManager::LinkTimes ReplicationManager::Link() const {
  std::shared_ptr<ReplClient> client;
  {
    std::lock_guard lock(mu_);
    client = client_;
  }
  if (!client) return {};
  return {client->last_io_ms(), client->link_down_since_ms()};
}

ReplicationManager::SyncProgress ReplicationManager::Sync() const {
  std::shared_ptr<ReplClient> client;
  {
    std::lock_guard lock(mu_);
    client = client_;
  }
  if (!client) return {};
  return {client->state() == ReplicaLinkState::kSync, client->sync_read_bytes(), client->sync_last_io_ms(),
          client->loading_start_ms(), client->loaded_bytes()};
}

bool ReplicationManager::SameMaster(const std::string& host, uint16_t port) const {
  std::lock_guard lock(mu_);
  return role() == ReplRole::kReplica && EqualsIgnoreCase(host, master_host_) && port == master_port_;
}

// M7a D22 (M6b D7): promoting a half-loaded node is refused, decided here after the client stopped: it was
// stopped mid-load, or the loader's abort failed and the node is still loading or marked (G1).
Status ReplicationManager::RefuseHalfLoaded(bool stopped_mid_load) const {
  const Engine* engine = options_.role.engine;
  const bool partial = engine != nullptr && (engine->loading() || log_.load_incomplete());
  if (stopped_mid_load || partial) return Status::UserError(std::string(kErrLoading));
  return Status::Ok();
}

std::shared_ptr<ReplClient> ReplicationManager::TakeClient() {
  std::lock_guard lock(mu_);
  return std::exchange(client_, nullptr);
}

bool ReplicationManager::StaleRefusing() const {
  return role() == ReplRole::kReplica && !serve_stale_.load(std::memory_order_acquire) &&
         link_state_.load(std::memory_order_acquire) != ReplicaLinkState::kConnected;
}

// checkGoodReplicasStatus (replication.c:3460): replicas never refuse writes for lack of replicas.
bool ReplicationManager::GoodReplicasOk() const {
  const int need = min_replicas_to_write_.load(std::memory_order_acquire);
  if (role() == ReplRole::kReplica || need == 0 ||
      min_replicas_max_lag_.load(std::memory_order_acquire) == 0) {
    return true;
  }
  return GoodReplicaCount() >= need;
}

int ReplicationManager::GoodReplicaCount() const {
  const int64_t max_lag = min_replicas_max_lag_.load(std::memory_order_acquire);
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  std::lock_guard lock(mu_);
  int good = 0;
  for (const auto& s : senders_) {
    if (s->alive() && s->online() && (now - s->last_ack_ms()) / 1000 <= max_lag) ++good;
  }
  return good;
}

void ReplicationManager::OnConfig(const ConfigValues& v) {
  serve_stale_.store(v.replica_serve_stale_data, std::memory_order_release);
  min_replicas_to_write_.store(v.min_replicas_to_write, std::memory_order_release);
  min_replicas_max_lag_.store(v.min_replicas_max_lag, std::memory_order_release);
  key_save_delay_us_.store(v.rdb_key_save_delay, std::memory_order_relaxed);
}

void ReplicationManager::RefreshConfig(const std::function<ConfigValues()>& snapshot) {
  std::lock_guard lock(config_mu_);
  OnConfig(snapshot());
}

std::shared_ptr<ReplClient> ReplicationManager::MakeClient() {
  if (options_.role.engine == nullptr) return nullptr;  // no engine to apply through (unit tests)
  ReplClient::Callbacks cb;
  cb.identity = [this] { return identity(); };
  cb.persist_identity = [this](const ReplIdentity& id) { return PersistAndPublish(id); };
  cb.trim_backlog = options_.role.trim_backlog;
  cb.on_state = [this](ReplicaLinkState s) { link_state_.store(s, std::memory_order_release); };
  cb.publish_identity = [this](const ReplIdentity& id) {  // the load txn persisted it (M6b D5)
    std::lock_guard lock(mu_);
    identity_ = id;
  };
  cb.on_baseline_known = [this] { baseline_unknown_.store(false, std::memory_order_release); };
  ReplClient::ConfigSnapshotFn config = options_.role.config;
  if (!config) config = [] { return ConfigValues{}; };
  ReplClient::Options client_options = options_.client;
  client_options.baseline_unknown = baseline_unknown_.load(std::memory_order_acquire);
  return std::make_shared<ReplClient>(*options_.role.engine, log_, std::move(config), std::move(cb),
                                      client_options);
}

Status ReplicationManager::PersistAndPublish(const ReplIdentity& id) {
  if (Status st = PersistIdentity(storage_, id); !st.ok()) return st;
  std::lock_guard lock(mu_);
  identity_ = id;
  return Status::Ok();
}

void ReplicationManager::SetReplicaOf(const std::string& value) {
  if (options_.role.set_replicaof) options_.role.set_replicaof(value);
}

void ReplicationManager::DropAllReplicas() {
  std::vector<std::unique_ptr<ReplSender>> doomed;
  {
    std::lock_guard lock(mu_);
    doomed.swap(senders_);
  }
  for (auto& s : doomed) s->Stop();  // outside mu_: joins
}

uint64_t ReplicationManager::OldestNeeded() const {
  std::lock_guard lock(mu_);
  uint64_t oldest = kNoReplicaNeeds;
  for (const auto& s : senders_) {
    if (s->alive()) oldest = std::min(oldest, s->oldest_needed());
  }
  for (const auto& [id, p] : pending_) oldest = std::min(oldest, std::max<uint64_t>(p.next_seq, 1));
  return oldest;
}

void ReplicationManager::DropReplicasNeeding(uint64_t up_to) {
  std::vector<std::unique_ptr<ReplSender>> doomed;
  std::vector<Pending> forgotten;  // dropped outside mu_
  {
    std::lock_guard lock(mu_);
    const auto split = std::stable_partition(senders_.begin(), senders_.end(),
                                             [&](const auto& s) { return s->oldest_needed() > up_to; });
    std::move(split, senders_.end(), std::back_inserter(doomed));
    senders_.erase(split, senders_.end());
    forgotten =
        TakePendingLocked([&](const Pending& p) { return std::max<uint64_t>(p.next_seq, 1) <= up_to; });
  }
  for (auto& s : doomed) {  // outside mu_: joins
    spdlog::warn(
        "dropping replica {}:{}: it needs seq {}, but the backlog is trimmed through {}; it needs a "
        "full resynchronisation",
        s->peer_ip(), s->listening_port(), s->oldest_needed(), up_to);
    s->Stop();
  }
}

void ReplicationManager::TickLoop() {
  std::unique_lock lock(mu_);
  while (!shut_down_) {
    if (tick_cv_.wait_for(lock, kTick, [this] { return shut_down_; })) break;
    lock.unlock();
    Reap();
    lock.lock();
  }
}

// Joins senders whose link dropped and forgets hand-offs that never completed within repl-timeout
// (the client went away before its +CONTINUE was flushed).
void ReplicationManager::Reap() {
  const auto timeout = Timeout();
  const auto now = std::chrono::steady_clock::now();
  std::vector<std::unique_ptr<ReplSender>> dead;
  std::vector<Pending> expired;  // dropped outside mu_
  {
    std::lock_guard lock(mu_);
    const auto split =
        std::stable_partition(senders_.begin(), senders_.end(), [](const auto& s) { return s->alive(); });
    std::move(split, senders_.end(), std::back_inserter(dead));
    senders_.erase(split, senders_.end());
    expired = TakePendingLocked([&](const Pending& p) { return now - p.created > timeout; });
  }
  for (auto& s : dead) s->Stop();
  waits_.Prune();  // WAIT clients that timed out, were unblocked or went away
}

int64_t ReplicationManager::CountAcked(uint64_t seq) const { return CountAtLeast(OnlineAcks(), seq); }

std::vector<uint64_t> ReplicationManager::OnlineAcks() const {
  std::lock_guard lock(mu_);
  std::vector<uint64_t> acks;
  for (const auto& s : senders_) {
    if (s->alive() && s->online()) acks.push_back(s->acked());
  }
  return acks;
}

void ReplicationManager::AddWaiter(std::shared_ptr<BlockedClient> client, uint64_t seq, int64_t numreplicas) {
  waits_.Add(std::move(client), seq, numreplicas);
  OnAck();  // an ACK may have arrived between the caller's count and the Add
}

void ReplicationManager::OnAck() {
  if (waits_.size() == 0) return;
  for (auto& ready : waits_.Release(OnlineAcks())) {
    ready.client->Unblock(":" + std::to_string(ready.count) + "\r\n");  // outside mu_ and the list's lock
  }
}

std::string ReplicationManager::replid() const {
  std::lock_guard lock(mu_);
  return identity_.replid;
}

ReplIdentity ReplicationManager::identity() const {
  std::lock_guard lock(mu_);
  return identity_;
}

ReplicationManager::Counters ReplicationManager::counters() const {
  Counters c;
  c.sync_full = sync_full_.load(std::memory_order_relaxed);
  c.sync_partial_ok = sync_partial_ok_.load(std::memory_order_relaxed);
  c.sync_partial_err = sync_partial_err_.load(std::memory_order_relaxed);
  std::lock_guard lock(mu_);
  c.connected_replicas = LiveSendersLocked();
  return c;
}

std::vector<ReplicationManager::ReplicaInfo> ReplicationManager::Replicas() const {
  std::lock_guard lock(mu_);
  std::vector<ReplicaInfo> out;
  out.reserve(senders_.size());
  for (const auto& s : senders_) {
    out.push_back({s->peer_ip(), s->listening_port(), s->acked(), s->last_ack_ms(), s->alive(), s->online()});
  }
  return out;
}

uint64_t ReplicationManager::LiveSendersLocked() const {
  return static_cast<uint64_t>(
      std::count_if(senders_.begin(), senders_.end(), [](const auto& s) { return s->alive(); }));
}

std::vector<ReplicationManager::Pending> ReplicationManager::TakePendingLocked(
    const std::function<bool(const Pending&)>& pred) {
  std::vector<Pending> out;
  for (auto it = pending_.begin(); it != pending_.end();) {
    if (pred(it->second)) {
      out.push_back(std::move(it->second));
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
  return out;
}

size_t ReplicationManager::pending_count() const {
  std::lock_guard lock(mu_);
  return pending_.size();
}

}  // namespace larderkv::repl
