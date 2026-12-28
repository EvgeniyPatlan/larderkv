#include "server/redact.h"

#include <algorithm>

#include "common/string_util.h"

namespace larderkv {
namespace {

bool IsSecretConfig(std::string_view name) {
  return EqualsIgnoreCase(name, "requirepass") || EqualsIgnoreCase(name, "masterauth") ||
         EqualsIgnoreCase(name, "masteruser");
}

void RedactFrom(std::vector<std::string>& out, size_t first) {
  for (size_t i = first; i < out.size(); ++i) out[i] = std::string(kRedacted);
}

// Redis helloCommand's option walk; an unknown option is stepped over rather than ending the walk, so a
// later AUTH is still found.
void RedactHello(std::vector<std::string>& out) {
  for (size_t j = 2; j < out.size(); ++j) {
    const size_t more = out.size() - j - 1;
    if (EqualsIgnoreCase(out[j], "auth")) {
      if (more < 2) return RedactFrom(out, j + 1);
      out[j + 1] = std::string(kRedacted);
      out[j + 2] = std::string(kRedacted);
      j += 2;
    } else if (EqualsIgnoreCase(out[j], "setname") && more >= 1) {
      ++j;
    }
  }
}

void RedactConfigSet(std::vector<std::string>& out) {
  if ((out.size() - 2) % 2 != 0) {  // refused, but which argument is a value is unknown
    const bool any =
        std::any_of(out.begin() + 2, out.end(), [](const std::string& a) { return IsSecretConfig(a); });
    if (any) RedactFrom(out, 2);
    return;
  }
  for (size_t i = 2; i + 1 < out.size(); i += 2) {
    if (IsSecretConfig(out[i])) out[i + 1] = std::string(kRedacted);
  }
}

}  // namespace

std::vector<std::string> RedactForLog(const std::vector<std::string>& argv) {
  std::vector<std::string> out = argv;
  if (out.empty()) return out;
  if (EqualsIgnoreCase(out[0], "auth")) {
    RedactFrom(out, 1);
  } else if (EqualsIgnoreCase(out[0], "hello")) {
    RedactHello(out);
  } else if (EqualsIgnoreCase(out[0], "config") && out.size() >= 3 && EqualsIgnoreCase(out[1], "set")) {
    RedactConfigSet(out);
  }
  return out;
}

}  // namespace larderkv
