#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "minilsm/skip_list.h"
#include "minilsm/types.h"

namespace minilsm {

// In-memory sorted table backed by a skiplist. All mutations are serialized by
// DB's unique lock; lookups happen under a shared lock.
class MemTable {
 public:
  void Add(uint64_t seq, ValueType type, const std::string& key,
           const std::string& value);

  // Returns the newest version of user_key whose sequence number <= snapshot.
  LookupResult Lookup(const std::string& user_key, uint64_t snapshot,
                      std::string* value) const;

  // Entries in InternalKey order (used to build an SSTable on flush).
  void Collect(std::vector<MemEntry>* out) const;

  size_t ApproximateSize() const { return mem_usage_; }
  bool Empty() const { return list_.empty(); }

 private:
  using Skip = SkipList<InternalKey, std::string, InternalKeyLess>;
  Skip list_;
  size_t mem_usage_ = 0;
};

}  // namespace minilsm