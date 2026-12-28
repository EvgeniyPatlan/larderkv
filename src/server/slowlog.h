#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace larderkv {

// One SLOWLOG entry, in Redis 7.2's reply order.
struct SlowLogEntry {
  uint64_t id = 0;
  int64_t unix_s = 0;
  int64_t duration_us = 0;
  std::vector<std::string> args;  // already truncated (32 args, 128 bytes each) and redacted
  std::string peer;               // "ip:port"
  std::string name;               // CLIENT SETNAME, "" if none
};

// The server's slow log (Redis slowlog.c): the newest slowlog-max-len commands that took at least
// slowlog-log-slower-than microseconds. One per server. Wants() reads two atomics, so a fast command never
// takes the mutex; Add/Get/Len/Reset/Configure take it. Thread-safe.
class SlowLog {
 public:
  static constexpr size_t kMaxArgc = 32;     // SLOWLOG_ENTRY_MAX_ARGC
  static constexpr size_t kMaxArgLen = 128;  // SLOWLOG_ENTRY_MAX_STRING
  static constexpr int64_t kDefaultSlowerThan = 10000;
  static constexpr int64_t kDefaultMaxLen = 128;

  // slower_than < 0 turns logging off, 0 logs every command. Shrinking max_len drops the oldest entries.
  void Configure(int64_t slower_than_us, int64_t max_len);
  bool Wants(int64_t duration_us) const;
  // Applies Redis' truncation: more than 32 args keep 31 and end with "... (N more arguments)"; an arg over
  // 128 bytes keeps 128 and gets "... (N more bytes)". Ids start at 0 and keep growing across Reset.
  void Add(int64_t unix_s, int64_t duration_us, const std::vector<std::string>& argv, std::string peer,
           std::string name);
  // The same, with the arguments at `secret_indexes` (ascending; SecretArgIndexes) logged as "(redacted)":
  // redacted before truncation, so no prefix of a secret survives, and without copying the whole argv.
  void Add(int64_t unix_s, int64_t duration_us, const std::vector<std::string>& argv,
           const std::vector<size_t>& secret_indexes, std::string peer, std::string name);
  std::vector<SlowLogEntry> Get(int64_t count) const;  // newest first; count < 0 = all
  size_t Len() const;
  void Reset();

 private:
  void TrimLocked(size_t max_len);

  std::atomic<int64_t> slower_than_{kDefaultSlowerThan};
  std::atomic<int64_t> max_len_{kDefaultMaxLen};
  mutable std::mutex mu_;
  std::deque<SlowLogEntry> entries_;  // newest at the front
  uint64_t next_id_ = 0;
};

}  // namespace larderkv
