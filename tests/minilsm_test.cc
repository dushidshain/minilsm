#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "minilsm/bloom_filter.h"
#include "minilsm/db.h"
#include "minilsm/memtable.h"
#include "minilsm/skip_list.h"
#include "minilsm/sstable.h"
#include "minilsm/status.h"
#include "minilsm/types.h"
#include "minilsm/util.h"
#include "minilsm/wal.h"

namespace fs = std::filesystem;
using namespace minilsm;

namespace {

int g_failures = 0;
long g_checks = 0;
std::string g_current;

#define CHECK_TRUE(cond)                                                   \
  do {                                                                     \
    ++g_checks;                                                            \
    if (!(cond)) {                                                         \
      ++g_failures;                                                        \
      std::cerr << "  [CHECK FAIL] " << #cond << " at line " << __LINE__   \
                << " (" << g_current << ")\n";                             \
    }                                                                      \
  } while (0)

#define CHECK_OK(expr)                                                      \
  do {                                                                      \
    Status _st = (expr);                                                    \
    ++g_checks;                                                             \
    if (!_st.ok()) {                                                        \
      ++g_failures;                                                         \
      std::cerr << "  [CHECK FAIL] " << #expr << " -> " << _st.ToString()   \
                << " at line " << __LINE__ << " (" << g_current << ")\n";   \
    }                                                                       \
  } while (0)

fs::path TempRoot() { return fs::temp_directory_path() / "minilsm_unit_tests"; }
fs::path FreshDir() {
  fs::path dir = TempRoot() / g_current;
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  return dir;
}

std::string Num(int i, int width = 6) {
  std::string s = std::to_string(i);
  if (static_cast<int>(s.size()) < width) {
    s = std::string(static_cast<size_t>(width - s.size()), '0') + s;
  }
  return s;
}

void AppendGarbage(const std::string& path, int bytes) {
  std::ofstream out(path.c_str(), std::ios::binary | std::ios::app);
  for (int i = 0; i < bytes; ++i) out.put(static_cast<char>(0xA5));
}

// ---------------------------------------------------------------------------
// Utility / data structure tests
// ---------------------------------------------------------------------------

void TestCrc32KnownVectors() {
  CHECK_TRUE(Crc32(std::string("")) == 0u);
  CHECK_TRUE(Crc32(std::string("123456789")) == 0xCBF43926u);
  CHECK_TRUE(Crc32(std::string("hello world")) == 0x0D4A1185u);
  const std::string data = "abc";
  CHECK_TRUE(Crc32(data.data(), data.size()) == Crc32(data));
}

void TestFixedEncodingRoundtrip() {
  std::string buf;
  PutFixed8(buf, 0xAB);
  PutFixed32(buf, 0x12345678u);
  PutFixed64(buf, 0x0102030405060708ULL);
  size_t pos = 0;
  uint8_t a = 0;
  uint32_t b = 0;
  uint64_t c = 0;
  CHECK_TRUE(DecodeFixed8(buf, pos, &a) && a == 0xAB);
  CHECK_TRUE(DecodeFixed32(buf, pos, &b) && b == 0x12345678u);
  CHECK_TRUE(DecodeFixed64(buf, pos, &c) && c == 0x0102030405060708ULL);
  CHECK_TRUE(pos == buf.size());
  uint32_t dummy = 0;
  std::string short_buf = "ab";
  size_t p2 = 0;
  CHECK_TRUE(!DecodeFixed32(short_buf, p2, &dummy));
}

void TestHash64() {
  const uint64_t h1 = Hash64(std::string("minilsm"), 1);
  const uint64_t h2 = Hash64(std::string("minilsm"), 1);
  const uint64_t h3 = Hash64(std::string("minilsm"), 2);
  const uint64_t h4 = Hash64(std::string("minilsm2"), 1);
  CHECK_TRUE(h1 == h2);
  CHECK_TRUE(h1 != h3);
  CHECK_TRUE(h1 != h4);
}

// ---------------------------------------------------------------------------
// Bloom filter
// ---------------------------------------------------------------------------

void TestBloomNoFalseNegative() {
  std::vector<std::string> keys;
  for (int i = 0; i < 2000; ++i) keys.push_back("key-" + Num(i));
  const BloomFilter filter = BloomFilter::Create(keys, 10);
  for (const auto& key : keys) CHECK_TRUE(filter.KeyMayMatch(key));

  int false_positives = 0;
  for (int i = 0; i < 2000; ++i) {
    if (filter.KeyMayMatch("absent-" + Num(i))) ++false_positives;
  }
  CHECK_TRUE(false_positives < 100);  // expected ~1%, allow generous bound
  CHECK_TRUE(filter.num_probes() >= 1 && filter.num_probes() <= 30);
  CHECK_TRUE(filter.bit_count() >= 64);
}

void TestBloomSerializeParse() {
  std::vector<std::string> keys = {"alpha", "beta", "gamma", "\0bin", "delta"};
  const BloomFilter filter = BloomFilter::Create(keys, 10);
  const std::string blob = filter.Serialize();
  BloomFilter parsed;
  CHECK_OK(BloomFilter::Parse(blob, &parsed));
  for (const auto& key : keys) CHECK_TRUE(parsed.KeyMayMatch(key));
  CHECK_TRUE(!parsed.KeyMayMatch("definitely-absent-xyz"));
  CHECK_TRUE(parsed.bit_count() == filter.bit_count());
  BloomFilter bad;
  CHECK_TRUE(!BloomFilter::Parse("xx", &bad).ok());
  std::string trunc = blob.substr(0, blob.size() - 2);
  CHECK_TRUE(!BloomFilter::Parse(trunc, &bad).ok());
}

// ---------------------------------------------------------------------------
// Skiplist and memtable
// ---------------------------------------------------------------------------

void TestSkipListOrderAndSeek() {
  using Skip = SkipList<int, std::string, std::less<int>>;
  Skip list;
  std::vector<int> values;
  for (int i = 0; i < 200; ++i) values.push_back(i);
  std::mt19937 rng(7);
  std::shuffle(values.begin(), values.end(), rng);
  std::map<int, std::string> model;
  for (int v : values) {
    list.Insert(v, "val-" + std::to_string(v));
    model[v] = "val-" + std::to_string(v);
  }
  CHECK_TRUE(list.size() == model.size());
  auto it = list.Begin();
  auto mit = model.begin();
  while (it.Valid() && mit != model.end()) {
    CHECK_TRUE(it.key() == mit->first);
    CHECK_TRUE(it.value() == mit->second);
    it.Next();
    ++mit;
  }
  CHECK_TRUE(!it.Valid() && mit == model.end());

  auto seek = list.Seek(100);
  CHECK_TRUE(seek.Valid() && seek.key() == 100);
  auto miss = list.Seek(1000);
  CHECK_TRUE(!miss.Valid());
}

void TestMemTableVersionsAndTombstone() {
  MemTable mem;
  mem.Add(1, ValueType::kValue, "a", "v1");
  mem.Add(2, ValueType::kValue, "a", "v2");
  mem.Add(3, ValueType::kDeletion, "a", "");
  mem.Add(4, ValueType::kValue, "b", "vb");

  std::string value;
  CHECK_TRUE(mem.Lookup("a", 1, &value) == LookupResult::kFound && value == "v1");
  CHECK_TRUE(mem.Lookup("a", 2, &value) == LookupResult::kFound && value == "v2");
  CHECK_TRUE(mem.Lookup("a", 3, &value) == LookupResult::kDeleted);
  CHECK_TRUE(mem.Lookup("a", 4, &value) == LookupResult::kDeleted);
  CHECK_TRUE(mem.Lookup("a", 99, &value) == LookupResult::kDeleted);
  CHECK_TRUE(mem.Lookup("b", 99, &value) == LookupResult::kFound && value == "vb");
  CHECK_TRUE(mem.Lookup("b", 3, &value) == LookupResult::kNotFound);
  CHECK_TRUE(mem.Lookup("zzz", 99, &value) == LookupResult::kNotFound);

  std::vector<MemEntry> entries;
  mem.Collect(&entries);
  CHECK_TRUE(entries.size() == 4);
  const InternalKeyLess less;
  for (size_t i = 1; i < entries.size(); ++i) {
    CHECK_TRUE(less(entries[i - 1].key, entries[i].key));
  }
}

// ---------------------------------------------------------------------------
// WAL
// ---------------------------------------------------------------------------

void TestWalAppendRecoverRoundtrip() {
  const fs::path dir = FreshDir();
  const std::string path = (dir / "wal.log").string();
  WALWriter writer(path);
  CHECK_OK(writer.Open(false));
  std::vector<WALRecord> expected;
  for (int i = 0; i < 100; ++i) {
    WALRecord r;
    r.seq = static_cast<uint64_t>(i + 1);
    r.type = (i % 7 == 0) ? ValueType::kDeletion : ValueType::kValue;
    r.key = "key-" + Num(i);
    r.value = (r.type == ValueType::kDeletion) ? "" : "value-" + Num(i) + std::string(20, 'x');
    if (i == 13) {
      r.key.push_back('\0');
      r.key += "bin";
      r.value.push_back('\0');
    }
    CHECK_OK(writer.Append(r.seq, r.type, r.key, r.value));
    expected.push_back(r);
  }
  writer.Close();

  std::vector<WALRecord> recovered;
  bool truncated = true;
  CHECK_OK(RecoverWAL(path, &recovered, &truncated));
  CHECK_TRUE(!truncated);
  CHECK_TRUE(recovered.size() == expected.size());
  for (size_t i = 0; i < expected.size() && i < recovered.size(); ++i) {
    CHECK_TRUE(recovered[i].seq == expected[i].seq);
    CHECK_TRUE(recovered[i].type == expected[i].type);
    CHECK_TRUE(recovered[i].key == expected[i].key);
    CHECK_TRUE(recovered[i].value == expected[i].value);
  }
}

void TestWalCorruptTail() {
  const fs::path dir = FreshDir();
  const std::string path = (dir / "wal.log").string();
  WALWriter writer(path);
  CHECK_OK(writer.Open(false));
  CHECK_OK(writer.Append(1, ValueType::kValue, "k1", "v1"));
  CHECK_OK(writer.Append(2, ValueType::kValue, "k2", "v2"));
  writer.Close();
  AppendGarbage(path, 5);

  std::vector<WALRecord> recovered;
  bool truncated = false;
  CHECK_OK(RecoverWAL(path, &recovered, &truncated));
  CHECK_TRUE(truncated);
  CHECK_TRUE(recovered.size() == 2);
  CHECK_TRUE(recovered[1].key == "k2");
}

void TestWalCrcMismatchStops() {
  const fs::path dir = FreshDir();
  const std::string path = (dir / "wal.log").string();
  WALWriter writer(path);
  CHECK_OK(writer.Open(false));
  CHECK_OK(writer.Append(1, ValueType::kValue, "k1", "v1"));
  CHECK_OK(writer.Append(2, ValueType::kValue, "k2", "v2"));
  writer.Close();

  std::fstream f(path.c_str(), std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(0, std::ios::end);
  const std::streamoff size = f.tellg();
  f.seekg(size - 1);
  char c = 0;
  f.get(c);
  c = static_cast<char>(c ^ 0x5A);
  f.seekp(size - 1);
  f.put(c);
  f.close();

  std::vector<WALRecord> recovered;
  bool truncated = false;
  std::string missing = (dir / "nope.log").string();
  CHECK_OK(RecoverWAL(missing, &recovered, &truncated));
  CHECK_TRUE(recovered.empty());
  recovered.clear();
  CHECK_OK(RecoverWAL(path, &recovered, &truncated));
  CHECK_TRUE(truncated);
  CHECK_TRUE(recovered.size() == 1);
  CHECK_TRUE(recovered[0].key == "k1");
}

// ---------------------------------------------------------------------------
// SSTable
// ---------------------------------------------------------------------------

std::vector<MemEntry> MakeSSTEntries(int count) {
  std::vector<MemEntry> entries;
  for (int i = 0; i < count; ++i) {
    const std::string key = "k" + Num(i);
    MemEntry v1;
    v1.key = {key, 1, ValueType::kValue};
    v1.value = "v1-" + Num(i);
    entries.push_back(v1);
    if (i % 5 == 0) {
      MemEntry v2;
      v2.key = {key, 2, ValueType::kValue};
      v2.value = "v2-" + Num(i);
      entries.push_back(v2);
    }
    if (i % 11 == 0) {
      MemEntry del;
      del.key = {key, 3, ValueType::kDeletion};
      entries.push_back(del);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const MemEntry& a, const MemEntry& b) {
              return InternalKeyLess()(a.key, b.key);
            });
  return entries;
}

void TestSSTableWriteOpenLookup() {
  const fs::path dir = FreshDir();
  const std::string path = (dir / "sst_1.sst").string();
  const std::vector<MemEntry> entries = MakeSSTEntries(500);
  uint64_t size = 0;
  CHECK_OK(SSTable::Write(path, entries, 10, &size));
  CHECK_TRUE(size > 0);

  std::shared_ptr<SSTable> table;
  CHECK_OK(SSTable::Open(path, &table));
  CHECK_TRUE(table->file_number() == 1);
  CHECK_TRUE(table->entry_count() == entries.size());
  CHECK_TRUE(table->index_entries() > 0);
  CHECK_TRUE(table->bloom_bytes() > 0);
  CHECK_TRUE(table->file_size() == size);

  std::string value;
  for (int i = 0; i < 500; ++i) {
    const std::string key = "k" + Num(i);
    if (i % 11 == 0) {
      CHECK_TRUE(table->Lookup(key, 99, &value) == LookupResult::kDeleted);
      CHECK_TRUE(table->Lookup(key, 1, &value) == LookupResult::kFound);
      CHECK_TRUE(table->Lookup(key, 0, &value) == LookupResult::kNotFound);
    } else if (i % 5 == 0) {
      CHECK_TRUE(table->Lookup(key, 99, &value) == LookupResult::kFound &&
                 value == "v2-" + Num(i));
      CHECK_TRUE(table->Lookup(key, 1, &value) == LookupResult::kFound &&
                 value == "v1-" + Num(i));
      CHECK_TRUE(table->Lookup(key, 0, &value) == LookupResult::kNotFound);
    } else {
      CHECK_TRUE(table->Lookup(key, 99, &value) == LookupResult::kFound &&
                 value == "v1-" + Num(i));
    }
  }
  CHECK_TRUE(table->Lookup("missing-key", 99, &value) == LookupResult::kNotFound);
  CHECK_TRUE(table->Lookup("k000000x", 99, &value) == LookupResult::kNotFound);
}

void TestSSTableForEachSorted() {
  const fs::path dir = FreshDir();
  const std::string path = (dir / "sst_9.sst").string();
  const std::vector<MemEntry> entries = MakeSSTEntries(200);
  CHECK_OK(SSTable::Write(path, entries, 10));
  std::shared_ptr<SSTable> table;
  CHECK_OK(SSTable::Open(path, &table));
  std::vector<MemEntry> scanned;
  table->ForEach([&scanned](const MemEntry& e) { scanned.push_back(e); });
  CHECK_TRUE(scanned.size() == entries.size());
  const InternalKeyLess less;
  for (size_t i = 0; i < scanned.size() && i < entries.size(); ++i) {
    CHECK_TRUE(InternalKeyEqual(scanned[i].key, entries[i].key));
    CHECK_TRUE(scanned[i].value == entries[i].value);
    if (i > 0) CHECK_TRUE(less(scanned[i - 1].key, scanned[i].key));
  }
}

// ---------------------------------------------------------------------------
// DB
// ---------------------------------------------------------------------------

void TestDbBasicCrud() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 1024;
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));

  std::string value;
  CHECK_TRUE(db->Get("nope", &value).IsNotFound());
  CHECK_OK(db->Put("a", "1"));
  CHECK_OK(db->Get("a", &value));
  CHECK_TRUE(value == "1");
  CHECK_OK(db->Put("a", "2"));
  CHECK_OK(db->Get("a", &value));
  CHECK_TRUE(value == "2");
  CHECK_OK(db->Delete("a"));
  CHECK_TRUE(db->Get("a", &value).IsNotFound());
  CHECK_OK(db->Put("a", "3"));
  CHECK_OK(db->Get("a", &value));
  CHECK_TRUE(value == "3");

  CHECK_OK(db->Put("", "empty-key"));
  CHECK_OK(db->Get("", &value));
  CHECK_TRUE(value == "empty-key");
  CHECK_OK(db->Put("empty-val", ""));
  CHECK_OK(db->Get("empty-val", &value));
  CHECK_TRUE(value.empty());

  db->Close();
  CHECK_TRUE(!db->Put("after-close", "x").ok());
}

void TestDbEmptyAndFlush() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  std::string value;
  CHECK_TRUE(db->Get("missing", &value).IsNotFound());
  CHECK_OK(db->Flush());
  CHECK_OK(db->CompactAll());
  const Stats st = db->GetStats();
  CHECK_TRUE(st.sst_files == 0);
  CHECK_TRUE(st.flushes == 0);
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  CHECK_OK(db->Flush());
  CHECK_TRUE(db->GetStats().sst_files == 0);
  db->Close();
}

void TestDbWalRecoveryAfterClose() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 1 << 20;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 300; ++i) {
    CHECK_OK(db->Put("wal-" + Num(i), "val-" + Num(i)));
  }
  CHECK_TRUE(db->GetStats().flushes == 0);
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  const Stats st = db->GetStats();
  CHECK_TRUE(st.recovered_records == 300);
  CHECK_TRUE(st.sst_files == 0);
  std::string value;
  for (int i = 0; i < 300; ++i) {
    CHECK_OK(db->Get("wal-" + Num(i), &value));
    CHECK_TRUE(value == "val-" + Num(i));
  }
  CHECK_OK(db->Put("after-reopen", "ok"));
  db->Close();
  db.reset();
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  CHECK_OK(db->Get("wal-" + Num(299), &value));
  CHECK_TRUE(value == "val-" + Num(299));
  CHECK_OK(db->Get("after-reopen", &value));
  CHECK_TRUE(value == "ok");
  db->Close();
}

void TestDbWalTornTailRecovery() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 1 << 20;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 50; ++i) {
    CHECK_OK(db->Put("torn-" + Num(i), "v-" + Num(i)));
  }
  db->Close();
  db.reset();

  const fs::path wal_path = dir / "wal_1.log";
  CHECK_TRUE(fs::exists(wal_path));
  AppendGarbage(wal_path.string(), 7);

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  const Stats st = db->GetStats();
  CHECK_TRUE(st.wal_truncated);
  CHECK_TRUE(st.recovered_records == 50);
  std::string value;
  for (int i = 0; i < 50; ++i) {
    CHECK_OK(db->Get("torn-" + Num(i), &value));
    CHECK_TRUE(value == "v-" + Num(i));
  }
  CHECK_OK(db->Put("new-key", "new-value"));
  db->Close();
  db.reset();
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  CHECK_OK(db->Get("new-key", &value));
  CHECK_TRUE(value == "new-value");
  CHECK_OK(db->Get("torn-" + Num(49), &value));
  CHECK_TRUE(value == "v-" + Num(49));
  db->Close();
}

void TestDbAutoFlushCreatesSSTable() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 512;
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 300; ++i) {
    CHECK_OK(db->Put("f-" + Num(i), "value-" + Num(i) + std::string(16, 'q')));
  }
  const Stats st = db->GetStats();
  CHECK_TRUE(st.flushes >= 2);
  CHECK_TRUE(st.sst_files == st.flushes);
  size_t sst_on_disk = 0;
  for (const auto& entry : fs::directory_iterator(dir)) {
    if (entry.path().filename().string().rfind("sst_", 0) == 0 &&
        entry.path().extension() == ".sst") {
      ++sst_on_disk;
    }
  }
  CHECK_TRUE(sst_on_disk == st.sst_files);
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  std::string value;
  for (int i = 0; i < 300; ++i) {
    CHECK_OK(db->Get("f-" + Num(i), &value));
    CHECK_TRUE(value == "value-" + Num(i) + std::string(16, 'q'));
  }
  CHECK_TRUE(db->Get("f-299-x", &value).IsNotFound());
  db->Close();
}

void TestDbCompactionMergesFiles() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 384;
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 300; ++i) {
    CHECK_OK(db->Put("c-" + Num(i), "v1-" + Num(i) + std::string(20, 'a')));
  }
  for (int i = 0; i < 300; i += 3) {
    CHECK_OK(db->Put("c-" + Num(i), "v2-" + Num(i) + std::string(20, 'b')));
  }
  for (int i = 0; i < 300; i += 5) {
    CHECK_OK(db->Delete("c-" + Num(i)));
  }
  CHECK_OK(db->Flush());
  const size_t before = db->GetStats().sst_files;
  CHECK_TRUE(before >= 4);
  CHECK_OK(db->CompactAll());
  const size_t after = db->GetStats().sst_files;
  CHECK_TRUE(after == 1);
  CHECK_TRUE(db->GetStats().compactions == 1);

  size_t sst_on_disk = 0;
  for (const auto& entry : fs::directory_iterator(dir)) {
    if (entry.path().filename().string().rfind("sst_", 0) == 0 &&
        entry.path().extension() == ".sst") {
      ++sst_on_disk;
    }
  }
  CHECK_TRUE(sst_on_disk == 1);

  // A new write after compaction must keep working.
  CHECK_OK(db->Put("c-after", "after-compaction"));
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  std::string value;
  for (int i = 0; i < 300; ++i) {
    Status s = db->Get("c-" + Num(i), &value);
    if (i % 5 == 0) {
      CHECK_TRUE(s.IsNotFound());
    } else if (i % 3 == 0) {
      CHECK_TRUE(s.ok() && value == "v2-" + Num(i) + std::string(20, 'b'));
    } else {
      CHECK_TRUE(s.ok() && value == "v1-" + Num(i) + std::string(20, 'a'));
    }
  }
  CHECK_OK(db->Get("c-after", &value));
  CHECK_TRUE(value == "after-compaction");
  db->Close();
}

void TestDbBackgroundCompaction() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 512;
  opt.level0_compaction_trigger = 3;
  opt.enable_background_compaction = true;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 500; ++i) {
    CHECK_OK(db->Put("bg-" + Num(i), "value-" + Num(i) + std::string(24, 'k')));
  }
  bool compacted = false;
  for (int i = 0; i < 100; ++i) {
    if (db->GetStats().compactions > 0) {
      compacted = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  CHECK_TRUE(compacted);
  std::string value;
  for (int i = 0; i < 500; ++i) {
    CHECK_OK(db->Get("bg-" + Num(i), &value));
    CHECK_TRUE(value == "value-" + Num(i) + std::string(24, 'k'));
  }
  db->Close();
  db.reset();
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 500; ++i) {
    CHECK_OK(db->Get("bg-" + Num(i), &value));
    CHECK_TRUE(value == "value-" + Num(i) + std::string(24, 'k'));
  }
  db->Close();
}

void TestDbBinaryKeysAndValues() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 512;
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  std::vector<std::pair<std::string, std::string>> pairs;
  for (int i = 0; i < 120; ++i) {
    std::string key = "b";
    key.push_back('\0');
    key.append(Num(i));
    key.push_back(static_cast<char>(i));
    std::string val;
    val.push_back('\0');
    val.append("val-" + Num(i));
    val.push_back('\0');
    val.push_back(static_cast<char>(240 - i));
    CHECK_OK(db->Put(key, val));
    pairs.emplace_back(std::move(key), std::move(val));
  }
  CHECK_OK(db->Flush());
  db->Close();
  db.reset();
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (const auto& kv : pairs) {
    std::string got;
    CHECK_OK(db->Get(kv.first, &got));
    CHECK_TRUE(got == kv.second);
  }
  db->Close();
}

void TestDbRandomModel() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 2048;
  opt.level0_compaction_trigger = 3;
  opt.enable_background_compaction = true;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));

  const int key_space = 1500;
  std::map<std::string, std::string> model;
  std::mt19937 rng(12345);
  for (int op = 0; op < 12000; ++op) {
    const std::string key = "rm-" + Num(static_cast<int>(rng() % key_space));
    const int kind = static_cast<int>(rng() % 10);
    if (kind < 5) {
      const std::string value = "v-" + std::to_string(op) + "-" + std::string(24, 'm');
      CHECK_OK(db->Put(key, value));
      model[key] = value;
    } else if (kind < 7) {
      CHECK_OK(db->Delete(key));
      model.erase(key);
    } else {
      std::string got;
      Status s = db->Get(key, &got);
      auto it = model.find(key);
      if (it == model.end()) {
        CHECK_TRUE(s.IsNotFound());
      } else {
        CHECK_TRUE(s.ok() && got == it->second);
      }
    }
  }
  CHECK_TRUE(db->GetStats().flushes >= 5);

  for (int i = 0; i < key_space; ++i) {
    const std::string key = "rm-" + Num(i);
    std::string got;
    Status s = db->Get(key, &got);
    auto it = model.find(key);
    if (it == model.end()) {
      CHECK_TRUE(s.IsNotFound());
    } else {
      CHECK_TRUE(s.ok() && got == it->second);
    }
  }
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < key_space; ++i) {
    const std::string key = "rm-" + Num(i);
    std::string got;
    Status s = db->Get(key, &got);
    auto it = model.find(key);
    if (it == model.end()) {
      CHECK_TRUE(s.IsNotFound());
    } else {
      CHECK_TRUE(s.ok() && got == it->second);
    }
  }
  db->Close();
}

void TestDbConcurrentReadersWriters() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 4096;
  opt.level0_compaction_trigger = 3;
  opt.enable_background_compaction = true;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 100; ++i) {
    CHECK_OK(db->Put("seed-" + Num(i), "seed-value-" + Num(i)));
  }

  std::atomic<bool> failed{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&db, t, &failed] {
      for (int i = 0; i < 300; ++i) {
        if (!db->Put("cw" + std::to_string(t) + "-" + Num(i),
                     "thread-" + std::to_string(t) + "-" + Num(i))
                 .ok()) {
          failed.store(true);
          return;
        }
      }
    });
  }
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&db, &failed] {
      std::string value;
      for (int i = 0; i < 1200; ++i) {
        const std::string key = "seed-" + Num(i % 100);
        if (!db->Get(key, &value).ok() || value != "seed-value-" + Num(i % 100)) {
          failed.store(true);
          return;
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK_TRUE(!failed.load());

  std::string value;
  for (int t = 0; t < 4; ++t) {
    for (int i = 0; i < 300; ++i) {
      CHECK_OK(db->Get("cw" + std::to_string(t) + "-" + Num(i), &value));
      CHECK_TRUE(value == "thread-" + std::to_string(t) + "-" + Num(i));
    }
  }
  db->Close();
}

void TestDbReopenAcrossSSTAndWAL() {
  const fs::path dir = FreshDir();
  Options opt;
  opt.write_buffer_size = 1 << 20;  // keep the second batch in WAL only
  opt.enable_background_compaction = false;
  std::unique_ptr<DB> db;
  CHECK_OK(DB::Open(dir.string(), opt, &db));
  for (int i = 0; i < 120; ++i) {
    CHECK_OK(db->Put("mix-" + Num(i), "sst-" + Num(i)));
  }
  CHECK_OK(db->Flush());
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  CHECK_TRUE(db->GetStats().sst_files >= 1);
  for (int i = 120; i < 180; ++i) {
    CHECK_OK(db->Put("mix-" + Num(i), "wal-" + Num(i)));
  }
  db->Close();
  db.reset();

  CHECK_OK(DB::Open(dir.string(), opt, &db));
  CHECK_TRUE(db->GetStats().recovered_records == 60);
  std::string value;
  for (int i = 0; i < 120; ++i) {
    CHECK_OK(db->Get("mix-" + Num(i), &value));
    CHECK_TRUE(value == "sst-" + Num(i));
  }
  for (int i = 120; i < 180; ++i) {
    CHECK_OK(db->Get("mix-" + Num(i), &value));
    CHECK_TRUE(value == "wal-" + Num(i));
  }
  db->Close();
}

struct TestCase {
  const char* name;
  void (*fn)();
};

}  // namespace

int main() {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
#endif
  const std::vector<TestCase> tests = {
      {"crc32_known_vectors", TestCrc32KnownVectors},
      {"fixed_encoding_roundtrip", TestFixedEncodingRoundtrip},
      {"hash64_deterministic", TestHash64},
      {"bloom_no_false_negative", TestBloomNoFalseNegative},
      {"bloom_serialize_parse", TestBloomSerializeParse},
      {"skiplist_order_and_seek", TestSkipListOrderAndSeek},
      {"memtable_versions_tombstone", TestMemTableVersionsAndTombstone},
      {"wal_append_recover", TestWalAppendRecoverRoundtrip},
      {"wal_corrupt_tail", TestWalCorruptTail},
      {"wal_crc_mismatch", TestWalCrcMismatchStops},
      {"sstable_write_open_lookup", TestSSTableWriteOpenLookup},
      {"sstable_foreach_sorted", TestSSTableForEachSorted},
      {"db_basic_crud", TestDbBasicCrud},
      {"db_empty_and_flush", TestDbEmptyAndFlush},
      {"db_wal_recovery", TestDbWalRecoveryAfterClose},
      {"db_wal_torn_tail", TestDbWalTornTailRecovery},
      {"db_auto_flush_sst", TestDbAutoFlushCreatesSSTable},
      {"db_compaction_merges", TestDbCompactionMergesFiles},
      {"db_background_compaction", TestDbBackgroundCompaction},
      {"db_binary_keys", TestDbBinaryKeysAndValues},
      {"db_random_model", TestDbRandomModel},
      {"db_concurrent_rw", TestDbConcurrentReadersWriters},
      {"db_reopen_sst_wal", TestDbReopenAcrossSSTAndWAL},
  };

  std::error_code ec;
  fs::remove_all(TempRoot(), ec);
  int failed_tests = 0;
  for (const TestCase& tc : tests) {
    g_current = tc.name;
    const int before = g_failures;
    tc.fn();
    const bool ok = (g_failures == before);
    if (!ok) ++failed_tests;
    std::cout << (ok ? "[  PASSED  ] " : "[  FAILED  ] ") << tc.name << "\n";
  }
  fs::remove_all(TempRoot(), ec);

  std::cout << "================================================\n";
  std::cout << tests.size() << " tests, " << g_checks << " checks, "
            << failed_tests << " failed test(s), " << g_failures
            << " failed check(s)\n";
  if (failed_tests == 0) std::cout << "[  ALL TESTS PASSED  ]\n";
  return failed_tests == 0 ? 0 : 1;
}