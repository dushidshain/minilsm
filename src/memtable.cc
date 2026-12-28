#include "minilsm/memtable.h"

#include <utility>

namespace minilsm {

void MemTable::Add(uint64_t seq, ValueType type, const std::string& key,
                   const std::string& value) {
  InternalKey ikey{key, seq, type};
  mem_usage_ += sizeof(InternalKey) + key.size() + value.size() + 32;
  list_.Insert(ikey, value);
}

LookupResult MemTable::Lookup(const std::string& user_key, uint64_t snapshot,
                              std::string* value) const {
  // Using kDeletion (the smallest type at a given sequence) makes the seek
  // target land on the newest entry with seq <= snapshot regardless of
  // whether that entry is a put or a tombstone.
  InternalKey target{user_key, snapshot, ValueType::kDeletion};
  auto it = list_.Seek(target);
  if (!it.Valid() || it.key().user_key != user_key) {
    return LookupResult::kNotFound;
  }
  if (it.key().type == ValueType::kDeletion) {
    return LookupResult::kDeleted;
  }
  if (value != nullptr) *value = it.value();
  return LookupResult::kFound;
}

void MemTable::Collect(std::vector<MemEntry>* out) const {
  out->clear();
  out->reserve(list_.size());
  for (auto it = list_.Begin(); it.Valid(); it.Next()) {
    MemEntry entry;
    entry.key = it.key();
    entry.value = it.value();
    out->push_back(std::move(entry));
  }
}

}  // namespace minilsm