#include "commands/command_meta.h"

// Metas for commands only LarderKV has, in the shapes command_meta_gen.cc uses for Redis' commands
// (clusterx is a Kvrocks command: the cluster controller's entry point).
namespace larderkv::meta {
namespace {

constexpr Node B(std::string_view s) { return {Node::kBulk, s, 0, {}}; }
constexpr Node S(std::string_view s) { return {Node::kSimple, s, 0, {}}; }
constexpr Node T(std::span<const Node> kids) { return {Node::kSet, {}, 0, kids}; }

// admin: ACL categories as Redis derives them from the flags (@admin @slow @dangerous), no tips, no key
// specs.
constexpr Node kClusterxCategories[] = {S("@admin"), S("@slow"), S("@dangerous")};
constexpr Node kClusterxTail[] = {T(kClusterxCategories), T({}), T({})};
constexpr Node kClusterxDocs[] = {
    B("summary"), B("Controller entry point: pushes the cluster topology, migrates slots (Kvrocks style)."),
    B("since"),   B("0.1.0"),
    B("group"),   B("cluster")};

constexpr CommandMeta kCommands[] = {{"clusterx", {}, kClusterxTail, kClusterxDocs, {}}};

}  // namespace

const CommandMeta* FindLarderkvMeta(std::string_view name) {
  for (const CommandMeta& m : kCommands) {
    if (m.name == name) return &m;
  }
  return nullptr;
}

}  // namespace larderkv::meta
