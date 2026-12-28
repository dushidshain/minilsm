#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "minilsm/memtable.h"
#include "minilsm/sstable.h"
#include "minilsm/status.h"
#include "minilsm/wal.h"

namespace minilsm {

struct Options {
  size_t write_buffer_size = 1 << 20;  // flush memtable to SSTable after 1 MiB
  int bloom_bits_per_key = 10;
  int level0_compaction_trigger = 4;
  bool enable_background_compaction = true;
};

struct Stats {
  uint64_t puts = 0;
  uint64_t deletes = 0;
  uint64_t gets = 0;
  uint64_t flushes = 0;
  uint64_t compactions = 0;
  uint64_t recovered_records = 0;
  size_t sst_files = 0;
  uint64_t memtable_bytes = 0;
  uint64_t disk_bytes = 0;
  bool wal_truncated = false;
};

// A small LSM-tree key-value store:
//   WAL -> MemTable (skiplist) -> immutable SSTables -> full-merge compaction
class DB {
 public:
  static Status Open(const std::string& path, const Options& options,
                     std::unique_ptr<DB>* db);

  ~DB();

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  Status Put(const std::string& key, const std::string& value);
  Status Delete(const std::string& key);
  Status Get(const std::string& key, std::string* value) const;

  // Forces the current memtable into a new SSTable.
  Status Flush();

  // Synchronously compacts all SSTables into one.
  Status CompactAll();

  Stats GetStats() const;
  void Close();

 private:
  DB() = default;

  Status Init();
  Status InitFresh();
  Status InitFromManifest();
  Status WriteManifest(uint64_t next_file, uint64_t wal_num,
                       const std::vector<std::shared_ptr<SSTable>>& files) const;

  Status FlushMemTableLocked();
  Status CompactLocked();
  void BGThread();

  std::string SSTPath(uint64_t num) const;
  std::string WALPath(uint64_t num) const;
  std::string ManifestPath() const;
  std::string ManifestTmpPath() const;

  std::string dir_;
  Options options_;
  mutable std::shared_mutex mu_;
  std::condition_variable_any compact_cv_;
  bool bg_stop_ = false;
  bool compact_requested_ = false;
  bool closed_ = false;
  std::thread bg_thread_;

  std::unique_ptr<MemTable> mem_;
  std::unique_ptr<WALWriter> wal_;
  // Newest first (highest file number first).
  std::vector<std::shared_ptr<SSTable>> files_;

  uint64_t next_file_number_ = 1;
  uint64_t wal_num_ = 0;
  uint64_t last_sequence_ = 0;

  std::atomic<uint64_t> puts_{0};
  std::atomic<uint64_t> deletes_{0};
  mutable std::atomic<uint64_t> gets_{0};
  std::atomic<uint64_t> flushes_{0};
  std::atomic<uint64_t> compactions_{0};
  std::atomic<uint64_t> recovered_{0};
  bool wal_truncated_ = false;
};

}  // namespace minilsm