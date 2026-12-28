#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "minilsm/db.h"
#include "minilsm/util.h"
#include "minilsm/wal.h"

namespace fs = std::filesystem;
using namespace minilsm;

namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string PadNumber(int i, int width = 6) {
  std::string s = std::to_string(i);
  if (static_cast<int>(s.size()) < width) {
    s = std::string(static_cast<size_t>(width - s.size()), '0') + s;
  }
  return s;
}

void PrintStats(const Stats& s) {
  std::cout << "  puts=" << s.puts << " deletes=" << s.deletes
            << " gets=" << s.gets << " flushes=" << s.flushes
            << " compactions=" << s.compactions << "\n";
  std::cout << "  sst_files=" << s.sst_files
            << " memtable_bytes=" << s.memtable_bytes
            << " disk_bytes=" << s.disk_bytes
            << " recovered_records=" << s.recovered_records << "\n";
}

int RunDemo(const std::string& base_dir) {
  const auto demo_start = Clock::now();
  const fs::path root =
      base_dir.empty() ? (fs::temp_directory_path() / "minilsm_demo")
                       : fs::path(base_dir);
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);

  int passed = 0;
  const int total = 8;
  auto report = [&](bool ok, const std::string& name) {
    if (ok) {
      ++passed;
      std::cout << "  [PASS] " << name << "\n";
    } else {
      std::cout << "  [FAIL] " << name << "\n";
    }
  };

  std::cout << "===============================================================\n";
  std::cout << " MiniLSM v1.0.0 能力自检 Demo (C++17, 纯标准库)\n";
  std::cout << " 运行环境: " << (sizeof(void*) == 8 ? "64-bit" : "32-bit")
            << " | 线程数: " << std::thread::hardware_concurrency() << "\n";
  std::cout << "===============================================================\n";

  // 1. Basic CRUD + overwrite + delete + flush.
  {
    Options opt;
    opt.write_buffer_size = 2048;
    opt.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "basic").string(), opt, &db);
    bool ok = s.ok();
    std::map<std::string, std::string> model;
    for (int i = 0; i < 600 && ok; ++i) {
      const std::string key = "user:" + PadNumber(i);
      const std::string value = "value-" + PadNumber(i) + "-" +
                                std::string(48, static_cast<char>('a' + i % 26));
      s = db->Put(key, value);
      ok = ok && s.ok();
      model[key] = value;
    }
    for (int i = 0; i < 60 && ok; ++i) {
      const std::string key = "user:" + PadNumber(i * 7 % 600);
      const std::string value = "updated-" + PadNumber(i) + "-" + std::string(40, 'z');
      s = db->Put(key, value);
      ok = ok && s.ok();
      model[key] = value;
    }
    for (int i = 0; i < 60 && ok; ++i) {
      const std::string key = "user:" + PadNumber(i * 11 % 600);
      s = db->Delete(key);
      ok = ok && s.ok();
      model.erase(key);
    }
    for (const auto& kv : model) {
      std::string got;
      s = db->Get(kv.first, &got);
      if (!s.ok() || got != kv.second) {
        ok = false;
        break;
      }
    }
    const Stats st = db->GetStats();
    ok = ok && st.flushes > 0;
    if (db) db->Close();
    report(ok, "基础读写：600 次写入 + 覆盖 + 删除，与内存模型逐键一致，且触发自动刷盘");
  }

  // 2. WAL replay without flushing the memtable.
  {
    std::unique_ptr<DB> db;
    Options opt;
    opt.write_buffer_size = 1 << 20;
    Status s = DB::Open((root / "wal").string(), opt, &db);
    bool ok = s.ok();
    for (int i = 0; i < 200 && ok; ++i) {
      s = db->Put("wal-key-" + PadNumber(i), "wal-value-" + PadNumber(i));
      ok = ok && s.ok();
    }
    if (db) db->Close();
    db.reset();
    s = DB::Open((root / "wal").string(), opt, &db);
    ok = ok && s.ok() && db->GetStats().recovered_records == 200;
    for (int i = 0; i < 200 && ok; ++i) {
      std::string got;
      s = db->Get("wal-key-" + PadNumber(i), &got);
      ok = ok && s.ok() && got == "wal-value-" + PadNumber(i);
    }
    if (db) db->Close();
    report(ok, "WAL 崩溃恢复：未手动刷盘的 200 条记录，关闭重开后从 WAL 完整回放");
  }

  // 3. SSTable point lookups after reopen.
  {
    Options opt;
    opt.write_buffer_size = 1024;
    opt.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "sstable").string(), opt, &db);
    bool ok = s.ok();
    for (int i = 0; i < 300 && ok; ++i) {
      s = db->Put("point-" + PadNumber(i), "payload-" + PadNumber(i));
      ok = ok && s.ok();
    }
    if (db) {
      s = db->Flush();
      ok = ok && s.ok();
    }
    const size_t files_before = db->GetStats().sst_files;
    if (db) db->Close();
    db.reset();
    s = DB::Open((root / "sstable").string(), opt, &db);
    ok = ok && s.ok() && files_before >= 1 && db->GetStats().recovered_records == 0;
    for (int i = 0; i < 300 && ok; ++i) {
      std::string got;
      s = db->Get("point-" + PadNumber(i), &got);
      ok = ok && s.ok() && got == "payload-" + PadNumber(i);
    }
    std::string missing;
    ok = ok && db->Get("point-999999", &missing).IsNotFound();
    if (db) db->Close();
    report(ok, "SSTable 点查：稀疏索引 + 布隆过滤器，重开后 300 键全部命中、缺失键正确返回 NotFound");
  }

  // 4. Full-merge compaction.
  {
    Options opt;
    opt.write_buffer_size = 512;
    opt.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "compact").string(), opt, &db);
    bool ok = s.ok();
    for (int i = 0; i < 400 && ok; ++i) {
      s = db->Put("c-" + PadNumber(i), "v1-" + std::string(32, 'x'));
      ok = ok && s.ok();
    }
    for (int i = 0; i < 400; i += 10) {
      s = db->Put("c-" + PadNumber(i), "v2-" + std::string(32, 'y'));
      ok = ok && s.ok();
    }
    for (int i = 5; i < 400; i += 20) {
      s = db->Delete("c-" + PadNumber(i));
      ok = ok && s.ok();
    }
    if (db) {
      s = db->Flush();
      ok = ok && s.ok();
    }
    const size_t files_before = db->GetStats().sst_files;
    if (db) {
      s = db->CompactAll();
      ok = ok && s.ok();
    }
    const size_t files_after = db->GetStats().sst_files;
    ok = ok && files_before >= 4 && files_after <= 1;
    if (db) db->Close();
    db.reset();
    s = DB::Open((root / "compact").string(), opt, &db);
    ok = ok && s.ok();
    for (int i = 0; i < 400 && ok; ++i) {
      std::string got;
      s = db->Get("c-" + PadNumber(i), &got);
      if (i % 20 == 5) {
        ok = ok && s.IsNotFound();
      } else if (i % 10 == 0) {
        ok = ok && s.ok() && got == "v2-" + std::string(32, 'y');
      } else {
        ok = ok && s.ok() && got == "v1-" + std::string(32, 'x');
      }
    }
    if (db) db->Close();
    report(ok, "Compaction：多 SSTable 全量归并去重（" + std::to_string(files_before) +
                    " -> " + std::to_string(files_after) + " 个文件），重启后数据一致");
  }

  // 5. Tombstone semantics across flushes and reopen.
  {
    Options opt;
    opt.write_buffer_size = 256;
    opt.enable_background_compaction = false;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "tombstone").string(), opt, &db);
    bool ok = s.ok();
    for (int i = 0; i < 40 && ok; ++i) {
      s = db->Put("t-" + PadNumber(i), "alive-" + PadNumber(i));
      ok = ok && s.ok();
    }
    for (int i = 0; i < 20 && ok; ++i) {
      s = db->Delete("t-" + PadNumber(i));
      ok = ok && s.ok();
    }
    if (db) ok = ok && db->Flush().ok();
    if (db) ok = ok && db->CompactAll().ok();
    if (db) db->Close();
    db.reset();
    s = DB::Open((root / "tombstone").string(), opt, &db);
    ok = ok && s.ok();
    for (int i = 0; i < 40 && ok; ++i) {
      std::string got;
      s = db->Get("t-" + PadNumber(i), &got);
      if (i < 20) {
        ok = ok && s.IsNotFound();
      } else {
        ok = ok && s.ok() && got == "alive-" + PadNumber(i);
      }
    }
    if (db) db->Close();
    report(ok, "墓碑与删除语义：删除记录在刷盘、压缩与重启后依然不可见，存活键不受影响");
  }

  // 6. Binary-safe keys and values.
  {
    Options opt;
    opt.write_buffer_size = 512;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "binary").string(), opt, &db);
    bool ok = s.ok();
    std::vector<std::pair<std::string, std::string>> pairs;
    for (int i = 0; i < 80 && ok; ++i) {
      std::string key = "bin";
      key.push_back('\0');
      key.append(PadNumber(i));
      key.push_back(static_cast<char>(i));
      std::string value;
      value.push_back('\0');
      value.append("val-" + PadNumber(i));
      value.push_back('\0');
      value.push_back(static_cast<char>(255 - i));
      s = db->Put(key, value);
      ok = ok && s.ok();
      pairs.emplace_back(std::move(key), std::move(value));
    }
    if (db) ok = ok && db->Flush().ok();
    if (db) db->Close();
    db.reset();
    s = DB::Open((root / "binary").string(), opt, &db);
    ok = ok && s.ok();
    for (const auto& kv : pairs) {
      std::string got;
      s = db->Get(kv.first, &got);
      ok = ok && s.ok() && got == kv.second;
    }
    if (db) db->Close();
    report(ok, "二进制安全：键值包含 '\\0' 与高位字节，刷盘重开后仍逐字节一致");
  }

  // 7. Corrupt WAL tail handling.
  {
    const std::string wal_path = (root / "corrupt_wal.log").string();
    WALWriter writer(wal_path);
    Status s = writer.Open(false);
    bool ok = s.ok();
    for (int i = 0; i < 3 && ok; ++i) {
      s = writer.Append(static_cast<uint64_t>(i + 1), ValueType::kValue,
                        "k" + std::to_string(i), "v" + std::to_string(i));
      ok = ok && s.ok();
    }
    writer.Close();
    {
      std::ofstream tail(wal_path.c_str(), std::ios::binary | std::ios::app);
      const char garbage[6] = {'b', 'a', 'd', '!', '?', '\0'};
      tail.write(garbage, sizeof(garbage));
    }
    std::vector<WALRecord> records;
    bool truncated = false;
    s = RecoverWAL(wal_path, &records, &truncated);
    ok = ok && s.ok() && truncated && records.size() == 3 &&
         records[0].key == "k0" && records[2].key == "k2";
    report(ok, "WAL 损坏尾部：CRC32 校验发现撕裂记录并截断，之前 3 条合法记录完整保留");
  }

  // 8. Concurrent writers and readers.
  {
    Options opt;
    opt.write_buffer_size = 4096;
    opt.level0_compaction_trigger = 3;
    std::unique_ptr<DB> db;
    Status s = DB::Open((root / "concurrent").string(), opt, &db);
    bool ok = s.ok();
    for (int i = 0; i < 100 && ok; ++i) {
      ok = db->Put("shared-" + PadNumber(i), "seed-" + PadNumber(i)).ok();
    }
    std::atomic<bool> failed{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&db, t, &failed] {
        for (int i = 0; i < 150; ++i) {
          const std::string key = "w" + std::to_string(t) + "-" + PadNumber(i);
          if (!db->Put(key, "value-" + PadNumber(i)).ok()) {
            failed.store(true);
            return;
          }
        }
      });
    }
    for (int t = 0; t < 4; ++t) {
      threads.emplace_back([&db, &failed] {
        std::string value;
        for (int i = 0; i < 300; ++i) {
          const int idx = i % 100;
          Status gs = db->Get("shared-" + PadNumber(idx), &value);
          if (!gs.ok()) {
            failed.store(true);
            return;
          }
        }
      });
    }
    for (auto& th : threads) th.join();
    ok = ok && !failed.load();
    for (int t = 0; t < 4 && ok; ++t) {
      for (int i = 0; i < 150 && ok; ++i) {
        std::string got;
        s = db->Get("w" + std::to_string(t) + "-" + PadNumber(i), &got);
        ok = ok && s.ok() && got == "value-" + PadNumber(i);
      }
    }
    if (db) db->Close();
    report(ok, "并发安全：4 个写线程并发写入 600 键，4 个读线程同时点查，无错误无丢失");
  }

  fs::remove_all(root, ec);
  const double elapsed = MsSince(demo_start);
  std::cout << "---------------------------------------------------------------\n";
  std::cout << "自检完成：" << passed << "/" << total << " 项通过，用时 "
            << std::fixed << std::setprecision(2) << elapsed << " ms\n";
  return passed == total ? 0 : 1;
}

int RunBench(const std::string& dir, int n) {
  if (n <= 0) n = 30000;
  const fs::path root =
      dir.empty() ? (fs::temp_directory_path() / "minilsm_bench") : fs::path(dir);
  std::error_code ec;
  fs::remove_all(root, ec);
  fs::create_directories(root, ec);

  Options opt;
  opt.write_buffer_size = 256 * 1024;
  opt.level0_compaction_trigger = 4;
  opt.enable_background_compaction = false;

  std::unique_ptr<DB> db;
  Status s = DB::Open(root.string(), opt, &db);
  if (!s.ok()) {
    std::cerr << "open failed: " << s.ToString() << "\n";
    return 1;
  }

  std::vector<std::string> keys(static_cast<size_t>(n));
  std::string value(128, 'v');
  for (int i = 0; i < n; ++i) keys[static_cast<size_t>(i)] = "key_" + PadNumber(i, 8);

  bool ok = true;
  auto put_start = Clock::now();
  for (int i = 0; i < n; ++i) {
    s = db->Put(keys[static_cast<size_t>(i)], value);
    if (!s.ok()) {
      ok = false;
      break;
    }
  }
  const double put_ms = MsSince(put_start);
  const double put_ops = n / (put_ms / 1000.0);

  std::mt19937_64 rng(20261228ULL);
  std::vector<double> latencies;
  latencies.reserve(static_cast<size_t>(n));
  auto get_start = Clock::now();
  for (int i = 0; i < n && ok; ++i) {
    const int idx = static_cast<int>(rng() % static_cast<uint64_t>(n));
    const auto op_start = Clock::now();
    std::string got;
    s = db->Get(keys[static_cast<size_t>(idx)], &got);
    latencies.push_back(
        std::chrono::duration<double, std::micro>(Clock::now() - op_start).count());
    if (!s.ok() || got != value) {
      ok = false;
      break;
    }
  }
  const double get_ms = MsSince(get_start);
  const double get_ops = n / (get_ms / 1000.0);
  std::sort(latencies.begin(), latencies.end());
  const double p50 = latencies.empty() ? 0.0 : latencies[latencies.size() / 2];
  const double p99 = latencies.empty() ? 0.0
                                       : latencies[std::min(latencies.size() - 1,
                                                            latencies.size() * 99 / 100)];
  double avg_lat = 0.0;
  for (double v : latencies) avg_lat += v;
  if (!latencies.empty()) avg_lat /= static_cast<double>(latencies.size());

  const int overwrite_n = n / 2;
  const std::string value2(128, 'w');
  std::vector<char> overwritten(static_cast<size_t>(n), 0);
  auto ow_start = Clock::now();
  for (int i = 0; i < overwrite_n && ok; ++i) {
    const int idx = static_cast<int>(rng() % static_cast<uint64_t>(n));
    s = db->Put(keys[static_cast<size_t>(idx)], value2);
    if (!s.ok()) {
      ok = false;
      break;
    }
    overwritten[static_cast<size_t>(idx)] = 1;
  }
  const double ow_ms = MsSince(ow_start);
  const double ow_ops = overwrite_n / (ow_ms / 1000.0);

  const Stats before_compact = db->GetStats();
  const int verify_n = n;
  auto vg_start = Clock::now();
  for (int i = 0; i < verify_n && ok; ++i) {
    const int idx = static_cast<int>(rng() % static_cast<uint64_t>(n));
    std::string got;
    s = db->Get(keys[static_cast<size_t>(idx)], &got);
    const std::string& expect = overwritten[static_cast<size_t>(idx)] ? value2 : value;
    if (!s.ok() || got != expect) {
      ok = false;
      break;
    }
  }
  const double vg_ms = MsSince(vg_start);
  const double vg_ops = verify_n / (vg_ms / 1000.0);

  auto compact_start = Clock::now();
  s = db->CompactAll();
  const double compact_ms = MsSince(compact_start);
  const Stats after_compact = db->GetStats();
  if (!s.ok()) ok = false;

  db->Close();
  db.reset();
  auto reopen_start = Clock::now();
  s = DB::Open(root.string(), opt, &db);
  const double reopen_ms = MsSince(reopen_start);
  if (!s.ok()) ok = false;
  const Stats after_reopen = db->GetStats();
  for (int i = 0; i < 3000 && ok; ++i) {
    const int idx = static_cast<int>(rng() % static_cast<uint64_t>(n));
    std::string got;
    s = db->Get(keys[static_cast<size_t>(idx)], &got);
    const std::string& expect = overwritten[static_cast<size_t>(idx)] ? value2 : value;
    if (!s.ok() || got != expect) ok = false;
  }
  if (db) db->Close();

  std::cout << "MiniLSM Benchmark (C++17)\n";
  std::cout << "===============================================================\n";
  std::cout << "N=" << n << "  value_size=128B  write_buffer_size=256KB  "
            << "compaction=manual\n";
  std::cout << std::fixed << std::setprecision(2);
  std::cout << "Put (sequential)       : " << n << " ops | " << put_ms
            << " ms | " << std::setprecision(0) << put_ops << " ops/s\n";
  std::cout << std::setprecision(2);
  std::cout << "Get (random hit)       : " << n << " ops | " << get_ms
            << " ms | " << std::setprecision(0) << get_ops << " ops/s"
            << std::setprecision(1) << " | avg " << avg_lat << " us | p50 " << p50
            << " us | p99 " << p99 << " us\n";
  std::cout << std::setprecision(2);
  std::cout << "Overwrite (random)     : " << overwrite_n << " ops | " << ow_ms
            << " ms | " << std::setprecision(0) << ow_ops << " ops/s\n";
  std::cout << std::setprecision(2);
  std::cout << "Get (after overwrite)  : " << verify_n << " ops | " << vg_ms
            << " ms | " << std::setprecision(0) << vg_ops << " ops/s\n";
  std::cout << std::setprecision(2);
  std::cout << "Compaction (full merge): " << compact_ms << " ms | SST "
            << before_compact.sst_files << " -> " << after_compact.sst_files
            << " | compactions=" << after_compact.compactions << "\n";
  std::cout << "Reopen (manifest + sst): " << reopen_ms << " ms | recovered_wal="
            << after_reopen.recovered_records << " | sst=" << after_reopen.sst_files
            << " | disk=" << after_reopen.disk_bytes << " bytes\n";
  std::cout << "Result                 : " << (ok ? "ALL CHECKS PASSED" : "FAILED")
            << "\n";

  fs::remove_all(root, ec);
  return ok ? 0 : 1;
}

void PrintShellHelp() {
  std::cout << "Commands:\n"
            << "  put <key> <value>   insert or overwrite\n"
            << "  get <key>           read a key\n"
            << "  del <key>           delete a key\n"
            << "  flush               flush memtable to SSTable\n"
            << "  compact             compact all SSTables\n"
            << "  stats               print statistics\n"
            << "  help                show this help\n"
            << "  quit                exit\n";
}

int RunShell(const std::string& dir) {
  const std::string path = dir.empty() ? (fs::current_path() / "minilsm_data").string() : dir;
  Options opt;
  std::unique_ptr<DB> db;
  Status s = DB::Open(path, opt, &db);
  if (!s.ok()) {
    std::cerr << "open failed: " << s.ToString() << "\n";
    return 1;
  }
  std::cout << "MiniLSM shell on " << path << " (type 'help' for commands)\n";
  std::string line;
  while (true) {
    std::cout << "minilsm> " << std::flush;
    if (!std::getline(std::cin, line)) break;
    if (line.empty()) continue;
    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;
    if (cmd == "quit" || cmd == "exit") break;
    if (cmd == "help") {
      PrintShellHelp();
    } else if (cmd == "put") {
      std::string key, value;
      iss >> key;
      std::getline(iss, value);
      if (!value.empty() && value[0] == ' ') value.erase(0, 1);
      if (key.empty()) {
        std::cout << "usage: put <key> <value>\n";
        continue;
      }
      s = db->Put(key, value);
      std::cout << (s.ok() ? "OK" : s.ToString()) << "\n";
    } else if (cmd == "get") {
      std::string key;
      iss >> key;
      std::string value;
      s = db->Get(key, &value);
      if (s.ok()) {
        std::cout << value << "\n";
      } else {
        std::cout << s.ToString() << "\n";
      }
    } else if (cmd == "del") {
      std::string key;
      iss >> key;
      s = db->Delete(key);
      std::cout << (s.ok() ? "OK" : s.ToString()) << "\n";
    } else if (cmd == "flush") {
      s = db->Flush();
      std::cout << (s.ok() ? "OK" : s.ToString()) << "\n";
    } else if (cmd == "compact") {
      s = db->CompactAll();
      std::cout << (s.ok() ? "OK" : s.ToString()) << "\n";
    } else if (cmd == "stats") {
      PrintStats(db->GetStats());
    } else {
      std::cout << "unknown command: " << cmd << " (type 'help')\n";
    }
  }
  db->Close();
  return 0;
}

void PrintUsage() {
  std::cout << "MiniLSM - a small LSM-tree key-value storage engine (C++17)\n"
            << "Usage:\n"
            << "  minilsm demo  [dir]        run the 8-item self check\n"
            << "  minilsm bench [dir] [N]    run the benchmark (default N=30000)\n"
            << "  minilsm shell [dir]        interactive REPL\n";
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
#endif
  if (argc < 2) {
    PrintUsage();
    return 1;
  }
  const std::string cmd = argv[1];
  if (cmd == "demo") {
    return RunDemo(argc >= 3 ? argv[2] : "");
  }
  if (cmd == "bench") {
    const int n = argc >= 4 ? std::atoi(argv[3]) : 30000;
    return RunBench(argc >= 3 ? argv[2] : "", n);
  }
  if (cmd == "shell") {
    return RunShell(argc >= 3 ? argv[2] : "");
  }
  if (cmd == "version" || cmd == "--version") {
    std::cout << "MiniLSM 1.0.0 (C++17)\n";
    return 0;
  }
  PrintUsage();
  return cmd == "help" || cmd == "--help" ? 0 : 1;
}