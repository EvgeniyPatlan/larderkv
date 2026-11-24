#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "storage/column_family.h"

namespace larderkv {

// A DeletePrefix (is_prefix: lo = the prefix) or DeleteRange [lo, hi) a transaction committed.
struct RangeDelete {
  ColumnFamily cf = ColumnFamily::kMeta;
  std::string lo;
  std::string hi;  // DeleteRange only; empty = to the end
  bool is_prefix = true;
  uint64_t elements = 0;  // elements the range is known to delete (a collection delete); 0 = unknown
};

// Told about the range deletes of each committed write (Engine, M3 plan E6). Called on the
// committing thread while its key stripes and the gate are still held: implementations must
// only record or enqueue, never block on storage.
class CommitListener {
 public:
  virtual ~CommitListener() = default;
  virtual void OnCommitted(const std::vector<RangeDelete>& deletes) = 0;
};

}  // namespace larderkv
