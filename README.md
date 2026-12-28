# MiniLSM — C++17 LSM-Tree 键值存储引擎

一个**只用 C++17 标准库**实现的嵌入式键值存储引擎（零第三方依赖），用真实可运行的代码覆盖 C++ 后端/基础架构岗位的核心考点：**手写数据结构、内存管理、RAII、移动语义、模板、多线程同步、二进制序列化、文件 I/O 与崩溃恢复**。

项目不是玩具 KV：它有完整的写前日志（WAL）、跳表内存表、不可变 SSTable（稀疏索引 + 布隆过滤器）、后台全量归并 Compaction、墓碑删除、损坏尾部截断恢复，以及 23 个测试用例 / 28,217 条断言。

---

## 一、亮点特性

| 模块 | 实现要点 | 对应 C++ / 系统能力 |
| --- | --- | --- |
| **WAL（`wal.cc`）** | 记录格式 `[CRC32][len][type][seq][key_len][key][val_len][val]`，每次写入追加并 flush；恢复时逐条校验 CRC32，遇到撕裂/损坏尾部**自动截断**，之前的数据完整保留 | 二进制序列化、CRC32、文件流、异常边界处理 |
| **MemTable（`skip_list.h`、`memtable.cc`）** | 自写**模板跳表**（12 层、随机层高、按内部键有序），支持多版本与墓碑；查询用 `Seek` 定位最新版本 | 模板编程、指针操作、析构释放、随机数 |
| **SSTable（`sstable.cc`）** | 不可变有序文件：数据区 + **稀疏索引**（每 16 条一个锚点）+ **布隆过滤器** + 40 字节 footer；boot 时校验 magic 与所有偏移，解析失败返回 `Corruption` | 内存布局、二分查找、布隆过滤器、自定义文件格式 |
| **布隆过滤器（`bloom_filter.cc`）** | 双哈希（`h1 + i*h2`），默认 10 bits/key、7 个探测位；序列化/反序列化保证 bit 位数按字节对齐 | 哈希、位运算、边界校验 |
| **Compaction（`db.cc`）** | 后台线程 + 条件变量触发；全量归并多个 SSTable，按 `user_key` 去重保留最新版本、丢弃墓碑，原子写新 MANIFEST 后删除旧文件 | `std::thread`、`condition_variable_any`、`shared_mutex`、文件生命周期 |
| **并发与持久性** | 读写锁（`std::shared_mutex`）：写唯一锁、读共享锁；序列号 `seq` 决定版本；`Close()` 优雅停止后台线程 | RAII、锁、线程生命周期、原子计数 |
| **工程化** | 无第三方依赖；CMake + Makefile 双构建；自带 `demo`、`bench`、`shell` 三个可执行入口；23 个单测覆盖正常与异常路径 | 工程结构、测试、基准测试、CLI |

---

## 二、整体架构

```text
                 Put / Delete
                      │
                      ▼
              ┌───────────────┐
              │  WALWriter    │  追加写 + flush，CRC32 保护
              │  wal_N.log    │
              └───────┬───────┘
                      ▼
              ┌───────────────┐  超过 write_buffer_size
              │  MemTable     │ ──────────────────────┐
              │  (SkipList)   │                       │
              └───────┬───────┘                       ▼
                      │                        ┌───────────────┐
                      │                        │   SSTable     │
                      │                        │  sst_N.sst    │
                      │                        └───────┬───────┘
                      │                                │ files_ 达到阈值
                      ▼                                ▼
             Get：MemTable → SSTable(新→旧)    后台 Background Compaction
             布隆过滤器过滤 + 稀疏索引二分        全量归并去重、清理墓碑
```

- **写路径**：`Put`/`Delete` → 加唯一锁 → 追加 WAL → 写 MemTable（跳表）→ 超过阈值则冻结并刷成 L0 SSTable → 切换新 WAL、更新 MANIFEST、删除旧 WAL → 文件数达到阈值时通知后台 Compaction。
- **读路径**：`Get` → 加共享锁 → 先查 MemTable；未命中则按文件号从新到旧查 SSTable（先过布隆过滤器，再用稀疏索引二分定位，最后在一个 block 内顺序找第一个 `seq <= snapshot` 的版本）。
- **恢复路径**：打开目录 → 解析 `MANIFEST` → 加载并校验全部 SSTable → 用 CRC32 回放 WAL（损坏尾部自动 `resize_file` 截断）→ 打开 WAL 追加写入 → 启动后台线程。
- **版本语义**：每条记录带 `seq`（全局单调递增）；内部键排序为 `(user_key 升序, seq 降序)`；删除写墓碑 `kDeletion`；`Get` 找到的第一个版本若是墓碑则返回 `NotFound`。

---

## 三、快速开始

### 环境要求

- 支持 C++17 的编译器：GCC 9+、Clang 10+、MSVC 2019+
- 无第三方库依赖（只需要线程库）

### Windows（MinGW-w64，PowerShell）

```powershell
cd minilsm
mkdir build | Out-Null
$src = @('src/crc32.cc','src/bloom_filter.cc','src/memtable.cc','src/wal.cc','src/sstable.cc','src/db.cc')

# 测试程序
g++ -std=c++17 -O2 -Wall -Wextra -pthread -Iinclude @src tests/minilsm_test.cc -o build/minilsm_tests.exe
.\build\minilsm_tests.exe

# 命令行程序
g++ -std=c++17 -O2 -Wall -Wextra -pthread -Iinclude @src src/main.cc -o build/minilsm.exe
.\build\minilsm.exe demo
.\build\minilsm.exe bench
```

### Linux / macOS

```bash
cd minilsm
make            # 生成 build/minilsm 和 build/minilsm_tests
make test       # 23 个单元测试
make demo       # 8 项能力自检
make bench      # 基准测试
```

或使用 CMake：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/minilsm demo
```

### 命令行用法

```text
minilsm demo  [dir]        运行 8 项能力自检（默认临时目录）
minilsm bench [dir] [N]    运行基准测试（默认 N=30000）
minilsm shell [dir]        交互式 REPL：put/get/del/flush/compact/stats/quit
```

`shell` 示例：

```text
$ ./build/minilsm shell ./data
minilsm> put hello world
OK
minilsm> get hello
world
minilsm> del hello
OK
minilsm> stats
```

### 作为库使用

```cpp
#include "minilsm/db.h"
using namespace minilsm;

int main() {
  Options options;
  options.write_buffer_size = 1 << 20;  // 1 MiB
  options.level0_compaction_trigger = 4;

  std::unique_ptr<DB> db;
  auto s = DB::Open("./my_db", options, &db);
  db->Put("user:1001", "alice");
  std::string value;
  s = db->Get("user:1001", &value);  // s.ok() && value == "alice"
  db->Delete("user:1001");
  db->CompactAll();
  db->Close();
}
```

---

## 四、实测结果

### 1. 单元测试（Windows 11 / MinGW-w64 g++ 13.2.0）

```text
23 tests, 28217 checks, 0 failed test(s), 0 failed check(s)
[  ALL TESTS PASSED  ]
```

覆盖内容：CRC32 / 编码 / 哈希、布隆过滤器无误判阴性、跳表有序与 Seek、MemTable 多版本与墓碑、WAL 往返与损坏尾部/CRC 破坏、SSTable 读写与快照查询、DB 基础 CRUD、空库、WAL 重放、自动刷盘、Compaction 归并、后台 Compaction、二进制键值、随机模型校验、并发读写、SST+WAL 混合重开。

### 2. 能力自检 Demo（`minilsm demo`，8/8）

```text
  [PASS] 基础读写：600 次写入 + 覆盖 + 删除，与内存模型逐键一致，且触发自动刷盘
  [PASS] WAL 崩溃恢复：未手动刷盘的 200 条记录，关闭重开后从 WAL 完整回放
  [PASS] SSTable 点查：稀疏索引 + 布隆过滤器，重开后 300 键全部命中、缺失键正确返回 NotFound
  [PASS] Compaction：多 SSTable 全量归并去重（92 -> 1 个文件），重启后数据一致
  [PASS] 墓碑与删除语义：删除记录在刷盘、压缩与重启后依然不可见，存活键不受影响
  [PASS] 二进制安全：键值包含 '\0' 与高位字节，刷盘重开后仍逐字节一致
  [PASS] WAL 损坏尾部：CRC32 校验发现撕裂记录并截断，之前 3 条合法记录完整保留
  [PASS] 并发安全：4 个写线程并发写入 600 键，4 个读线程同时点查，无错误无丢失
自检完成：8/8 项通过
```

### 3. 基准测试（N=30000，每值 128 字节，write_buffer_size=256 KiB，Windows 11 本地）

| 操作 | 吞吐 / 耗时 | 延迟 |
| --- | --- | --- |
| 顺序 Put（每次 flush WAL） | 33,146 ops/s（30,000 ops，905 ms） | — |
| 随机 Get（全命中） | 586,041 ops/s（30,000 ops，51.19 ms） | avg 1.6 µs / p50 2.0 µs / p99 3.0 µs |
| 随机覆盖 | 41,537 ops/s（15,000 ops，361 ms） | — |
| 覆盖后随机 Get（校验值） | 390,457 ops/s（30,000 ops，76.83 ms） | — |
| 全量 Compaction | 144.90 ms（SST 文件 37 → 1） | — |
| 关闭后重新打开 | 8.52 ms（回放 WAL 896 条，磁盘 4.96 MB） | — |

> 说明：数字来自本机实跑（可执行文件见 `reports/benchmark_windows.txt`），不同 CPU/磁盘会有差异；Put 每笔都同步 flush 到用户态缓冲，换用批量/异步刷盘后写吞吐会明显更高。

---

## 五、关键设计

### 1. 内部键与多版本

```cpp
struct InternalKey {
  std::string user_key;
  uint64_t seq;      // 全局单调递增序列号
  ValueType type;    // kValue / kDeletion
};
```

比较规则：`user_key` 升序 → `seq` 降序 → `type` 升序。这样同一条记录的新版本总排在旧版本前面，查询只要找到**第一个 `seq <= snapshot` 的项**，它就是这个键的最新版；如果是 `kDeletion`，说明该键已被删除。

### 2. WAL 记录与崩溃恢复

- 每条记录包含 CRC32、payload 长度与完整 payload；`Append` 写完立即 `flush()`。
- `RecoverWAL` 按顺序扫描，遇到长度越界、CRC 不匹配或字段截断即判定为撕裂尾部；**把文件截断到最后一个合法偏移**再重新打开追加，避免后续写入被坏尾挡住。
- 恢复后把 WAL 中的记录重新加入 MemTable，把最大 `seq` 恢复为 `last_sequence_`，新写入从 `last_sequence_ + 1` 继续。

### 3. SSTable 文件格式

```text
[ data entries ... ][ sparse index ][ bloom filter ][ footer 40B ]
footer: index_off(8B) index_size(8B) bloom_off(8B) bloom_size(8B) magic(8B)
entry : key_len(4B) seq(8B) type(1B) key value_len(4B) value
```

- 数据区按内部键有序，写满一条就追加一条。
- 每 16 条取一个索引项（键 + 文件偏移），点查时先在索引上二分找到最近的锚点，再最多顺序扫一个 block。
- 布隆过滤器只存每个 `user_key` 一次（构建时去重），点查先过滤，减少大量无效文件读取。
- 打开时校验 magic、footer 偏移、索引边界和数据区完整性，任何损坏都返回 `Corruption`。

### 4. Compaction 与并发

- 当 `files_.size() >= level0_compaction_trigger` 时，后台线程被条件变量唤醒，执行全量归并：读取所有 SSTable 的所有条目，按内部键排序，去重保留每个 `user_key` 的最新版本，丢弃墓碑，写成一个新 SSTable；先原子替换 `MANIFEST`，再删除旧 `.sst` 文件。
- `Put/Delete/Flush/CompactAll` 使用 `std::unique_lock<std::shared_mutex>`，`Get` 使用 `std::shared_lock`，因此读者之间可并行，写者与读者互斥；统计计数使用 `std::atomic<uint64_t>`。
- `Close()` 先置停止标志并唤醒后台线程，`join()` 后再关闭 WAL，避免析构悬空。

### 5. MANIFEST

文本文件，内容为：

```text
MINILSM_MANIFEST_V1
next_file 34
wal 33
sst 32
sst 30
...
```

`Flush` 与 `Compaction` 都通过 `MANIFEST.tmp` 写完后替换旧文件；重启时通过它恢复文件清单、下一个可用文件号与当前 WAL 编号。

---

## 六、目录结构

```text
minilsm/
├── include/minilsm/
│   ├── status.h        # 状态码与 Status
│   ├── types.h         # InternalKey / ValueType / 比较器
│   ├── util.h          # 定长编码、Hash64、Crc32 声明
│   ├── skip_list.h     # 模板跳表
│   ├── memtable.h      # MemTable
│   ├── bloom_filter.h  # 布隆过滤器
│   ├── wal.h           # WALWriter + 恢复
│   ├── sstable.h       # SSTable
│   └── db.h            # DB / Options / Stats
├── src/
│   ├── crc32.cc
│   ├── bloom_filter.cc
│   ├── memtable.cc
│   ├── wal.cc
│   ├── sstable.cc
│   ├── db.cc
│   └── main.cc         # demo / bench / shell
├── tests/minilsm_test.cc   # 23 个测试
├── docs/
│   ├── ARCHITECTURE.md     # 深入设计说明
│   └── INTERVIEW_QA.md     # 面试高频问答
├── reports/                # 实测输出
├── CMakeLists.txt
├── Makefile
└── README.md
```

---

## 七、已知限制与后续演进

- **单线程写锁**：所有写操作串行；后续可以把 WAL 追加、MemTable 插入与刷盘拆到独立写线程，减少 `Put` 阻塞。
- **SSTable 整文件读入内存**：为了简化删除文件与并发读，打开时把整个文件缓存在内存；数据量更大时可改为 `mmap`/`pread` + Block Cache。
- **全量 Compaction**：当前是 size-tiered 全量归并，适合中小数据量；进一步可实现 Leveled Compaction 与并发 Compaction。
- **没有 Snapshot API**：内部已有 `seq` 与快照查询接口（`MemTable::Lookup/SSTable::Lookup` 接收 snapshot），但 `DB` 暂未暴露 `GetSnapshot()`。
- **压缩与校验**：数据块未做 Snappy/LZ4 压缩；可按块增加 CRC 或 xxHash 校验。

---

## 八、License

本项目为个人学习与求职作品，代码可自由用于学习与面试展示。