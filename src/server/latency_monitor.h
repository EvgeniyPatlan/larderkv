#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "net/command_observer.h"

namespace larderkv {

// Redis' latency monitor (latency.c): per event, the last 160 per-second samples (a second keeps its
// maximum) and the all-time maximum. Off while the threshold (latency-monitor-threshold, milliseconds) is 0.
// One per server. Wants() reads one atomic, so a fast command never takes the mutex. Thread-safe.
class LatencyMonitor {
 public:
  static constexpr size_t kHistoryLen = 160;  // LATENCY_TS_LEN
  static constexpr std::string_view kCommandEvent = "command";
  static constexpr std::string_view kFastCommandEvent = "fast-command";
  static constexpr std::string_view kNetworkWorkerEvent = "network-worker";  // LarderKV-only

  struct Latest {
    std::string event;
    int64_t unix_s = 0;
    int64_t latest_ms = 0;
    int64_t max_ms = 0;
  };

  void SetThresholdMs(int64_t ms);                                  // 0 (or less) = off
  bool Wants(int64_t ms) const;                                     // on and ms >= the threshold
  void Record(std::string_view event, int64_t unix_s, int64_t ms);  // ignored unless Wants(ms)
  std::vector<Latest> LatestAll() const;                            // sorted by event name
  std::vector<std::pair<int64_t, int64_t>> History(
      std::string_view event) const;  // {unix_s, ms}, oldest first
  // Forgets the named events (all of them when empty); returns how many existed.
  size_t Reset(const std::vector<std::string>& events);

 private:
  struct Series {
    std::vector<std::pair<int64_t, int64_t>> samples;  // oldest first, at most kHistoryLen
    int64_t max_ms = 0;
  };

  std::atomic<int64_t> threshold_ms_{0};
  mutable std::mutex mu_;
  std::map<std::string, Series, std::less<>> series_;
};

// Which latency events a finished command feeds, and with how many milliseconds (spec "The duration
// rule"): `command` or `fast-command` (kCmdFast) get the whole duration, `network-worker` the time the
// command held its network thread.
struct LatencyEvents {
  std::string_view command_event;
  int64_t command_ms = 0;
  int64_t worker_ms = 0;  // fed to kNetworkWorkerEvent
};
LatencyEvents RouteLatencyEvents(bool fast_command, net::CommandTiming t);

}  // namespace larderkv
