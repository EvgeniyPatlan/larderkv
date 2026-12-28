#include "server/scan_executor.h"

#include <spdlog/spdlog.h>

#include <exception>
#include <utility>

namespace larderkv {

ScanExecutor::ScanExecutor(size_t threads, size_t max_queued, std::function<void()> wake_waiters)
    : max_queued_(max_queued), wake_waiters_(std::move(wake_waiters)) {
  threads_.reserve(threads);
  for (size_t i = 0; i < threads; ++i) threads_.emplace_back([this] { WorkerLoop(); });
}

ScanExecutor::~ScanExecutor() { Stop(); }

bool ScanExecutor::Submit(Job job) {
  if (!job.cancel) job.cancel = std::make_shared<std::atomic<bool>>(false);
  {
    std::lock_guard l(mu_);
    if (refusing_ || queue_.size() >= max_queued_) return false;
    queue_.push_back(std::move(job));
  }
  work_cv_.notify_one();
  return true;
}

void ScanExecutor::WorkerLoop() {
  std::unique_lock l(mu_);
  for (;;) {
    work_cv_.wait(l, [this] { return stopping_ || !queue_.empty(); });
    if (queue_.empty()) return;  // stopping_
    Job job = std::move(queue_.front());
    queue_.pop_front();
    const bool cancelled = job.cancel->load(std::memory_order_acquire);  // e.g. its client left while queued
    const uint64_t ticket = next_ticket_++;
    if (!cancelled) running_.emplace(ticket, job.cancel);
    l.unlock();
    try {
      if (!cancelled) {
        job.run();
      } else if (job.on_dropped) {
        job.on_dropped();
      }
    } catch (const std::exception& e) {
      spdlog::error("scan job failed: {}", e.what());
    } catch (...) {
      spdlog::error("scan job failed with an unknown exception");
    }
    job = Job{};  // its captures go before the barrier may return
    l.lock();
    if (!cancelled) {
      running_.erase(ticket);
      idle_cv_.notify_all();
    }
  }
}

void ScanExecutor::CancelAllAndWait() {
  CancelInline();  // first: it never waits
  std::deque<Job> dropped;
  uint64_t cutoff = 0;
  {
    std::lock_guard l(mu_);
    dropped.swap(queue_);
    for (Job& j : dropped) j.cancel->store(true, std::memory_order_release);
    for (auto& [ticket, flag] : running_) flag->store(true, std::memory_order_release);
    cutoff = next_ticket_;
  }
  if (wake_waiters_) wake_waiters_();  // a job waiting for the gate re-checks its flag (ruling R6)
  for (Job& j : dropped) {
    try {
      if (j.on_dropped) j.on_dropped();
    } catch (const std::exception& e) {
      spdlog::error("dropping a scan job failed: {}", e.what());
    } catch (...) {
      spdlog::error("dropping a scan job failed with an unknown exception");
    }
  }
  dropped.clear();
  std::unique_lock l(mu_);
  idle_cv_.wait(l, [&] { return running_.empty() || running_.begin()->first >= cutoff; });
}

void ScanExecutor::Stop() {
  const std::lock_guard stop(stop_mu_);
  {
    std::lock_guard l(mu_);
    if (refusing_) return;  // stopped already: App resets the engine wake_waiters_ reaches after the first
    refusing_ = true;
  }
  RefuseInline();
  CancelAllAndWait();
  {
    std::lock_guard l(mu_);
    stopping_ = true;
  }
  work_cv_.notify_all();
  for (std::thread& t : threads_) {
    if (t.joinable()) t.join();
  }
}

ScanExecutor::InlineRegistration::InlineRegistration(InlineRegistration&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), id_(other.id_) {}

ScanExecutor::InlineRegistration& ScanExecutor::InlineRegistration::operator=(
    InlineRegistration&& other) noexcept {
  if (this != &other) {
    Reset();
    owner_ = std::exchange(other.owner_, nullptr);
    id_ = other.id_;
  }
  return *this;
}

ScanExecutor::InlineRegistration::~InlineRegistration() { Reset(); }

void ScanExecutor::InlineRegistration::Reset() {
  if (owner_ != nullptr) std::exchange(owner_, nullptr)->UnregisterInline(id_);
}

ScanExecutor::InlineRegistration ScanExecutor::RegisterInline(std::shared_ptr<std::atomic<bool>> flag) {
  std::lock_guard l(inline_mu_);
  if (inline_refusing_ || load_pending_ > 0) flag->store(true, std::memory_order_release);
  const uint64_t id = next_inline_++;
  inline_.emplace(id, std::move(flag));
  return InlineRegistration(this, id);
}

void ScanExecutor::UnregisterInline(uint64_t id) {
  std::lock_guard l(inline_mu_);
  inline_.erase(id);
}

void ScanExecutor::CancelInline() {
  std::lock_guard l(inline_mu_);
  for (auto& [id, flag] : inline_) flag->store(true, std::memory_order_release);
}

void ScanExecutor::RaiseLoadPending() {
  std::lock_guard l(inline_mu_);
  ++load_pending_;
}

void ScanExecutor::DropLoadPending() {
  std::lock_guard l(inline_mu_);
  --load_pending_;
}

void ScanExecutor::RefuseInline() {
  std::lock_guard l(inline_mu_);
  inline_refusing_ = true;  // under the same lock as the sweep: no registration slips between
  for (auto& [id, flag] : inline_) flag->store(true, std::memory_order_release);
}

bool ScanExecutor::inline_refused() const {
  std::lock_guard l(inline_mu_);
  return inline_refusing_;
}

size_t ScanExecutor::running() const {
  std::lock_guard l(mu_);
  return running_.size();
}

bool ScanExecutor::stopped() const {
  std::lock_guard l(mu_);
  return refusing_;
}

}  // namespace larderkv
