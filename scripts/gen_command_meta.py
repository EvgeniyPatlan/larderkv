#!/usr/bin/env python3
"""Generates src/commands/command_meta_gen.cc from Redis' command JSON files.

  git clone --depth 1 -b 7.2.16 https://github.com/redis/redis notes/redis-7.2.16
  python3 scripts/gen_command_meta.py --redis-src notes/redis-7.2.16 --out src/commands/command_meta_gen.cc

Needs the Redis source at tag 7.2.16 (clone it as above, to any directory) and clang-format-18 on PATH.

The table holds, per Redis command and subcommand, the RESP values Redis 7.2 replies with in
COMMAND INFO (fields 7-9, and fields 1-6 for subcommands) and COMMAND DOCS. It mirrors, in
Redis' src/server.c: addReplyCommandInfo, addReplyFlagsForCommand, addReplyCommandTips,
addReplyCommandKeySpecs, addReplyFlagsForKeyArgs, addReplyCommandDocs, addReplyCommandHistory,
addReplyCommandArgList, addReplyFlagsForArg, addReplyDocFlagsForCommand,
populateCommandLegacyRangeSpec and setImplicitACLCategories; in src/acl.c:
addReplyCommandCategories; and how utils/generate-command-code.py turns the JSON into C strings.
The output is deterministic and passed through clang-format-18.
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys

# addReplyFlagsForCommand order; None = hidden on purpose by Redis.
COMMAND_FLAGS = [
    ("WRITE", "write"), ("READONLY", "readonly"), ("DENYOOM", "denyoom"), ("MODULE", "module"),
    ("ADMIN", "admin"), ("PUBSUB", "pubsub"), ("NOSCRIPT", "noscript"), ("BLOCKING", "blocking"),
    ("LOADING", "loading"), ("STALE", "stale"), ("SKIP_MONITOR", "skip_monitor"),
    ("SKIP_SLOWLOG", "skip_slowlog"), ("ASKING", "asking"), ("FAST", "fast"), ("NO_AUTH", "no_auth"),
    ("MAY_REPLICATE", None), ("SENTINEL", None), ("ONLY_SENTINEL", None),
    ("NO_MANDATORY_KEYS", "no_mandatory_keys"), ("PROTECTED", None),
    ("NO_ASYNC_LOADING", "no_async_loading"), ("NO_MULTI", "no_multi"), ("MOVABLE_KEYS", "movablekeys"),
    ("ALLOW_BUSY", "allow_busy"), ("TOUCHES_ARBITRARY_KEYS", None),
]
# addReplyFlagsForKeyArgs order.
KEY_FLAGS = [
    ("RO", "RO"), ("RW", "RW"), ("OW", "OW"), ("RM", "RM"), ("ACCESS", "access"), ("UPDATE", "update"),
    ("INSERT", "insert"), ("DELETE", "delete"), ("NOT_KEY", "not_key"), ("INCOMPLETE", "incomplete"),
    ("VARIABLE_FLAGS", "variable_flags"),
]
# ACLCommandCategories order (acl.c).
ACL_CATEGORIES = [
    "keyspace", "read", "write", "set", "sortedset", "list", "hash", "string", "bitmap", "hyperloglog",
    "geo", "stream", "pubsub", "admin", "fast", "slow", "blocking", "dangerous", "connection",
    "transaction", "scripting",
]
# addReplyDocFlagsForCommand order.
DOC_FLAGS = [("DEPRECATED", "deprecated"), ("SYSCMD", "syscmd")]
# JSON group -> COMMAND_GROUP_STR (generate-command-code.py GROUPS + commands.def).
GROUPS = {
    "generic": "generic", "string": "string", "list": "list", "set": "set", "sorted_set": "sorted-set",
    "hash": "hash", "pubsub": "pubsub", "transactions": "transactions", "connection": "connection",
    "server": "server", "scripting": "scripting", "hyperloglog": "hyperloglog", "cluster": "cluster",
    "sentinel": "sentinel", "geo": "geo", "stream": "stream", "bitmap": "bitmap",
}
ARG_TYPES = {"string", "integer", "double", "key", "pattern", "unix-time", "pure-token", "oneof", "block"}


def die(msg):
    sys.exit("gen_command_meta: " + msg)


# --- C string semantics -----------------------------------------------------------------------------
# Redis' generator pastes JSON strings into C literals ("%s"); what Redis replies is what the C
# compiler makes of that text (e.g. MIGRATE's token '""' becomes `""""`, i.e. the empty string).

def c_literal_value(text):
    out, i = [], 0
    if not text.startswith('"'):
        die("not a C literal: %r" % text)
    while i < len(text):
        if text[i] != '"':
            die("not a C literal: %r" % text)
        i += 1
        while True:
            if i >= len(text):
                die("unterminated C literal: %r" % text)
            ch = text[i]
            if ch == '"':
                i += 1
                break
            if ch == "\n":
                die("raw newline in C literal: %r" % text)
            if ch == "\\":
                esc = text[i + 1:i + 2]
                mapped = {"n": "\n", "t": "\t", "\\": "\\", '"': '"', "'": "'"}.get(esc)
                if mapped is None:
                    die("unsupported escape in %r" % text)
                out.append(mapped)
                i += 2
                continue
            out.append(ch)
            i += 1
    return "".join(out)


def optional_desc_string(desc, field, upper=False):
    """generate-command-code.py get_optional_desc_string: falsy -> NULL (None)."""
    v = desc.get(field)
    if not v:
        return None
    if upper:
        v = v.upper()
    return c_literal_value(('"%s"' % v).replace("\n", "\\n"))


def raw_string(v):
    """A JSON string written as "%s" without newline escaping (tips, history, keywords)."""
    return c_literal_value('"%s"' % v)


# --- Node pool ----------------------------------------------------------------------------------------

def cpp_string(s):
    out = []
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif " " <= ch <= "~":
            out.append(ch)
        else:
            die("unexpected character %r" % ch)
    return '"%s"' % "".join(out)


class Pool:
    """Interns node lists as constexpr arrays; identical lists share one array."""

    def __init__(self):
        self.ids = {}
        self.lines = []

    def span(self, nodes):
        if not nodes:
            return "{}"
        key = tuple(nodes)
        name = self.ids.get(key)
        if name is None:
            name = "kL%d" % len(self.ids)
            self.ids[key] = name
            self.lines.append("constexpr Node %s[] = {%s};" % (name, ", ".join(nodes)))
        return name

    def bulk(self, s):
        return "B(%s)" % cpp_string(s)

    def simple(self, s):
        return "S(%s)" % cpp_string(s)

    def integer(self, n):
        return "I(%d)" % n

    def array(self, nodes):
        return "A(%s)" % self.span(nodes)

    def set(self, nodes):
        return "T(%s)" % self.span(nodes)

    def map(self, pairs):
        flat = []
        for k, v in pairs:
            flat += [self.bulk(k), v]
        return "M(%s)" % self.span(flat)


# --- Redis semantics ---------------------------------------------------------------------------------

def check_known(values, table, what, name):
    known = {k for k, _ in table}
    for v in values:
        if v not in known:
            die("%s: unknown %s %s" % (name, what, v))


def flag_set(pool, values, table):
    return pool.set([pool.simple(reply) for key, reply in table if reply and key in values])


def legacy_range(specs):
    """populateCommandLegacyRangeSpec: returns (firstkey, lastkey, keystep) as COMMAND INFO prints
    them, and whether the command gets the movablekeys flag."""
    def is_index_range(s):
        return bool(s["begin_search"].get("index")) and bool(s["find_keys"].get("range"))

    if not specs:
        return (0, 0, 0), False
    if len(specs) == 1 and is_index_range(specs[0]):
        s = specs[0]
        pos, rng = s["begin_search"]["index"]["pos"], s["find_keys"]["range"]
        movable = "INCOMPLETE" in s.get("flags", [])
        last = rng["lastkey"] + pos if rng["lastkey"] >= 0 else rng["lastkey"]
        return (pos, last, rng["step"]), movable

    def u32(x):
        return x & 0xFFFFFFFF

    def s32(x):
        return x - (1 << 32) if x & 0x80000000 else x

    movable, firstkey, lastkey, prev_lastkey = False, None, 0, 0
    for s in specs:
        if not is_index_range(s):
            movable = True
            continue
        pos, rng = s["begin_search"]["index"]["pos"], s["find_keys"]["range"]
        if rng["step"] != 1 or (prev_lastkey and prev_lastkey != pos - 1):
            movable = True
            continue
        if "INCOMPLETE" in s.get("flags", []):
            movable = True
        firstkey = pos if firstkey is None else min(firstkey, pos)
        abs_last = rng["lastkey"] + pos if rng["lastkey"] >= 0 else rng["lastkey"]
        lastkey = s32(max(u32(lastkey), u32(abs_last)))
        prev_lastkey = lastkey
    if firstkey is None:
        return (0, 0, 0), True
    rel_last = lastkey if lastkey < 0 else lastkey - firstkey
    last = rel_last + firstkey if rel_last >= 0 else rel_last
    return (firstkey, last, 1), movable


def acl_categories(desc):
    """The command's acl_categories plus setImplicitACLCategories."""
    flags = set(desc.get("command_flags", []))
    cats = {c.lower() for c in desc.get("acl_categories", [])}
    for c in cats:
        if c not in ACL_CATEGORIES:
            die("unknown ACL category %s" % c)
    if "WRITE" in flags:
        cats.add("write")
    if "READONLY" in flags and "scripting" not in cats:
        cats.add("read")
    if "ADMIN" in flags:
        cats |= {"admin", "dangerous"}
    if "PUBSUB" in flags:
        cats.add("pubsub")
    if "FAST" in flags:
        cats.add("fast")
    if "BLOCKING" in flags:
        cats.add("blocking")
    if "fast" not in cats:
        cats.add("slow")
    return ["@" + c for c in ACL_CATEGORIES if c in cats]


def key_spec_node(pool, spec, name):
    check_known(spec.get("flags", []), KEY_FLAGS, "key spec flag", name)
    pairs = []
    notes = optional_desc_string(spec, "notes")
    if notes is not None:
        pairs.append(("notes", pool.bulk(notes)))
    pairs.append(("flags", flag_set(pool, spec.get("flags", []), KEY_FLAGS)))

    bs = spec["begin_search"]
    if bs.get("index"):
        bs_node = pool.map([("type", pool.bulk("index")),
                            ("spec", pool.map([("index", pool.integer(bs["index"]["pos"]))]))])
    elif bs.get("keyword"):
        kw = bs["keyword"]
        bs_node = pool.map([("type", pool.bulk("keyword")),
                            ("spec", pool.map([("keyword", pool.bulk(raw_string(kw["keyword"]))),
                                               ("startfrom", pool.integer(kw["startfrom"]))]))])
    elif "unknown" in bs:
        bs_node = pool.map([("type", pool.bulk("unknown")), ("spec", pool.map([]))])
    else:
        die("%s: invalid begin_search" % name)
    pairs.append(("begin_search", bs_node))

    fk = spec["find_keys"]
    if fk.get("range"):
        r = fk["range"]
        fk_node = pool.map([("type", pool.bulk("range")),
                            ("spec", pool.map([("lastkey", pool.integer(r["lastkey"])),
                                               ("keystep", pool.integer(r["step"])),
                                               ("limit", pool.integer(r["limit"]))]))])
    elif fk.get("keynum"):
        k = fk["keynum"]
        fk_node = pool.map([("type", pool.bulk("keynum")),
                            ("spec", pool.map([("keynumidx", pool.integer(k["keynumidx"])),
                                               ("firstkey", pool.integer(k["firstkey"])),
                                               ("keystep", pool.integer(k["step"]))]))])
    elif "unknown" in fk:
        fk_node = pool.map([("type", pool.bulk("unknown")), ("spec", pool.map([]))])
    else:
        die("%s: invalid find_keys" % name)
    pairs.append(("find_keys", fk_node))
    return pool.map(pairs)


def arg_list(pool, args, name):
    """addReplyCommandArgList."""
    nodes = []
    for a in args:
        arg_name = raw_string(a["name"].lower())
        typ = a["type"]
        if typ not in ARG_TYPES:
            die("%s: unknown arg type %s" % (name, typ))
        nested = typ in ("oneof", "block")
        pairs = [("name", pool.bulk(arg_name)), ("type", pool.bulk(typ))]
        if not nested:
            display = raw_string(a["display"].lower()) if "display" in a else arg_name
            pairs.append(("display_text", pool.bulk(display)))
        if "key_spec_index" in a and a["key_spec_index"] != -1:
            pairs.append(("key_spec_index", pool.integer(a["key_spec_index"])))
        for field, upper in (("token", True), ("summary", False), ("since", False),
                             ("deprecated_since", False)):
            v = optional_desc_string(a, field, upper)
            if v is not None:
                pairs.append((field, pool.bulk(v)))
        arg_flags = [f for f, k in (("optional", "optional"), ("multiple", "multiple"),
                                    ("multiple_token", "multiple_token")) if a.get(k, False)]
        if arg_flags:
            pairs.append(("flags", pool.set([pool.simple(f) for f in arg_flags])))
        if nested:
            pairs.append(("arguments", arg_list(pool, a["arguments"], name)))
        nodes.append(pool.map(pairs))
    return pool.array(nodes)


def doc_fields(pool, desc, group):
    """addReplyCommandDocs fields, in order, without "subcommands"."""
    flat = []

    def add(k, v):
        flat.extend([pool.bulk(k), v])

    for field in ("summary", "since"):
        v = optional_desc_string(desc, field)
        if v is not None:
            add(field, pool.bulk(v))
    add("group", pool.bulk(GROUPS[group]))
    v = optional_desc_string(desc, "complexity")
    if v is not None:
        add("complexity", pool.bulk(v))
    doc_flags = desc.get("doc_flags", [])
    check_known(doc_flags, DOC_FLAGS, "doc flag", desc.get("summary"))
    if doc_flags:
        add("doc_flags", flag_set(pool, doc_flags, DOC_FLAGS))
    for field in ("deprecated_since", "replaced_by"):
        v = optional_desc_string(desc, field)
        if v is not None:
            add(field, pool.bulk(v))
    if desc.get("history"):
        add("history", pool.set([pool.array([pool.bulk(raw_string(since)), pool.bulk(raw_string(change))])
                                 for since, change in desc["history"]]))
    if desc.get("arguments"):
        add("arguments", arg_list(pool, desc["arguments"], desc.get("summary")))
    return flat


def command_meta(pool, name, desc, group, is_sub):
    """A C++ CommandMeta initializer for one command."""
    flags = desc.get("command_flags", [])
    check_known(flags, COMMAND_FLAGS, "command flag", name)
    specs = desc.get("key_specs", [])
    head = []
    if is_sub:
        (first, last, step), movable = legacy_range(specs)
        shown = set(flags) | ({"MOVABLE_KEYS"} if movable else set())
        head = [pool.bulk(name), pool.integer(desc["arity"]), flag_set(pool, shown, COMMAND_FLAGS),
                pool.integer(first), pool.integer(last), pool.integer(step)]
    tail = [
        pool.set([pool.simple(c) for c in acl_categories(desc)]),
        pool.set([pool.bulk(raw_string(t.lower())) for t in desc.get("command_tips", [])]),
        pool.set([key_spec_node(pool, s, name) for s in specs]),
    ]
    return [cpp_string(name), pool.span(head), pool.span(tail), pool.span(doc_fields(pool, desc, group))]


def load(redis_src):
    commands, subcommands = {}, {}
    for path in sorted(glob.glob(os.path.join(redis_src, "src", "commands", "*.json"))):
        with open(path, encoding="utf-8") as f:
            for name, desc in json.load(f).items():
                if "ONLY_SENTINEL" in desc.get("command_flags", []):
                    continue  # populateCommandStructure drops these outside sentinel mode
                if desc.get("container"):
                    subcommands.setdefault(desc["container"].lower(), {})[name.lower()] = desc
                else:
                    commands[name.lower()] = desc
    return commands, subcommands


def redis_version(redis_src):
    with open(os.path.join(redis_src, "src", "version.h"), encoding="utf-8") as f:
        m = re.search(r'REDIS_VERSION "([^"]+)"', f.read())
    if not m:
        die("no REDIS_VERSION in version.h")
    return m.group(1)


PROLOGUE = """\
// generated by scripts/gen_command_meta.py from Redis {version}; do not edit.
// Derived from Redis' src/commands/*.json, Copyright (c) 2006-2020, Salvatore Sanfilippo, BSD-3-Clause:
// see third_party/redis-commands/COPYRIGHT.
#include <algorithm>
#include <cstdint>
#include <span>
#include <string_view>

#include "commands/command_meta.h"

namespace larderkv::meta {{
namespace {{

constexpr Node B(std::string_view s) {{ return {{Node::kBulk, s, 0, {{}}}}; }}
constexpr Node S(std::string_view s) {{ return {{Node::kSimple, s, 0, {{}}}}; }}
constexpr Node I(int64_t n) {{ return {{Node::kInt, {{}}, n, {{}}}}; }}
constexpr Node M(std::span<const Node> kids) {{ return {{Node::kMap, {{}}, 0, kids}}; }}
constexpr Node A(std::span<const Node> kids) {{ return {{Node::kArray, {{}}, 0, kids}}; }}
constexpr Node T(std::span<const Node> kids) {{ return {{Node::kSet, {{}}, 0, kids}}; }}

"""

EPILOGUE = """
}}  // namespace

const CommandMeta* FindRedisMeta(std::string_view name) {{
  const auto* it = std::lower_bound(std::begin(kCommands), std::end(kCommands), name,
                                    [](const CommandMeta& m, std::string_view n) {{ return m.name < n; }});
  return it != std::end(kCommands) && it->name == name ? it : nullptr;
}}

}}  // namespace larderkv::meta
"""


def generate(redis_src):
    commands, subcommands = load(redis_src)
    for container in subcommands:
        if container not in commands:
            die("subcommands of unknown container %s" % container)
    pool = Pool()
    tables = []
    entries = []
    for name in sorted(commands):
        desc = commands[name]
        group = desc["group"]
        if group not in GROUPS:
            die("%s: unknown group %s" % (name, group))
        subs_span = "{}"
        subs = subcommands.get(name, {})
        if subs:
            rows = []
            for sub in sorted(subs):
                sdesc = subs[sub]
                if sdesc.get("group", group) != group:
                    die("%s|%s: group differs from its container" % (name, sub))
                rows.append(command_meta(pool, "%s|%s" % (name, sub), sdesc, group, True) + ["{}"])
            subs_span = "kSub_%s" % re.sub(r"[^a-z0-9]", "_", name)
            tables.append("constexpr CommandMeta %s[] = {%s};" %
                          (subs_span, ", ".join("{%s}" % ", ".join(r) for r in rows)))
        entries.append(command_meta(pool, name, desc, group, False) + [subs_span])
    body = [PROLOGUE.format(version=redis_version(redis_src))]
    body += [line + "\n" for line in pool.lines]
    body += [t + "\n" for t in tables]
    body.append("constexpr CommandMeta kCommands[] = {%s};\n" %
                ", ".join("{%s}" % ", ".join(e) for e in entries))
    body.append(EPILOGUE.format())
    return "".join(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--redis-src", required=True, help="Redis source tree (needs src/commands, src/version.h)")
    parser.add_argument("--out", required=True, help="output .cc path")
    parser.add_argument("--clang-format", default="clang-format-18")
    args = parser.parse_args()
    code = generate(args.redis_src)
    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    style = "--style=file:" + os.path.join(repo, ".clang-format")  # the repo's style wherever --out points
    formatted = subprocess.run([args.clang_format, style, "--assume-filename=command_meta_gen.cc"],
                               input=code, capture_output=True, text=True, check=True, cwd=repo).stdout
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(formatted)


if __name__ == "__main__":
    main()
