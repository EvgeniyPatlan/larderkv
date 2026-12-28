#include "server/slowlog.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace larderkv {
namespace {

constexpr std::string_view kRedactedArg = "(redacted)";

// Redis slowlogCreateEntry's argument folding, after redactClientCommandArgument's replacements.
std::vector<std::string> TruncateArgs(const std::vector<std::string>& argv,
                                      const std::vector<size_t>& secrets) {
  const size_t argc = std::min(argv.size(), SlowLog::kMaxArgc);
  std::vector<std::string> out;
  out.reserve(argc);
  for (size_t j = 0; j < argc; ++j) {
    if (argc != argv.size() && j == argc - 1) {
      out.push_back("... (" + std::to_string(argv.size() - argc + 1) + " more arguments)");
    } else if (std::binary_search(secrets.begin(), secrets.end(), j)) {
      out.emplace_back(kRedactedArg);
    } else if (argv[j].size() > SlowLog::kMaxArgLen) {
      out.push_back(argv[j].substr(0, SlowLog::kMaxArgLen) + "... (" +
                    std::to_string(argv[j].size() - SlowLog::kMaxArgLen) + " more bytes)");
    } else {
      out.push_back(argv[j]);
    }
  }
  return out;
}

}  // namespace

void SlowLog::Configure(int64_t slower_than_us, int64_t max_len) {
  std::lock_guard lock(mu_);
  slower_than_.store(slower_than_us, std::memory_order_relaxed);
  max_len_.store(std::max<int64_t>(max_len, 0), std::memory_order_relaxed);
  TrimLocked(static_cast<size_t>(max_len_.load(std::memory_order_relaxed)));
}

bool SlowLog::Wants(int64_t duration_us) const {
  const int64_t threshold = slower_than_.load(std::memory_order_relaxed);
  return threshold >= 0 && duration_us >= threshold;
}

void SlowLog::Add(int64_t unix_s, int64_t duration_us, const std::vector<std::string>& argv, std::string peer,
                  std::string name) {
  Add(unix_s, duration_us, argv, {}, std::move(peer), std::move(name));
}

void SlowLog::Add(int64_t unix_s, int64_t duration_us, const std::vector<std::string>& argv,
                  const std::vector<size_t>& secret_indexes, std::string peer, std::string name) {
  SlowLogEntry e{
      0, unix_s, duration_us, TruncateArgs(argv, secret_indexes), std::move(peer), std::move(name)};
  std::lock_guard lock(mu_);
  e.id = next_id_++;
  entries_.push_front(std::move(e));
  TrimLocked(static_cast<size_t>(max_len_.load(std::memory_order_relaxed)));
}

std::vector<SlowLogEntry> SlowLog::Get(int64_t count) const {
  std::lock_guard lock(mu_);
  const size_t n = count < 0 ? entries_.size() : std::min(entries_.size(), static_cast<size_t>(count));
  return {entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(n)};
}

size_t SlowLog::Len() const {
  std::lock_guard lock(mu_);
  return entries_.size();
}

void SlowLog::Reset() {
  std::lock_guard lock(mu_);
  entries_.clear();
}

void SlowLog::TrimLocked(size_t max_len) {
  while (entries_.size() > max_len) entries_.pop_back();
}

}  // namespace larderkv
