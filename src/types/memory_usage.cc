#include "types/memory_usage.h"

#include <algorithm>
#include <limits>

#include "encoding/key_codec.h"
#include "encoding/key_layout.h"
#include "encoding/meta_codec.h"
#include "types/collection.h"
#include "types/scan.h"

namespace larderkv {
namespace {

using encoding::ValueType;

// Test-only: elements read by the walks on the calling thread (declared in the tests).
thread_local size_t t_elements_read = 0;

constexpr size_t kScoreBytes = 8;  // a zset member's raw score, and its score-index key's score

struct MetaRecord {
  encoding::Metadata meta;
  size_t record_size = 0;
  size_t payload_size = 0;  // a string's value bytes, inside the record
};

// The live meta record of the key, or nullopt when it is missing or expired.
Result<std::optional<MetaRecord>> LoadMeta(ReadView& view, uint8_t db, std::string_view key, int64_t now_ms) {
  auto raw = view.Get(ColumnFamily::kMeta, encoding::MetaKeyFor(db, key));
  if (!raw.ok()) {
    if (raw.status().IsNotFound()) return std::optional<MetaRecord>();
    return raw.status();
  }
  auto decoded = encoding::DecodeMetadata(*raw);
  if (!decoded.ok()) return decoded.status();
  if (decoded->meta.IsExpired(now_ms)) return std::optional<MetaRecord>();
  return std::optional<MetaRecord>(MetaRecord{decoded->meta, raw->size(), decoded->payload.size()});
}

Collection CollectionOf(uint8_t db, std::string_view key, const encoding::Metadata& meta) {
  return Collection{
      db, std::string(key), encoding::LayoutSlot(key), StoredObject{ObjectState::kLive, meta, {}}, true, {}};
}

// Sum of the encoded sizes of the first `limit` elements, and how many there were.
struct Sample {
  uint64_t bytes = 0;
  uint64_t count = 0;
};

Result<Sample> SampleElements(ReadView& view, const Collection& c, size_t limit,
                              const std::atomic<bool>* cancel) {
  const bool zset = c.obj.meta.type == ValueType::kZSet;
  const uint64_t prefix = c.Prefix().size();
  Sample s;
  Status st = ForEachElement(
      view, c,
      [&](std::string_view field, std::string_view value) {
        ++t_elements_read;
        s.bytes += prefix + field.size() + value.size();
        if (zset) s.bytes += prefix + kScoreBytes + field.size();
        return ++s.count < limit;
      },
      cancel);
  if (!st.ok()) return st;
  return s;
}

}  // namespace

size_t MemoryUsageElementsReadForTest() { return t_elements_read; }

Result<std::optional<int64_t>> EstimateMemoryUsage(ReadView& view, uint8_t db, std::string_view key,
                                                   int64_t now_ms, size_t samples,
                                                   const std::atomic<bool>* cancel) {
  auto meta = LoadMeta(view, db, key, now_ms);
  if (!meta.ok()) return meta.status();
  const auto& found = *meta;
  if (!found.has_value()) return std::optional<int64_t>();
  const encoding::Metadata& m = found->meta;
  const uint64_t payload = found->payload_size;
  // The record without a string's value (the value is added below, once).
  const uint64_t header = found->record_size - payload;
  uint64_t total = key.size() + header;
  if (!m.IsCollection()) {
    total += payload;
    return std::optional<int64_t>(static_cast<int64_t>(total));
  }
  const size_t limit = samples == 0 ? std::numeric_limits<size_t>::max() : samples;
  auto sample = SampleElements(view, CollectionOf(db, key, m), limit, cancel);
  if (!sample.ok()) return sample.status();
  if (sample->count > 0) total += sample->bytes * m.size / sample->count;
  return std::optional<int64_t>(static_cast<int64_t>(total));
}

Result<size_t> MemoryUsageElementsToRead(ReadView& view, uint8_t db, std::string_view key, int64_t now_ms,
                                         size_t samples) {
  auto meta = LoadMeta(view, db, key, now_ms);
  if (!meta.ok()) return meta.status();
  const auto& found = *meta;
  if (!found.has_value() || !found->meta.IsCollection()) return size_t{0};
  const uint64_t size = found->meta.size;
  return static_cast<size_t>(samples == 0 ? size : std::min<uint64_t>(samples, size));
}

}  // namespace larderkv
