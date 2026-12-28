#pragma once
#include <cstdint>
#include <functional>
#include <istream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/status.h"

namespace larderkv {

// Defaults per spec §9.
struct ConfigValues {
  std::string bind = "127.0.0.1";
  uint16_t port = 6666;
  int workers = 0;  // 0 = number of CPUs
  std::string dir = "./data";
  std::string sync_mode = "interval";  // none | interval | full
  // M3 E6: compact the whole subkey/zscore CFs after this many collection deletes; 0 = never.
  // Until that compaction runs, iterating in a slot right after a very large collection was
  // deleted can be slow (dead subkeys are skipped one by one); with 0 that cost stays.
  uint64_t compaction_collection_deletes = 1000;
  // ...and only once the deleted elements are at least this fraction of the subkey CF's sstable keys
  // (0 = count alone). Stops a few big-CF rewrites for a CF that is mostly live.
  double compaction_collection_dead_ratio = 0.2;
  uint64_t sync_interval_us = 1'000'000;
  uint64_t block_cache_size = 4ULL << 30;
  // B10: 256 MB, not 64 MB: fewer, larger flushes cut the CPU per write. Memory stays bounded by
  // memtable_queue_max_memory below rather than by the queue count.
  uint64_t memtable_size = 256ULL << 20;
  // B10: the most memory the queued (sealed, not yet flushed) memtables may hold together; writes throttle
  // from 3/4 of it and block at it, as at 3/4 of l0_stall_threshold memtables and at that count (0 = count
  // only; at least 2 x memtable_size when set; startup only).
  uint64_t memtable_queue_max_memory = 2ULL << 30;
  // M8: TidesDB merge trigger (flush-tier tables) and write backpressure threshold; see StorageOptions.
  // Raised from TidesDB's 4 and 16, which stalled every writer while a merge rewrote a large level.
  // 64, not 32: a list workload's meta rewrite holds both merge threads long enough for the replog's
  // flush tier to reach 16 tables. The queue band throttles from 3/4 of it (48 memtables), the flush-tier
  // band from 1/2. Both derive from this one count, so the count cannot also bound queued memtable memory
  // (64 x 256 MB = 16 GB): memtable_queue_max_memory does that.
  int l1_file_count_trigger = 8;
  int l0_stall_threshold = 64;
  // Size of a TidesDB btree node (4kb-64kb; the default is TidesDB's own, so nothing changes unless set) and
  // the first level whose tables are compressed (0 = every level; the flush tier is level 1). Both are
  // applied to every column family at open.
  uint64_t btree_block_size = 4096;
  int compression_start_level = 0;
  // B1: a plain SET may skip its pre-write read of a key the special-key filter says never was a
  // collection or had a TTL (runtime; "no" makes every SET read, as before).
  bool blind_set = true;
  // B3: each TidesDB memtable keeps a whole-key bloom (1/64 of memtable-size, at least 64 KB) so a point
  // read skips the memtables that cannot hold its key (startup only).
  bool memtable_bloom = true;
  // After Redis's stop-writes-on-bgsave-error: once TidesDB's flushes have failed for longer than
  // stop_writes_on_flush_error_after seconds (0 = at once), write commands other than DEL, UNLINK, FLUSHDB
  // and FLUSHALL answer MISCONF until a flush installs. A failed flush keeps its memtable and log and so does
  // every newer one, so without it memory and logs grow for as long as flushes fail (runtime).
  bool stop_writes_on_flush_error = true;
  int64_t stop_writes_on_flush_error_after = 60;
  std::string requirepass;  // empty = no AUTH required
  int maxclients = 10000;
  int64_t busy_reply_threshold_ms = 5000;  // busy-reply-threshold / lua-time-limit (M5b)
  uint64_t client_query_buffer_limit = 1ULL << 30;
  // SLOWLOG (Redis 7.2 names and defaults; runtime): commands taking at least this many microseconds are
  // logged (0 = every command, -1 = none), and the log keeps the newest slowlog-max-len of them.
  int64_t slowlog_log_slower_than = 10000;
  int64_t slowlog_max_len = 128;
  // LATENCY (Redis 7.2, runtime): events (command, fast-command, LarderKV's network-worker) taking at least
  // this many milliseconds are recorded; 0 = the monitor is off.
  int64_t latency_monitor_threshold = 0;
  std::string compression = "lz4";  // no | lz4 | zstd (startup only)
  std::string loglevel = "notice";  // debug | verbose | notice | warning
  std::string logfile;              // empty = stderr
  // Replication (M6a D15, D19, D12).
  std::string replicaof;          // "" = master; else "<host> <port>" (startup only)
  std::string masterauth;         // never logged; CONFIG GET returns it like requirepass does
  std::string masteruser;         // AUTH <user> <pass> when set
  bool replica_read_only = true;  // only "yes" accepted in M6a (D12)
  uint64_t repl_backlog_size = 1ULL << 30;
  int64_t repl_backlog_ttl = 3600;  // seconds, 0 = never trim by age
  bool repl_backlog_lazy = true;  // no replog records until a replica or migration needs them (startup only)
  int64_t repl_timeout = 60;      // seconds, min 1
  std::string replica_announce_ip;  // REPLCONF ip-address
  int replica_announce_port = 0;    // 0 = use port
  int replica_priority = 100;       // shown in INFO only
  // Replication, M6b.
  bool replica_serve_stale_data = true;  // replica-serve-stale-data (M6b D8)
  int min_replicas_to_write = 0;         // min-replicas-to-write (D12)
  int min_replicas_max_lag = 10;         // min-replicas-max-lag, seconds (D12)
  int key_load_delay = 0;                // hidden test knob: us per key a replica loads (D14)
  int rdb_key_save_delay = 0;            // hidden test knob: us per key a master streams (D14)

  // Cluster (M7a).
  bool cluster_enabled = false;  // cluster-enabled (D19): startup-only, db 0 only, roles from the controller

  // Slot migration (M7b D17, Kvrocks names and defaults); runtime, read before every chunk.
  int64_t migrate_sequence_gap = 10000;  // migrate-sequence-gap: replog lag that starts the fence
  int migrate_batch_size_kb = 16;        // migrate-batch-size-kb: IMPORTDATA chunk size
  int migrate_batch_rate_limit_mb = 16;  // migrate-batch-rate-limit-mb: MiB/s of chunk bytes
  int migrate_delay_ms = 0;  // hidden test knob (D25): holds a job in its snapshot phase and fence

  // Whole-keyspace scans (issue #2): the pool's threads and how many jobs may wait for one (startup only).
  uint64_t scan_threads = 2;
  uint64_t scan_queue_max = 64;
  // DBSIZE's cached count is recounted once it is older than this and keys were written since (runtime).
  int64_t dbsize_max_age_ms = 60000;
  // A plain DBSIZE after writes waits for an exact recount when the last one took at most this long (0 =
  // never by this rule; dbsize-max-age-ms 0 always waits) (runtime).
  int64_t dbsize_exact_under_ms = 100;
  // While writes continue, DBSIZE's counts are recounted in the background, at most this percent of the
  // time: the next recount waits (100 - pct) / pct times the last one's duration after it ended, and at most
  // one starts per second (0 = off) (runtime).
  int64_t dbsize_auto_recount_pct = 10;

  // Hidden test knob (issue #2): enables DEBUG PARK <ms>, which parks the call off its worker and replies +OK
  // after <ms> from another thread (startup only).
  bool debug_park_command = false;
  // Hidden test knob (issue #2): microseconds every whole-keyspace scan loop sleeps per entry, so a few
  // thousand keys make a scan that lasts seconds (startup only; 0 = off).
  int scan_key_delay_us = 0;
};

class Config {
 public:
  using Pairs = std::vector<std::pair<std::string, std::string>>;

  Status LoadFile(const std::string& path);                // Redis-style "name value" lines
  Status ApplyArgs(const std::vector<std::string>& args);  // {"--port", "7000", ...}
  // Reads LARDERKV_REQUIREPASS (spec §9: secrets may come from the environment). Values are
  // validated like the config file's; never logged. An empty variable counts as unset (fail-safe:
  // an unexpanded ${PASS} must never disable auth); its name is appended to *ignored if non-null.
  Status ApplyEnv(const std::function<const char*(const char*)>& getenv_fn,
                  std::vector<std::string>* ignored = nullptr);
  Status Set(std::string_view name, std::string_view value, bool at_runtime);
  // All-or-nothing. On failure *failed_name (if non-null) names the offending option.
  Status SetMany(const Pairs& pairs, bool at_runtime, std::string* failed_name);
  Pairs Get(std::string_view pattern) const;  // case-insensitive glob, sorted by name
  Status Rewrite() const;                     // rewrites the loaded file with current values
  ConfigValues Snapshot() const;
  std::string file_path() const;
  // M6b D13: called after every successful Set/SetMany/LoadFile, outside the lock, with the new values.
  // Never called on failure. Set it before the Config is shared between threads.
  void SetOnChange(std::function<void(const ConfigValues&)> fn) { on_change_ = std::move(fn); }

 private:
  Status LoadLocked(std::istream& in, const std::string& path, ConfigValues* applied);
  std::function<void(const ConfigValues&)> on_change_;
  mutable std::shared_mutex mu_;
  mutable std::mutex rewrite_mu_;
  ConfigValues values_;
  std::string file_path_;
};

}  // namespace larderkv
