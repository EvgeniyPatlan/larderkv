#include "commands/command_meta.h"

#include <algorithm>

namespace larderkv::meta {

const CommandMeta* FindMeta(std::string_view name) {
  const size_t bar = name.find('|');
  const std::string_view top = name.substr(0, bar);
  const CommandMeta* m = FindLarderkvMeta(top);
  if (m == nullptr) m = FindRedisMeta(top);
  if (m == nullptr || bar == std::string_view::npos) return m;
  const auto it = std::lower_bound(m->subcommands.begin(), m->subcommands.end(), name,
                                   [](const CommandMeta& c, std::string_view n) { return c.name < n; });
  return it != m->subcommands.end() && it->name == name ? &*it : nullptr;
}

std::span<const std::string_view> ImplementedSubcommands(std::string_view command) {
  // Read from each container's dispatcher: CONFIG and COMMAND in cmd_server.cc, CLIENT in
  // cmd_connection.cc, SCRIPT in cmd_script.cc, CLUSTER in cmd_cluster.cc (its Kvrocks-only IMPORT and
  // IMPORTDATA have no Redis meta), OBJECT in cmd_object.cc, SLOWLOG and LATENCY in cmd_server.cc, MEMORY in
  // cmd_memory.cc. CLUSTERX's subcommands are Kvrocks-style and have no Redis meta. HELP only where the
  // dispatcher answers it.
  static constexpr std::string_view kConfig[] = {"get", "resetstat", "rewrite", "set"};
  static constexpr std::string_view kClient[] = {"getname", "id",      "info",    "list",   "pause",
                                                 "setinfo", "setname", "unblock", "unpause"};
  static constexpr std::string_view kCommand[] = {"count", "docs", "getkeys", "info", "list"};
  static constexpr std::string_view kScript[] = {"debug", "exists", "flush", "help", "kill", "load"};
  static constexpr std::string_view kCluster[] = {"countkeysinslot", "getkeysinslot", "help",  "info",
                                                  "keyslot",         "myid",          "nodes", "replicas",
                                                  "reset",           "shards",        "slots"};
  static constexpr std::string_view kObject[] = {"encoding", "freq", "help", "refcount"};
  static constexpr std::string_view kSlowlog[] = {"get", "help", "len", "reset"};
  static constexpr std::string_view kLatency[] = {"help", "history", "latest", "reset"};
  static constexpr std::string_view kMemory[] = {"help", "usage"};
  if (command == "config") return kConfig;
  if (command == "client") return kClient;
  if (command == "command") return kCommand;
  if (command == "script") return kScript;
  if (command == "cluster") return kCluster;
  if (command == "object") return kObject;
  if (command == "slowlog") return kSlowlog;
  if (command == "latency") return kLatency;
  if (command == "memory") return kMemory;
  return {};
}

void WriteNode(resp::ReplyBuilder& r, const Node& n) {
  switch (n.kind) {
    case Node::kMap:
      r.MapHeader(n.kids.size() / 2);
      break;
    case Node::kArray:
      r.ArrayHeader(n.kids.size());
      break;
    case Node::kSet:
      r.SetHeader(n.kids.size());
      break;
    case Node::kBulk:
      r.Bulk(n.text);
      return;
    case Node::kSimple:
      r.SimpleString(n.text);
      return;
    case Node::kInt:
      r.Integer(n.num);
      return;
  }
  for (const Node& kid : n.kids) WriteNode(r, kid);
}

}  // namespace larderkv::meta
