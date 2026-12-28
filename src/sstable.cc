#include "minilsm/sstable.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <utility>

#include "minilsm/util.h"

namespace minilsm {
namespace {

constexpr size_t kFooterSize = 40;

uint64_t ParseFileNumber(const std::string& path) {
  const std::string name = std::filesystem::path(path).filename().string();
  if (name.rfind("sst_", 0) != 0) return 0;
  const size_t dot = name.rfind(".sst");
  if (dot == std::string::npos || dot <= 4) return 0;
  try {
    return std::stoull(name.substr(4, dot - 4));
  } catch (...) {
    return 0;
  }
}

}  // namespace

void SSTable::AppendEntry(std::string& dst, const MemEntry& entry) {
  PutFixed32(dst, static_cast<uint32_t>(entry.key.user_key.size()));
  PutFixed64(dst, entry.key.seq);
  PutFixed8(dst, static_cast<uint8_t>(entry.key.type));
  dst.append(entry.key.user_key);
  PutFixed32(dst, static_cast<uint32_t>(entry.value.size()));
  dst.append(entry.value);
}

bool SSTable::DecodeEntry(size_t pos, MemEntry* entry, size_t* next_pos) const {
  if (pos + 4 > data_end_) return false;
  size_t p = pos;
  uint32_t key_len = 0;
  if (!DecodeFixed32(data_, p, &key_len)) return false;
  if (p + 8 + 1 > data_end_) return false;
  uint64_t seq = 0;
  uint8_t type = 0;
  if (!DecodeFixed64(data_, p, &seq) || !DecodeFixed8(data_, p, &type)) {
    return false;
  }
  if (type > 1 || key_len > data_end_ - p) return false;
  std::string key = data_.substr(p, key_len);
  p += key_len;

  if (p + 4 > data_end_) return false;
  uint32_t value_len = 0;
  if (!DecodeFixed32(data_, p, &value_len)) return false;
  if (value_len > data_end_ - p) return false;
  std::string value = data_.substr(p, value_len);
  p += value_len;

  entry->key.user_key = std::move(key);
  entry->key.seq = seq;
  entry->key.type = type == 0 ? ValueType::kDeletion : ValueType::kValue;
  entry->value = std::move(value);
  *next_pos = p;
  return true;
}

Status SSTable::Write(const std::string& path,
                      const std::vector<MemEntry>& entries,
                      int bloom_bits_per_key, uint64_t* file_size) {
  std::string data;
  data.reserve(entries.size() * 64 + 64);

  std::vector<IndexEntry> index;
  std::vector<std::string> keys;
  keys.reserve(entries.size());

  for (size_t i = 0; i < entries.size(); ++i) {
    if (i % kIndexInterval == 0) {
      IndexEntry ie;
      ie.key = entries[i].key;
      ie.offset = data.size();
      index.push_back(std::move(ie));
    }
    AppendEntry(data, entries[i]);
    if (keys.empty() || keys.back() != entries[i].key.user_key) {
      keys.push_back(entries[i].key.user_key);
    }
  }

  const BloomFilter bloom = BloomFilter::Create(keys, bloom_bits_per_key);
  const std::string bloom_buf = bloom.Serialize();

  std::string index_buf;
  PutFixed32(index_buf, static_cast<uint32_t>(index.size()));
  for (const IndexEntry& ie : index) {
    PutFixed32(index_buf, static_cast<uint32_t>(ie.key.user_key.size()));
    PutFixed64(index_buf, ie.key.seq);
    PutFixed8(index_buf, static_cast<uint8_t>(ie.key.type));
    index_buf.append(ie.key.user_key);
    PutFixed64(index_buf, ie.offset);
  }

  const uint64_t index_offset = data.size();
  std::string out = std::move(data);
  out.append(index_buf);
  const uint64_t bloom_offset = out.size();
  out.append(bloom_buf);

  PutFixed64(out, index_offset);
  PutFixed64(out, static_cast<uint64_t>(index_buf.size()));
  PutFixed64(out, bloom_offset);
  PutFixed64(out, static_cast<uint64_t>(bloom_buf.size()));
  PutFixed64(out, kMagic);

  std::ofstream f(path.c_str(), std::ios::binary | std::ios::trunc);
  if (!f.is_open()) {
    return Status::IOError("failed to create SSTable: " + path);
  }
  f.write(out.data(), static_cast<std::streamsize>(out.size()));
  f.flush();
  if (!f.good()) {
    return Status::IOError("failed to write SSTable: " + path);
  }
  f.close();
  if (file_size != nullptr) *file_size = out.size();
  return Status::OK();
}

Status SSTable::Open(const std::string& path, std::shared_ptr<SSTable>* table) {
  std::ifstream in(path.c_str(), std::ios::binary);
  if (!in.is_open()) {
    return Status::IOError("failed to open SSTable: " + path);
  }
  in.seekg(0, std::ios::end);
  const std::streamoff file_size = in.tellg();
  if (file_size < 0 || static_cast<size_t>(file_size) < kFooterSize) {
    return Status::Corruption("SSTable file too small: " + path);
  }
  in.seekg(0, std::ios::beg);

  auto t = std::make_shared<SSTable>();
  t->path_ = path;
  t->file_size_ = static_cast<uint64_t>(file_size);
  t->file_number_ = ParseFileNumber(path);
  t->data_.resize(static_cast<size_t>(file_size));
  in.read(&t->data_[0], file_size);
  if (!in) return Status::IOError("failed to read SSTable: " + path);

  const std::string& d = t->data_;
  const size_t foot = d.size() - kFooterSize;
  const uint64_t index_off = DecodeFixed64At(d, foot);
  const uint64_t index_size = DecodeFixed64At(d, foot + 8);
  const uint64_t bloom_off = DecodeFixed64At(d, foot + 16);
  const uint64_t bloom_size = DecodeFixed64At(d, foot + 24);
  const uint64_t magic = DecodeFixed64At(d, foot + 32);
  if (magic != kMagic) return Status::Corruption("bad SSTable magic: " + path);

  const uint64_t body = static_cast<uint64_t>(foot);
  if (index_off > body || index_size > body - index_off ||
      bloom_off > body || bloom_size > body - bloom_off) {
    return Status::Corruption("SSTable footer offsets out of range: " + path);
  }
  t->data_end_ = index_off;

  Status s = BloomFilter::Parse(d.substr(static_cast<size_t>(bloom_off),
                                         static_cast<size_t>(bloom_size)),
                                &t->bloom_);
  if (!s.ok()) return s;

  size_t p = static_cast<size_t>(index_off);
  const size_t index_end = static_cast<size_t>(index_off + index_size);
  if (p + 4 > index_end) {
    return Status::Corruption("SSTable index truncated: " + path);
  }
  uint32_t count = 0;
  DecodeFixed32(d, p, &count);
  t->index_.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t key_len = 0;
    uint64_t seq = 0;
    uint64_t offset = 0;
    uint8_t type = 0;
    if (p + 4 > index_end || !DecodeFixed32(d, p, &key_len)) {
      return Status::Corruption("SSTable index entry truncated: " + path);
    }
    if (p + 8 + 1 > index_end || !DecodeFixed64(d, p, &seq) ||
        !DecodeFixed8(d, p, &type) || type > 1) {
      return Status::Corruption("SSTable index key truncated: " + path);
    }
    if (key_len > index_end - p) {
      return Status::Corruption("SSTable index key overflows: " + path);
    }
    std::string key = d.substr(p, key_len);
    p += key_len;
    if (p + 8 > index_end || !DecodeFixed64(d, p, &offset)) {
      return Status::Corruption("SSTable index offset truncated: " + path);
    }
    if (t->data_end_ > 0 && offset >= t->data_end_) {
      return Status::Corruption("SSTable index offset out of data range: " + path);
    }
    IndexEntry ie;
    ie.key = {std::move(key), seq, type == 0 ? ValueType::kDeletion : ValueType::kValue};
    ie.offset = offset;
    t->index_.push_back(std::move(ie));
  }
  if (p != index_end) {
    return Status::Corruption("SSTable index has trailing bytes: " + path);
  }

  size_t q = 0;
  size_t entries = 0;
  while (q < t->data_end_) {
    MemEntry entry;
    size_t next = 0;
    if (!t->DecodeEntry(q, &entry, &next)) {
      return Status::Corruption("corrupt SSTable data entry: " + path);
    }
    if (entry.key.seq > t->max_seq_) t->max_seq_ = entry.key.seq;
    q = next;
    ++entries;
  }
  if (q != t->data_end_) {
    return Status::Corruption("SSTable data section length mismatch: " + path);
  }
  t->entry_count_ = entries;

  *table = std::move(t);
  return Status::OK();
}

LookupResult SSTable::Lookup(const std::string& user_key, uint64_t snapshot,
                             std::string* value) const {
  if (data_end_ == 0 || index_.empty()) return LookupResult::kNotFound;
  if (!bloom_.KeyMayMatch(user_key)) return LookupResult::kNotFound;

  const InternalKey target{user_key, snapshot, ValueType::kDeletion};
  const InternalKeyLess less;
  size_t lo = 0;
  size_t hi = index_.size();
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (!less(target, index_[mid].key)) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  size_t pos = 0;
  if (lo > 0) pos = static_cast<size_t>(index_[lo - 1].offset);
  while (pos < data_end_) {
    MemEntry entry;
    size_t next = 0;
    if (!DecodeEntry(pos, &entry, &next)) break;
    if (less(entry.key, target)) {
      pos = next;
      continue;
    }
    if (entry.key.user_key != user_key) return LookupResult::kNotFound;
    if (entry.key.type == ValueType::kDeletion) return LookupResult::kDeleted;
    if (value != nullptr) *value = std::move(entry.value);
    return LookupResult::kFound;
  }
  return LookupResult::kNotFound;
}

void SSTable::ForEach(const std::function<void(const MemEntry&)>& fn) const {
  size_t pos = 0;
  while (pos < data_end_) {
    MemEntry entry;
    size_t next = 0;
    if (!DecodeEntry(pos, &entry, &next)) break;
    fn(entry);
    pos = next;
  }
}

}  // namespace minilsm