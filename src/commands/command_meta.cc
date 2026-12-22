#include "commands/command_meta.h"

namespace larderkv::meta {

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
