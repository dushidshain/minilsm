#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "minilsm/bloom_filter.h"
#include "minilsm/status.h"
#include "minilsm/types.h"

namespace minilsm {

// Immutable sorted table stored on disk. File layout:
//   [data entries...][sparse index][bloom filter][footer (40B)]
//
// Data entry: [key_len 4B][seq 8B][type 1B][key][val_len 4B][value]
// Footer:     [index_off 8B][index_size 8B][bloom_off 8B][bloom_size 8B][magic 8B]
//
// On Open the whole file is buffered in memory, while point lookups still go
// through the sparse index and bloom filter.
class SSTable {
 public:
  static Status Write(const std::string& path,
                      const std::vector<MemEntry>& entries,
                      int bloom_bits_per_key,
                      uint64_t* file_size = nullptr);

  static Status Open(const std::string& path, std::shared_ptr<SSTable>* table);

  // Finds the newest version of user_key with seq <= snapshot.
  LookupResult Lookup(const std::string& user_key, uint64_t snapshot,
                      std::string* value) const;

  void ForEach(const std::function<void(const MemEntry&)>& fn) const;

  const std::string& path() const { return path_; }
  uint64_t file_number() const { return file_number_; }
  uint64_t file_size() const { return file_size_; }
  uint64_t max_seq() const { return max_seq_; }
  size_t entry_count() const { return entry_count_; }
  size_t bloom_bytes() const { return bloom_.byte_size(); }
  size_t index_entries() const { return index_.size(); }

 private:
  struct IndexEntry {
    InternalKey key;
    uint64_t offset = 0;
  };

  static void AppendEntry(std::string& dst, const MemEntry& entry);
  bool DecodeEntry(size_t pos, MemEntry* entry, size_t* next_pos) const;

  std::string path_;
  uint64_t file_number_ = 0;
  uint64_t file_size_ = 0;
  uint64_t max_seq_ = 0;
  uint64_t data_end_ = 0;
  std::string data_;
  std::vector<IndexEntry> index_;
  BloomFilter bloom_;
  size_t entry_count_ = 0;

  static constexpr size_t kIndexInterval = 16;
  static constexpr uint64_t kMagic = 0x4D494E494C534D31ULL;  // "MINILSM1"
};

}  // namespace minilsm