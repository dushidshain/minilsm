# MiniLSM 架构与实现说明

本文档说明 MiniLSM 的核心数据结构、磁盘格式、读写流程、并发模型与故障恢复路径，适合配合源码阅读或面试讲解使用。

---

## 1. 分层结构

```text
DB
 ├── WALWriter / RecoverWAL          持久化每次写操作（崩溃恢复依据）
 ├── MemTable (SkipList)             内存中有序的最新写入
 ├── vector<shared_ptr<SSTable>>     不可变磁盘表，文件号越大越新
 ├── MANIFEST                        当前活跃文件清单
 └── Background Thread                达到阈值时执行全量 Compaction
```

### 为什么需要这些组件

- **WAL**：如果只有 MemTable，进程崩溃会丢数据；WAL 顺序追加写，比重写有序文件便宜，是 LSM 的持久化入口。
- **MemTable**：把随机写变成内存中有序结构，刷盘时可以顺序写出 SSTable。
- **SSTable**：不可变、有序、带索引和布隆过滤器的磁盘文件，读多写少的场景下可以避免随机写放大。
- **Compaction**：把多个 SSTable 合并，清理旧版本与墓碑，控制读放大和空间放大。

---

## 2. 内部键与排序

```cpp
enum class ValueType : uint8_t { kDeletion = 0, kValue = 1 };

struct InternalKey {
  std::string user_key;
  uint64_t seq;
  ValueType type;
};
```

比较器 `InternalKeyLess`：

1. `user_key` 字典序升序；
2. 同一 `user_key`，`seq` 降序（新版本在前）；
3. 同一 `seq`，`type` 升序（`kDeletion` 在 `kValue` 前）。

### 快照查询的定位技巧

查询某个键在 `snapshot` 时刻的值时，构造目标键：

```cpp
InternalKey target{user_key, snapshot, ValueType::kDeletion};
```

在有序结构上做 `lower_bound(target)`（跳表 `Seek` 或 SSTable 稀疏索引二分 + 顺序扫描），返回的第一个元素就是该 `user_key` 下 `seq <= snapshot` 的最新版本。`type` 取最小的 `kDeletion` 是为了在 `seq` 恰好相等时也能命中同 seq 的 `kValue` 记录。

---

## 3. WAL 格式

每条记录：

```text
[ crc32 (4B, little-endian) ][ payload_len (4B) ][ payload ]
payload:
[ type (1B) ][ seq (8B) ][ key_len (4B) ][ key ][ val_len (4B) ][ value ]
```

- `Append` 拼出整条记录后一次 `write`，随后 `flush()`；
- `RecoverWAL` 逐条读取：长度越界、CRC 不匹配、字段不完整都视为撕裂尾部，立即停止；
- 恢复结束后若发现坏尾，调用 `std::filesystem::resize_file(path, valid_end)` 截断，保证之后追加的新记录不会被坏尾挡住；
- `WALWriter::Open(true)` 以 `std::ios::app | std::ios::binary` 方式重新打开已有 WAL。

---

## 4. 跳表 MemTable

`include/minilsm/skip_list.h` 是模板类 `SkipList<Key, Value, Comparator>`：

- 固定最大 12 层，随机层高：`while (level < max && (rng() & 3) == 0) ++level`；
- `Insert`：从高层到低层寻找前置节点 `prev[]`，再按节点层高逐层插入；
- `Seek(target)`：从高层向下，找到最后一个 `< target` 的节点，返回其第 0 层后继（即 `lower_bound`）；
- `MemTable` 在跳表层外统计 `mem_usage_`（键+值+节点近似开销），达到 `write_buffer_size` 时触发刷盘。

复杂度：插入/查找/删除期望 `O(log N)`，层高期望为常数。

---

## 5. SSTable 文件格式

```text
+---------------------------------------------------------------+
|                      data entries                             |
|  [key_len 4B][seq 8B][type 1B][key][val_len 4B][value] ...     |
+---------------------------------------------------------------+
|                      sparse index                             |
|  [count 4B]                                                    |
|  重复 count 次：[key_len 4B][seq 8B][type 1B][key][offset 8B]  |
+---------------------------------------------------------------+
|                      bloom filter                             |
|  [k 4B][byte_len 4B][bits ...]                                 |
+---------------------------------------------------------------+
|                      footer (40B)                             |
|  index_off 8B | index_size 8B | bloom_off 8B | bloom_size 8B | magic 8B |
+---------------------------------------------------------------+
```

- 每写 16 条数据（`kIndexInterval = 16`）记录一条稀疏索引；
- 布隆过滤器对 `user_key` 去重后构建，默认 10 bits/key；
- Footer magic 为 `0x4D494E494C534D31`（`"MINILSM1"`）；
- `Open` 时一次性读入文件内容并校验 magic、各段偏移、索引完整性与数据区每条记录能否正确解码；任何异常返回 `Status::Corruption`；
- `Lookup` 先 `bloom_.KeyMayMatch`，再在索引上找最后一个 `<= target` 的锚点（`lo == 0` 时从偏移 0 开始），顺序扫描直到遇到 `>= target` 的项。

### 布隆过滤器

- 哈希：`h1 = Hash64(key, seed1)`、`h2 = Hash64(key, seed2) | 1`；第 i 个位为 `(h1 + i * h2) % bits`；
- 位数向上取整到 8 的倍数，保证序列化只保存字节时反序列化得到的 `bits_` 与构建时完全一致（否则取模结果不同会产生假阴性）；
- 没有假阴性（不会漏掉存在的 key），只有可控的假阳性。

---

## 6. 写流程（Put / Delete）

```text
Put(key, value)
  ├─ 加 unique_lock
  ├─ seq = ++last_sequence_
  ├─ wal_->Append(seq, kValue, key, value)   // 失败则回滚 last_sequence_
  ├─ mem_->Add(seq, kValue, key, value)
  ├─ puts_++
  └─ if mem_->ApproximateSize() >= write_buffer_size:
         FlushMemTableLocked()
              ├─ 收集 MemTable 条目（按内部键有序）
              ├─ 分配 sst_num / new_wal_num
              ├─ SSTable::Write(...) 并重新 Open 校验
              ├─ 创建新 WAL（trunc 模式）
              ├─ 新文件列表 = [新 SSTable] + 旧 files_
              ├─ WriteManifest(next_file, new_wal_num, new_files)
              ├─ 关闭并删除旧 WAL
              └─ 替换 wal_ / wal_num_ / files_ / mem_
```

### 失败回滚

- WAL 追加失败：`--last_sequence_` 回滚，不写 MemTable；
- 刷盘写 SSTable 失败：恢复 `next_file_number_`，保留原状态；
- MANIFEST 写入失败：关闭并删除新 WAL/SSTable，恢复文件号计数，原状态不变。

---

## 7. 读流程（Get）

```text
Get(key, *value)
  ├─ 加 shared_lock
  ├─ MemTable::Lookup(key, last_sequence_, value)
  │    ├─ kFound   → 返回 OK
  │    └─ kDeleted → 返回 NotFound
  └─ for file in files_（文件号从大到小，新文件在前）:
       file->Lookup(key, last_sequence_, value)
         ├─ kFound   → 返回 OK
         └─ kDeleted → 返回 NotFound
  └─ 全部未命中 → NotFound
```

当 SSTable 数量增多（例如 L0 文件过多）时，每层文件都要查一次，因此需要 Compaction 控制文件数量；布隆过滤器用于快速排除“这个文件里肯定没有这个 key”，避免读放大。

---

## 8. Compaction

触发条件（满足任一）：

1. 后台条件变量谓词：`files_.size() >= level0_compaction_trigger` 且允许后台压缩；
2. 外部显式调用 `CompactAll()`。

全量归并步骤：

1. 把 `files_` 中所有 SSTable 的条目收集到 `all`；
2. 按 `InternalKeyLess` 排序；
3. 扫描排序结果：同一 `user_key` 只保留第一条（`seq` 最大，即最新版本）；遇到 `kDeletion` 丢弃（因为所有旧文件都参与了本次压缩，墓碑不再需要保留）；
4. 把结果写到新的 SSTable（文件号为当前最大号 + 1）；
5. 写 MANIFEST（只列新文件）；
6. 交换 `files_`，删除所有旧 `.sst` 文件。

正确性要点：

- 旧文件中被覆盖的旧版本、被删除的键在 compaction 后不会“复活”；
- 新写入 always 有更大的文件号（MemTable 刷盘或 WAL），在 `Get` 的遍历顺序中排在 compaction 结果前面；
- Compaction 与写操作都在 `mu_` 唯一锁下串行，不会出现写一半被读到的中间状态。

---

## 9. 并发模型

- `std::shared_mutex mu_`：
  - `Put` / `Delete` / `Flush` / `CompactAll`：`std::unique_lock`；
  - `Get` / `GetStats`：`std::shared_lock`；
- 后台线程 `BGThread` 在 `std::condition_variable_any compact_cv_` 上等待，被 `FlushMemTableLocked` 之后的 `notify` 唤醒（或由 `Close()` 唤醒退出）；
- `puts_ / deletes_ / gets_ / flushes_ / compactions_ / recovered_` 为 `std::atomic<uint64_t>`，其中 `gets_` 为 `mutable`，以便 const 的 `Get()` 中计数；
- `Close()`：置 `closed_ = true`、`bg_stop_ = true` → `notify_all()` → `join()` → 关闭 WAL、清空文件列表；
- 析构函数调用 `Close()`，保证 RAII 安全。

---

## 10. MANIFEST 与恢复

```text
MINILSM_MANIFEST_V1
next_file 34
wal 33
sst 32
sst 30
...
```

`InitFromManifest` 步骤：

1. 逐行解析版本头、`next_file`、`wal`、`sst` 列表；
2. 打开每个 SSTable（文件缺失/损坏直接返回错误），并取所有 SSTable 的最大 `seq` 作为 `last_sequence_` 初值；
3. 按文件号从大到小排序 `files_`（新文件优先）；
4. `RecoverWAL` 回放当前 WAL 中的记录到 MemTable，更新 `last_sequence_` 为最大值；
5. 以追加重启 WAL；
6. 启动后台线程。

> 第 2 步恢复最大 `seq` 很关键：否则只从 SSTable 恢复、WAL 为空时 `last_sequence_` 为 0，所有历史记录的 `seq` 都大于快照 0，查询会全部落空。

`next_file_number_` 取 `max(manifest.next_file, max(sst/wal 文件号) + 1)`，避免文件号回绕覆盖旧文件。

---

## 11. 测试与验证

`tests/minilsm_test.cc` 使用轻量断言宏与测试表，不依赖 GoogleTest：

- 23 个测试函数，28,217 条断言；
- 覆盖模块：编码/哈希/CRC32、布隆、跳表、MemTable、WAL、SSTable、DB；
- 覆盖异常路径：WAL 尾随垃圾、CRC 位翻转、缺失 key、空库、Close 后写入、二进制键值；
- 随机模型测试：12,000 次随机 Put/Delete/Get 与 `std::map` 模型对比，期间触发多次自动刷盘与后台 Compaction，关闭重开后再全量对比 1,500 个键；
- 并发测试：4 写线程 × 300 键 + 4 读线程 × 1,200 次查询，校验 1,200 个键无丢失；
- 基准测试 `minilsm bench [N]`：输出 Put/Get/Overwrite/Compaction/Reopen 吞吐与 p50/p99 延迟。