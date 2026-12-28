#include "minilsm/bloom_filter.h"

#include <algorithm>
#include <cstdint>

#include "minilsm/util.h"

namespace minilsm {

BloomFilter BloomFilter::Create(const std::vector<std::string>& keys,
                                int bits_per_key) {
  BloomFilter filter;
  if (bits_per_key < 1) bits_per_key = 1;
  const uint32_t raw_bits = std::max<uint32_t>(
      64u, static_cast<uint32_t>(keys.size()) * static_cast<uint32_t>(bits_per_key));
  // Round up to a whole byte so bit_count() round-trips exactly through Parse().
  const uint32_t bits = ((raw_bits + 7u) / 8u) * 8u;
  int k = static_cast<int>(bits_per_key * 0.69);
  if (k < 1) k = 1;
  if (k > 30) k = 30;

  filter.k_ = k;
  filter.bits_ = bits;
  filter.data_.assign((bits + 7u) / 8u, '\0');

  for (const std::string& key : keys) {
    const uint64_t h1 = Hash64(key, 0xbc9f1d34ULL);
    const uint64_t h2 = Hash64(key, 0x2f6e2b1aULL) | 1ULL;
    for (int i = 0; i < k; ++i) {
      const uint64_t bitpos = (h1 + static_cast<uint64_t>(i) * h2) % bits;
      filter.data_[bitpos / 8u] =
          static_cast<char>(static_cast<uint8_t>(filter.data_[bitpos / 8u]) |
                            static_cast<uint8_t>(1u << (bitpos % 8u)));
    }
  }
  return filter;
}

bool BloomFilter::KeyMayMatch(const std::string& key) const {
  if (data_.empty()) return true;  // no filter present
  if (bits_ == 0) return false;
  const uint64_t h1 = Hash64(key, 0xbc9f1d34ULL);
  const uint64_t h2 = Hash64(key, 0x2f6e2b1aULL) | 1ULL;
  for (int i = 0; i < k_; ++i) {
    const uint64_t bitpos = (h1 + static_cast<uint64_t>(i) * h2) % bits_;
    const uint8_t byte = static_cast<uint8_t>(data_[bitpos / 8u]);
    if ((byte & static_cast<uint8_t>(1u << (bitpos % 8u))) == 0) {
      return false;
    }
  }
  return true;
}

std::string BloomFilter::Serialize() const {
  std::string out;
  PutFixed32(out, static_cast<uint32_t>(k_));
  PutFixed32(out, static_cast<uint32_t>(data_.size()));
  out.append(data_);
  return out;
}

Status BloomFilter::Parse(const std::string& data, BloomFilter* out) {
  size_t pos = 0;
  uint32_t k = 0;
  uint32_t byte_len = 0;
  if (!DecodeFixed32(data, pos, &k) || !DecodeFixed32(data, pos, &byte_len)) {
    return Status::Corruption("bloom filter header truncated");
  }
  if (k > 30) return Status::Corruption("invalid bloom probe count");
  if (byte_len > data.size() - pos) {
    return Status::Corruption("bloom filter payload truncated");
  }
  out->k_ = static_cast<int>(k);
  out->bits_ = byte_len * 8u;
  out->data_.assign(data.data() + pos, byte_len);
  return Status::OK();
}

}  // namespace minilsm