#include "server/latency_monitor.h"

#include <algorithm>

namespace larderkv {

void LatencyMonitor::SetThresholdMs(int64_t ms) { threshold_ms_.store(ms, std::memory_order_relaxed); }

bool LatencyMonitor::Wants(int64_t ms) const {
  const int64_t threshold = threshold_ms_.load(std::memory_order_relaxed);
  return threshold > 0 && ms >= threshold;
}

void LatencyMonitor::Record(std::string_view event, int64_t unix_s, int64_t ms) {
  if (!Wants(ms)) return;
  std::lock_guard lock(mu_);
  auto it = series_.find(event);
  if (it == series_.end()) it = series_.emplace(std::string(event), Series{}).first;
  Series& s = it->second;
  s.max_ms = std::max(s.max_ms, ms);
  if (!s.samples.empty() && s.samples.back().first == unix_s) {  // the same second keeps its maximum
    s.samples.back().second = std::max(s.samples.back().second, ms);
    return;
  }
  if (s.samples.size() == kHistoryLen) s.samples.erase(s.samples.begin());
  s.samples.emplace_back(unix_s, ms);
}

std::vector<LatencyMonitor::Latest> LatencyMonitor::LatestAll() const {
  std::lock_guard lock(mu_);
  std::vector<Latest> out;
  for (const auto& [event, s] : series_) {
    if (s.samples.empty()) continue;
    out.push_back({event, s.samples.back().first, s.samples.back().second, s.max_ms});
  }
  return out;
}

std::vector<std::pair<int64_t, int64_t>> LatencyMonitor::History(std::string_view event) const {
  std::lock_guard lock(mu_);
  const auto it = series_.find(event);
  return it == series_.end() ? std::vector<std::pair<int64_t, int64_t>>{} : it->second.samples;
}

size_t LatencyMonitor::Reset(const std::vector<std::string>& events) {
  std::lock_guard lock(mu_);
  if (events.empty()) {
    const size_t n = series_.size();
    series_.clear();
    return n;
  }
  size_t n = 0;
  for (const std::string& e : events) n += series_.erase(e);
  return n;
}

LatencyEvents RouteLatencyEvents(bool fast_command, net::CommandTiming t) {
  return {fast_command ? LatencyMonitor::kFastCommandEvent : LatencyMonitor::kCommandEvent, t.total_us / 1000,
          t.worker_us / 1000};
}

}  // namespace larderkv
