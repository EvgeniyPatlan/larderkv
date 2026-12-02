#pragma once
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include "common/status.h"
#include "storage/column_family.h"

// The engine boundary (spec §3.1). Everything above storage/ talks only to these
// interfaces; TidesStorage and InMemoryStorage implement them and must pass the
// same contract suite (tests/contract).
namespace larderkv {

inline constexpr size_t kMaxRangeBoundSize = 256;  // TidesDB TDB_MAX_RANGE_BOUND_SIZE
// TidesDB reserves at most 32 distinct range intervals per commit. TidesStorage sends this many
// distinct DeletePrefix/DeleteRange calls per transaction to the engine as native range deletes and
// materialises the rest as point deletes, leaving headroom below the engine's table.
inline constexpr size_t kMaxNativeRangeDeletes = 30;

struct IterOptions {
  std::string lower;  // inclusive; empty = from the first key
  std::string upper;  // exclusive; empty = to the last key
  // false: read stored blocks without looking them up in, pinning them from or adding them to the block
  // cache, for a one-pass bulk scan that would otherwise evict the hot set and leave the cached blocks'
  // memory owned by its (long-lived, mostly idle) thread. Results are the same; storages without a
  // cache ignore it.
  bool fill_cache = true;
  // false: an entry whose value cannot be read (see Status::ValueLost) fails the positioning call that
  // reaches it, with that status. true: the iterator stops on it as on any entry, key() is its key,
  // value() is empty and value_lost() is true; a caller that sets this checks value_lost() before it
  // reads value(), since an empty value can also be a real one.
  bool tolerate_lost_values = false;
};

// A new Iterator is unpositioned (Valid() == false) until a Seek* call.
// key()/value() require Valid().
// Empty targets: Seek("") behaves as SeekToFirst(); SeekForPrev("") returns OK with Valid() == false.
// Reaching the end is not an error: positioning calls return OK and Valid() turns false.
// key()/value() remain valid until the next positioning call. An Iterator must be
// destroyed before the ReadView/WriteTxn that created it.
// Cost: TidesStorage enforces the bounds over an unbounded engine iterator, so the call that leaves
// the range (the last Next()/Seek(), or Prev()/SeekForPrev() below `lower`) can step over every
// deleted-but-not-yet-compacted key beyond that bound: O(dead keys past the bound) until compaction
// physically drops them.
class Iterator {
 public:
  virtual ~Iterator() = default;
  virtual Status SeekToFirst() = 0;                         // first key >= lower
  virtual Status SeekToLast() = 0;                          // last key < upper
  virtual Status Seek(std::string_view target) = 0;         // first key >= target
  virtual Status SeekForPrev(std::string_view target) = 0;  // last key <= target
  virtual Status Next() = 0;                                // InvalidArgument if !Valid()
  virtual Status Prev() = 0;                                // InvalidArgument if !Valid()
  virtual bool Valid() const = 0;
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  // Valid() and the entry's value could not be read (IterOptions::tolerate_lost_values).
  virtual bool value_lost() const { return false; }
};

class ReadView {
 public:
  virtual ~ReadView() = default;
  // NotFound when absent; InvalidArgument for an empty key; ValueLost when the key is there but its value
  // cannot be read.
  virtual Result<std::string> Get(ColumnFamily cf, std::string_view key) = 0;
  virtual Result<std::unique_ptr<Iterator>> NewIterator(ColumnFamily cf, IterOptions opts = {}) = 0;
};

// Buffered operations take effect in program order, for reads inside the
// transaction and at commit.
// BeginRead views and WriteTxn reads observe commits made after the view/transaction
// was created (read-committed); BeginSnapshot views never do. An Iterator reflects the
// data as of its creation or newer - callers must not rely on either.
// Savepoints: use unique names (re-using a live name is unspecified). RollbackToSavepoint(s) undoes the
// writes made after s and drops the savepoints taken after s; s itself stays (standard SQL), so it can be
// rolled back to again and must still be released.
// ReleaseSavepoint(s) forgets s without undoing anything: the writes made since s stay, and the savepoints
// taken before or after s remain usable. Release savepoints that are no longer needed: TidesDB finds a
// savepoint by name with a linear scan, so every Savepoint/RollbackToSavepoint/ReleaseSavepoint call is
// O(live savepoints) there.
// Reads observe this transaction's own buffered writes. Destroying an unfinished
// transaction rolls it back. After Commit/Rollback every call returns InvalidArgument.
class WriteTxn : public ReadView {
 public:
  virtual Status Put(ColumnFamily cf, std::string_view key, std::string_view value) = 0;
  virtual Status Delete(ColumnFamily cf, std::string_view key) = 0;
  // Any number of DeletePrefix/DeleteRange calls may be buffered in one transaction.
  // O(1) to write (O(keys in range) past kMaxNativeRangeDeletes distinct ranges).
  // prefix: 1..kMaxRangeBoundSize bytes. A later Put in the same transaction under the prefix survives.
  virtual Status DeletePrefix(ColumnFamily cf, std::string_view prefix) = 0;
  // Deletes [lo, hi). lo: 1..256 bytes; hi: 0..256 bytes, empty = to the end; lo < hi.
  virtual Status DeleteRange(ColumnFamily cf, std::string_view lo, std::string_view hi) = 0;
  virtual Status Savepoint(std::string_view name) = 0;
  virtual Status RollbackToSavepoint(std::string_view name) = 0;  // NotFound if unknown
  virtual Status ReleaseSavepoint(std::string_view name) = 0;     // NotFound if unknown
  virtual Status Commit() = 0;
  virtual Status Rollback() = 0;
  // Reports that key would have been rewritten with the bytes it already holds: nothing reaches
  // storage, but a transaction that tracks its writes (RecordingTxn, for WATCH) counts it as one.
  virtual void NoteRewrite(ColumnFamily /*cf*/, std::string_view /*key*/) {}
  // Tells a transaction that tracks its range deletes (RecordingTxn) how many elements the one issued
  // just before deletes. Storage itself ignores it.
  virtual void HintRangeElements(uint64_t /*n*/) {}
};

// B1: told about every Put to ColumnFamily::kMeta, after the key validated and before the engine buffers
// it, whatever the transaction later does (commit, rollback, savepoint rollback). Called on the writer's
// thread; must be cheap, never block and never call the Storage.
class MetaPutHook {
 public:
  virtual ~MetaPutHook() = default;
  virtual void OnMetaPut(std::string_view meta_key, std::string_view value) noexcept = 0;
};

// ReadViews and WriteTxns must be destroyed before the Storage that created them.
class Storage {
 public:
  virtual ~Storage() = default;
  virtual Result<std::unique_ptr<WriteTxn>> BeginWrite() = 0;     // read-committed
  virtual Result<std::unique_ptr<ReadView>> BeginRead() = 0;      // latest committed data
  virtual Result<std::unique_ptr<ReadView>> BeginSnapshot() = 0;  // frozen point in time
  // Installs the hook (null = none). Call before the first BeginWrite whose transaction may Put meta;
  // each WriteTxn reads it once at BeginWrite. A decorator forwards to the storage that executes the Puts.
  virtual void SetMetaPutHook(MetaPutHook* hook) = 0;
};

}  // namespace larderkv
