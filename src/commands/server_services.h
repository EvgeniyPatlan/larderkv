#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "encoding/key_codec.h"
#include "server/config.h"

namespace larderkv {

namespace cluster {
class ClusterManager;
}
namespace migrate {
class MigrationService;
}

class BlockingRegistry;
class ClientPause;
class ClientRegistry;
class CommandRegistry;
class CursorStore;
class Engine;
class KeyCountCache;
class OidAllocator;
class Replication;
class ScanExecutor;
class ScriptEngine;
class SlowLog;
class LatencyMonitor;
class SpecialKeyFilter;
class WatchRegistry;

// One attached replica as INFO lists it: "send_bulk" while a full sync transfers its snapshot, then "online".
struct ReplicaLine {
  std::string ip;
  int port = 0;
  uint64_t offset = 0;           // last REPLCONF ACK (a seq)
  int64_t lag_seconds = 0;       // now - last ACK
  std::string state = "online";  // "send_bulk" until the sender is online (offset and lag 0 then)
};

// What INFO's Replication, Keyspace `sequence` and sync counters show (M6a D16). Offsets are LarderKV seqs.
struct ReplicationStats {
  bool replica = false;
  std::string master_host;
  int master_port = 0;
  bool link_up = false;
  int64_t last_io_seconds_ago = -1;
  int64_t link_down_since_seconds = -1;  // -1 = never connected since REPLICAOF
  bool sync_in_progress = false;         // a full sync is being received (M6b D11)
  int64_t sync_total_bytes = 0;          // always 0: the snapshot size is unknown (server.c:6045)
  int64_t sync_read_bytes = 0;
  int64_t sync_last_io_seconds_ago = 0;
  uint64_t applied_seq = 0;
  uint64_t read_seq = 0;
  int replica_priority = 100;
  bool read_only = true;
  bool min_replicas_enabled = false;  // min-replicas-to-write and -max-lag both non-zero (D12)
  int good_replicas = 0;
  std::vector<ReplicaLine> replicas;
  std::string replid;
  std::string replid2;         // empty = unset (shown as 40 zeros)
  int64_t second_offset = -1;  // newest history end_seq + 1, or -1
  uint64_t master_offset = 0;  // the log's last seq
  uint64_t backlog_size_config = 0;
  bool backlog_active = true;  // false while repl-backlog-lazy keeps the log dormant
  uint64_t first_retained = 1;
  uint64_t histlen = 0;
  uint64_t sync_full = 0;
  uint64_t sync_partial_ok = 0;
  uint64_t sync_partial_err = 0;
};

struct ServerStats {
  ReplicationStats repl;
  std::string version;
  int64_t pid = 0;
  uint16_t tcp_port = 0;
  int64_t uptime_seconds = 0;
  int workers = 0;
  int maxclients = 0;
  uint64_t connected_clients = 0;
  uint64_t total_connections = 0;
  uint64_t total_commands = 0;
  std::string data_dir;
  std::string sync_mode;
  std::string storage_compression;  // "no", "lz4" or "zstd"
  // Entries in sstables, all CFs but the replog (dead ones until compaction drops them).
  uint64_t storage_keys = 0;
  uint64_t storage_tombstones = 0;
  uint64_t storage_flushes = 0;
  uint64_t storage_compactions = 0;
  uint64_t storage_compaction_pending = 0;  // work units waiting on the engine's compaction pool
  // L0 write admission: bytes the queued memtables hold, and how often (and how long) commits were paced.
  uint64_t storage_memtable_queue_bytes = 0;
  uint64_t storage_writes_throttled = 0;
  uint64_t storage_writes_blocked = 0;
  uint64_t storage_write_stall_us = 0;
  // Block cache: bytes charged for the nodes it holds, and how many.
  uint64_t storage_block_cache_bytes = 0;
  uint64_t storage_block_cache_entries = 0;
  uint64_t storage_block_cache_hits = 0;
  uint64_t storage_block_cache_misses = 0;
  // Per-column-family flush/compaction byte counters and level layout, in ColumnFamily order.
  struct CfIo {
    std::string name;
    uint64_t flush_bytes_written = 0;
    uint64_t compaction_bytes_read = 0;
    uint64_t compaction_bytes_written = 0;
    uint64_t user_bytes_written = 0;
    std::string levels;  // "L1=<tables>/<bytes>,L2=..." for the levels that exist
    std::vector<std::pair<std::string, uint64_t>> sched;  // INFO's cf_<name>_sched_<name> fields
  };
  std::vector<CfIo> storage_cf_io;
  // The value log and its id index, as (name, value) for INFO's storage_vlog_<name> fields.
  std::vector<std::pair<std::string, uint64_t>> storage_vlog;
  uint64_t background_compactions = 0;          // CompactionScheduler jobs completed
  uint64_t background_compaction_failures = 0;  // jobs given up after retries
  uint64_t expired_keys = 0;                    // removed by the active-expiry reaper
  uint64_t blocked_clients = 0;                 // clients waiting in a blocking command
  uint64_t lua_memory = 0;                      // bytes held by the Lua VM
  uint64_t cached_scripts = 0;
  uint64_t blocking_keys = 0;      // distinct keys with at least one blocked client
  uint64_t scan_jobs_running = 0;  // ScanExecutor jobs inside their run (issue #2)
  // INFO keyspace's db<N>:keys (issue #2): KeyCountCache's counts, all 0 before its first recount.
  std::array<uint64_t, encoding::kNumDatabases> db_keys{};
  bool loading = false;               // INFO loading (M6b D11)
  int64_t loading_start_time = 0;     // unix seconds
  uint64_t loading_loaded_bytes = 0;  // LOAD payload bytes applied
  int64_t loading_eta_seconds = 0;    // Redis's formula (server.c:5850), computed in App::Stats
  bool cluster_enabled = false;       // INFO # Cluster and redis_mode (M7a D25)
  // B1: the special-key filter behind blind SET (SpecialKeyFilter::state_name and counters).
  std::string blind_set_filter_state = "building";
  uint64_t blind_set_filter_keys = 0;
  uint64_t blind_set_filter_bytes = 0;
  uint64_t blind_set_filter_rebuilds = 0;  // completed SpecialKeyService rebuilds
  uint64_t blind_set_skipped_reads = 0;    // SET keys written without a pre-write read
  // Flushes (FlushErrorGuard's last reading) and whether stop-writes-on-flush-error refuses writes.
  bool flush_failing = false;
  int64_t flush_failing_seconds = 0;
  uint64_t flush_failures = 0;
  std::string flush_last_error;  // empty = none since the store opened
  bool flush_writes_stopped = false;
  int64_t last_save_unix = 0;  // rdb_last_save_time: the last installed flush, as LASTSAVE
};

// What command handlers may ask of the server. Implemented by App (Task 19) and
// by test::FakeServerServices.
class ServerServices {
 public:
  virtual ~ServerServices() = default;
  virtual Config& config() = 0;
  virtual const CommandRegistry& registry() const = 0;
  virtual ServerStats Stats() const = 0;
  virtual void ResetStats() = 0;
  virtual void RequestShutdown() = 0;              // must not block; the main thread performs the shutdown
  virtual Engine& engine() = 0;                    // data access for commands (Task 5)
  virtual OidAllocator& oids() = 0;                // collection object ids (M3 E1)
  virtual CursorStore& cursors() = 0;              // SCAN cursor table (Task 14)
  virtual BlockingRegistry& blocking() = 0;        // blocked clients (M4 F4)
  virtual WatchRegistry& watches() = 0;            // WATCH state (M5a G2)
  virtual ScriptEngine& scripts() = 0;             // EVAL / SCRIPT (M5b)
  virtual Replication& replication() = 0;          // role queries (M6a)
  virtual ClientPause& pause() = 0;                // CLIENT PAUSE (M7a D21)
  virtual cluster::ClusterManager* cluster() = 0;  // null unless cluster-enabled (M7a)
  virtual migrate::MigrationService* migration() = 0;  // null unless cluster-enabled (M7b)
  virtual SpecialKeyFilter& special_keys() = 0;        // blind SET (B1); fed by the storage hook
  virtual ScanExecutor& scans() = 0;                   // whole-keyspace scans off the workers (issue #2)
  virtual KeyCountCache& key_counts() = 0;             // DBSIZE's background count (issue #2)
  virtual LatencyMonitor& latency() = 0;               // LATENCY, fed by the connections' command timing
  virtual SlowLog& slowlog() = 0;                      // SLOWLOG, fed by the connections' command timing
  virtual ClientRegistry& clients() = 0;               // CLIENT LIST / INFO: every client connection
  // stop-writes-on-flush-error: flushes have failed for longer than its bound, so writes get MISCONF.
  virtual bool WritesStopped() const = 0;
  // LASTSAVE: unix seconds of the last memtable flush to install, the server's start before the first.
  virtual int64_t LastSaveUnix() const = 0;
};

}  // namespace larderkv
