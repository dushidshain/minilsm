# MiniLSM 面试高频问答

按“是什么 → 为什么 → 项目里怎么做 → 代价/改进”组织，回答时结合具体文件名与数字更有说服力。

### Q1：介绍一下这个项目

MiniLSM 是我用 C++17 标准库从零实现的嵌入式 LSM-Tree 键值存储引擎，零第三方依赖，约 2000 行核心代码。写路径是 WAL → 跳表 MemTable → 不可变 SSTable，读路径是 MemTable 优先、再从新到旧查 SSTable；SSTable 带稀疏索引和布隆过滤器，支持后台线程全量 Compaction 与墓碑删除，WAL 使用 CRC32 校验并能从撕裂尾部恢复。项目有 23 个单元测试、28,217 条断言，基准里 30,000 条 128B 数据点查约 58 万 ops/s，37 个 SST 文件全量压缩约 145 ms。

### Q2：为什么用 LSM-Tree，而不是 B+ 树？

- B+ 树是原地更新，随机写会触发页分裂和随机 I/O；LSM 把随机写转成 WAL 顺序追加 + 内存有序结构 + 顺序写 SSTable，写放大和写延迟更可控。
- 代价是读放大（要查多层文件）和空间放大（旧版本、墓碑要等 Compaction 清理），还需要后台 Compaction。
- 适合写多、追加多、允许最终合并的场景（如 RocksDB、LevelDB）；如果读多且事务复杂，B+ 树可能更直接。

### Q3：WAL 记录格式是什么？怎么处理崩溃？

格式是 `[CRC32 4B][payload_len 4B][payload]`，payload 里有 `type`、`seq`、`key_len`、`key`、`val_len`、`value`。每次 `Append` 写完立即 `flush()`。

恢复时顺序扫描：

1. 先读 8 字节头，如果剩余长度不足 8 字节，说明头部被撕裂，停止；
2. 如果 `payload_len` 超出剩余文件长度，停止；
3. 对 payload 重新算 CRC32，与头部不一致就停止；
4. 解析字段，长度不自洽也停止。

停止位置之前的记录全部合法，之后视为坏尾；**项目里会把坏尾通过 `resize_file` 截断到最后一个合法偏移**，否则后续追加的新记录会排在垃圾字节后面，下次恢复再也读不到。

### Q4：为什么恢复后要跟踪 `last_sequence_`？从 SSTable 恢复时怎么办？

`seq` 是版本比较和快照查询的基础。如果只从 SSTable 恢复而不恢复最大 `seq`，`last_sequence_` 会从 0 开始，所有历史记录 `seq > 0`，查询时“找第一个 `seq <= snapshot`”就会全部跳过，表现为重开后所有 key 都 NotFound。

项目里有两处恢复：

- 打开每个 SSTable 时顺便扫描数据区记录最大值 `max_seq()`；
- WAL 回放时用记录里的 `seq` 更新 `last_sequence_`。

取二者最大值，新写入再从 `last_sequence_ + 1` 开始。

### Q5：内部键为什么按 `seq` 降序？查询目标键的 `type` 为什么用 `kDeletion`？

按 `seq` 降序可以让同一个 `user_key` 的新版本排在旧版本前面，`lower_bound` 找到的第一个 `seq <= snapshot` 的版本就是答案。

目标键用 `kDeletion` 是因为排序第三关键字是 `type` 升序，而 `kDeletion = 0` 是最小值。这样即使快照 `seq` 恰好等于某条记录且记录是删除，`lower_bound` 也能命中它，而不是跳过它去找更旧的版本；如果是写入记录，`type = 1 > 0`，仍然排在目标之后被命中。

### Q6：跳表为什么随机层高？怎么保证查找是 O(log N)？

每个新节点以 1/4 的概率继续向上层生长，最高 12 层。跳表相当于给有序链表建了多级“快车轨道”：第 k 层的节点期望数量是 N/4^k，从最高层往下走，每层期望走常数步，总期望查找步数 O(log N)。相比平衡树，跳表的插入不需要旋转、实现简单、无锁化改造也更方便（虽然本项目为了简洁使用外部锁）。

### Q7：SSTable 的稀疏索引和布隆过滤器分别解决什么问题？

- **稀疏索引**：每 16 条记录记一个 `(内部键, 文件偏移)` 锚点。点查时对索引二分，找到最后一个 `<= target` 的锚点，从该偏移最多顺序扫 16 条记录。用很少的内存把“全文件二分/扫描”降成“索引二分 + 小范围扫描”。
- **布隆过滤器**：先判断 key 是否可能存在，若判定不存在就直接跳过整个文件，避免磁盘/内存读取；代价是存在假阳性、没有假阴性，且不支持删除（SSTable 不可变，所以没问题）。

### Q8：布隆过滤器为什么把位数向上取整到 8 的倍数？

过滤器的位数组按字节序列化，反序列化时只能根据“字节数 × 8”推出 `bits_`。如果构建时 `bits_ = 110`（11 个 key × 10 bits），序列化后是 14 字节，反序列化算出 `bits_ = 112`；同一个 key 的 `(h1 + i*h2) % bits` 在模 110 和模 112 下结果可能不同，就会把存在的 key 判成不存在——这是我在测试小文件（11 条记录）时实际踩到的问题。修复方式是创建时把 `bits` 向上对齐到 8 的倍数，保证往返一致。

### Q9：这里的 Compaction 怎么实现？为什么墓碑可以直接删掉？

当前是**全量归并**：把 `files_` 里所有 SSTable 的条目读出来，按内部键排序，同一 `user_key` 只保留第一条（`seq` 最大），移除 `kDeletion`，写一个新 SSTable，再替换 MANIFEST、删旧文件。

墓碑可以删是因为所有旧文件都参与了本次压缩，没有任何更旧的数据可能被墓碑“遮住”；如果有文件不参与压缩，就不能随便删墓碑，否则旧数据会复活。

后台线程通过 `condition_variable_any` 等待；`FlushMemTableLocked` 增加文件数，达到 `level0_compaction_trigger` 后唤醒。测试里设置小的 buffer 和阈值可以稳定触发。

### Q10：并发读写怎么保证线程安全？

- `std::shared_mutex`：写操作（`Put/Delete/Flush/CompactAll`）用 `unique_lock`，读操作（`Get/GetStats`）用 `shared_lock`；多个读者可并发，读与写互斥。
- `SSTable` 对象一旦创建就不可变；Compaction 会用 `shared_ptr` 持有旧文件列表，交换 `files_` 后再删除旧文件。由于读、写都在锁内完成对 `files_` 的访问，不会出现悬空指针。
- 统计计数使用 `std::atomic<uint64_t>`；`gets_` 声明为 `mutable` 才能在 `const Get()` 中递增。
- `Close()` 先设置停止标志并 notify，再 `join()` 后台线程，最后关闭 WAL，避免后台线程访问已释放对象。

### Q11：Put 的性能瓶颈在哪里？怎么优化？

当前 `Put` 每笔都 `WAL.Append` 并 `flush`，而且是单个写锁串行，所以顺序写约 3.3 万 ops/s。可优化方向：

1. **批量写 / Group Commit**：多个线程的 WAL 记录合并成一次 `write + fsync`，用 `condition_variable` 通知等待者；
2. **异步 fsync**：`flush` 只进用户态缓冲，按时间或字节数定期 `fsync`，换取更高吞吐（代价是崩溃时可能丢最后一批数据）；
3. **减小锁粒度**：WAL 追加、MemTable 插入、刷盘拆到后台写线程，读操作通过 immutable MemTable 列表无锁可见；
4. **SSTable 不再整文件载入内存**：改 `pread` + Block Cache，减少打开大文件时的内存和时间。

### Q12：为什么 SSTable 打开时要把整个文件读进内存？有什么取舍？

当前实现为了简化文件生命周期与并发读：SSTable 打开后无需持有文件句柄，删除文件时在 Windows 上也不会因句柄占用失败；点查在内存 buffer 上做，速度快。代价是内存占用等于 SST 文件大小，不适合超大数据集。生产实现通常使用 `mmap` 或 `pread` + LRU Block Cache，并保持稀疏索引和布隆过滤器常驻内存。

### Q13：怎么测试崩溃恢复和坏尾？

- `wal_append_recover`：写入 100 条含二进制、删除标记的记录，关闭后重新解析，逐字段对比；
- `wal_corrupt_tail`：合法 WAL 后追加 5 字节垃圾，恢复应得到原记录且 `truncated=true`；
- `wal_crc_mismatch`：翻转最后一条记录的一个字节，恢复停在坏记录之前，保留前面合法记录；
- `db_wal_recovery`：300 次 Put 不手动 Flush，关闭重开，统计 `recovered_records == 300` 并逐键校验；
- `db_wal_torn_tail`：WAL 追加垃圾后重开、再写入新键、再重开，确认旧 50 条与新键都能读到（验证坏尾截断修复）。

### Q14：项目里做过哪些边界处理？

- 空 key、空 value、包含 `\0` 和 0xFF 的二进制键值；
- 查询缺失 key、空库、Close 后继续写；
- 文件长度不足 footer、magic 错误、索引/布隆偏移越界、索引尾随字节等损坏文件的 `Corruption` 返回；
- 写文件失败、MANIFEST 替换失败的回滚；
- 后台线程退出时避免死锁与悬空引用。

### Q15：如果继续做，你会加什么？

1. **Leveled Compaction**：L0 → L1 → ... 分层，限制每层大小与重叠，降低读放大与写放大；
2. **Snapshot / 事务 API**：暴露 `GetSnapshot()` 与 `WriteBatch`，支持一致读与原子批写；
3. **块缓存与 `mmap`/`pread`**：避免整文件驻留内存；
4. **数据块压缩与校验**：Snappy/LZ4 + 每块 CRC32C；
5. **迭代器**：合并 MemTable 与多个 SSTable 的有序迭代器，支持前缀扫描，可用于范围查询。