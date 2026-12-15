# 事务系统与 MVCC 设计

## 1. 设计总览

第一版事务范围：**单分片事务 + 每分片独立 Raft Group**。事务由目标 Shard Leader 上的 `TransactionManager` 管理；未提交写只存在于 Leader 事务 workspace 中，不写入共享数据页；**提交时把整个写集封装为一条 Raft 日志命令**，Raft 提交并 apply 后状态才可见，`CommitTs = 该命令的 Raft log index`。因此：

- 未提交事务对所有其他事务不可见（包括其他副本）；
- 事务中止只需丢弃 workspace 与释放锁，不产生持久化副作用；
- 所有副本 apply 顺序一致，生成相同 MVCC 版本与相同 CommitTs，不依赖本地时钟；
- 单分片内 `CommitTs` 与 Raft 日志索引同域、严格递增且稳定（同 index 同 term 下内容相同）。

## 2. Transaction 生命周期

```mermaid
stateDiagram-v2
    [*] --> Active: Begin (Leader 分配 TxnId)
    Active --> Active: 语句执行 (ReadIndex 取 stmt read_ts, 加锁, StageWrite)
    Active --> Committing: Commit 收到, 冻结写集
    Committing --> Committed: Raft commit + 本地 applied_index >= index + 锁释放
    Active --> Aborting: Abort/超时/死锁 victim/Leader 变更
    Committing --> Aborting: Propose/apply 失败或失去领导权
    Aborting --> Aborted: 丢弃 workspace, 释放锁
    Committed --> [*]
    Aborted --> [*]
```

### 2.1 Transaction 结构

```cpp
enum class TxnState : uint8_t { Active, Committing, Committed, Aborting, Aborted };
enum class IsolationLevel : uint8_t { ReadCommitted, RepeatableRead, Serializable };

using TxnId = uint64_t; // 分片内: (term_low32 << 32) | per_term_seq

struct TxnWorkspace {
  // key -> 最新写操作（insert/update/delete），同时保存原值用于读己之写覆盖
  std::unordered_map<RowKey, WriteOp> writes;
};

struct Transaction {
  TxnId txn_id;
  ShardId shard_id;
  RaftTerm leader_term;
  IsolationLevel isolation = IsolationLevel::ReadCommitted;
  TxnState state = TxnState::Active;
  std::optional<CommitTs> fixed_snapshot; // RC 为空; RR/Serializable 首次读固定
  TxnWorkspace workspace;
  std::vector<LockHandle> locks;
  SteadyTime start_time;
  SteadyTime last_activity;
  std::atomic<bool> abort_requested{false};
  std::string abort_reason;
};
```

- **TxnId 分配**：Leader 在任期 term 内使用原子序号；`txn_id = (uint64_t(term & 0xFFFFFFFF) << 32) | seq`。Leader 切换后 term 增大，旧事务不会与新事务 ID 冲突；旧 Leader 未提交事务不会再提交。
- **写集大小限制**：第一版限制单事务写集序列化后大小（如 8 MiB）与行数（如 10000），超限返回 `TXN_TOO_LARGE`，避免单条 Raft 命令过大；后续可扩展大事务分片提交协议。

### 2.2 事务提交协议

```mermaid
sequenceDiagram
    participant TM as TransactionManager
    participant RM as RaftNode
    participant SM as DBStateMachine
    participant L as LockManager
    TM->>TM: Commit(txn): state=Committing; 读取并排序写集
    TM->>TM: 构造 Command{type=TxnCommit, txn_id, writes[]} (确定性顺序)
    TM->>RM: Propose(entry) -> 返回 future(entry_index, term)
    RM->>RM: Leader append + fsync; 多数派复制并提交
    alt 提交并成为 Leader 本地 commit
        RM->>SM: Apply(index, term, command)
        SM->>SM: 应用写集: 版本创建/索引更新 + 本地 WAL(APPLY_COMMIT) 持久化
        SM-->>RM: applied_index = index
        RM-->>TM: committed(index)
        TM->>L: 释放事务锁
        TM->>TM: state=Committed; 返回 CommitTs=index
    else 失去 Leader/超时/日志冲突
        RM-->>TM: NotLeader / 未知结果
        TM->>L: 释放锁; state=Aborted
        TM-->>Client: RETRYABLE_ERROR / NOT_LEADER
    end
```

**提交成功条件**：`entry.index <= commit_index`（多数派持久化）且 **本地 `applied_index >= entry.index`**（可通过 apply 完成通知/`WaitApplied`）。若只满足 Raft commit 但本地尚未 apply，返回成功会导致读不到自己的数据，因此必须等待 apply；Follower 可滞后 apply，由恢复/追上流程补齐。

**结果未知处理**：若 Leader 在等待 commit 时失去领导权/崩溃，客户端收到 `NOT_LEADER` 或连接失败。由于提交可能已在多数派上发生，客户端不得盲目重试同一逻辑事务（可能重复写）——协议上提交命令携带 `TxnId` 与 `CommandId`，若客户端需要确认结果，可向新 Leader 查询 `TxnStatus`（通过 Raft 日志按 map 查询？见下）：

- 第一版简化：写命令是确定性的“应用写集”命令，包含 `txn_id` 与唯一 `command_id`（由 Leader 在 Propose 前确定并返回/可由客户端请求幂等键派生）；`CommitTxn` RPC 带 `client_request_id`，Coordinator/Shard 在内存/幂等索引保留已提交 txn 状态（一定时间 TTL）。Leader 变更后未提交事务直接 Abort，新 Leader 不继承内存事务状态，因此“未知提交”更倾向于按幂等键查询或客户端重试整个事务（需业务幂等）。文档明确此语义：**第一版提供 at-most-once per TxnId apply 与结果未知可重试事务；不保证客户端无幂等键的自动重试**。

## 3. 锁管理

### 3.1 锁模式与锁对象

- 锁模式：`Shared(S)`、`Exclusive(X)`；第一版行级锁粒度：`(TableId, RowKey)`，其中 `RowKey` 为规范化主键编码；DDL 使用表级排他锁/协调器串行化。
- 兼容矩阵：S 与 S 兼容；S 与 X、X 与 X 冲突。
- 事务持有 X 锁直到 Commit/Abort；Read Committed 读不加锁，通过 MVCC 快照读。

### 3.2 LockManager 结构

```cpp
struct LockTag { TableId table_id; std::string encoded_key; /* 或表级 */ };
struct LockRequest { TxnId txn_id; LockMode mode; bool granted; std::condition_variable cv; };
class LockManager {
 public:
  Result<LockHandle> Lock(TxnId txn, const LockTag& tag, LockMode mode,
                          std::chrono::milliseconds timeout);
  void Unlock(const LockHandle& handle);
  void UnlockAll(TxnId txn);
  bool IsLocked(const LockTag& tag) const;
 private:
  struct LockBucket {
    std::mutex mu;
    std::list<std::shared_ptr<LockRequest>> waiters; // 或 granted owner 列表
    std::unordered_map<TxnId, LockMode> granted;
  };
  std::vector<LockBucket> buckets_; // 按 hash(tag) 分桶，降低竞争
};
```

- **等待实现**：等待在锁桶内注册 waiter（不无限忙等），使用 condition_variable + 超时；避免阻塞网络 IO 线程——执行写语句在 Worker 线程中等待或使用异步回调/Future；超时返回 `LOCK_TIMEOUT`。
- **升级/重入**：同事务重复获取相同/更低模式锁可直接成功；升级 S→X 若存在其他持锁者需等待并避免自死锁。
- **锁持有与 workspace**：写操作先在 workspace 暂存，锁在所有写操作开始前/写行时获取；Commit 时冻结写集，apply 完成后释放。Abort/超时/Leader 降级立即释放本事务所有锁并唤醒等待者。

### 3.3 死锁检测

- **方法**：维护 waits-for graph：节点为 TxnId，边 `T -> U` 表示 T 等待 U 持有的锁。检测可在每次阻塞入队时做增量 DFS（等待图较小）或后台周期（如 50ms）全图环检测。
- **Victim 选择**：选择环中“年轻”或回滚代价小（写集小、开始时间晚）的事务；将其标记 `Abort`，唤醒等待者并返回该事务 `DEADLOCK` 错误。
- **并发**：wait-for 边在锁桶加锁时维护；为避免跨桶锁死，采用统一全局 `wait_graph_mutex_` 或固定桶顺序；第一版允许全局图锁（锁等待频率低，先保正确），性能优化阶段再分片。
- **超时兜底**：即使检测有遗漏，`lock_timeout`（默认 5s 可配置）保证事务不会永久挂起。

### 3.4 隔离级别规则

| 级别 | 快照获取 | 写冲突 | 读行为 | 第一版支持 |
|---|---|---|---|---|
| Read Committed（默认） | 每条语句开始通过 ReadIndex 取新 `read_ts`；事务内写锁持有到结束 | 行级 X 锁串行化同一行写；基于语句快照检查/覆盖 | 只读已提交版本 + workspace；不可重复读可能发生 | 实现并验证 |
| Repeatable Read | 事务首次读/写时固定 `fixed_snapshot`，后续语句复用；需延长旧版本生命周期（GC 低水位） | 同 RC 行锁；更新时若基于旧快照发现行已被更新，可返回串行化冲突（乐观校验/首写者胜） | 同一事务看到同一快照（除自己写） | 设计预留，不默认启用 |
| Serializable | 在 RR 基础上引入 SSI（读写依赖检测）或严格 2PL；或对单分片事务使用可串行化快照隔离 | 冲突检测/中止 | 可串行化历史 | 研究/扩展，不作为第一版验收 |

隔离语义说明：RC 允许不可重复读与幻读（新提交行可被后续语句看到，扫描基于新语句快照）；RR 防不可重复读但不自动防幻读，除非后续实现 predicate/range 锁或 SSI。文档明确此边界，不宣称未实现能力。

## 4. MVCC 版本设计

### 4.1 版本存储与链

- 每个逻辑行版本是一个物理记录 `TupleVersion`，格式为 32B `RecordHeader` + 行数据：

```
RecordHeader (32 B, packed little-endian):
  uint64 begin_ts;          // 创建该版本的 CommitTs
  uint64 end_ts;            // 被更新/删除覆盖的 CommitTs; 0 = 当前版本
  RID    prev_version_rid;  // 指向同逻辑行更旧的版本 (page_id u64 + slot u32)
  uint32 flags;             // bit0 deleted/tombstone, 其他保留
```

- **版本链方向**：同一逻辑行（由主键/行标识确定）的新版本通过 `prev_version_rid` 指向旧版本（新→旧）；头版本通常是索引/版本目录中的最新版本，旧版本通过链或索引历史条目访问。
- **索引条目**：每个版本有索引条目 `(encoded_key, begin_ts, RID)`（主键/二级索引均如此），同一 key 允许多个版本条目；B+Tree 比较顺序为 key 字节序 + begin_ts 倒序/升序确定性规则。这样二级索引键变更时旧版本条目保留（其可见性由 tuple 的 end_ts 控制），GC 再清除；点查/范围扫描可取得候选 RID 后检查可见性。
- **更新/删除流程（apply 时）**：
  1. 用新版本 `commit_ts` 关闭当前头版本：`old.end_ts = commit_ts`（在旧版本页上更新 header，写 WAL）。
  2. 插入新版本（更新为带新行数据，删除为 `deleted` tombstone 或直接关闭旧版本不建可见版本；为恢复与链一致性，删除建立 `deleted` 版本 `begin_ts=commit_ts,end_ts=0`，查询判断为不存在）。
  3. 新版本 `prev_version_rid = old.rid`；写入索引条目 `(key, commit_ts, new_rid)`（若主键变更，旧键旧版本关闭 + 新键新版本插入，索引条目分别处理）。
  4. 同一 apply 中所有页修改生成 WAL `PAGE_WRITE` 记录，最后 `APPLY_COMMIT{raft_index,raft_term}` 持久化。
- **读己之写**：事务 workspace 中的未提交写优先于快照结果；对主键/条件定位时合并检查 workspace 的插入/删除/更新。
- **写写冲突**：Leader 行级 X 锁保证同一行写串行；在持有锁后基于当前最新提交状态/语句快照检查条件与唯一约束；失败则 abort/返回冲突。因为未提交写不进共享页，两个并发事务不可能同时创建同一提交版本。

### 4.2 可见性检查

```cpp
bool IsTupleVisible(const RecordHeader& h, CommitTs read_ts) {
  if (h.begin_ts > read_ts) return false;              // 快照后提交
  if (h.end_ts != 0 && h.end_ts <= read_ts) return false; // 已被该快照可见的后续版本覆盖
  return (h.flags & kDeletedFlag) == 0;
}
```

- 读流程（按 key）：在版本链/索引候选中寻找满足 `IsTupleVisible(h, read_ts)` 的最新版本；若找到 tombstone 或到链尾则不存在。
- 扫描流程：索引/表扫描返回所有候选版本，过滤可见性并按行标识去重（同一逻辑行只返回一个可见版本）。快照隔离正确性来自 `read_ts` 单调与 commit_ts 全序。
- **Snapshot 获取**：
  - Read Committed 语句快照：Leader 执行 `ReadIndex`：记录当前 `commit_index` 为 `read_index`，向多数派确认领导权（心跳/Quorum），等待 `applied_index >= read_index`，返回 `read_index` 作为 `read_ts`。读取使用 `read_ts` 的 MVCC 快照，保证线性一致读。
  - 事务工作区读：`read_ts` 由语句快照决定；写操作需要最新已提交状态时也受锁保护。
- **未提交不可见**：共享页只包含已提交 apply 的版本；workspace 仅所属事务可见，其他事务不可见。

### 4.3 版本垃圾回收（GC）

- **水位线**：`oldest_active_read_ts = min(active txns' fixed_snapshot / last read_ts, current ReadIndex 读快照)`；没有活跃事务时取当前 `commit_index`（保守可再减安全余量）。还受未完成查询/快照读者（包括 `WaitApplied`/DDL）注册的 pin 时间戳约束。
- **回收条件**：版本 `end_ts != 0 && end_ts <= oldest_active_read_ts` 且不再是链头；tombstone 版本在无更旧可见版本需要保留时可一并回收；回收需同时删除索引条目（在同一次 apply/GC 操作中生成 WAL 记录）并释放记录空间（更新 Slotted Page/空闲空间，页空后可复用）。
- **执行方式**：后台 GC 任务在 Shard Leader 执行；GC 本身是状态机操作（改变页内容），**必须通过 Raft 复制为 `GcCommand` 或作为确定性 apply 的一部分**，保证所有副本页状态一致。第一版让 Leader 在低峰或 checkpoint 前提交 `GcCommand`（包含待回收 RID 列表，由先前只读扫描计算）；Follower 确定性执行。GC 不改变可见数据，可幂等。
- **长事务影响**：活跃事务注册其 `read_ts` 到 `ActiveSnapshotRegistry`（Leader 内存，apply/GC 可读）；长事务阻止 GC 推进，监控 `oldest_active_age`，超过配置阈值记录告警；事务超时/强制中止后水位推进。Follower 同步应用到 `GcCommand` 时不依赖 Leader 内存水位（命令携带确定水位/待删集合）。
- **防止误删**：GC 前检查页记录版本 header 的 `end_ts` / `prev_version_rid` 仍匹配命令中的预期版本；不匹配则跳过（幂等保护）。

### 4.4 崩溃恢复与版本状态

- 本地 WAL 重做恢复所有已持久化的 `PAGE_WRITE`（包括旧版本 end_ts 更新、新版本插入、索引条目）到 `applied_index`；未完成的 apply 命令通过 Raft Log 重放（幂等）完成。
- 版本时间戳来自 Raft 日志索引，恢复后无需重新分配；`CommitTs` 与 `applied_index` 对齐验证：页面/checkpoint 记录的最大版本 begin_ts 不应超过恢复的 applied_index；若本地持久化状态超前 Raft commit_index，拒绝服务并告警（见恢复文档）。
- 事务表/锁不持久化，重启或 Leader 切换后所有未提交事务不存在，客户端收到失败并重试。

## 5. MVCC 与 Raft 协同要点

| 问题 | 决策 |
|---|---|
| CommitTs 谁产生 | 由 Raft 日志索引决定：`TxnCommit` 命令所在 log index 即 commit_ts；不依赖本地时钟，所有副本一致 |
| 多副本如何获得相同时间戳 | 命令携带 txn_id/write_set，apply 时所有副本以同一 `entry.index` 设置 begin_ts/end_ts；Raft 日志顺序即提交全序 |
| 未提交是否可见 | 否；未提交只存在 Leader workspace，不进入 Raft Log/共享页 |
| Apply 与版本创建关系 | apply 严格按 log index 顺序执行；每个 `TxnCommit` 一次原子 apply（页修改+WAL+APPLY_COMMIT）；日志中无部分版本 |
| Leader Failover 影响 | 已提交日志由新 Leader 继续 apply；未提交事务在旧 Leader 内存中丢失并 abort；新 Leader term 产生新 TxnId 命名空间；客户端未知结果通过幂等键/重试语义处理 |
| 快照与水位 | Raft Snapshot 包含 `SnapshotIndex/term` 与本地 checkpoint 的 `applied_index`；快照后 `applied_index == SnapshotIndex`，版本状态完整 |
| ReadTs 来源 | Leader ReadIndex 确认后取 `read_index`；Follower 若提供读需转发/ReadIndex，默认不启用 |

## 6. Read Committed 下并发场景说明

1. **T1 更新行 A 未提交，T2 读 A**：T2 看到旧已提交版本（T1 写未 apply）；T2 不阻塞。
2. **T1 更新 A 未提交，T2 更新 A**：T2 获取 X 锁阻塞/超时；T1 提交后 T2 继续，基于新语句快照/当前版本判断，更新成功；若 T1 abort 则 T2 获取锁基于原版本执行。
3. **T1 插入新行未提交，T2 扫描**：T2 不看到新行；T1 提交后，T2 后续语句（新 read_ts）可看到。
4. **T1 删除 A 提交，T2 旧语句快照未结束**：T2 使用旧 read_ts 仍按快照可见性看到 A（语句级快照在语句执行期间保持一致），取决于语句是否已取得 read_ts；语句完成后下一语句用新快照不再看到。
5. **死锁**：T1 锁 A 等 B，T2 锁 B 等 A → 检测选 victim abort，另一个继续。

## 7. 跨分片 2PC 扩展接口（第一版不实现）

预留以下抽象，保证未来扩展不破坏单分片路径：

- `ITransactionCoordinator`：管理全局 TxnId、参与者列表、事务状态持久化（2PC 状态表通过 Meta/全局协调者 Raft 复制）。
- 参与者协议：`Prepare(txn_id, shard_id, write_set) -> Prepared/Abort`：Shard Leader 将写集写入 **Prepared 日志**（Raft 提交 `PrepareTxn`，持久化锁与写集，可保证崩溃后恢复）；`Commit(txn_id, commit_ts/global_ts)`：提交 `CommitPrepared` Raft 命令；`Abort`：`AbortPrepared` 释放。
- 协调者故障恢复：2PC 状态（Init/Preparing/Prepared/Committing/Committed/Aborting/Aborted）持久化；新协调者读取状态继续驱动 commit/abort；超时向参与者查询/终止；参与者 Prepared 后需支持 `QueryStatus`。
- 全局时间戳：需要 TSO/HLC/混合逻辑时钟服务或 Raft 全局序列，用于跨分片一致的快照与 MVCC 排序；第一版单分片 CommitTs 仅 per-shard，不承诺跨分片全局快照。
- 接口预留但不启用；`TxnManager::Commit` 当前调用单分片提交器 `SingleShardCommitter`，未来由 `TxnCoordinator` 替换/包装。

## 8. 测试方案与难点

- **单元**：Txn 状态机转换；锁兼容/等待/超时/释放；wait-for graph 环检测与 victim；TxnId 唯一性（term 切换）；CommitTs = index 断言；可见性公式穷举矩阵（begin/end/read_ts/deleted）；GC 水位与长事务。
- **并发**：TSan 下多线程事务提交/读取；热点行锁竞争；死锁重复；并行提交同 Raft 组（日志顺序验证）；Lead failover 期间事务结果语义。
- **恢复**：apply 各阶段崩溃（WAL 写入前/后、页修改后、APPLY_COMMIT 前/后）、重启后版本链/可见性一致；快照恢复后 GC 与版本访问。
- **难点**：提交结果未知语义与幂等；apply 与本地 WAL 原子边界；GC 复制与长事务水位；版本链/索引条目一致性与空间回收；后续跨分片时间戳与 2PC 恢复。
