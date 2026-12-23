#include "server/flush_error_guard.h"

#include <spdlog/spdlog.h>

#include <cassert>

namespace larderkv {

void FlushErrorGuard::Configure(bool enabled, std::chrono::seconds after) {
  const std::lock_guard lock(mu_);
  enabled_ = enabled;
  after_ = after;
  Decide();
}

void FlushErrorGuard::Poll() {
  std::optional<FlushReading> r = options_.read ? options_.read() : std::nullopt;
  if (!r) return;
  const std::lock_guard lock(mu_);
  // Flushes installed before the first Poll move LASTSAVE to that Poll's time.
  if (r->installs > seen_installs_ && options_.now_unix) last_install_unix_ = options_.now_unix();
  seen_installs_ = r->installs;
  reading_ = std::move(*r);
  Decide();
}

int64_t FlushErrorGuard::LastInstallUnix() const {
  const std::lock_guard lock(mu_);
  return last_install_unix_;
}

void FlushErrorGuard::Decide() {
  const bool refusing = enabled_ && reading_.failing && reading_.failing_for >= after_;
  if (refusing == refusing_.load(std::memory_order_relaxed)) return;
  refusing_.store(refusing, std::memory_order_relaxed);
  if (refusing) {
    spdlog::error(
        "flushes have failed for {} s ({}), so the memtables and logs they keep grow: write commands are "
        "refused with MISCONF until a flush installs (stop-writes-on-flush-error)",
        std::chrono::duration_cast<std::chrono::seconds>(reading_.failing_for).count(), reading_.last_error);
  } else if (reading_.failing) {
    spdlog::warn("flushes still fail, but stop-writes-on-flush-error no longer refuses writes");
  } else {
    spdlog::warn("flushes install again: write commands are accepted again");
  }
}

FlushErrorGuard::State FlushErrorGuard::state() const {
  const std::lock_guard lock(mu_);
  return {reading_, refusing_.load(std::memory_order_relaxed)};
}

void FlushErrorGuard::Start() {
  assert(!thread_.joinable());
  {
    const std::lock_guard lock(mu_);
    stop_ = false;
  }
  thread_ = std::thread([this] { Loop(); });
}

void FlushErrorGuard::Stop() {
  {
    const std::lock_guard lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void FlushErrorGuard::Loop() {
  std::unique_lock lock(mu_);
  while (!stop_) {
    lock.unlock();
    Poll();
    lock.lock();
    cv_.wait_for(lock, options_.tick, [this] { return stop_; });
  }
}

}  // namespace larderkv
