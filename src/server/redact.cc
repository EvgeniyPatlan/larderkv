#include "server/redact.h"

#include <algorithm>
#include <cstdint>

#include "common/string_util.h"

namespace larderkv {
namespace {

bool IsSecretConfig(std::string_view name) {
  return EqualsIgnoreCase(name, "requirepass") || EqualsIgnoreCase(name, "masterauth") ||
         EqualsIgnoreCase(name, "masteruser");
}

void MarkFrom(size_t first, size_t size, std::vector<size_t>& out) {
  for (size_t i = first; i < size; ++i) out.push_back(i);
}

// Redis helloCommand's option walk; an unknown option is stepped over rather than ending the walk, so a
// later AUTH is still found.
void MarkHello(const std::vector<std::string>& argv, std::vector<size_t>& out) {
  int64_t ignored = 0;
  const size_t first = argv.size() >= 2 && ParseInt64(argv[1], &ignored) ? 2 : 1;
  for (size_t j = first; j < argv.size(); ++j) {
    const size_t more = argv.size() - j - 1;
    if (EqualsIgnoreCase(argv[j], "auth")) {
      if (more < 2) return MarkFrom(j + 1, argv.size(), out);
      out.push_back(j + 1);
      out.push_back(j + 2);
      j += 2;
    } else if (EqualsIgnoreCase(argv[j], "setname") && more >= 1) {
      ++j;
    }
  }
}

void MarkConfigSet(const std::vector<std::string>& argv, std::vector<size_t>& out) {
  if ((argv.size() - 2) % 2 != 0) {  // refused, but which argument is a value is unknown
    if (std::any_of(argv.begin() + 2, argv.end(), [](const std::string& a) { return IsSecretConfig(a); })) {
      MarkFrom(2, argv.size(), out);
    }
    return;
  }
  for (size_t i = 2; i + 1 < argv.size(); i += 2) {
    if (IsSecretConfig(argv[i])) out.push_back(i + 1);
  }
}

}  // namespace

std::vector<size_t> SecretArgIndexes(const std::vector<std::string>& argv) {
  std::vector<size_t> out;
  if (argv.empty()) return out;
  if (EqualsIgnoreCase(argv[0], "auth")) {
    MarkFrom(1, argv.size(), out);
  } else if (EqualsIgnoreCase(argv[0], "hello")) {
    MarkHello(argv, out);
  } else if (EqualsIgnoreCase(argv[0], "config") && argv.size() >= 3 && EqualsIgnoreCase(argv[1], "set")) {
    MarkConfigSet(argv, out);
  }
  return out;
}

std::vector<std::string> RedactForLog(const std::vector<std::string>& argv) {
  std::vector<std::string> out = argv;
  for (size_t i : SecretArgIndexes(argv)) out[i] = std::string(kRedacted);
  return out;
}

}  // namespace larderkv
