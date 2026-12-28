#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace minilsm {

// CRC32 (IEEE 802.3, poly 0xEDB88320), used for WAL record integrity.
uint32_t Crc32(const char* data, size_t len);

inline uint32_t Crc32(const std::string& data) {
  return Crc32(data.data(), data.size());
}

inline void PutFixed8(std::string& dst, uint8_t v) {
  dst.push_back(static_cast<char>(v));
}

inline void PutFixed32(std::string& dst, uint32_t v) {
  for (int i = 0; i < 4; ++i) {
    dst.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
  }
}

inline void PutFixed64(std::string& dst, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    dst.push_back(static_cast<char>((v >> (8 * i)) & 0xFFu));
  }
}

inline bool DecodeFixed8(const std::string& src, size_t& pos, uint8_t* out) {
  if (pos + 1 > src.size()) return false;
  *out = static_cast<uint8_t>(src[pos]);
  pos += 1;
  return true;
}

inline bool DecodeFixed32(const std::string& src, size_t& pos, uint32_t* out) {
  if (pos + 4 > src.size()) return false;
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<uint32_t>(static_cast<uint8_t>(src[pos + i])) << (8 * i);
  }
  pos += 4;
  *out = v;
  return true;
}

inline bool DecodeFixed64(const std::string& src, size_t& pos, uint64_t* out) {
  if (pos + 8 > src.size()) return false;
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(static_cast<uint8_t>(src[pos + i])) << (8 * i);
  }
  pos += 8;
  *out = v;
  return true;
}

inline uint64_t DecodeFixed64At(const std::string& src, size_t pos) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(static_cast<uint8_t>(src[pos + i])) << (8 * i);
  }
  return v;
}

// FNV-1a followed by a splitmix64-style finalizer.
inline uint64_t Hash64(const char* data, size_t len, uint64_t seed) {
  uint64_t h = 1469598103934665603ULL ^ seed;
  for (size_t i = 0; i < len; ++i) {
    h ^= static_cast<uint8_t>(data[i]);
    h *= 1099511628211ULL;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  h *= 0xc4ceb9fe1a85ec53ULL;
  h ^= h >> 33;
  return h;
}

inline uint64_t Hash64(const std::string& s, uint64_t seed) {
  return Hash64(s.data(), s.size(), seed);
}

}  // namespace minilsm