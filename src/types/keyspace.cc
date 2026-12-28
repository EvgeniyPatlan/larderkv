#include "types/keyspace.h"

#include "encoding/key_codec.h"
#include "encoding/meta_codec.h"
#include "exec/scan_barrier.h"
#include "types/errors.h"
#include "types/object_store.h"
#include "types/scan.h"

namespace larderkv {

Result<int64_t> DeleteKeys(WriteTxn& txn, uint8_t db, const std::vector<std::string_view>& keys,
                           int64_t now_ms) {
  int64_t deleted = 0;
  for (std::string_view key : keys) {
    auto obj = LoadForWrite(txn, db, key, now_ms, LostPolicy::kTolerate);
    if (!obj.ok()) return obj.status();
    if (!obj->exists()) continue;  // a lost key exists: its record goes, whatever it held
    if (Status st = DeleteObject(txn, db, key, obj->meta); !st.ok()) return st;
    ++deleted;
  }
  return deleted;
}

Result<int64_t> CountExisting(ReadView& view, uint8_t db, const std::vector<std::string_view>& keys,
                              int64_t now_ms) {
  int64_t n = 0;
  for (std::string_view key : keys) {
    auto obj = LoadObject(view, db, key, now_ms, LostPolicy::kTolerate);
    if (!obj.ok()) return obj.status();
    if (obj->exists()) ++n;
  }
  return n;
}

Result<std::string> TypeOf(ReadView& view, uint8_t db, std::string_view key, int64_t now_ms) {
  auto obj = LoadObject(view, db, key, now_ms, LostPolicy::kTolerate);
  if (!obj.ok()) return obj.status();
  return obj->exists() ? std::string(encoding::TypeName(obj->meta.type)) : std::string("none");
}

Status FlushDb(WriteTxn& txn, uint8_t db) {
  for (ColumnFamily cf : kKeyspaceCfs) {
    if (Status st = txn.DeletePrefix(cf, encoding::DbPrefix(db)); !st.ok()) return st;
  }
  return Status::Ok();
}

Status FlushAll(WriteTxn& txn) {
  for (ColumnFamily cf : kKeyspaceCfs) {
    if (Status st = txn.DeleteRange(cf, encoding::DbPrefix(0), encoding::DbPrefix(encoding::kNumDatabases));
        !st.ok()) {
      return st;
    }
  }
  return Status::Ok();
}

Result<uint64_t> CountKeys(ReadView& view, uint8_t db, int64_t now_ms, const std::atomic<bool>* cancel) {
  IterOptions range{encoding::DbPrefix(db), encoding::DbPrefix(static_cast<uint8_t>(db + 1))};
  range.tolerate_lost_values = true;  // a key whose value is lost is a key: its deadline cannot be told
  auto it = view.NewIterator(ColumnFamily::kMeta, std::move(range));
  if (!it.ok()) return it.status();
  uint64_t n = 0;
  Status st = (*it)->SeekToFirst();
  for (size_t i = 0; st.ok() && (*it)->Valid(); st = (*it)->Next(), ++i) {
    if (ScanCancelPoll(i, cancel)) return ScanCancelledStatus();
    if ((*it)->value_lost()) {
      ++n;
      continue;
    }
    auto meta = encoding::DecodeMetadata((*it)->value());
    if (!meta.ok()) return meta.status();
    if (!meta->meta.IsExpired(now_ms)) ++n;
  }
  if (!st.ok()) return st;
  return n;
}

Status CountKeysChunk(ReadView& view, std::string_view after, size_t max_entries, int64_t now_ms,
                      const std::atomic<bool>* cancel, CountChunk* out) {
  *out = CountChunk{};
  IterOptions range{encoding::DbPrefix(0), encoding::DbPrefix(encoding::kNumDatabases)};
  range.tolerate_lost_values = true;
  auto it = view.NewIterator(ColumnFamily::kMeta, std::move(range));
  if (!it.ok()) return it.status();
  Status st = after.empty() ? (*it)->SeekToFirst() : (*it)->Seek(std::string(after) + '\0');
  size_t n = 0;
  for (; st.ok() && (*it)->Valid() && n < max_entries; st = (*it)->Next(), ++n) {
    if (ScanCancelPoll(n, cancel)) return ScanCancelledStatus();
    out->last_key = std::string((*it)->key());
    bool live = true;
    if (!(*it)->value_lost()) {
      auto meta = encoding::DecodeMetadata((*it)->value());
      if (!meta.ok()) return meta.status();
      live = !meta->meta.IsExpired(now_ms);
    }
    if (live) ++out->counts[encoding::MetaKeyDb(out->last_key)];
  }
  if (!st.ok()) return st;
  out->done = !(*it)->Valid();
  return Status::Ok();
}

namespace {

// Redis 7.2 expireGenericCommand condition checks; current == 0 means no deadline (infinite).
bool ConditionHolds(const ExpireCondition& c, int64_t current, int64_t when) {
  if (c.nx && current != 0) return false;
  if (c.xx && current == 0) return false;
  if (c.gt && (current == 0 || when <= current)) return false;
  if (c.lt && current != 0 && when >= current) return false;
  return true;
}

}  // namespace

Result<int64_t> SetKeyExpire(WriteTxn& txn, uint8_t db, std::string_view key, int64_t when_ms,
                             const ExpireCondition& cond, int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms, LostPolicy::kTolerate);
  if (!obj.ok()) return obj.status();
  if (obj->lost()) {
    // A deadline in the past removes the key whatever it held. Any other needs the record it is written into
    // (the value is in it), and a condition needs the deadline it compares with: both are lost.
    const bool plain = !cond.nx && !cond.xx && !cond.gt && !cond.lt;
    if (!plain || when_ms > now_ms) return LostValueError(key);
    if (Status st = DeleteObject(txn, db, key, obj->meta); !st.ok()) return st;
    return int64_t{1};
  }
  if (!obj->live() || !ConditionHolds(cond, obj->meta.expire_ms, when_ms)) return int64_t{0};
  const Status st = when_ms <= now_ms ? DeleteObject(txn, db, key, obj->meta)
                                      : SetObjectExpire(txn, db, key, *obj, when_ms);
  if (!st.ok()) return st;
  return int64_t{1};
}

Result<int64_t> KeyTtlMs(ReadView& view, uint8_t db, std::string_view key, bool absolute, int64_t now_ms) {
  auto obj = LoadObject(view, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (!obj->live()) return int64_t{-2};
  if (obj->meta.expire_ms == 0) return int64_t{-1};
  const int64_t v = absolute ? obj->meta.expire_ms : obj->meta.expire_ms - now_ms;
  return v < 0 ? int64_t{0} : v;
}

Result<int64_t> PersistKey(WriteTxn& txn, uint8_t db, std::string_view key, int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (!obj->live() || obj->meta.expire_ms == 0) return int64_t{0};
  if (Status st = SetObjectExpire(txn, db, key, *obj, 0); !st.ok()) return st;
  return int64_t{1};
}

Result<int64_t> RenameKey(WriteTxn& txn, uint8_t db, std::string_view src, std::string_view dst, bool nx,
                          int64_t now_ms) {
  auto from = LoadForWrite(txn, db, src, now_ms, LostPolicy::kTolerate);
  if (!from.ok()) return from.status();
  if (!from->exists()) return Status::UserError(std::string(kErrNoSuchKey));
  if (src == dst) return int64_t{nx ? 0 : 1};
  if (from->lost()) return LostValueError(src);  // there is nothing to move
  auto to = LoadForWrite(txn, db, dst, now_ms, LostPolicy::kTolerate);
  if (!to.ok()) return to.status();
  if (to->exists()) {  // a lost dst is replaced like any other
    if (nx) return int64_t{0};
    if (Status st = DeleteObject(txn, db, dst, to->meta); !st.ok()) return st;
  }
  if (Status st = MoveObject(txn, db, src, dst, *from); !st.ok()) return st;
  return int64_t{1};
}

}  // namespace larderkv
