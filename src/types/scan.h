#pragma once
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/status.h"
#include "encoding/meta_codec.h"
#include "storage/storage.h"
#include "types/scan_position.h"

// Keyspace iteration (SCAN/KEYS/RANDOMKEY) over the db's contiguous meta range (D1).
namespace larderkv {

struct ScanFilter {
  std::optional<std::string_view> pattern;  // nullopt = everything; Redis: set unless exactly "*"
  std::optional<encoding::ValueType> type;  // nullopt = any type
  bool match_nothing = false;               // unknown TYPE name: Redis 7.2 returns no keys
};

struct ScanPage {
  std::vector<std::string> keys;
  std::string next_position;  // last examined meta key; empty = iteration finished
};

// Positions `it` at the first entry strictly after `pos` (empty key = the first entry); a
// truncated position steps past the key matching its size and digest (see CursorStore).
Status SeekPast(Iterator& it, const ScanPosition& pos);

std::optional<encoding::ValueType> TypeFromName(std::string_view name);
// Examines up to `count` meta entries of db strictly after `position` (empty key = from the
// start). For a truncated position it first walks the keys starting with the saved prefix and
// starts after the one matching full_size and digest, or at the prefix if none does; those
// walked entries are neither counted nor returned.
Status ScanKeys(ReadView& view, uint8_t db, const ScanPosition& position, size_t count,
                const ScanFilter& filter, int64_t now_ms, ScanPage* out);
// Entries between polls of a cancel flag by the whole-keyspace loops (issue #2).
inline constexpr size_t kCancelCheckEvery = 1024;
// Hidden test knob scan-key-delay-us (issue #2): with us > 0 every whole-keyspace loop (MatchingKeys,
// CountKeys, CountKeysChunk, the digest walk) sleeps `us` before each entry and polls its cancel flag after
// it, so a few thousand keys make a scan that lasts seconds. Process-wide: App sets it once at startup, when
// configured. The inline paths (MULTI, Lua, DEBUG DIGEST-SLOTS) sleep too, under the engine gate; acceptable
// for a hidden, test-only knob.
inline std::atomic<int> g_scan_key_delay_us{0};
inline void SetScanKeyDelayUs(int us) { g_scan_key_delay_us.store(us, std::memory_order_relaxed); }
// A whole-keyspace loop's step before entry n: true once `cancel` (may be null) is set. Polls before every
// kCancelCheckEvery-th entry, the first included, or before every entry while the delay is on.
inline bool ScanCancelPoll(size_t n, const std::atomic<bool>* cancel) {
  if (const int us = g_scan_key_delay_us.load(std::memory_order_relaxed); us > 0) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
  } else if (n % kCancelCheckEvery != 0) {
    return false;
  }
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}
// Live keys of db matching pattern. A set `cancel` is polled as ScanCancelPoll says; once set the loop stops
// with ScanCancelledStatus().
Status MatchingKeys(ReadView& view, uint8_t db, std::string_view pattern, int64_t now_ms,
                    std::vector<std::string>* out, const std::atomic<bool>* cancel = nullptr);
// Slotless RANDOMKEY: live keys examined per call (kvrocks redis_db.h RANDOM_KEY_SCAN_LIMIT).
inline constexpr size_t kRandomKeyBatch = 60;
// RANDOMKEY gives up (nil) after this many attempts, each examining at most kRandomKeyMaxSkip meta entries:
// a long run of expired, unreaped keys must not stall the worker.
inline constexpr int kRandomKeyAttempts = 100;
inline constexpr size_t kRandomKeyMaxSkip = 1024;
// A random live key of db; nullopt if db has none (or after the caps above). Slotted: the first live key from
// a random slot on, wrapping around; each attempt starts at a fresh random slot.
// Slotless (no slot to seek to; kvrocks Database::RandomKey): one of the next
// kRandomKeyBatch live keys after the user key `cursor` (empty = from the first), from the first key when
// none follows; the caller passes the key the previous call returned.
Result<std::optional<std::string>> RandomKey(ReadView& view, uint8_t db, int64_t now_ms, uint64_t random,
                                             std::string_view cursor = {});

struct ElementPage {
  std::vector<std::string> items;  // fields, or field/value pairs flattened when with_values
  std::string next_position;       // last examined subkey; empty = iteration finished
};

// HSCAN/SSCAN: examines up to `count` elements of the collection whose subkey prefix is
// `prefix`, strictly after `position` (empty key = from the first). Fields not matching
// `pattern` are examined (counted) but not returned.
Status ScanElements(ReadView& view, std::string_view prefix, const ScanPosition& position, size_t count,
                    std::optional<std::string_view> pattern, bool with_values, ElementPage* out);

}  // namespace larderkv
