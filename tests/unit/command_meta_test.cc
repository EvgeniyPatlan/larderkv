#include "commands/command_meta.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "resp/reply_builder.h"

namespace larderkv::meta {
namespace {

std::vector<std::string_view> Texts(const Node& n) {
  std::vector<std::string_view> out;
  for (const Node& k : n.kids) out.push_back(k.text);
  return out;
}

// The value of key `key` in a kMap node (k,v,k,v...); fails the test when absent.
const Node& Get(const Node& map, std::string_view key) {
  EXPECT_EQ(map.kind, Node::kMap);
  for (size_t i = 0; i + 1 < map.kids.size(); i += 2) {
    if (map.kids[i].text == key) return map.kids[i + 1];
  }
  ADD_FAILURE() << "no key " << key;
  static const Node kNone{};
  return kNone;
}

// doc_fields is a flat k,v list; wrap it so Get() can search it.
Node DocsMap(const CommandMeta& m) { return Node{Node::kMap, {}, 0, m.doc_fields}; }

TEST(CommandMeta, GetHasRedisCategoriesAndKeySpec) {
  const CommandMeta* get = FindRedisMeta("get");
  ASSERT_NE(get, nullptr);
  EXPECT_EQ(get->name, "get");
  EXPECT_TRUE(get->info_head.empty());
  ASSERT_EQ(get->info_tail.size(), 3U);
  const Node& cats = get->info_tail[0];
  EXPECT_EQ(cats.kind, Node::kSet);
  EXPECT_EQ(Texts(cats), (std::vector<std::string_view>{"@read", "@string", "@fast"}));
  EXPECT_EQ(cats.kids[0].kind, Node::kSimple);
  EXPECT_EQ(get->info_tail[1].kind, Node::kSet);
  EXPECT_TRUE(get->info_tail[1].kids.empty());  // no tips

  const Node& specs = get->info_tail[2];
  ASSERT_EQ(specs.kind, Node::kSet);
  ASSERT_EQ(specs.kids.size(), 1U);
  const Node& spec = specs.kids[0];
  ASSERT_EQ(spec.kids.size(), 6U);  // flags, begin_search, find_keys (no notes)
  EXPECT_EQ(spec.kids[0].text, "flags");
  EXPECT_EQ(Texts(Get(spec, "flags")), (std::vector<std::string_view>{"RO", "access"}));
  const Node& bs = Get(spec, "begin_search");
  EXPECT_EQ(Get(bs, "type").text, "index");
  EXPECT_EQ(Get(Get(bs, "spec"), "index").num, 1);
  const Node& fk = Get(spec, "find_keys");
  EXPECT_EQ(Get(fk, "type").text, "range");
  const Node& range = Get(fk, "spec");
  EXPECT_EQ(Texts(range), (std::vector<std::string_view>{"lastkey", "", "keystep", "", "limit", ""}));
  EXPECT_EQ(Get(range, "lastkey").num, 0);
  EXPECT_EQ(Get(range, "keystep").num, 1);
  EXPECT_EQ(Get(range, "limit").num, 0);
}

TEST(CommandMeta, EvalKeySpecIsKeynum) {
  const CommandMeta* eval = FindRedisMeta("eval");
  ASSERT_NE(eval, nullptr);
  const Node& specs = eval->info_tail[2];
  ASSERT_EQ(specs.kids.size(), 1U);
  const Node& fk = Get(specs.kids[0], "find_keys");
  EXPECT_EQ(Get(fk, "type").text, "keynum");
  const Node& keynum = Get(fk, "spec");
  EXPECT_EQ(Get(keynum, "keynumidx").num, 0);
  EXPECT_EQ(Get(keynum, "firstkey").num, 1);
  EXPECT_EQ(Get(keynum, "keystep").num, 1);
  // EVAL is @scripting and readonly-less: implicit @slow, no @read.
  EXPECT_EQ(Texts(eval->info_tail[0]), (std::vector<std::string_view>{"@slow", "@scripting"}));
}

TEST(CommandMeta, ConfigHasGetSubcommand) {
  const CommandMeta* config = FindRedisMeta("config");
  ASSERT_NE(config, nullptr);
  auto it = std::find_if(config->subcommands.begin(), config->subcommands.end(),
                         [](const CommandMeta& s) { return s.name == "config|get"; });
  ASSERT_NE(it, config->subcommands.end());
  // Redis' leading INFO fields for a subcommand: name, arity, flags, first, last, step.
  ASSERT_EQ(it->info_head.size(), 6U);
  EXPECT_EQ(it->info_head[0].kind, Node::kBulk);
  EXPECT_EQ(it->info_head[0].text, "config|get");
  EXPECT_EQ(it->info_head[1].num, -3);
  EXPECT_EQ(Texts(it->info_head[2]),
            (std::vector<std::string_view>{"admin", "noscript", "loading", "stale"}));
  EXPECT_EQ(Texts(it->info_tail[0]), (std::vector<std::string_view>{"@admin", "@slow", "@dangerous"}));
  EXPECT_TRUE(it->subcommands.empty());
}

TEST(CommandMeta, DocsFieldsForSet) {
  const CommandMeta* set = FindRedisMeta("set");
  ASSERT_NE(set, nullptr);
  const Node docs = DocsMap(*set);
  // Redis' addReplyCommandDocs order; history is present for SET.
  std::vector<std::string_view> keys;
  for (size_t i = 0; i < set->doc_fields.size(); i += 2) keys.push_back(set->doc_fields[i].text);
  EXPECT_EQ(keys, (std::vector<std::string_view>{"summary", "since", "group", "complexity", "history",
                                                 "arguments"}));
  EXPECT_FALSE(Get(docs, "summary").text.empty());
  EXPECT_EQ(Get(docs, "since").text, "1.0.0");
  EXPECT_EQ(Get(docs, "group").text, "string");
  EXPECT_EQ(Get(docs, "complexity").text, "O(1)");
  const Node& args = Get(docs, "arguments");
  EXPECT_EQ(args.kind, Node::kArray);
  ASSERT_FALSE(args.kids.empty());
  EXPECT_EQ(Get(args.kids[0], "name").text, "key");
  EXPECT_EQ(Get(args.kids[0], "type").text, "key");
  EXPECT_EQ(Get(args.kids[0], "key_spec_index").num, 0);
  EXPECT_EQ(Get(docs, "history").kind, Node::kSet);
}

TEST(CommandMeta, SortedSetGroupUsesRedisSpelling) {
  const CommandMeta* zadd = FindRedisMeta("zadd");
  ASSERT_NE(zadd, nullptr);
  EXPECT_EQ(Get(DocsMap(*zadd), "group").text, "sorted-set");
}

TEST(CommandMeta, UnknownIsNull) {
  EXPECT_EQ(FindRedisMeta("clusterx"), nullptr);
  EXPECT_EQ(FindRedisMeta(""), nullptr);
  EXPECT_EQ(FindRedisMeta("GET"), nullptr);         // lowercase only
  EXPECT_EQ(FindRedisMeta("sentinel"), nullptr);    // sentinel-only: absent from a Redis server
  EXPECT_EQ(FindRedisMeta("config|get"), nullptr);  // top level only
}

TEST(CommandMeta, WriteNodeKinds) {
  const CommandMeta* get = FindRedisMeta("get");
  ASSERT_NE(get, nullptr);
  resp::ReplyBuilder r2(2);
  WriteNode(r2, get->info_tail[0]);
  EXPECT_EQ(r2.buffer(), "*3\r\n+@read\r\n+@string\r\n+@fast\r\n");
  resp::ReplyBuilder r3(3);
  WriteNode(r3, get->info_tail[0]);
  EXPECT_EQ(r3.buffer(), "~3\r\n+@read\r\n+@string\r\n+@fast\r\n");

  resp::ReplyBuilder spec(3);
  WriteNode(spec, get->info_tail[2]);
  EXPECT_EQ(
      spec.buffer(),
      "~1\r\n%3\r\n$5\r\nflags\r\n~2\r\n+RO\r\n+access\r\n"
      "$12\r\nbegin_search\r\n%2\r\n$4\r\ntype\r\n$5\r\nindex\r\n$4\r\nspec\r\n%1\r\n$5\r\nindex\r\n:1\r\n"
      "$9\r\nfind_keys\r\n%2\r\n$4\r\ntype\r\n$5\r\nrange\r\n$4\r\nspec\r\n%3\r\n"
      "$7\r\nlastkey\r\n:0\r\n$7\r\nkeystep\r\n:1\r\n$5\r\nlimit\r\n:0\r\n");
}

}  // namespace
}  // namespace larderkv::meta
