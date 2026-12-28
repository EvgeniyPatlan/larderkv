#include "server/redact.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace larderkv {
namespace {

using Args = std::vector<std::string>;

constexpr const char* kR = "(redacted)";

// Every secret-carrying form LarderKV accepts: AUTH, HELLO ... AUTH, and CONFIG SET of the secret-valued
// configs (requirepass, masterauth, masteruser, as Redis 7.2's SENSITIVE_CONFIG). LarderKV has no MIGRATE
// command, no ACL, and its CLUSTERX / CLUSTER subcommands carry no password.
TEST(Redact, SecretsAreRedacted) {
  EXPECT_EQ(RedactForLog({"AUTH", "p"}), (Args{"AUTH", kR}));
  EXPECT_EQ(RedactForLog({"auth", "u", "p"}), (Args{"auth", kR, kR}));
  EXPECT_EQ(RedactForLog({"HELLO", "3", "AUTH", "u", "p", "SETNAME", "n"}),
            (Args{"HELLO", "3", "AUTH", kR, kR, "SETNAME", "n"}));
  EXPECT_EQ(RedactForLog({"hello", "3", "setname", "auth", "auth", "u", "p"}),
            (Args{"hello", "3", "setname", "auth", "auth", kR, kR}));
  // No protover: refused by HELLO's handler (which ran, so it is logged), the secret still hidden.
  EXPECT_EQ(RedactForLog({"HELLO", "AUTH", "default", "pw"}), (Args{"HELLO", "AUTH", kR, kR}));
  EXPECT_EQ(RedactForLog({"hello", "auth", "pw"}), (Args{"hello", "auth", kR}));
  EXPECT_EQ(RedactForLog({"CONFIG", "SET", "requirepass", "x", "maxclients", "5"}),
            (Args{"CONFIG", "SET", "requirepass", kR, "maxclients", "5"}));
  EXPECT_EQ(RedactForLog({"CONFIG", "SET", "masterauth", "x"}), (Args{"CONFIG", "SET", "masterauth", kR}));
  EXPECT_EQ(RedactForLog({"config", "set", "MasterUser", "u", "RequirePass", "x"}),
            (Args{"config", "set", "MasterUser", kR, "RequirePass", kR}));
}

TEST(Redact, MalformedSecretFormsStillHideTheSecret) {
  EXPECT_EQ(RedactForLog({"HELLO", "3", "AUTH", "u"}), (Args{"HELLO", "3", "AUTH", kR}));
  EXPECT_EQ(RedactForLog({"HELLO", "3", "BOGUS", "AUTH", "u", "p"}),
            (Args{"HELLO", "3", "BOGUS", "AUTH", kR, kR}));
  // An odd argument count is refused, but the log must not show the value in any alignment.
  EXPECT_EQ(RedactForLog({"CONFIG", "SET", "maxclients", "requirepass", "x"}),
            (Args{"CONFIG", "SET", kR, kR, kR}));
}

TEST(Redact, SecretArgIndexesAreAscendingPositions) {
  EXPECT_EQ(SecretArgIndexes({"AUTH", "u", "p"}), (std::vector<size_t>{1, 2}));
  EXPECT_EQ(SecretArgIndexes({"CONFIG", "SET", "maxclients", "5", "requirepass", "x"}),
            (std::vector<size_t>{5}));
  EXPECT_EQ(SecretArgIndexes({"HELLO", "3", "SETNAME", "n", "AUTH", "u", "p"}), (std::vector<size_t>{5, 6}));
  EXPECT_TRUE(SecretArgIndexes({"GET", "k"}).empty());
}

TEST(Redact, EverythingElseIsUnchanged) {
  const std::vector<Args> plain = {{"GET", "k"},
                                   {"AUTH"},
                                   {"HELLO", "3"},
                                   {"HELLO", "3", "SETNAME", "n"},
                                   {"CONFIG", "GET", "requirepass"},
                                   {"CONFIG", "SET", "maxclients", "5"},
                                   {"SET", "requirepass", "x"},
                                   {"CLUSTERX", "MIGRATE", "0-10", "abc", "sync"},
                                   {}};
  for (const Args& a : plain) EXPECT_EQ(RedactForLog(a), a);
}

}  // namespace
}  // namespace larderkv
