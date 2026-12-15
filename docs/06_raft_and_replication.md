# Raft 共识与复制状态机设计

## 1. Raft 架构

每个数据 Shard（ShardId ≥ 1）对应一个独立 Raft Group，副本数默认 3（可配 1 用于单机测试）；Meta 元数据也由一个 Raft Group（Shard 0）承载。每个节点可同时运行多个 `RaftNode`，共享网络传输与线程池，但日志、状态机、定时器与选票完全独立。

```mermaid
flowchart TB
    subgraph Node[Storage Node]
        R1[RaftNode Shard 1]
        R2[RaftNode Shard 2]
        R3[RaftNode Meta Shard 0]
        RT[RaftTransport<br/>RPC client/server]
        EV[Per-node / per-group Event Queue]
        LS[RaftLogStore]
        SS[RaftStableStore]
        SM[StateMachine Adapter]
        R1 --> LS
        R2 --> LS
        R3 --> LS
        R1 --> SS
        RT <--> EV --> R1 & R2 & R3
        R1 --> SM
    end
    Peers[Peer Storage Nodes] <-->|RequestVote/AppendEntries/InstallSnapshot| RT
```

职责边界：`RaftNode` 只负责选举、日志复制、提交索引、快照与持久化元数据；不解析业务命令，不访问数据库页。业务状态机通过 `IStateMachine` 接口（`Apply/ TakeSnapshot/ RestoreSnapshot/ AppliedIndex`）接入。

## 2. 状态与持久化

### 2.1 持久化状态（每个 RaftNode 独立）

| 状态 | 说明 | 持久化位置 |
|---|---|---|
| `current_term` | 当前任期，单调递增 | `raft_meta`（stable file） |
| `voted_for` | 本任期投票给哪个 NodeId（空/自身/其他） | `raft_meta` |
| `log[]` | 日志条目（index 从 1 递增；快照后前缀可截断） | `raft/shard_<id>/log_<seq>.seg` |
| Snapshot 元数据 | `last_included_index`、`last_included_term`、checksum | `snapshot_<index>/meta` + `CURRENT` 指针 |

`raft_meta` 格式（固定小端、带 CRC32C）：

```
magic "MDRM" (4) | version u16 | reserved u16 | current_term u64 |
voted_for u32 | snapshot_index u64 | snapshot_term u64 | crc32c u32
```

写入采用 **临时文件 + write + fsync + rename + fsync(dir)**（或双槽备份页轮换）保证原子性；`current_term/voted_for` 变更必须在向外部发送任何依赖新任期的 RPC（投票响应/请求）之前持久化并 fsync。

### 2.2 易失状态

- `role`：Follower / Candidate / Leader；
- `leader_id`；
- `commit_index`（初值恢复为快照索引或 0，由 Leader 后续告知/推进）；
- `last_applied`（状态机已应用索引，实际持久化在 StateMachine/本地 WAL；内存缓存用于调度）；
- Leader 维护 `next_index[peer]`、`match_index[peer]`（初值 `last_log_index+1` / 0）。

### 2.3 Raft 日志段格式

- 段文件 `log_<first_index>.seg`，每段最大 64 MiB；顺序追加写；
- 每条记录：`magic(4) | version(1) | type(1) | flags(2) | payload_len(4) | index(8) | term(8) | command_id(8) | crc32c(4) | payload(payload_len)`；
- 记录类型：`NORMAL`、`NOOP`、`CONFIG`（预留）、`SNAPSHOT_POINTER`（预留）；
- 读取时逐条校验 CRC 与 index 连续性；
- 尾部不完整/CRC 错误记录在启动时截断到最后有效记录（与 Raft 日志追加特性一致）；若中间记录损坏则拒绝启动（防止静默丢已提交日志）；
- 写入路径：追加到内存/OS buffer → 按 batch 执行 `fdatasync`；在以下时刻必须确保日志持久化：Leader 回复 `Propose` 前（需多数派持久化才提交，本地自身日志需 fsync 后才计入 ack）、Follower 回复 AppendEntries 成功前、Candidate 投票前（投票前只需持久化 term/vote，不要求自身日志 fsync，但推荐持久化）。

## 3. Leader 选举

```mermaid
sequenceDiagram
    participant F1 as Follower A
    participant F2 as Follower B
    participant F3 as Follower C
    Note over F1: 选举超时随机 300-600ms (未收到心跳)
    F1->>F1: PreVote(可选): 询问是否有资格 (term=cur+1, 不持久化)
    F1->>F1: term++, role=Candidate, voted_for=self; persist raft_meta + fsync
    F1->>F2: RequestVote(term, candidate_id, last_log_index, last_log_term)
    F1->>F3: RequestVote(...)
    F2-->>F1: VoteGranted=true/false (term, ...)
    F3-->>F1: VoteGranted=true/false
    F1->>F1: 获得多数票 (含自己) -> Leader
    F1->>F1: 初始化 next_index=last_log_index+1, match_index=0
    F1->>F1: 追加当前 term 的 NOOP 条目并复制
    F1->>F2: AppendEntries(heartbeat/AE, term, prev_idx/term, entries, leader_commit)
    F1->>F3: AppendEntries(...)
```

### 3.1 投票规则（严格）

Follower 收到 `RequestVote(term, candidate_id, last_log_index, last_log_term)`：

1. 若 `term < current_term`：拒绝，返回自己 term。
2. 若 `term > current_term`：转 Follower，更新 `current_term`、清空 `voted_for`（并持久化 fsync）。
3. 若 `voted_for` 非空且不等于 `candidate_id`：拒绝。
4. 若 `voted_for` 为空/自身且 candidate 日志至少一样新：
   - `last_log_term > my_last_log_term`，或
   - 相等且 `last_log_index >= my_last_log_index`；
   则持久化 `voted_for=candidate_id`（fsync）后授予投票。
5. 收到更高 term 的 AppendEntries/InstallSnapshot 时同样更新 term 并转为 Follower。

**PreVote（可配置默认开启）**：Candidate 先以 `term+1` 发起 PreVote，不修改持久化 term/vote，只有多数派表示“若你发起正式选举我会投票”才真正递增 term，避免网络分区节点不断抬高 term 干扰集群。PreVote 不改变上述正式投票安全性。

### 3.2 选举定时器

- 心跳间隔 `heartbeat_interval = 100ms`；选举超时随机范围 `[election_timeout_min=300ms, election_timeout_max=600ms]`，每次重置使用随机数（可播种便于测试）。
- Leader 定期检查 quorum（CheckQuorum 可选）：若长时间未收到多数派响应，主动退位为 Follower，避免孤立 Leader 服务过期读/写；即使不启用 CheckQuorum，ReadIndex 的多数派确认也能保证读安全。
- Leader 收到更高 term RPC 立即降级并清理 Leader 状态（不删除已持久化日志）。

## 4. 日志复制

### 4.1 AppendEntries 协议

```
AppendEntriesRequest {
  term, leader_id, prev_log_index, prev_log_term,
  entries[], leader_commit
}
AppendEntriesResponse {
  term, success, match_index, conflict_index, conflict_term
}
```

Follower 处理：

1. `term < current_term`：返回失败及自己 term。
2. `term >= current_term`：更新 term（若更大则清 voted_for 并持久化），重置选举超时，记录 `leader_id`，转 Follower。
3. 检查 `prev_log_index` 位置：若本地日志没有该 index 或该 index 的 term ≠ `prev_log_term`：
   - 返回失败，`conflict_index = min(prev_log_index, my_last_log_index+1)`、`conflict_term` 用于快速回退（可选优化）；
4. 若通过一致性检查：删除与 entries 冲突的本地未提交后缀（从第一个冲突 index 起），追加新 entries；
5. **先持久化日志（append + fsync）再返回 success**（至少确保 entries 已 fsync；若 entries 为空心跳无需 fsync）；
6. 更新 `commit_index = min(leader_commit, last_log_index)` 并通知 apply loop。

### 4.2 Leader 复制循环

- 每个 peer 一个复制状态/协程或事件驱动发送：发送从 `next_index[peer]` 开始的 entries（限制单批大小/字节，如最多 128 条或 1 MiB），携带 `prev_log_index/term` 与 `leader_commit`。
- 收到成功响应：`match_index[peer] = match_index`、`next_index[peer] = match_index+1`；推进 commit_index（见下）。
- 收到失败响应：根据 `conflict_index/conflict_term` 回退 `next_index`（至少减 1，不无限重试原位）；网络错误使用退避重试，不降低 term。
- **批量与流水线**：允许在未收到上一批响应时继续发送下一批（pipeline 窗口受上限约束），通过 `next_index` 与响应 index 管理；简化第一版可单在途批次 per peer，但接口预留批量。
- Leader 选举成功后有 `NOOP` 条目：用于提交当前 term 之前遗留的旧 term 已复制条目，并作为 ReadIndex 的基准；只有当前 term 的条目通过多数派复制后才可推进 `commit_index`。

### 4.3 提交规则（多数派与安全性）

- 对每个 N > commit_index，若存在多数派使得 `match_index[peer] >= N`，且 `log[N].term == current_term`，则令 `commit_index = N`。**必须检查 term == current_term**（Raft 论文图 8：不能仅凭旧 term 条目在多数派上就提交）。
- 当前 term 的 NOOP 被提交后，之前的旧 term 条目随之间接提交（日志前缀顺序一致）。
- `leader_commit` 只通过 AppendEntries 传播给 Follower；Follower 只能 `commit_index = min(leader_commit, last_log_index)`，不得自行提交。
- 已提交日志不可被覆盖：Raft 安全性由领导者完整性（Leader Completeness）+ 日志匹配保证；任何新 Leader 一定包含所有已提交条目。实现中禁止对 `commit_index` 以内的日志进行截断/覆盖（follower 冲突截断只允许 `> commit_index`；若发现冲突位于已提交范围视为致命错误）。

## 5. 复制状态机与应用的接入

### 5.1 命令与确定性

- `RaftNode` 把已提交日志交给 `StateMachine::Apply(index, term, command)`，必须**严格按 index 递增顺序**（`index == last_applied+1`），单线程顺序执行；重复/旧索引条目幂等跳过。
- 支持命令类型：
  - `TxnCommit`：包含 `txn_id`、按规范化顺序排列的写集（insert/update/delete 的 TableId/RID或key/Tuple/预期版本信息）；apply 时创建 MVCC 版本、更新索引/表页并写本地 WAL。
  - `DdlApply`：Catalog 变更、创建/删除表/索引结构（含 `DdlOperationId` 幂等键）。
  - `GcCommand`：版本垃圾回收的确定性删除集合。
  - `NoOp`：无状态变更，仅用于提交推进/基准。
  - 未来 `Prepare/CommitPrepared`（2PC 预留）。
- **确定性要求**：命令内包含全部输入（类型、值、ID、配置版本）；状态机禁止读取系统时间、随机数、非确定性哈希遍历顺序（写集/GC 列表排序后处理）、本地不参与复制的配置分叉；错误分类需一致（例如数据约束冲突应在 Leader 提议前检查，apply 不应出现因副本环境差异导致的失败）。

### 5.2 Apply 并发与持久化顺序

- 每 Shard 一个 `ApplyLoop`（Raft 内部线程/事件驱动），从 `commit_index` 取下一 index；调用 `DBStateMachine::Apply`。
- **Apply 与本地 WAL 协同**：
  1. `DBStateMachine` 开始应用命令：通过 BufferPool 修改页（每次页修改生成 WAL `PAGE_WRITE`，记录 `raft_index/raft_term`）。
  2. 所有页修改写入 WAL buffer 后追加 `APPLY_COMMIT{raft_index, raft_term}` 记录，并 `FlushUpTo` 使该记录 fsync。
  3. 持久化 `applied_index = raft_index`（内存原子 + checkpoint/WAL 记录已覆盖）。
  4. 更新 `last_applied` 并通知 `WaitApplied` 等待者/Leader 提交回调。
- 如果 apply 过程崩溃：重启后本地 WAL Redo 恢复页到已 fsync 的 APPLY_COMMIT 状态；`applied_index` 恢复到最后完整 APPLY_COMMIT；Raft 侧从 Raft Log 重新 apply `index > applied_index` 的已提交日志。
- **幂等性与恢复规则**：每个 Raft index 的 `PAGE_WRITE... + APPLY_COMMIT` 构成持久化原子批次，批次 fsync 完成并持久化 `applied_index` 前，该 index 的脏页不允许刷盘。崩溃恢复时只重做到最后一个完整 `APPLY_COMMIT`，尾部无 `APPLY_COMMIT` 的记录组丢弃，随后从 Raft Log 重新逻辑 apply `index > applied_index` 的已提交命令；`index <= applied_index` 的命令直接跳过。详见 09 文档。

### 5.3 Raft Log 与数据库 WAL 的职责区别（核心）

| 维度 | Raft Log（每 Shard） | 本地数据库 WAL（每 Shard 副本） |
|---|---|---|
| 权威性 | **复制与提交的权威日志**；决定哪些命令提交、提交顺序、CommitTs | 本地页崩溃恢复的物理 redo 日志；不决定提交 |
| 内容 | 逻辑/半逻辑命令（TxnCommit 写集、DDL、GC） | 生理 redo（page_id/offset/bytes）与 APPLY_COMMIT |
| 副本一致性 | 所有副本日志经复制达成一致；Leader 多数派提交 | 各副本独立生成，内容应最终等价，仅需本地恢复 |
| 提交点 | `commit_index` 由 Raft 多数派决定；客户端提交成功条件之一 | 仅表示本地页修改可恢复；不表示事务提交 |
| 持久化时序 | 选举前 term/vote fsync；响应投票/复制确认前日志 fsync | 页刷盘前必须 WAL fsync 到 page_lsn；APPLY_COMMIT fsync 后 applied_index 持久 |
| 截断/压缩 | 按 Snapshot 截断前缀（last_included_index 之前） | 按 Checkpoint 截断（checkpoint LSN 之前） |
| 恢复角色 | 重启后从 Leader 同步/重放已提交命令 | 启动先重做本地页到 applied_index，再与 Raft 对齐 |

### 5.4 完整写入/提交/刷盘/恢复时序

```mermaid
sequenceDiagram
    participant C as Client/Coordinator
    participant L as Leader (Shard)
    participant RL as Leader Raft Log
    participant F as Follower Raft Log
    participant SM as StateMachine/Apply
    participant W as Local WAL/Pages

    C->>L: COMMIT txn
    L->>L: 冻结写集, 构造 TxnCommit command
    L->>RL: append entry(index=i, term=t) + fsync
    L->>F: AppendEntries(i, term, prev)
    F->>F: consistency check; append + fsync
    F-->>L: success(match=i)
    L->>L: 多数派 match>=i 且 term==current -> commit_index=i
    L->>SM: Apply(i, term, TxnCommit)
    SM->>W: page modifications -> WAL PAGE_WRITE; append APPLY_COMMIT(i,t)
    W->>W: write + fdatasync (group commit)
    SM->>SM: applied_index=i
    SM-->>L: apply done
    L->>L: 释放事务锁, 通知 CommitResult(commit_ts=i)
    L-->>C: COMMIT OK
    F->>F: leader_commit 推进后 Apply(i) 同样写本地 WAL
    Note over W: 页写回前必须 FlushUpTo(page_lsn); checkpoint/snapshot 前 FlushAll
```

### 5.5 完整恢复时序

```mermaid
sequenceDiagram
    participant N as Restarting Node
    participant M as Local Meta/Checkpoint
    participant W as Local WAL
    participant P as Data Pages
    participant R as RaftLogStore
    participant L as Cluster Leader/Peers
    participant SM as StateMachine

    N->>M: 读取 checkpoint(applied_index, checkpoint_lsn)
    N->>W: 扫描 checkpoint_lsn 之后 WAL 记录, 校验 CRC, 截断不完整尾部
    N->>P: Redo PAGE_WRITE (page_lsn < lsn), 重建 applied_index
    N->>R: 加载 raft_meta(term,vote,snapshot meta) + 校验日志段尾部
    N->>N: role=Follower, commit_index=snapshot_index
    N->>L: 连接集群/接收 AppendEntries
    L-->>N: 推进 commit_index / 必要时 InstallSnapshot
    N->>SM: Apply(index > applied_index) 已提交日志
    SM->>W: 写 PAGE_WRITE + APPLY_COMMIT + 持久化 applied_index
    N->>N: 可正常服务（若成为 Leader 则先 NOOP 提交与 ReadIndex）
```

## 6. Snapshot 与安装

### 6.1 创建 Snapshot

- 触发：日志量超阈值（如 10000 条或 64 MiB）或定时；由 Raft 层在安全点（`applied_index` 达到目标、apply 暂停）请求 `StateMachine::TakeSnapshot()`。
- 流程：
  1. 暂停/屏障 apply（或使用一致性快照机制），记录 `snapshot_index = last_applied`、`snapshot_term = log[snapshot_index].term`。
  2. 触发本地 StorageEngine Checkpoint（flush 页/写 meta），生成一致的数据库状态快照（可用硬链接/拷贝数据页 + WAL/checkpoint 元数据，或逻辑导出；第一版采用 checkpoint + 复制/冻结数据目录文件或压缩页镜像）。
  3. 写入 `snapshot_<index>/meta`（含 snapshot index/term、applied_index、checkpoint_lsn、checksum、文件清单），fsync 文件与目录，更新 `CURRENT` 指针原子切换。
  4. 更新 Raft stable snapshot 元数据；截断 `last_included_index` 之前的 Raft 日志（保留从 `snapshot_index+1` 开始日志；若保留少量前缀便于调试需在恢复时忽略）。
- **一致性**：Snapshot 包含的状态必须精确等于 `applied_index == snapshot_index` 时的状态；本地 WAL 与快照的 checkpoint_lsn 关联记录，恢复时从该点继续。

### 6.2 InstallSnapshot

- 当 Leader 发现 Follower 需要 `next_index <= snapshot_index`（日志已被截断）时，发送 `InstallSnapshot` RPC：包含 `term, leader_id, last_included_index, last_included_term, offset, data[], done`，分块大小如 64 KiB–1 MiB，按 offset 顺序发送，附带整体 checksum。
- Follower：
  1. 校验 term/leader；若 `last_included_index <= commit_index/applied_index` 则忽略（已拥有该状态）。
  2. 接收分块写入临时目录/文件，做 offset 连续性/大小/CRC 校验；完成后 fsync。
  3. 原子安装：清空/替换本地数据与 Raft 日志为快照状态，更新 `raft_meta`（current_term 保持不变、snapshot_index/term 更新）、`commit_index = last_included_index`、`last_applied = last_included_index`（状态机已恢复），截断/重建日志从 snapshot_index+1 开始。
  4. 返回成功；旧日志清理。
- 安装失败/中途崩溃：保留旧快照与旧数据，删除临时目录；下次重试从 0 offset 重新安装（可加断点续传但第一版简化重传）。安装后若需恢复本地 WAL，则快照包含的 checkpoint 已是一致状态，无需重放旧 WAL。

## 7. 节点重启、故障与网络分区

### 7.1 节点重启流程

1. 读取 `raft_meta` 得到 `current_term/voted_for/snapshot_index/term`，反序列化并校验。
2. 校验快照目录（若存在）与数据/checkpoint；若损坏尝试上一快照或报错。
3. 加载日志段并修复尾部（截断损坏/不完整尾记录）；若发现已提交范围损坏记为致命错误并停止服务。
4. 执行本地 Storage WAL 恢复（见 03/09 文档），得到 `applied_index`；校验 `applied_index >= snapshot_index` 且不超过日志可见范围（否则从快照/日志修复）。
5. 初始角色 Follower，`commit_index = snapshot_index`，选举定时器启动；收到 Leader 的 AppendEntries 后更新 commit/apply 追平。
6. 若重启后成为 Leader：初始化 `next_index` 为 `last_log_index+1`，追加 NoOp，提交后服务写/读（ReadIndex）。

### 7.2 故障场景预期行为

| 场景 | Raft 行为 | 对外服务 | 测试方法 |
|---|---|---|---|
| Leader 崩溃 | Follower 选举超时选新 Leader；新 Leader 日志包含所有已提交条目；未提交条目可能被覆盖/丢弃 | 期间写/强一致读失败/重试；新 Leader 选出后恢复；旧 Leader 未提交事务 abort | kill -9 Leader，验证已提交数据、事务结果语义、新 Leader 选出时间 |
| Follower 崩溃 | 不影响多数派；恢复后通过 AppendEntries/InstallSnapshot 补齐 | 正常服务 | kill Follower，写入数据，重启验证追平与状态哈希一致 |
| 多数派丢失 | 无 Leader 可当选/无法提交；旧 Leader 若未启用 CheckQuorum 可能保留但 ReadIndex/写 Propose 无法获多数确认 | 写与强一致读不可用（返回超时/不可用）；已有确认数据安全 | 隔离 ≥(N/2+1) 节点，验证拒绝服务与恢复 |
| 网络分区 | 少数派侧无法提交；多数派侧选出 Leader 继续；旧 Leader 在少数派侧不能完成 ReadIndex/提交 | 多数派可用；少数派返回 NotLeader/超时；分区恢复后日志冲突截断并追平 | 使用测试网络代理注入分区、丢包、延迟、重放 |
| 日志冲突 | Leader 强制 Follower 截断未提交冲突后缀并替换 | 已提交日志不变 | 构造旧 Leader 分区写入竞态，验证新 Leader 提交与旧日志覆盖安全 |
| 快照安装 | Follower 落后日志被截断时流式安装快照并重建状态 | 安装期间该副本不可用于读（非 Leader 本就不服务默认读） | 截断 Leader 日志后重启落后 Follower，验证安装与数据一致 |
| 节点重启 | 先本地 WAL 恢复，再与 Raft 对齐；重新加入不丢失已提交 | 启动期间不可用；恢复后追平 | 在 WAL/apply/日志写入各故障点 kill，重启后一致性检查 |

## 8. ReadIndex 与线性一致读

作为第一版安全 Leader Read 的基础：

1. Leader 收到读请求（或 Coordinator 请求 snapshot/read_ts）：要求自己仍是当前 term 的 Leader（否则 `NOT_LEADER`）。
2. 记录当前 `commit_index` 为 `read_index`（或按请求目标）。
3. 向多数派发送一次心跳/空 AppendEntries，确认至少多数派仍认可本 Leader（若期间发现更高 term 则降级失败）。
4. 等待 `applied_index >= read_index`（apply 可能滞后于 commit）。
5. 返回 `read_ts = read_index`（或执行读取）；读取状态必须位于 apply 之后，且包含所有 `commit_index <= read_index` 的已提交命令。
6. 读请求可批量合并（多个 ReadIndex 一次心跳确认，取最大 index 满足所有读）；
7. Lease Read（依赖有界时钟假设）与 Follower Read（转发 ReadIndex/等待 applied）作为后续优化/扩展，第一版默认关闭；任何 Follower 本地读仅作为显式 `StaleRead`，不保证线性一致。

## 9. 测试与难点

- **Raft 正确性测试**：模拟集群（可控制时钟/网络/磁盘故障）验证 Election Safety、Leader Append-Only、Log Matching、Leader Completeness、State Machine Safety；论文图 8 场景；随机分区/丢包/延迟/重放（消息重复、乱序、过期 term）；任期提升与 PreVote。
- **持久化测试**：在 `raft_meta` 写入前/后、日志 append 前/后 fsync 前/后、apply 各点强制崩溃，重启验证安全性；日志尾部截断损坏/中间损坏行为。
- **快照测试**：创建/截断/安装失败恢复、安装期间并发 AppendEntries、快照校验和损坏。
- **难点**：严格持久化顺序（term/vote/log 先于对外响应）、commit 当前 term 规则、日志冲突回退正确性、apply 与本地 WAL 幂等边界、快照与 applied_index 一致、长时间网络分区下日志增长/截断与恢复。
