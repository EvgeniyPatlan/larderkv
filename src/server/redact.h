#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace larderkv {

inline constexpr std::string_view kRedacted = "(redacted)";

// argv with every argument that may hold a secret replaced by "(redacted)", as Redis'
// redactClientCommandArgument does before a command reaches SLOWLOG. The forms LarderKV accepts:
//   AUTH [user] password            every argument after AUTH
//   HELLO ... AUTH user password    the two arguments after AUTH
//   CONFIG SET name value ...       the value of requirepass, masterauth and masteruser (Redis 7.2's
//                                   SENSITIVE_CONFIG set among LarderKV's configs)
// A malformed form that might still carry a secret (HELLO ... AUTH with one argument, CONFIG SET with an odd
// count naming a secret config) has every argument that could be the secret redacted. Everything else is
// returned unchanged. LarderKV has no MIGRATE, ACL or password-carrying CLUSTER/CLUSTERX subcommand.
std::vector<std::string> RedactForLog(const std::vector<std::string>& argv);

}  // namespace larderkv
