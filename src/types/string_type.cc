#include "types/string_type.h"

#include <cmath>
#include <limits>

#include "common/number_format.h"
#include "common/string_util.h"
#include "encoding/key_codec.h"
#include "types/errors.h"
#include "types/object_store.h"

namespace larderkv {
namespace {

using Condition = SetOptions::Condition;

Status WrongType() { return Status::UserError(std::string(kErrWrongType)); }

// B1: a key that never was a collection or had a TTL is missing or a plain string without one, and for
// both the read path's write set is the same: the string's meta record (WriteString deletes no expire
// entry for a TTL-less string and drops collection data only for a collection), so reading is skipped.
bool SkipRead(const SpecialKeyFilter* special, uint8_t db, std::string_view key) {
  return special != nullptr && special->SkipReadAllowed(encoding::MetaKeyFor(db, key));
}

}  // namespace

Result<std::optional<std::string>> StringGet(ReadView& view, uint8_t db, std::string_view key,
                                             int64_t now_ms) {
  auto obj = LoadObject(view, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (!obj->live()) return std::optional<std::string>();
  if (!obj->IsString()) return WrongType();
  return std::optional<std::string>(std::move(obj->payload));
}

Status StringSet(WriteTxn& txn, uint8_t db, std::string_view key, std::string_view value,
                 const SetOptions& opts, int64_t now_ms, SetResult* out) {
  *out = SetResult{};
  if (opts.condition == Condition::kAlways && !opts.get && !opts.keep_ttl &&
      !(opts.expire_ms != 0 && opts.expire_ms <= now_ms) && SkipRead(opts.special, db, key)) {
    out->written = true;
    out->read_skipped = true;
    return WriteString(txn, db, key, value, opts.expire_ms, StoredObject{});
  }
  // A lost old value is replaced like any other: only what the command reads of it (GET, KEEPTTL) fails.
  auto old = LoadForWrite(txn, db, key, now_ms, LostPolicy::kTolerate);
  if (!old.ok()) return old.status();
  if (old->lost() && (opts.get || opts.keep_ttl)) return LostValueError(key);
  if (opts.get && old->live()) {
    if (!old->IsString()) return WrongType();
    out->old_value = old->payload;
  }
  if ((opts.condition == Condition::kIfMissing && old->exists()) ||
      (opts.condition == Condition::kIfExists && !old->exists())) {
    return Status::Ok();
  }
  out->written = true;
  const int64_t expire_ms = opts.keep_ttl ? (old->live() ? old->meta.expire_ms : 0) : opts.expire_ms;
  if (expire_ms != 0 && expire_ms <= now_ms) {  // EXAT/PXAT in the past: set, then already expired
    return old->exists() ? DeleteObject(txn, db, key, old->meta) : Status::Ok();
  }
  return WriteString(txn, db, key, value, expire_ms, *old);
}

Result<std::optional<std::string>> StringGetDel(WriteTxn& txn, uint8_t db, std::string_view key,
                                                int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (!obj->live()) return std::optional<std::string>();
  if (!obj->IsString()) return WrongType();
  if (Status st = DeleteObject(txn, db, key, obj->meta); !st.ok()) return st;
  return std::optional<std::string>(std::move(obj->payload));
}

Result<bool> StringMultiSet(WriteTxn& txn, uint8_t db, const std::vector<KeyValue>& pairs,
                            bool only_if_none_exist, int64_t now_ms, const SpecialKeyFilter* special,
                            size_t* skipped_reads) {
  if (skipped_reads != nullptr) *skipped_reads = 0;
  if (only_if_none_exist) {
    for (const auto& [key, value] : pairs) {
      auto obj = LoadForWrite(txn, db, key, now_ms, LostPolicy::kTolerate);
      if (!obj.ok()) return obj.status();
      if (obj->exists()) return false;
    }
  }
  for (const auto& [key, value] : pairs) {
    if (!only_if_none_exist && SkipRead(special, db, key)) {
      if (Status st = WriteString(txn, db, key, value, 0, StoredObject{}); !st.ok()) return st;
      if (skipped_reads != nullptr) ++*skipped_reads;
      continue;
    }
    auto old = LoadForWrite(txn, db, key, now_ms, LostPolicy::kTolerate);
    if (!old.ok()) return old.status();
    if (Status st = WriteString(txn, db, key, value, 0, *old); !st.ok()) return st;
  }
  return true;
}

Result<std::vector<std::optional<std::string>>> StringMultiGet(ReadView& view, uint8_t db,
                                                               const std::vector<std::string_view>& keys,
                                                               int64_t now_ms) {
  std::vector<std::optional<std::string>> out;
  out.reserve(keys.size());
  for (std::string_view key : keys) {
    auto obj = LoadObject(view, db, key, now_ms);
    if (!obj.ok()) return obj.status();
    out.push_back(obj->IsString() ? std::optional<std::string>(std::move(obj->payload)) : std::nullopt);
  }
  return out;
}

Result<std::optional<std::string>> StringGetEx(WriteTxn& txn, uint8_t db, std::string_view key,
                                               const GetExResolver& resolve, int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (!obj->live()) return std::optional<std::string>();
  if (!obj->IsString()) return WrongType();
  auto change = resolve();
  if (!change.ok()) return change.status();
  Status st;
  if (change->kind == GetExChange::Kind::kSetExpire) {
    st = change->expire_ms <= now_ms ? DeleteObject(txn, db, key, obj->meta)
                                     : SetObjectExpire(txn, db, key, *obj, change->expire_ms);
  } else if (change->kind == GetExChange::Kind::kPersist && obj->meta.expire_ms != 0) {
    st = SetObjectExpire(txn, db, key, *obj, 0);
  }
  if (!st.ok()) return st;
  return std::optional<std::string>(std::move(obj->payload));
}

Result<int64_t> StringAppend(WriteTxn& txn, uint8_t db, std::string_view key, std::string_view tail,
                             int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (obj->live() && !obj->IsString()) return WrongType();
  if (obj->payload.size() + tail.size() > kMaxStringSize)
    return Status::UserError(std::string(kErrStringTooLong));
  std::string value = std::move(obj->payload);
  value.append(tail);
  const int64_t expire_ms = obj->live() ? obj->meta.expire_ms : 0;
  if (Status st = WriteString(txn, db, key, value, expire_ms, *obj); !st.ok()) return st;
  return static_cast<int64_t>(value.size());
}

Result<int64_t> StringSetRange(WriteTxn& txn, uint8_t db, std::string_view key, int64_t offset,
                               std::string_view value, int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (obj->live() && !obj->IsString()) return WrongType();
  std::string current = std::move(obj->payload);
  if (value.empty()) return static_cast<int64_t>(current.size());
  if (static_cast<uint64_t>(offset) + value.size() > kMaxStringSize) {
    return Status::UserError(std::string(kErrStringTooLong));
  }
  const size_t end = static_cast<size_t>(offset) + value.size();
  if (current.size() < end) current.resize(end, '\0');
  current.replace(static_cast<size_t>(offset), value.size(), value);
  const int64_t expire_ms = obj->live() ? obj->meta.expire_ms : 0;
  if (Status st = WriteString(txn, db, key, current, expire_ms, *obj); !st.ok()) return st;
  return static_cast<int64_t>(current.size());
}

std::string_view RedisRange(std::string_view s, int64_t start, int64_t end) {
  const auto len = static_cast<int64_t>(s.size());
  if (start < 0 && end < 0 && start > end) return {};
  if (start < 0) start += len;
  if (end < 0) end += len;
  if (start < 0) start = 0;
  if (end < 0) end = 0;
  if (end >= len) end = len - 1;
  if (start > end || len == 0) return {};
  return s.substr(static_cast<size_t>(start), static_cast<size_t>(end - start + 1));
}

Result<int64_t> StringIncrBy(WriteTxn& txn, uint8_t db, std::string_view key, int64_t delta, int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (obj->live() && !obj->IsString()) return WrongType();
  int64_t value = 0;
  if (obj->live() && !ParseInt64(obj->payload, &value)) return Status::UserError(std::string(kErrNotInteger));
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  if ((delta < 0 && value < 0 && delta < kMin - value) || (delta > 0 && value > 0 && delta > kMax - value)) {
    return Status::UserError(std::string(kErrOverflow));
  }
  value += delta;
  const int64_t expire_ms = obj->live() ? obj->meta.expire_ms : 0;
  if (Status st = WriteString(txn, db, key, std::to_string(value), expire_ms, *obj); !st.ok()) return st;
  return value;
}

Result<std::string> StringIncrByFloat(WriteTxn& txn, uint8_t db, std::string_view key, long double delta,
                                      int64_t now_ms) {
  auto obj = LoadForWrite(txn, db, key, now_ms);
  if (!obj.ok()) return obj.status();
  if (obj->live() && !obj->IsString()) return WrongType();
  long double value = 0;
  if (obj->live() && !ParseLongDouble(obj->payload, &value))
    return Status::UserError(std::string(kErrNotFloat));
  value += delta;
  if (std::isnan(value) || std::isinf(value)) return Status::UserError(std::string(kErrNanOrInfinity));
  std::string text = FormatLongDouble(value);
  const int64_t expire_ms = obj->live() ? obj->meta.expire_ms : 0;
  if (Status st = WriteString(txn, db, key, text, expire_ms, *obj); !st.ok()) return st;
  return text;
}

}  // namespace larderkv
