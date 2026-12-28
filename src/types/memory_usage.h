#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "common/status.h"
#include "storage/storage.h"

// MEMORY USAGE: an estimate of the bytes a key takes in LarderKV's encoding (not Redis' RAM number).
namespace larderkv {

// A key whose walk reads at most this many elements is answered on the network worker; a longer one runs on
// the scan pool.
inline constexpr size_t kMemoryUsageInlineMax = 64;
// MEMORY USAGE's default SAMPLES (Redis OBJ_COMPUTE_SIZE_DEF_SAMPLES).
inline constexpr size_t kMemoryUsageDefaultSamples = 5;

// The estimate for `key` in `db`, or nullopt when it is missing or logically expired at now_ms.
//   key bytes + the stored metadata record (without a string's value) + the value's bytes (string), or, for a
//   collection, the element count in the metadata times the average encoded size of the first `samples`
//   elements in storage order (every element when samples is 0). An element counts its subkey (prefix, field)
//   and value; a zset member also counts its score-index entry (prefix, 8-byte score, member).
// Deterministic for a given key, samples and stored data. A set `cancel` is polled as ScanCancelPoll says;
// once set the walk stops with ScanCancelledStatus().
Result<std::optional<int64_t>> EstimateMemoryUsage(ReadView& view, uint8_t db, std::string_view key,
                                                   int64_t now_ms, size_t samples,
                                                   const std::atomic<bool>* cancel = nullptr);

// How many elements EstimateMemoryUsage would read for these arguments: 0 for a missing, expired or string
// key, else min(samples, element count) (the element count when samples is 0). One metadata read.
Result<size_t> MemoryUsageElementsToRead(ReadView& view, uint8_t db, std::string_view key, int64_t now_ms,
                                         size_t samples);

}  // namespace larderkv
