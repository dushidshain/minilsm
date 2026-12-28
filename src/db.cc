#include "minilsm/db.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

namespace minilsm {

namespace fs = std::filesystem;

std::string DB::SSTPath(uint64_t num) const {
  return (fs::path(dir_) / ("sst_" + std::to_string(num) + ".sst")).string();
}

std::string DB::WALPath(uint64_t num) const {
  return (fs::path(dir_) / ("wal_" + std::to_string(num) + ".log")).string();
}

std::string DB::ManifestPath() const {
  return (fs::path(dir_) / "MANIFEST").string();
}

std::string DB::ManifestTmpPath() const {
  return (fs::path(dir_) / "MANIFEST.tmp").string();
}

Status DB::Open(const std::string& path, const Options& options,
                std::unique_ptr<DB>* db) {
  auto instance = std::unique_ptr<DB>(new DB());
  instance->dir_ = path;
  instance->options_ = options;
  Status s = instance->Init();
  if (!s.ok()) return s;
  *db = std::move(instance);
  return Status::OK();
}

DB::~DB() { Close(); }

Status DB::Init() {
  std::error_code ec;
  fs::create_directories(dir_, ec);
  if (ec) {
    return Status::IOError("failed to create DB directory: " + ec.message());
  }
  mem_ = std::make_unique<MemTable>();

  Status s;
  if (fs::exists(ManifestPath(), ec)) {
    s = InitFromManifest();
  } else {
    s = InitFresh();
  }
  if (!s.ok()) return s;

  if (mem_->ApproximateSize() >= options_.write_buffer_size) {
    s = FlushMemTableLocked();
    if (!s.ok()) return s;
  }

  bg_thread_ = std::thread(&DB::BGThread, this);
  return Status::OK();
}

Status DB::InitFresh() {
  next_file_number_ = 1;
  wal_num_ = next_file_number_++;
  wal_ = std::make_unique<WALWriter>(WALPath(wal_num_));
  Status s = wal_->Open(false);
  if (!s.ok()) return s;
  return WriteManifest(next_file_number_, wal_num_, files_);
}

Status DB::InitFromManifest() {
  std::ifstream in(ManifestPath().c_str(), std::ios::binary);
  if (!in.is_open()) {
    return Status::IOError("failed to open MANIFEST: " + ManifestPath());
  }

  std::string line;
  if (!std::getline(in, line)) {
    return Status::Corruption("empty MANIFEST");
  }
  if (!line.empty() && line.back() == '\r') line.pop_back();
  if (line != "MINILSM_MANIFEST_V1") {
    return Status::Corruption("unsupported MANIFEST version: " + line);
  }

  uint64_t next_file = 0;
  uint64_t wal_num = 0;
  std::vector<uint64_t> sst_nums;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::istringstream iss(line);
    std::string tag;
    uint64_t value = 0;
    if (!(iss >> tag)) continue;
    if (!(iss >> value)) {
      return Status::Corruption("bad MANIFEST line: " + line);
    }
    if (tag == "next_file") {
      next_file = value;
    } else if (tag == "wal") {
      wal_num = value;
    } else if (tag == "sst") {
      sst_nums.push_back(value);
    } else {
      return Status::Corruption("unknown MANIFEST tag: " + tag);
    }
  }
  if (next_file == 0 || wal_num == 0) {
    return Status::Corruption("MANIFEST is missing required fields");
  }

  next_file_number_ = next_file;
  wal_num_ = wal_num;
  files_.clear();
  uint64_t max_num = wal_num;
  for (uint64_t num : sst_nums) {
    std::shared_ptr<SSTable> table;
    Status s = SSTable::Open(SSTPath(num), &table);
    if (!s.ok()) return s;
    last_sequence_ = std::max(last_sequence_, table->max_seq());
    files_.push_back(std::move(table));
    max_num = std::max(max_num, num);
  }
  std::sort(files_.begin(), files_.end(),
            [](const std::shared_ptr<SSTable>& a,
               const std::shared_ptr<SSTable>& b) {
              return a->file_number() > b->file_number();
            });
  if (next_file_number_ <= max_num) next_file_number_ = max_num + 1;

  std::vector<WALRecord> records;
  bool truncated = false;
  Status s = RecoverWAL(WALPath(wal_num_), &records, &truncated);
  if (!s.ok()) return s;
  wal_truncated_ = truncated;
  for (const WALRecord& record : records) {
    mem_->Add(record.seq, record.type, record.key, record.value);
    last_sequence_ = std::max(last_sequence_, record.seq);
  }
  recovered_.store(records.size());

  wal_ = std::make_unique<WALWriter>(WALPath(wal_num_));
  return wal_->Open(true);
}

Status DB::WriteManifest(
    uint64_t next_file, uint64_t wal_num,
    const std::vector<std::shared_ptr<SSTable>>& files) const {
  const std::string tmp = ManifestTmpPath();
  {
    std::ofstream out(tmp.c_str(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Status::IOError("failed to write MANIFEST: " + tmp);
    }
    out << "MINILSM_MANIFEST_V1\n";
    out << "next_file " << next_file << "\n";
    out << "wal " << wal_num << "\n";
    for (const auto& f : files) {
      out << "sst " << f->file_number() << "\n";
    }
    out.flush();
    if (!out.good()) return Status::IOError("failed to flush MANIFEST: " + tmp);
  }

  std::error_code ec;
  fs::remove(ManifestPath(), ec);
  ec.clear();
  fs::rename(tmp, ManifestPath(), ec);
  if (ec) {
    return Status::IOError("failed to install MANIFEST: " + ec.message());
  }
  return Status::OK();
}

Status DB::Put(const std::string& key, const std::string& value) {
  std::unique_lock<std::shared_mutex> lock(mu_);
  if (closed_) return Status::IOError("DB is closed");
  const uint64_t seq = ++last_sequence_;
  Status s = wal_->Append(seq, ValueType::kValue, key, value);
  if (!s.ok()) {
    --last_sequence_;
    return s;
  }
  mem_->Add(seq, ValueType::kValue, key, value);
  puts_.fetch_add(1);
  if (mem_->ApproximateSize() >= options_.write_buffer_size) {
    s = FlushMemTableLocked();
  }
  return s;
}

Status DB::Delete(const std::string& key) {
  std::unique_lock<std::shared_mutex> lock(mu_);
  if (closed_) return Status::IOError("DB is closed");
  const uint64_t seq = ++last_sequence_;
  Status s = wal_->Append(seq, ValueType::kDeletion, key, "");
  if (!s.ok()) {
    --last_sequence_;
    return s;
  }
  mem_->Add(seq, ValueType::kDeletion, key, "");
  deletes_.fetch_add(1);
  if (mem_->ApproximateSize() >= options_.write_buffer_size) {
    s = FlushMemTableLocked();
  }
  return s;
}

Status DB::Get(const std::string& key, std::string* value) const {
  std::shared_lock<std::shared_mutex> lock(mu_);
  gets_.fetch_add(1);
  if (closed_) return Status::IOError("DB is closed");

  LookupResult result = mem_->Lookup(key, last_sequence_, value);
  if (result == LookupResult::kFound) return Status::OK();
  if (result == LookupResult::kDeleted) return Status::NotFound(key);

  for (const auto& file : files_) {
    result = file->Lookup(key, last_sequence_, value);
    if (result == LookupResult::kFound) return Status::OK();
    if (result == LookupResult::kDeleted) return Status::NotFound(key);
  }
  return Status::NotFound(key);
}

Status DB::Flush() {
  std::unique_lock<std::shared_mutex> lock(mu_);
  if (closed_) return Status::IOError("DB is closed");
  if (mem_->Empty()) return Status::OK();
  return FlushMemTableLocked();
}

Status DB::FlushMemTableLocked() {
  if (mem_->Empty()) return Status::OK();

  std::vector<MemEntry> entries;
  mem_->Collect(&entries);

  const uint64_t sst_num = next_file_number_++;
  const uint64_t new_wal_num = next_file_number_++;
  const std::string sst_path = SSTPath(sst_num);
  const std::string new_wal_path = WALPath(new_wal_num);

  Status s = SSTable::Write(sst_path, entries, options_.bloom_bits_per_key);
  if (!s.ok()) {
    next_file_number_ -= 2;
    return s;
  }

  std::shared_ptr<SSTable> table;
  s = SSTable::Open(sst_path, &table);
  if (!s.ok()) {
    std::error_code ec;
    fs::remove(sst_path, ec);
    next_file_number_ -= 2;
    return s;
  }

  auto new_wal = std::make_unique<WALWriter>(new_wal_path);
  s = new_wal->Open(false);
  if (!s.ok()) {
    std::error_code ec;
    fs::remove(sst_path, ec);
    next_file_number_ -= 2;
    return s;
  }

  std::vector<std::shared_ptr<SSTable>> new_files;
  new_files.reserve(files_.size() + 1);
  new_files.push_back(table);
  for (const auto& f : files_) new_files.push_back(f);

  s = WriteManifest(next_file_number_, new_wal_num, new_files);
  if (!s.ok()) {
    new_wal->Close();
    std::error_code ec;
    fs::remove(sst_path, ec);
    fs::remove(new_wal_path, ec);
    next_file_number_ -= 2;
    return s;
  }

  const uint64_t old_wal_num = wal_num_;
  if (wal_) {
    wal_->Close();
    wal_.reset();
  }
  std::error_code ec;
  fs::remove(WALPath(old_wal_num), ec);

  wal_ = std::move(new_wal);
  wal_num_ = new_wal_num;
  files_ = std::move(new_files);
  mem_ = std::make_unique<MemTable>();
  flushes_.fetch_add(1);
  // Wake the background worker so it re-checks the compaction trigger.
  compact_cv_.notify_all();
  return Status::OK();
}

Status DB::CompactLocked() {
  if (files_.size() < 2) return Status::OK();

  size_t total_entries = 0;
  for (const auto& f : files_) total_entries += f->entry_count();

  std::vector<MemEntry> all;
  all.reserve(total_entries);
  for (const auto& f : files_) {
    f->ForEach([&all](const MemEntry& entry) { all.push_back(entry); });
  }
  const InternalKeyLess less;
  std::sort(all.begin(), all.end(),
            [&less](const MemEntry& a, const MemEntry& b) {
              return less(a.key, b.key);
            });

  // Full merge: keep only the newest version of each user key and drop
  // tombstones because every older table participates in this compaction.
  std::vector<MemEntry> compacted;
  compacted.reserve(all.size());
  std::string last_user_key;
  bool first = true;
  for (const MemEntry& entry : all) {
    if (!first && entry.key.user_key == last_user_key) continue;
    first = false;
    last_user_key = entry.key.user_key;
    if (entry.key.type == ValueType::kDeletion) continue;
    compacted.push_back(entry);
  }

  const uint64_t new_num = next_file_number_++;
  const std::string new_path = SSTPath(new_num);
  Status s = SSTable::Write(new_path, compacted, options_.bloom_bits_per_key);
  if (!s.ok()) {
    --next_file_number_;
    return s;
  }

  std::shared_ptr<SSTable> new_table;
  s = SSTable::Open(new_path, &new_table);
  if (!s.ok()) {
    std::error_code ec;
    fs::remove(new_path, ec);
    --next_file_number_;
    return s;
  }

  std::vector<std::shared_ptr<SSTable>> new_files{new_table};
  s = WriteManifest(next_file_number_, wal_num_, new_files);
  if (!s.ok()) {
    std::error_code ec;
    fs::remove(new_path, ec);
    --next_file_number_;
    return s;
  }

  std::vector<std::shared_ptr<SSTable>> old_files = files_;
  files_ = std::move(new_files);
  for (const auto& f : old_files) {
    std::error_code ec;
    fs::remove(f->path(), ec);
  }
  compactions_.fetch_add(1);
  return Status::OK();
}

Status DB::CompactAll() {
  std::unique_lock<std::shared_mutex> lock(mu_);
  if (closed_) return Status::IOError("DB is closed");
  if (files_.size() < 2) return Status::OK();
  return CompactLocked();
}

void DB::BGThread() {
  for (;;) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    compact_cv_.wait(lock, [this] {
      return bg_stop_ ||
             (options_.enable_background_compaction && !closed_ &&
              files_.size() >=
                  static_cast<size_t>(options_.level0_compaction_trigger));
    });
    if (bg_stop_) break;
    if (!closed_ && files_.size() >= 2) {
      Status s = CompactLocked();
      if (!s.ok() && !bg_stop_) {
        // Avoid a tight retry loop on a persistent background error.
        compact_cv_.wait_for(lock, std::chrono::milliseconds(100),
                             [this] { return bg_stop_; });
      }
    }
  }
}

Stats DB::GetStats() const {
  std::shared_lock<std::shared_mutex> lock(mu_);
  Stats stats;
  stats.puts = puts_.load();
  stats.deletes = deletes_.load();
  stats.gets = gets_.load();
  stats.flushes = flushes_.load();
  stats.compactions = compactions_.load();
  stats.recovered_records = recovered_.load();
  stats.sst_files = files_.size();
  stats.memtable_bytes = mem_ ? mem_->ApproximateSize() : 0;
  uint64_t disk = 0;
  for (const auto& f : files_) disk += f->file_size();
  std::error_code ec;
  const auto wal_path = fs::path(WALPath(wal_num_));
  if (fs::exists(wal_path, ec)) {
    disk += static_cast<uint64_t>(fs::file_size(wal_path, ec));
  }
  stats.disk_bytes = disk;
  stats.wal_truncated = wal_truncated_;
  return stats;
}

void DB::Close() {
  {
    std::unique_lock<std::shared_mutex> lock(mu_);
    if (closed_) return;
    closed_ = true;
    bg_stop_ = true;
  }
  compact_cv_.notify_all();
  if (bg_thread_.joinable()) bg_thread_.join();
  std::unique_lock<std::shared_mutex> lock(mu_);
  if (wal_) {
    wal_->Close();
    wal_.reset();
  }
  files_.clear();
  mem_.reset();
}

}  // namespace minilsm