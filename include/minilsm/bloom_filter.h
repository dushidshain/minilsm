#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "minilsm/status.h"

namespace minilsm {

// Bloom filter with double hashing. A negative result means the key is
// definitely absent; a positive result means it is probably present.
class BloomFilter {
 public:
  BloomFilter() = default;

  static BloomFilter Create(const std::vector<std::string>& keys,
                            int bits_per_key = 10);

  bool KeyMayMatch(const std::string& key) const;

  // Format: [k (4B)][byte_len (4B)][bits...]
  std::string Serialize() const;
  static Status Parse(const std::string& data, BloomFilter* out);

  bool Empty() const { return data_.empty(); }
  uint32_t bit_count() const { return bits_; }
  size_t byte_size() const { return data_.size(); }
  int num_probes() const { return k_; }

 private:
  int k_ = 0;
  uint32_t bits_ = 0;
  std::string data_;
};

}  // namespace minilsm