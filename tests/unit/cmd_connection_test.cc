#include <gtest/gtest.h>

#include <algorithm>
#include <string>

#include "server/client_registry.h"
#include "support/command_harness.h"
#include "types/errors.h"

namespace larderkv {
namespace {

using test::CommandHarness;

TEST(Ping, Variants) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"PING"}), "+PONG\r\n");
  EXPECT_EQ(h.Run({"ping", "hello"}), "$5\r\nhello\r\n");
  EXPECT_EQ(h.Run({"PING", "a", "b"}), "-ERR wrong number of arguments for 'ping' command\r\n");
}

TEST(Echo, BinarySafe) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"ECHO", std::string("a\0\r\n", 4)}), std::string("$4\r\na\0\r\n\r\n", 10));
}

TEST(Quit, RepliesOkAndCloses) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"QUIT"}), "+OK\r\n");
  EXPECT_TRUE(h.session.close_after_reply);
}

TEST(Auth, WithoutConfiguredPassword) {
  CommandHarness h;
  EXPECT_NE(h.Run({"AUTH", "x"}).find("without any password configured"), std::string::npos);
  EXPECT_EQ(h.Run({"AUTH", "default", "anything"}), "+OK\r\n");
  EXPECT_EQ(h.Run({"AUTH", "bob", "x"}),
            "-WRONGPASS invalid username-password pair or user is disabled.\r\n");
}

TEST(Auth, PasswordFlow) {
  CommandHarness h;
  h.RequirePassword("s3cret");
  EXPECT_EQ(h.Run({"PING"}), "-NOAUTH Authentication required.\r\n");
  EXPECT_EQ(h.Run({"AUTH", "wrong"}), "-WRONGPASS invalid username-password pair or user is disabled.\r\n");
  EXPECT_FALSE(h.session.authenticated);
  EXPECT_EQ(h.Run({"AUTH", "s3cret"}), "+OK\r\n");
  EXPECT_TRUE(h.session.authenticated);
  EXPECT_EQ(h.Run({"PING"}), "+PONG\r\n");
  EXPECT_EQ(h.Run({"AUTH", "default", "s3cret"}), "+OK\r\n");
  EXPECT_EQ(h.Run({"AUTH", "other", "s3cret"}),
            "-WRONGPASS invalid username-password pair or user is disabled.\r\n");
}

TEST(Auth, SyntaxError) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"AUTH", "a", "b", "c"}), "-ERR syntax error\r\n");
}

TEST(Hello, DefaultsToResp2Map) {
  CommandHarness h;
  const std::string r = h.Run({"HELLO"});
  EXPECT_EQ(r.rfind("*14\r\n$6\r\nserver\r\n$5\r\nredis\r\n$7\r\nversion\r\n$5\r\n7.2.0\r\n", 0), 0u) << r;
  EXPECT_NE(r.find("$5\r\nproto\r\n:2\r\n$2\r\nid\r\n:7\r\n"), std::string::npos) << r;
  EXPECT_EQ(h.session.protocol, 2);
}

TEST(Hello, SwitchesToResp3) {
  CommandHarness h;
  const std::string r = h.Run({"HELLO", "3"});
  EXPECT_EQ(r.rfind("%7\r\n", 0), 0u) << r;
  EXPECT_NE(r.find("$7\r\nmodules\r\n*0\r\n"), std::string::npos) << r;
  EXPECT_EQ(h.session.protocol, 3);
  EXPECT_EQ(h.reply.protocol(), 3);
}

TEST(Hello, RejectsBadProtocol) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"HELLO", "4"}), "-NOPROTO unsupported protocol version\r\n");
  EXPECT_EQ(h.Run({"HELLO", "abc"}), "-ERR Protocol version is not an integer or out of range\r\n");
  EXPECT_EQ(h.Run({"HELLO", "3", "BOGUS"}), "-ERR Syntax error in HELLO option 'BOGUS'\r\n");
  EXPECT_EQ(h.session.protocol, 2);
}

TEST(Hello, AuthAndSetname) {
  CommandHarness h;
  h.RequirePassword("s3cret");
  EXPECT_EQ(h.Run({"HELLO", "3"}).rfind("-NOAUTH HELLO must be called", 0), 0u);
  EXPECT_EQ(h.Run({"HELLO", "3", "AUTH", "default", "bad"}).rfind("-WRONGPASS", 0), 0u);
  EXPECT_EQ(h.Run({"HELLO", "3", "AUTH", "default", "s3cret", "SETNAME", "conn1"}).rfind("%7\r\n", 0), 0u);
  EXPECT_TRUE(h.session.authenticated);
  EXPECT_EQ(h.session.name, "conn1");
}

TEST(Hello, SyntaxErrorAfterAuth) {
  CommandHarness h;
  h.RequirePassword("s3cret");
  const std::string r = h.Run({"HELLO", "3", "AUTH", "default", "s3cret", "BOGUS"});
  EXPECT_EQ(r.rfind("-ERR Syntax error in HELLO option 'BOGUS'", 0), 0u);
  EXPECT_FALSE(h.session.authenticated);
}

TEST(Hello, AuthErrorPreservesUnauthenticated) {
  CommandHarness h;
  h.RequirePassword("s3cret");
  const std::string r = h.Run({"HELLO", "3", "AUTH", "default", "s3cret", "AUTH", "default", "wrong"});
  EXPECT_EQ(r.rfind("-WRONGPASS", 0), 0u);
  EXPECT_FALSE(h.session.authenticated);
}

TEST(Hello, InvalidSetnameWithoutAuth) {
  CommandHarness h;
  h.RequirePassword("s3cret");
  const std::string r = h.Run({"HELLO", "3", "SETNAME", "bad name"});
  EXPECT_EQ(r.rfind("-NOAUTH HELLO must be called", 0), 0u);
}

TEST(Client, IdNamesAndInfo) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"CLIENT", "ID"}), ":7\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "GETNAME"}), "$-1\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "SETNAME", "bad name"}),
            "-ERR Client names cannot contain spaces, newlines or special characters.\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "SETNAME", "worker-1"}), "+OK\r\n");
  EXPECT_EQ(h.Run({"client", "getname"}), "$8\r\nworker-1\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "SETINFO", "LIB-NAME", "redis-py"}), "+OK\r\n");
  EXPECT_EQ(h.session.lib_name, "redis-py");
  EXPECT_EQ(h.Run({"CLIENT", "SETINFO", "COLOR", "x"}), "-ERR Unrecognized option 'COLOR'\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "FOO"}),
            "-ERR unknown subcommand or wrong number of arguments for 'FOO'. Try CLIENT HELP.\r\n");
}

// A bulk reply's payload (RESP2: CLIENT LIST/INFO are verbatim strings, bulk in RESP2).
std::string BulkBody(const std::string& reply) {
  const size_t crlf = reply.find("\r\n");
  if (reply.empty() || reply[0] != '$' || crlf == std::string::npos || reply.size() < crlf + 4) return "?";
  return reply.substr(crlf + 2, reply.size() - crlf - 4);
}

ClientRecord Record(uint64_t id, std::string addr) {
  ClientRecord r;
  r.id = id;
  r.addr = std::move(addr);
  r.laddr = "127.0.0.1:6666";
  r.fd = static_cast<int>(id) + 10;
  r.created_ms = ClientClockMs();
  r.last_ms = r.created_ms;
  return r;
}

TEST(ClientList, ClientInfoIsOwnLine) {
  CommandHarness h;
  ClientRegistry::Handle mine = h.services.clients().Add(Record(7, "10.0.0.1:1111"));
  ClientRegistry::Handle other = h.services.clients().Add(Record(42, "10.0.0.2:2222"));
  EXPECT_EQ(h.Run({"CLIENT", "SETNAME", "me"}), "+OK\r\n");
  const std::string line = BulkBody(h.Run({"CLIENT", "INFO"}));
  EXPECT_EQ(
      line.rfind("id=7 addr=10.0.0.1:1111 laddr=127.0.0.1:6666 fd=17 name=me age=0 idle=0 flags=N db=0 ", 0),
      0u)
      << line;
  EXPECT_NE(line.find(" cmd=client|info user=default redir=-1 resp=2 lib-name= lib-ver=\n"),
            std::string::npos)
      << line;
  EXPECT_EQ(line.find("id=42"), std::string::npos);
  EXPECT_EQ(h.Run({"CLIENT", "INFO", "x"}),
            "-ERR unknown subcommand or wrong number of arguments for 'INFO'. Try CLIENT HELP.\r\n");
}

TEST(ClientList, ClientListTypeNormalAndId) {
  CommandHarness h;
  ClientRegistry::Handle other = h.services.clients().Add(Record(42, "10.0.0.2:2222"));
  ClientRegistry::Handle mine = h.services.clients().Add(Record(7, "10.0.0.1:1111"));
  const std::string all = BulkBody(h.Run({"CLIENT", "LIST"}));
  EXPECT_EQ(all.rfind("id=7 addr=10.0.0.1:1111 ", 0), 0u) << all;
  const size_t second = all.find("\nid=42 addr=10.0.0.2:2222 ");
  ASSERT_NE(second, std::string::npos) << all;
  EXPECT_NE(all.find(" cmd=client|list "), std::string::npos) << all;  // the caller's own line is current
  EXPECT_EQ(all.back(), '\n');
  EXPECT_EQ(std::count(all.begin(), all.end(), '\n'), 2);
  const std::string normal = BulkBody(h.Run({"CLIENT", "LIST", "TYPE", "NORMAL"}));
  EXPECT_EQ(std::count(normal.begin(), normal.end(), '\n'), 2) << normal;
  const std::string by_id = BulkBody(h.Run({"client", "list", "id", "42", "999", "7", "42"}));
  ASSERT_EQ(std::count(by_id.begin(), by_id.end(), '\n'), 3) << by_id;  // argument order, repeats kept
  EXPECT_EQ(by_id.rfind("id=42 ", 0), 0u);
  EXPECT_NE(by_id.find("\nid=7 "), std::string::npos);
  EXPECT_EQ(by_id.find("\nid=42 ", 0), by_id.rfind("\nid=42 "));
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "ID", "999"}), "$0\r\n\r\n");
}

TEST(ClientList, ClientListTypeMasterReplicaEmpty) {
  CommandHarness h;
  ClientRegistry::Handle mine = h.services.clients().Add(Record(7, "10.0.0.1:1111"));
  for (const char* type : {"master", "replica", "slave", "PUBSUB"}) {
    EXPECT_EQ(h.Run({"CLIENT", "LIST", "TYPE", type}), "$0\r\n\r\n") << type;
  }
}

TEST(ClientList, ClientListBadTypeError) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "TYPE", "x"}), "-ERR Unknown client type 'x'\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "TYPE"}), "-ERR syntax error\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "ID"}), "-ERR syntax error\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "bogus"}), "-ERR syntax error\r\n");
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "TYPE", "normal", "x"}), "-ERR syntax error\r\n");
}

TEST(ClientList, ClientListIdBadArgError) {
  CommandHarness h;
  EXPECT_EQ(h.Run({"CLIENT", "LIST", "ID", "42", "abc"}), "-ERR Invalid client ID\r\n");
}

TEST(ClientUnblock, TimeoutAndErrorReasons) {  // Review Focus #4
  test::CommandHarness h;
  test::SecondClient other(h);
  const std::string id = std::to_string(other.session.id);
  EXPECT_EQ(other.Run({"BLPOP", "k", "0"}), "");
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", id, "BOGUS"}), test::Err(kErrUnblockReason));
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", "x"}), test::Err(kErrNotInteger));
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", "999"}), test::Int(0));
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", id}), test::Int(1));  // TIMEOUT is the default
  EXPECT_EQ(other.TakeUnblocked(), (std::vector<std::string>{"*-1\r\n"}));
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", id}), test::Int(0));
  EXPECT_EQ(other.Run({"BLPOP", "k", "0"}), "");
  EXPECT_EQ(h.Run({"CLIENT", "unblock", id, "error"}), test::Int(1));
  EXPECT_EQ(other.TakeUnblocked(), (std::vector<std::string>{test::Err(kErrUnblockedByClient)}));
}

TEST(ClientUnblock, TimeoutReplyUsesTheTargetsProtocol) {
  test::CommandHarness h;
  test::SecondClient other(h);
  other.session.protocol = 3;
  const std::string id = std::to_string(other.session.id);
  EXPECT_EQ(other.Run({"BLPOP", "k", "0"}), "");
  EXPECT_EQ(h.Run({"CLIENT", "UNBLOCK", id, "TIMEOUT"}), test::Int(1));
  EXPECT_EQ(other.TakeUnblocked(), (std::vector<std::string>{"_\r\n"}));
}

TEST(Hello, ReportsClusterModeWhenEnabled) {  // Kvrocks cmd_server.cc:1018-1024
  CommandHarness h;
  EXPECT_NE(h.Run({"HELLO"}).find("$4\r\nmode\r\n$10\r\nstandalone\r\n"), std::string::npos);
  ASSERT_TRUE(h.services.config_.Set("cluster-enabled", "yes", /*at_runtime=*/false).ok());
  EXPECT_NE(h.Run({"HELLO"}).find("$4\r\nmode\r\n$7\r\ncluster\r\n"), std::string::npos);
}

}  // namespace
}  // namespace larderkv
