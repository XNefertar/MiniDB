# 存储引擎设计

## 1. 总体分层

```
StorageEngine (per Shard)
├── DiskManager          文件、页分配、pread/pwrite、fsync
├── BufferPoolManager    Frame、PageTable、Clock、PageGuard、刷页
├── RecordManager / TableHeap   Slotted Page 上的行管理
├── BPlusTree           索引页、分裂/合并、范围扫描迭代器
├── WALManager           逻辑/物理 redo 日志、LSN、Group Commit
└── RecoveryManager      Checkpoint + WAL redo + Raft apply 对齐
```

存储引擎只处理页、记录与索引字节键；**不理解事务可见性、SQL 类型、Raft 提交**。事务层和状态机在其上构建。

## 2. DiskManager

### 2.1 职责与文件组织

- 管理每个 Shard 的数据目录：`data/shard_<id>/data_<file_id>.db`（每个文件固定最大 1 GiB = 65536 页 × 16 KiB，或按配置），元数据文件 `meta.db`。
- 页号映射：`PageId = (uint64_t(file_id) << 32) | page_no`；`page_no = page_id & 0xFFFFFFFF`，`file_id = page_id >> 32`。`PageId=0` 保留无效。
- 页分配：`allocated_pages` 计数 + **空闲页链表**（持久化在 meta 文件或专用 free-list page）；NewPage 优先复用空闲页，否则扩展文件（`ftruncate`/`fallocate`）并零填充逻辑页。
- 页释放：将 page_id 压入 free list，延迟到不再被任何 pin/引用后真正回收；B+Tree 结构修改在单次 apply 中保证不出现悬空引用。

### 2.2 接口

```cpp
struct PageId { uint64_t value; /* (file_id<<32)|page_no, 0 invalid */ };
class DiskManager {
 public:
  Result<Page> ReadPage(PageId id);
  Status WritePage(PageId id, const Page& page);
  Result<PageId> AllocatePage();
  Status FreePage(PageId id);
  Status SyncFile(uint32_t file_id);       // fdatasync
  Status SyncAll();
  Result<PageIdStats> Stats() const;
};
```

### 2.3 IO 模型与异常

- 生产路径使用 `pread/pwrite`（线程安全、无共享文件偏移）；通过 IO 线程池提交异步任务，返回 `std::future<Result<Page>>` 或回调；第一版允许在 IO 线程阻塞执行，Worker 线程不得直接做同步磁盘 IO。
- 写入页时校验页内 checksum（CRC32C）在 Debug/测试可检测静默损坏；读页校验失败返回 `PAGE_CHECKSUM_MISMATCH` 并标记存储不可用，需从 Raft Log/副本恢复。
- 写失败（ENOSPC/EIO）返回 `Status`，上层停止刷脏页并进入只读/不可用状态；不得吞错。`SyncFile` 保证该文件所有先前 write 持久化。
- 并发：同 `PageId` 的并发读由 Buffer Pool 合并；DiskManager 自身无页级锁，依赖上层不并发写同一页（由 frame latch + pin 保证）。

## 3. Page 与 Slotted Page

### 3.1 Page Size 选型

**选择固定 16 KiB（16384 B）**，理由：

| 方案 | 优点 | 缺点 | 结论 |
|---|---|---|---|
| 4 KiB | 写放大低，与 OS 页/文件系统对齐 | B+Tree 高度更高，元组多时分裂频繁，页数/PageTable 压力大 | 备选，适合小内存测试 |
| 8 KiB | 折中 | 相对 16 KiB 无明显优势 | 不选 |
| 16 KiB | 减少树高/IO 次数，适合批量 B+Tree 与行数据，SSD 友好；Buffer Pool 帧对齐 | 单页写放大较大，内存占用高；小表浪费空间 | **采用默认，16 KiB 为编译期常量** |

WAL 批量与 SSD 顺序写使 16 KiB 写放大可接受；测试提供小规模数据但页大小不变，避免格式分叉与恢复路径双实现。

### 3.2 页头与 Slotted Page 布局

所有页共享 32 字节 `PageHeader`（详见 15 文档）：

```
+---------------------- Page (16384 B) ----------------------+
| PageHeader (32 B)                                           |
|  slot directory (slot_count * 8 B, 从低地址向下增长)         |
|  free space                                                 |
|  records (从页尾向低地址增长，按 Slot.offset 定位)            |
+-------------------------------------------------------------+
```

`Slot { uint16 offset; uint16 length; uint16 flags; uint16 reserved; }`。`free_space_offset` 指向记录区起始（最低地址）。插入：先尝试在空闲区分配；若因碎片/空间不足但总空闲够，执行 **compact**（把所有记录向页尾紧缩，更新 slot offset，不改变 slot_id，从而 RID 稳定）。删除：清空 slot 标记（`SLOT_DELETED`），记录空间可回收；slot_id 不立即复用（避免 RID 歧义），GC/重建时可复用已删 slot 并保持旧 RID 不再可见。

页类型：`DATA_PAGE`、`BTreeLeafPage`、`BTreeInternalPage`、`META_PAGE`、`FREE_LIST_PAGE`、`SYSTEM_PAGE`。每页有 `page_lsn`（用于 redo 幂等）和 `checksum`。`Page` 类提供 `GetData()/GetSize()/MarkDirty()` 等，所有修改必须在持有 exclusive latch 下进行。

## 4. Buffer Pool Manager

### 4.1 结构

```cpp
class BufferPoolManager {
 public:
  Result<PageGuard> FetchPage(PageId id, PageLatchMode mode = PageLatchMode::Shared);
  Result<PageGuard> NewPage(PageId* out_id, PageLatchMode mode = PageLatchMode::Exclusive);
  Status FlushPage(PageId id);          // 写回并等待完成
  Status FlushAll();
  Result<PageId> EvictOne(bool dirty_ok);
  BufferPoolStats Stats() const;
 private:
  struct Frame {
    Page page;
    PageId page_id;
    uint32_t pin_count;
    bool is_dirty;
    bool is_loading;
    bool ref_bit;                 // Clock
    std::shared_mutex latch;      // PageLatch
    std::condition_variable load_cv;
  };
  std::vector<Frame> frames_;
  std::unordered_map<PageId, FrameId> page_table_;
  std::list<FrameId> free_list_;
  std::mutex table_mutex_;        // 保护 page_table_, free_list_, frame 元数据状态（非页内容）
  ClockReplacer replacer_;
  DiskManager& disk_;
  WALManager& wal_;
};
```

`PageGuard`（RAII）：

```cpp
class PageGuard {
 public:
  PageGuard() = default;
  PageGuard(BufferPoolManager* bpm, FrameId frame, PageLatchMode mode);
  PageGuard(PageGuard&&) noexcept;
  PageGuard& operator=(PageGuard&&) noexcept;
  PageGuard(const PageGuard&) = delete;
  ~PageGuard();                 // 释放 latch -> unpin -> 若可淘汰交由 Clock
  Page* GetPage(); const Page* GetPage() const;
  void Drop();                  // 提前释放
 private:
  BufferPoolManager* bpm_ = nullptr;
  FrameId frame_ = kInvalidFrameId;
  PageLatchMode mode_ = PageLatchMode::None;
  bool held_ = false;
};
```

**生命周期规则**：构造顺序为“pin（在 table_mutex 下）→ 释放 table_mutex → 获取 PageLatch”；析构逆序“释放 PageLatch → table_mutex 下 unpin（count 减 1，如果为 0 则通知/加入可淘汰候选）”。禁止在持有 PageGuard 时把裸 `Page*` 传出其作用域。

### 4.2 Page 读流程与并发加载

```mermaid
sequenceDiagram
    participant T as Worker Thread
    participant BP as BufferPool
    participant PT as PageTable (mutex)
    participant F as Frame/PageLatch
    participant D as DiskManager
    T->>BP: FetchPage(id, mode)
    BP->>PT: lock; 查 page_id
    alt 命中且非 loading
        PT-->>BP: frame_id
        BP->>PT: pin_count++; unlock
        BP->>F: 获取 shared/exclusive latch (按 mode)
        BP-->>T: PageGuard
    else 未命中
        BP->>PT: lock; 选 free frame 或 Clock victim (pin==0)
        BP->>PT: 标记 frame.is_loading=true, page_id=id, pin=1; unlock
        alt victim dirty
            BP->>BP: 先确保 WAL flush 到 victim.page_lsn
            BP->>D: WritePage(victim) / 异步
        end
        BP->>D: ReadPage(id)
        D-->>BP: Page
        BP->>F: 安装页, page_lsn=页面自带, checksum 校验
        BP->>PT: lock; is_loading=false; 唤醒 load_cv; unlock
        BP->>F: 获取 latch
        BP-->>T: PageGuard
    else 命中但 loading
        PT-->>BP: frame_id (loading)
        BP->>BP: 在 load_cv 等待直到加载完成（不增加 pin 前不阻塞淘汰）
        BP->>BP: 重新检查/重试 FetchPage
    end
```

- **同一 Page 并发加载**：只有第一个线程将 `is_loading=true` 并执行磁盘读，其余线程等待 `load_cv` 后重试命中；避免重复 IO 和 page_table 覆盖。
- **Pin/淘汰竞争**：选 victim 时必须在 `table_mutex_` 下确认 `pin_count==0 && !is_loading`，并先将该 frame 标记为 `evicting/is_loading`、从 page_table 移除旧映射、锁住 frame latch（或标记不可用）后再释放全局锁做 IO；读取页失败时恢复状态。由于 pin 只在 `table_mutex_` 下增加，已选中淘汰的 frame 不可能被新的 FetchPage 命中。
- **Dirty Page 写回**：写回前必须 `wal_->FlushUpTo(frame.page.page_lsn)`（WAL-before-data）；调用方持有页 latch 或先拷贝页数据以避免边写边改。写回完成清 dirty（若期间又被修改，`dirty` 重新置位且 page_lsn 更新）。`FlushPage` 等待完成以保证 checkpoint/快照语义。
- **淘汰算法选型**：**默认 Clock**（每帧 `ref_bit`，访问置 1，扫描时若 0 且 pin==0 则淘汰，否则清 0 继续），O(1) 近似 LRU、实现简单、锁竞争低；提供 `LRUReplacer` 作为可选配置用于实验对比。选择理由见 ADR。

### 4.3 并发控制规则

- 全局 `table_mutex_` 只保护元数据（映射、pin、dirty/ref 状态），临界区短，不执行磁盘 IO。
- `Frame::latch` 保护页内容；使用 `std::shared_mutex`（读共享、写独占）。Page latch 必须先 pin 再获取，避免淘汰页时仍有线程等待其 latch。
- 锁顺序固定：`table_mutex_` → `frame.latch`（但不在持 table_mutex 时阻塞等待 frame latch，具体实现先 pin 后释放 table_mutex 再取 frame latch）；B+Tree 操作按树层顺序取多个页 latch（crabbing）。
- `is_dirty/ref_bit` 可由 `table_mutex_` 保护；页内容修改在 exclusive page latch 下完成。

### 4.4 异常与资源不足

- Buffer Pool 全满且所有帧 pinned/loading：`FetchPage` 等待（带超时）或返回 `BUFFER_POOL_EXHAUSTED`，避免无限阻塞；提供 metrics（pin 分布）。
- 页校验失败/IO 失败：frame 标记错误并从 page_table 移除，返回错误；上层停止使用该页。
- PageGuard 析构永不抛异常；unpin 后若 pin=0 加入 Clock 候选。

## 5. Record Manager / TableHeap

### 5.1 Tuple 与记录编码

- `Tuple` 为 schema-aware 值集合（`Value`/字节缓冲）+ 32 字节 `RecordHeader`：`begin_ts`、`end_ts`、`prev_version_rid`、`flags`（deleted 等）。见 15 文档。
- 行编码：null bitmap + 固定长度列 + 变长列 offset/长度 + 变长数据；解码按 `Schema`，支持数值小端编码、字符串长度前缀（4B）与最大记录长度限制（如 8 KiB 保证一页至少容纳多条）。
- **Phase 1 实现范围**：`Tuple` 持有 `RecordHeader` 与不透明行负载字节（payload），负责 32 B header 的小端编解码与完整记录（header + payload）序列化；schema-aware 行编解码随 Phase 2 Catalog/SQL 层引入。单条记录上限为 8192 B（含 header），超出返回 `kRecordTooLarge`。
- `RID{PageId, uint32 slot_id}`；TableHeap 数据页的 slot 0 保留为页链指针，用户记录的 RID 从 slot 1 开始。

### 5.2 操作流程

- **Insert**：向 TableHeap 的 tail page 尝试插入；满则按页链从头线性扫描已有页的 `SlottedPage` 空闲空间（可触发 compact）复用；仍无空间则分配新页并追加到链尾（第一版未使用 free-space map）。插入返回 RID。
- **Get**：FetchPage(shared) → 读 slot → 校验 `page_id/slot_id` 有效 → 拷贝记录到 `Tuple` → 返回（不持有 PageGuard）。
- **Delete**：FetchPage(exclusive) → 标记 slot 删除（或 MVCC 由上层创建 tombstone 版本并更新旧版本 end_ts；物理删除由 GC 完成）。
- **Update**：MVCC 层调用版本写入：同页空间足够可原地写新版本槽（旧版本保留），否则新页插入；保证旧版本 RID 在 GC 前有效。Phase 1 的 `UpdateTuple` 提供底层原地替换（用于非 MVCC 场景与页链修改），MVCC 更新必须插入新版本记录。
- **Scan**：TableHeap 维护页链，当前实现把 `next_page_id`（8 B 小端，0 表示链尾）存在每页的保留 slot 0 中（保持 Page/SlottedPage 持久化格式不变）；迭代器逐页读取 link、跳过 slot 0 与已删 slot，返回 `Tuple + RID`。空堆（first_page_id 无效）扫描直接结束；重开已有堆时首次写入会沿链解析 tail。

### 5.3 并发与异常

- 所有记录修改在 exclusive page latch 下；读取在 shared page latch 下拷贝。TableHeap 页链扩展需锁住 tail page 或 meta 页，避免并发分配重复页。
- **Phase 1 实现**：TableHeap 用内部 mutex 串行化插入/页链扩展与 tail 解析；迭代器读取当前页时持有 shared PageGuard，跨页前释放旧页 guard。`Get/Update/DeleteTuple` 仅依赖页 latch；slot 0 与无效 PageId 返回 `kInvalidArgument`。
- 插入无空间返回 `NO_SPACE`（上层应触发扩页/分裂索引）；记录超过页容量返回 `RECORD_TOO_LARGE`；页链断裂/链接 slot 损坏或成环返回 `kPageCorrupted`。

## 6. B+Tree Index

### 6.1 节点布局

- **叶子页**：`PageHeader` + `BTreePageHeader{is_leaf, key_count, level, next_leaf_page, prev_leaf_page, parent_hint}` + 有序条目数组，每条目 `{key_len(u16), key_bytes, RID}`（变长键，按字节字典序比较；键编码需保序或按 schema 比较器，第一版使用固定顺序编码字节键）。
- **内部页**：`BTreePageHeader` + 有序 `separator key / child PageId` 项；第一个 key 可为哨兵；节点扇出受页大小约束。
- 根页 PageId 持久化在 Catalog `IndexInfo.root_page_id`；所有节点为 PageType 专用页，可通过 BufferPool 访问。

### 6.2 操作算法

- **Search(key)**：从 root 下降，在内部页二分/线性查找 `key < upper_bound` 确定子页；到叶页定位相等/下界条目返回 RID。
- **Insert(key, RID)**：
  1. 乐观/悲观 crabbing 下降并记录路径（root → leaf）。
  2. 叶页在 exclusive latch 下有序插入；溢出则按有序键中点分裂为左右叶（约 50/50），分配新页，链接 `next_leaf/prev_leaf`，复制/提升 separator key 到父页。
  3. 父页溢出递归分裂；根分裂时创建新根并更新 Catalog root（通过 apply 日志/元数据记录）。
  4. 释放 latch 时按 crabbing 协议保证上层未持有被释放/复用页的引用。
- **Delete(key, RID)**：定位条目并删除；若叶/内部页 key 数低于阈值（如 25%）可向兄弟借键或合并；合并需要同时 latch 父与兄弟（按页 ID 顺序加锁避免死锁），第一版可先实现删除不合并（延迟合并/重建）以降低复杂度，但接口/测试保留合并逻辑。**设计决策**：Phase 1 实现分裂与删除，合并作为可选 vacuum 优化（文档明确标记），避免复杂并发缺陷；Delete 后空页回收由 GC/重建处理。
- **Range Scan**：`BeginScan(lower, upper)` 返回 `BTreeIterator`，下降找到第一个 ≥ lower 的叶子，随后沿 `next_leaf` 前进到 upper；迭代器逐条返回 `(key, RID)`。跨页时释放旧页 latch 再获取下一页 latch，保证不长时间持锁。
- **唯一性**：B+Tree 允许重复物理键（因为 MVCC 多版本条目 `(key, begin_ts, RID)`）；逻辑唯一约束由事务层在锁保护下检查当前可见版本 + workspace。

### 6.3 并发访问

- 采用 **Latch Crabbing（Pessimistic）** 第一版：搜索用 read latch 逐层下降，取得子页后释放父页；插入/删除用 write latch 并在可能分裂/合并时按“安全节点”提前释放祖先 latch。为避免死锁，多页（父/兄弟）按固定顺序（先父后子、按 PageId 升序取兄弟）加锁；页面 latch 获取顺序从根向下，不得反向。
- 并发读与结构修改：Crabbing 保证分裂期间读者不会看到半更新状态；写者持有叶/父 latch 时完成链接。后续可演进 Optimistic Latch Coupling（BLink）以提高读并发。
- 与 BufferPool 交互：B+Tree 获取子页 PageGuard 后才释放父页 guard，确保路径页不被淘汰；禁止同时持有超过路径深度+少量兄弟数量的 guard 导致 pin 泄漏。

## 7. WAL 与恢复

### 7.1 WAL 记录与 LSN

- `LSN` 为每 Shard WAL 全局单调 `uint64_t`；每条记录有 `record_lsn`、`type`、`raft_index`、`raft_term`、`page_id`、`offset`、`redo_data`、`crc32c`。支持的记录：
  - `PAGE_WRITE`：生理 redo（页内偏移 + 修改后字节序列），apply 时产生，带 `page_lsn` 目标。
  - `APPLY_COMMIT`：`raft_index/raft_term` 表示一个 Raft 命令的页修改全部写入 WAL；是恢复时 `applied_index` 的持久边界。
  - `CHECKPOINT_BEGIN/END`：记录 checkpoint 与截断位置。
  - `META_UPDATE`：checkpoint 信息/root page 等信息（可通过页记录承载）。
- Group Commit：`WALManager::Append` 将记录序列化至内存 buffer 并分配 LSN；`FlushUpTo(lsn)` 等待后台 writer 将包含该 LSN 的批次 `write + fdatasync` 完成。Writer 线程每次聚合最多 N 字节/等待队列中的全部记录，减少 fsync 次数；等待者通过条件变量按 LSN 唤醒。

### 7.2 写入流程

```mermaid
sequenceDiagram
    participant A as ApplyThread/PageWriter
    participant W as WALManager
    participant B as WAL Buffer
    participant WT as WAL Writer Thread
    participant F as WAL Files
    participant P as BufferPool/Page
    A->>W: Append(record) -> lsn
    W->>B: 复制记录 (under wal_mutex)
    A->>W: FlushUpTo(lsn)
    WT->>B: 取批次 (可能合并多个等待者)
    WT->>F: write(records) + fdatasync
    WT->>A: 唤醒所有 target_lsn <= flushed_lsn
    A->>P: 修改页 page_lsn = max(LSN); mark dirty
    A->>A: ApplyCommit 记录 fsync 后更新 applied_index
    Note over A,P: 页写回磁盘前必须 FlushUpTo(page_lsn) (WAL rule)
```

### 7.3 Redo-Only 与撤销策略

本系统事务写集在提交前不修改共享页，未提交事务不产生 WAL/页修改，因此本地 WAL 只需 **Redo**，不需要 Undo/回滚物理页。异常进程崩溃发生在 apply 中途时，恢复重做该 Raft index 对应的全部 `PAGE_WRITE` 并完成 `APPLY_COMMIT`，再由 Raft 继续后续 index。若单条 `PAGE_WRITE` 部分写入磁盘，CRC 失败则丢弃不完整尾记录（WAL 文件尾部是唯一允许截断的），页脏数据由 checkpoint 后重做保证。

### 7.4 Checkpoint 与恢复

- **Checkpoint 触发**：WAL 超过阈值、定时器、快照/日志截断前、关闭时。
- **流程**：
  1. 记录 `checkpoint_begin` 与当前 `applied_index`、当前 LSN。
  2. flush 所有脏页（按 WAL-before-data，必要时强制 FlushUpTo）。
  3. 写 `CHECKPOINT_END` 元数据（含 checkpoint LSN、applied_index、root pages/snapshot 关联信息），fsync meta。
  4. 截断/回收 checkpoint 之前的 WAL 段（保留当前活动段与必要的安全余量）。
- **启动恢复流程**：
  1. 读取 meta/checkpoint 记录的 `checkpoint_lsn`、`applied_index` 与数据文件校验。
  2. 从 `checkpoint_lsn` 后扫描 WAL 段，逐条校验 CRC；遇到不完整尾部记录停止并截断该段。
  3. Redo：对每条 `PAGE_WRITE`，若目标页 `page_lsn < record.lsn` 则通过 BufferPool 重新应用（幂等），更新 `page_lsn`；遇到 `APPLY_COMMIT` 推进恢复的 `applied_index`。
  4. 恢复完成后 flush 页或按正常策略运行；之后进入 Raft/StateMachine 协调阶段：从 Raft Log 获取 committed entries，apply 所有 `index > applied_index` 的已提交命令（见 06/09 文档）。
- **恢复与 Raft 关系**：本地 WAL 恢复的 `applied_index` 必须不大于 Raft `commit_index`；若大于（如恢复出的日志来自被覆盖的旧 leader 分支？——不会，因为 apply 只发生在 committed 条目，但可能本地 WAL 已持久化 apply 而新 Raft 视图尚未知 commit；恢复时以 Raft 日志为准核对，若本地 `applied_index` 超出新 Leader commit_index 则阻塞并报不一致，禁止继续服务）。

### 7.5 关键并发/异常

- WAL buffer 有上限，满时 Append 阻塞/背压；flush 失败将 WAL 置 `Failed` 状态，后续提交/apply 返回 IO 错误并停止服务。
- WAL 文件轮转（如 64 MiB 段）：旧段在 checkpoint 确认后可删除；段文件命名含序号与起始 LSN。
- 记录大小上限防止单条 WAL 超限：大事务命令在 Raft 命令层分片/限制（第一版限制单事务写集大小，超过返回 `TXN_TOO_LARGE`）。

## 8. 测试方案与难点

- **单元**：Page 编解码/校验、Slotted Page 随机插入删除压缩、Buffer Pool 并发 Fetch 同一页只读一次、Clock 淘汰顺序、PageGuard 移动/析构无泄漏、B+Tree 与 `std::map` 随机对比、WAL 记录编解码/CRC/截断恢复。
- **并发**：多线程随机读写 B+Tree（TSan）、Buffer Pool 高并发 fetch/evict/flush、PageGuard 异常路径、Latch crabbing 死锁检测（超时/断言）。
- **崩溃恢复**：故障注入点位于 WAL Append 前后、WAL Flush 前后、Page 修改后、Page 写盘前后、Checkpoint 各阶段；重启后对比内存模型结果。
- **难点**：Buffer Pool 单页并发加载与淘汰竞争、B+Tree 分裂/合并不丢条目、Page latch 与全局锁顺序、WAL 尾部损坏、checkpoint 与 Raft applied_index 对齐。
