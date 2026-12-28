#pragma once

#include <cstdint>
#include <string>

namespace minilsm {

enum class ValueType : uint8_t {
  kDeletion = 0,
  kValue = 1,
};

struct InternalKey {
  std::string user_key;
  uint64_t seq = 0;
  ValueType type = ValueType::kValue;
};

// Internal ordering: user_key ascending, sequence descending (newest first),
// then value type ascending for deterministic tie-breaking.
struct InternalKeyLess {
  bool operator()(const InternalKey& a, const InternalKey& b) const {
    if (a.user_key != b.user_key) return a.user_key < b.user_key;
    if (a.seq != b.seq) return a.seq > b.seq;
    return static_cast<uint8_t>(a.type) < static_cast<uint8_t>(b.type);
  }
};

inline bool InternalKeyEqual(const InternalKey& a, const InternalKey& b) {
  return a.user_key == b.user_key && a.seq == b.seq && a.type == b.type;
}

struct MemEntry {
  InternalKey key;
  std::string value;
};

enum class LookupResult : uint8_t {
  kNotFound = 0,
  kFound = 1,
  kDeleted = 2,
};

}  // namespace minilsm