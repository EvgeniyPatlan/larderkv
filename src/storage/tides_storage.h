#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "storage/compactor.h"
#include "storage/storage.h"

namespace larderkv {

enum class SyncMode : uint8_t { kNone, kInterval, kFull };

enum class Compression : uint8_t { kNone, kLz4, kZstd };
std::string_view CompressionName(Compression c);  // "no", "lz4", "zstd"

struct CfStats {
  uint64_t total_keys = 0;        // in sstables (not the memtable)
  uint64_t total_tombstones = 0;  // point + range tombstones in sstables
  uint64_t compaction_count = 0;
  int l1_file_count_trigger = 0;                 // as configured on the family
  int dividing_level_offset = 0;                 // as configured on the family
  uint64_t flush_bytes_written = 0;              // on-disk bytes flushes wrote to L1
  uint64_t compaction_bytes_read = 0;            // on-disk input bytes of compactions
  uint64_t compaction_bytes_written = 0;         // on-disk output bytes of compactions
  uint64_t user_bytes_written = 0;               // logical key+value bytes committed
  std::vector<std::pair<int, uint64_t>> levels;  // (sstables, bytes) for L1..Ln, existing levels only
  size_t btree_block_size = 0;                   // as configured on the family
  int compression_start_level = 0;               // as configured on the family
  // The engine's background compaction scheduler for this family (tidesdb_cf_stats_t's sched_* fields), as
  // (name, value): the claim, what the scheduler ticks did with it, and the jobs it queued and ran.
  std::vector<std::pair<std::string, uint64_t>> sched = {};
};

// The value log and its in-memory id index (tidesdb_db_stats_t's vlog_* fields). The index holds one 48-byte
// bucket per value still in a segment, dead values in a segment that is not yet retired included.
struct VlogStats {
  uint64_t file_size = 0;
  uint64_t value_count = 0;   // index entries
  uint64_t stored_bytes = 0;  // on-disk bytes of the indexed values
  uint64_t live_bytes = 0;    // on-disk bytes the live sstables reference
  uint64_t dead_bytes = 0;
  uint64_t segment_count = 0;
  uint64_t segments_retired = 0;
  uint64_t index_capacity = 0;
  uint64_t index_tombstones = 0;
  uint64_t index_resizes = 0;
  uint64_t index_resize_us_max = 0;
  uint64_t purge_passes = 0;
  uint64_t purge_us_max = 0;
  uint64_t purge_hold_us_max = 0;
  // Reclaim jobs on the engine's compaction pool: one queued or running at a time.
  uint64_t gc_active = 0;
  uint64_t gc_queued = 0;
  uint64_t gc_finished = 0;
  uint64_t gc_running_us = 0;  // how long the running one has run, 0 when none is
  uint64_t gc_us_last = 0;
  uint64_t gc_us_max = 0;
  // Compactions empty a mostly dead segment by rewriting its live values ("respill") as they carry
  // them. bytes_written counts every append, these rewrites included.
  uint64_t bytes_written = 0;
  uint64_t segments_drainable = 0;
  uint64_t drainable_live_bytes = 0;  // what those rewrites still have to copy
  uint64_t respill_values = 0;
  uint64_t respill_bytes = 0;
  uint64_t respill_us = 0;
  uint64_t respill_read_us = 0;    // reading the stored block
  uint64_t respill_append_us = 0;  // appending the copy
  uint64_t respill_lock_us = 0;    // waiting for the index lock that every value read takes
};

struct StorageStats {
  std::array<CfStats, kColumnFamilyCount> cf{};
  uint64_t flush_count = 0;
  uint64_t compaction_count = 0;
  uint64_t compaction_pending =
      0;  // work units (merge jobs, reclaims) waiting on the engine's compaction pool
  int immutable_memtables = 0;
  size_t immutable_memtable_bytes = 0;  // what the queued memtables held when sealed
  uint64_t writes_throttled = 0;        // commits L0 admission made dwell
  uint64_t writes_blocked = 0;          // commits L0 admission made wait for the queue to drain
  uint64_t write_stall_us = 0;          // total time commits were held in L0 admission
  size_t block_cache_bytes = 0;         // what the block cache charges for the nodes it holds
  size_t block_cache_entries = 0;       // nodes the block cache holds
  uint64_t block_cache_hits = 0;        // block cache lookups served from the cache
  uint64_t block_cache_misses = 0;      // block cache lookups that went to disk
  uint64_t family_config_updates = 0;   // config updates Open issued to existing families
  VlogStats vlog;
};

// Whether TidesDB's flushes install (tidesdb-flush-failing-stats.patch). A flush that fails keeps its
// memtable and its log, and every newer one waits behind it, until a retry installs.
struct FlushHealth {
  bool failing = false;
  uint64_t failing_us = 0;  // how long they have failed, 0 while they install
  uint64_t failures = 0;    // failed flushes since the store opened, each retry counted
  // The last failure as "<description> (<TidesDB code>)", kept after flushes install again; empty for none.
  std::string last_error;
  uint64_t installs = 0;  // flushes installed since the store opened
};

struct StorageOptions {
  std::string path;
  SyncMode sync_mode = SyncMode::kInterval;
  uint64_t sync_interval_us = 1'000'000;
  size_t block_cache_size = 0;  // 0 = engine default
  size_t memtable_size = 0;     // 0 = engine default
  int flush_threads = 0;        // 0 = engine default
  int compaction_threads = 0;   // 0 = engine default
  // M8: flush-tier tables per family that trigger a merge, and the backlog (unflushed memtables, or
  // flush-tier tables) at which commits are throttled from half and blocked at the full value.
  // TidesDB's defaults (4, 16) throttle every writer while a merge rewrites a large level. 0 = default.
  int l1_file_count_trigger = 0;
  int l0_stall_threshold = 0;
  // Size of a btree node in bytes (0 = engine default, 4096) and the first level whose tables are
  // compressed (0 = every level, the flush tier being level 1). Applied to every family at open.
  size_t btree_block_size = 0;
  int compression_start_level = 0;
  Compression compression = Compression::kLz4;
  // A whole-key bloom in front of each memtable's skip list (TidesDB memtable_whole_key_bloom): point reads
  // skip the memtables that cannot hold the key. Costs 1/64 of memtable_size per memtable, at least 64 KB.
  bool memtable_bloom = false;
  // B10: byte budget for the queued (sealed, unflushed) memtables (TidesDB memtable_l0_queue_max_bytes):
  // commits throttle from 3/4 of it and block at it. 0 = the count limit alone. A non-zero value under
  // 2 x memtable_size is raised to that, so one sealed memtable never blocks writers on its own.
  size_t memtable_queue_max_bytes = 0;
  // Size at which the value log seals a segment (TidesDB vlog_segment_size; 0 = engine default, 256 MiB). A
  // reclaim needs two segments and a segment's worth of dead bytes, so tests shrink it to make one happen.
  size_t vlog_segment_size = 0;
};

// Storage backed by TidesDB. The only module that touches the TidesDB C API.
// Thread safety: BeginWrite/BeginRead/BeginSnapshot/Backup/Checkpoint/Compact/Stats may be
// called concurrently from multiple threads (the engine is thread-safe; the background
// compaction scheduler calls Compact from its own thread while transactions run). Each returned
// WriteTxn/ReadView/Iterator is single-threaded: use it from one thread at a time,
// and destroy it before this object. WriteTxn::Commit and Checkpoint run concurrently: TidesDB's
// commit gate keeps every commit atomic across memtable rotations, forced ones included. A commit
// with native range deletes may wait for room in the engine's shared range-hold table.
class TidesStorage final : public Storage, public Compactor {
 public:
  // Busy("... locked ...") when another handle or process holds the directory.
  static Result<std::unique_ptr<TidesStorage>> Open(const StorageOptions& options);
  ~TidesStorage() override;
  TidesStorage(const TidesStorage&) = delete;
  TidesStorage& operator=(const TidesStorage&) = delete;

  Result<std::unique_ptr<WriteTxn>> BeginWrite() override;
  Result<std::unique_ptr<ReadView>> BeginRead() override;
  Result<std::unique_ptr<ReadView>> BeginSnapshot() override;
  void SetMetaPutHook(MetaPutHook* hook) override;

  Status Backup(const std::string& dir);  // consistent, directly-openable copy
  Status Checkpoint() override;           // flush + fsync WAL/vlog/manifest

  Compression compression() const;  // what Open applied (kNone if this build lacks the algorithm)
  // Synchronous whole-CF compaction; drops data covered by range tombstones. Busy if a
  // compaction already holds the CF.
  Status Compact(ColumnFamily cf) override;
  Result<StorageStats> Stats();
  Result<FlushHealth> ReadFlushHealth();    // the db-level stats call alone, without Stats()'s per-family one
  size_t memtable_queue_max_bytes() const;  // the byte budget Open applied, after the clamp (0 = none)

 private:
  struct Impl;
  explicit TidesStorage(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace larderkv
