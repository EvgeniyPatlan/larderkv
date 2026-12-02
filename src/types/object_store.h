#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "common/status.h"
#include "encoding/meta_codec.h"
#include "storage/storage.h"

// The object lifecycle shared by every type (spec §4.2-4.5). This is the only code that
// writes the meta and expire CFs, and it keeps the invariant:
//   meta.expire_ms != 0  <=>  an entry ExpireKeyFor(db, expire_ms, key) -> oid exists.
namespace larderkv {

// kLost: the meta record is listed but its value cannot be read (Status::ValueLost). Only the loaders told to
// tolerate it (LostPolicy::kTolerate) report it, and the caller then decides, per command, what a key that
// exists, is a string (collection records are far below the value separation threshold, only a string's can
// be separated) and has an unknown deadline and value allows. meta is a string without a deadline; live() is
// false, so a caller that does not look for lost() takes the key for a missing one.
enum class ObjectState : uint8_t { kMissing, kExpired, kLive, kLost };

// What a loader does with a key whose value is lost: fail with LostValueError (naming the key), or report
// kLost.
enum class LostPolicy : uint8_t { kError, kTolerate };

// The reply of a command that needs the value or the deadline of key and finds it lost.
Status LostValueError(std::string_view key);

struct StoredObject {
  ObjectState state = ObjectState::kMissing;
  encoding::Metadata meta;
  std::string payload;  // STRING value

  bool live() const { return state == ObjectState::kLive; }
  bool lost() const { return state == ObjectState::kLost; }
  // The key is there, whether or not anything of it can be read.
  bool exists() const { return live() || lost(); }
  bool IsString() const { return live() && meta.type == encoding::ValueType::kString; }
};

std::string ExpireValue(uint64_t oid);  // value of an expire-CF entry: big-endian oid (0 for strings)
bool DecodeExpireValue(std::string_view value, uint64_t* oid);  // M7b D2: false unless 8 bytes

// Reads (db, key). An object whose deadline is <= now_ms is reported as kExpired.
Result<StoredObject> LoadObject(ReadView& view, uint8_t db, std::string_view key, int64_t now_ms,
                                LostPolicy lost = LostPolicy::kError);
// For writers: like LoadObject, but an expired object is deleted in txn (with its expire
// entry and collection data) and reported as kMissing.
Result<StoredObject> LoadForWrite(WriteTxn& txn, uint8_t db, std::string_view key, int64_t now_ms,
                                  LostPolicy lost = LostPolicy::kError);
// Deletes meta, the expire entry (if any) and the collection data of the object. Given the meta of a lost
// object it deletes the meta record only: the expire entry it may have had names a deadline nobody can read,
// stays, and is dropped by the reaper when it falls due (the record it names no longer says that deadline).
Status DeleteObject(WriteTxn& txn, uint8_t db, std::string_view key, const encoding::Metadata& meta);
// Replaces `old` (from LoadForWrite) with a string. expire_ms is absolute; 0 = no expiry.
Status WriteString(WriteTxn& txn, uint8_t db, std::string_view key, std::string_view value, int64_t expire_ms,
                   const StoredObject& old);
// Changes the deadline of a live object (0 = persist) and moves its expire entry.
Status SetObjectExpire(WriteTxn& txn, uint8_t db, std::string_view key, const StoredObject& obj,
                       int64_t expire_ms);
// Moves the live object obj (loaded from src) to dst, which the caller made absent, with its
// expire entry. A collection keeps its oid; if src and dst hash to different slots its elements
// are copied to dst's slot prefix (O(size)), otherwise nothing but meta moves (O(1)).
Status MoveObject(WriteTxn& txn, uint8_t db, std::string_view src, std::string_view dst,
                  const StoredObject& obj);
// Rewrites the meta record of an object whose deadline is unchanged, or of a new object
// without one (a collection's size changed). The expire index is not touched.
Status PutObjectMeta(WriteTxn& txn, uint8_t db, std::string_view key, const encoding::Metadata& meta);
// Deletes the meta record and expire entry of a collection whose elements were all removed
// one by one. Unlike DeleteObject it writes no DeletePrefix tombstone (M3 plan E2).
Status DeleteEmptyObject(WriteTxn& txn, uint8_t db, std::string_view key, const encoding::Metadata& meta);
// For the expire reaper only (documented exception to "writers call LoadForWrite"): removes the
// index entry (db, expire_ms, key) without touching meta.
Status DeleteStaleExpireEntry(WriteTxn& txn, uint8_t db, std::string_view key, uint64_t expire_ms);

}  // namespace larderkv
