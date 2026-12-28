#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace larderkv {

inline constexpr std::string_view kRedacted = "(redacted)";

// The positions in argv of every argument that may hold a secret, ascending, as Redis'
// redactClientCommandArgument marks them before a command reaches SLOWLOG. The forms LarderKV accepts:
//   AUTH [user] password            every argument after AUTH
//   HELLO [protover] AUTH user pw   the two arguments after AUTH (the walk starts at argv[1] when it is not
//                                   an integer, so HELLO AUTH u p, refused, is covered too)
//   CONFIG SET name value ...       the value of requirepass, masterauth and masteruser (Redis 7.2's
//                                   SENSITIVE_CONFIG set among LarderKV's configs)
// A malformed form that might still carry a secret (HELLO ... AUTH with one argument, CONFIG SET with an odd
// count naming a secret config) has every argument that could be the secret marked. Commands refused before
// their handler (an unknown MIGRATE ... AUTH, say) never reach SLOWLOG at all. LarderKV has no MIGRATE, ACL
// or password-carrying CLUSTER/CLUSTERX subcommand. Copies nothing.
std::vector<size_t> SecretArgIndexes(const std::vector<std::string>& argv);

// argv with the arguments SecretArgIndexes marks replaced by "(redacted)" (tests and tools; SLOWLOG redacts
// while it truncates, without this copy).
std::vector<std::string> RedactForLog(const std::vector<std::string>& argv);

}  // namespace larderkv
