#include <gtest/gtest.h>

#include <string>

#include "commands/cmd_object.h"
#include "support/command_harness.h"

namespace larderkv {
namespace {

using test::Bulk;
using test::CommandHarness;
using test::Err;
using test::Int;
using test::kNil;
using test::kOk;

TEST(StringEncoding, RedisRules) {
  EXPECT_EQ(StringEncoding("12345"), "int");
  EXPECT_EQ(StringEncoding("0"), "int");
  EXPECT_EQ(StringEncoding("-1"), "int");
  EXPECT_EQ(StringEncoding("-9223372036854775808"), "int");
  EXPECT_EQ(StringEncoding("9223372036854775807"), "int");
  for (const char* s :
       {"-0", "007", "+1", " 1", "1 ", "9223372036854775808", "-9223372036854775809", "", "-", "1a", "00"}) {
    EXPECT_NE(StringEncoding(s), "int") << s;
  }
  EXPECT_EQ(StringEncoding(std::string(44, 'a')), "embstr");
  EXPECT_EQ(StringEncoding(std::string(45, 'a')), "raw");
  EXPECT_EQ(StringEncoding(""), "embstr");
  EXPECT_EQ(StringEncoding("007"), "embstr");
}

struct ObjectCmds : ::testing::Test {
  CommandHarness h;
};

TEST_F(ObjectCmds, EncodingPerType) {
  h.Run({"SET", "i", "42"});
  h.Run({"SET", "e", "hello"});
  h.Run({"SET", "r", std::string(100, 'x')});
  h.Run({"RPUSH", "l", "a"});
  h.Run({"HSET", "h", "f", "v"});
  h.Run({"SADD", "s", "m"});
  h.Run({"ZADD", "z", "1", "m"});
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "i"}), Bulk("int"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "e"}), Bulk("embstr"));
  EXPECT_EQ(h.Run({"object", "encoding", "r"}), Bulk("raw"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "l"}), Bulk("quicklist"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "h"}), Bulk("hashtable"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "s"}), Bulk("hashtable"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "z"}), Bulk("skiplist"));
}

TEST_F(ObjectCmds, MissingKeyIsNull) {
  for (const char* sub : {"ENCODING", "FREQ", "REFCOUNT"}) {
    EXPECT_EQ(h.Run({"OBJECT", sub, "nope"}), kNil) << sub;
  }
  h.Resp3();
  for (const char* sub : {"ENCODING", "FREQ", "REFCOUNT"}) {
    EXPECT_EQ(h.Run({"OBJECT", sub, "nope"}), "_\r\n") << sub;
  }
}

TEST_F(ObjectCmds, FreqErrorsWithoutLfu) {
  h.Run({"SET", "k", "v"});
  EXPECT_EQ(h.Run({"OBJECT", "FREQ", "k"}),
            Err("ERR An LFU maxmemory policy is not selected, access frequency not tracked. Please note "
                "that when switching between policies at runtime LRU and LFU data will take some time to "
                "adjust."));
}

TEST_F(ObjectCmds, RefcountIsOne) {
  h.Run({"SET", "k", "v"});
  h.Run({"RPUSH", "l", "a"});
  EXPECT_EQ(h.Run({"OBJECT", "REFCOUNT", "k"}), Int(1));
  EXPECT_EQ(h.Run({"OBJECT", "REFCOUNT", "l"}), Int(1));
}

// Redis shares the integer objects 0..9999 (OBJ_SHARED_INTEGERS), whose refcount is OBJ_SHARED_REFCOUNT.
TEST_F(ObjectCmds, RefcountOfSharedIntegers) {
  constexpr int64_t kShared = 2147483647;
  const std::pair<const char*, int64_t> cases[] = {{"0", kShared}, {"42", kShared}, {"9999", kShared},
                                                   {"10000", 1},   {"-1", 1},       {"abc", 1}};
  for (const auto& [value, want] : cases) {
    h.Run({"SET", "k", value});
    EXPECT_EQ(h.Run({"OBJECT", "REFCOUNT", "k"}), Int(want)) << value;
  }
  h.Run({"RPUSH", "l", "42"});
  EXPECT_EQ(h.Run({"OBJECT", "REFCOUNT", "l"}), Int(1));
}

TEST_F(ObjectCmds, HelpOmitsIdletime) {
  const std::string help = h.Run({"OBJECT", "HELP"});
  EXPECT_EQ(help.substr(0, 4), "*12\r");
  EXPECT_NE(help.find("OBJECT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:"), std::string::npos);
  EXPECT_NE(help.find("ENCODING <key>"), std::string::npos);
  EXPECT_NE(help.find("FREQ <key>"), std::string::npos);
  EXPECT_NE(help.find("REFCOUNT <key>"), std::string::npos);
  EXPECT_NE(help.find("HELP"), std::string::npos);
  EXPECT_EQ(help.find("IDLETIME"), std::string::npos);
  h.Run({"SET", "k", "v"});
  EXPECT_EQ(h.Run({"OBJECT", "IDLETIME", "k"}), Err("ERR unknown subcommand 'IDLETIME'. Try OBJECT HELP."));
}

TEST_F(ObjectCmds, ArityAndUnknownSubcommand) {
  EXPECT_EQ(h.Run({"OBJECT"}), Err("ERR wrong number of arguments for 'object' command"));
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING"}),
            Err("ERR wrong number of arguments for 'object|encoding' command"));
  EXPECT_EQ(h.Run({"OBJECT", "HELP", "x"}), Err("ERR wrong number of arguments for 'object|help' command"));
  EXPECT_EQ(h.Run({"OBJECT", "BOGUS", "k"}), Err("ERR unknown subcommand 'BOGUS'. Try OBJECT HELP."));
}

TEST_F(ObjectCmds, ExpiredKeyIsNull) {
  h.Run({"SET", "k", "v"});
  EXPECT_EQ(h.Run({"PEXPIRE", "k", "1"}), Int(1));
  h.clock().Advance(10);
  EXPECT_EQ(h.Run({"OBJECT", "ENCODING", "k"}), kNil);
}

}  // namespace
}  // namespace larderkv
