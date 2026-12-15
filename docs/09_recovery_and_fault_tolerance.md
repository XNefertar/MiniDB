# 恢复与容错设计

## 1. 故障模型与核心不变量

MiniDB 面向的故障模型：进程崩溃（kill -9/panic）、机器重启、磁盘 IO 暂时失败、网络分区/丢包/延迟/重复/乱序、节点永久丢失（少数派）。不假设时钟完全同步（ReadIndex 不依赖时钟；Lease Read 未默认启用）；不假设单机磁盘不丢数据之外的静默损坏（依赖页/日志 CRC 检测）。

**必须始终成立的不变量**：

1. **已提交日志安全**：若某条 Raft 日志被多数派提交并返回成功，则任何新 Leader 必包含该条，且不会被覆盖/截断。
2. **状态机 apply 有序且幂等**：每 Shard 的 `applied_index` 严格按 1 递增，单线程 apply；崩溃后不会重复产生可见版本或漏 apply。
3. **WAL-before-data**：页写回磁盘前，其 `page_lsn` 对应的本地 WAL 已 fsync；Raft 日志/稳定元数据先于对外承诺（投票响应、复制确认、提交成功）。
4. **提交返回条件**：COMMIT 成功仅当 Raft 提交且本地 apply 完成；读取默认 Leader Read 经 ReadIndex 确认且 `applied_index >= read_index`。
5. **快照一致性**：Snapshot 状态与 `last_included_index == applied_index` 精确对应；安装快照后本地状态与日志同步一致。
6. **单分片事务边界**：跨分片写被拒绝；提交命令只有在 Raft 提交后才产生 MVCC 版本。

## 2. 本地 WAL 恢复

### 2.1 崩溃点与恢复行为

| 崩溃点 | 磁盘可能状态 | 恢复动作 |
|---|---|---|
| WAL Append 前（apply 未开始） | 无新页修改/无 WAL | 从 Raft Log 重新 apply 该 index |
| WAL 写入部分记录（尾损坏） | WAL 尾部不完整/CRC 错 | 扫描时截断到最后一个完整记录 |
| WAL Flush 前（未 fsync） | 数据可能丢失/部分落盘 | 未持久化 WAL 前缀视为未完成：从最后一个完整 `APPLY_COMMIT` 之后重新 apply；页可能已有脏修改但 WAL 未落盘时通过 page_lsn 保护？**规则**：页刷盘必须等待 WAL；若 apply 只改 buffer 未刷页且 WAL 丢，重建后从 Raft 重新 apply 干净；若页已刷盘则其 WAL 必已 fsync（WAL-before-data），故不会丢 |
| WAL `APPLY_COMMIT` 写入/fsync 后，页未刷盘 | WAL 有效，页可能旧 | Redo 所有 `PAGE_WRITE`（page_lsn < lsn 才应用）完成该 index |
| 页写回过程中崩溃 | 页可能部分写入/CRC 错 | 页校验失败视为损坏：若对应 WAL 可重做则从 checkpoint/备份恢复页后 redo；页 `page_lsn` 用于避免覆盖更新数据；必要时触发从副本/快照恢复（见 2.3） |
| Checkpoint 中途崩溃 | meta 可能指向旧/新 checkpoint，脏页部分刷 | 使用 checkpoint 双槽/原子 meta；从旧 checkpoint LSN 重放 WAL；重做幂等 |
| 快照创建中途崩溃 | 临时快照目录不完整 | 保留旧 `CURRENT`，删除临时目录，重做快照 |

### 2.2 启动恢复步骤（本地 + Raft 对齐）

```mermaid
flowchart TD
    A[进程启动] --> B[加载本地 checkpoint meta<br/>checkpoint_lsn, applied_index, root pages]
    B --> C[校验数据文件/页 header/可选 checksum]
    C --> D[扫描 WAL 段 checkpoint_lsn 之后<br/>逐条 CRC 校验, 截断不完整尾]
    D --> E[Redo PAGE_WRITE<br/>若 page_lsn < record_lsn 则应用并更新 page_lsn]
    E --> F[遇到 APPLY_COMMIT 推进 recovered_applied_index]
    F --> G[加载 raft_meta + 日志段<br/>校验尾部; 得到 snapshot_index/term]
    G --> H{recovered_applied_index <= 可核对范围?<br/>与 Raft commit_index 关系在连接后确认}
    H --> I[Raft 启动 Follower/连接 Leader<br/>获取 commit_index / 必要时 InstallSnapshot]
    I --> J{applied_index < commit_index?}
    J -->|是| K[从 Raft Log 取 index+1 起已提交命令<br/>逐条 Apply 写 WAL + APPLY_COMMIT + fsync]
    K --> J
    J -->|否| L[恢复正常服务<br/>若成为 Leader 先 NOOP/ReadIndex]
    I -->|发现本地 applied_index > commit_index 或<br/>已提交日志损坏| M[进入 Fatal/不可用状态<br/>告警并保留现场, 从副本/快照修复]
```

- **避免重复应用与单一原子规则**：
  1. `DBStateMachine::Apply` 首先比较 `index <= applied_index` 直接跳过；只有 `index == applied_index+1` 才执行。
  2. **每个 Raft index 的 apply 批次是持久化原子单元**：apply 将本 index 的全部 `PAGE_WRITE` 记录写入 WAL 缓冲，随后追加一条 `APPLY_COMMIT{raft_index, raft_term}`；调用 `WALManager::FlushUpTo(APPLY_COMMIT.lsn)` 并 fsync 完成后，才更新内存中的 `applied_index`。在此批次持久化之前，任何属于该 index 修改的脏页都不允许刷盘（BufferPool 刷页/checkpoint 必须检查并等待关联 apply 批次的 APPLY_COMMIT 已持久；实现上由 `WALManager::FlushUpTo` 保证 LSN 前缀已 fsync，apply 串行且批次边界清晰，BufferPool 记录每页对应的最后 apply 批次并在该批次完成前阻止刷页）。
  3. **恢复**：扫描 WAL 时只重做到最后一个完整 CRC 的 `APPLY_COMMIT`（即恢复 `applied_index`），其尾部没有 APPLY_COMMIT 的记录组直接丢弃；由于这些未完成批次的脏页从未被允许刷盘，丢弃后本地页仍处于该 index 之前的一致状态，随后由 Raft 从 `applied_index+1` 重新逻辑 apply 该已提交命令即可，不会出现重复版本或部分索引。
  4. **已完整 APPLY_COMMIT 但页未刷盘**：按 `PAGE_WRITE` 的 `page_lsn < record_lsn` 条件重做页修改（redo 幂等），恢复 `applied_index` 后继续向 Raft 对齐。
- **避免重复 apply 的幂等校验**：`applied_index` 持久化于 checkpoint 与 WAL APPLY_COMMIT；恢复后的 `applied_index` 不得回退；若发现 > Raft commit_index 或已提交日志缺口，进入不可用并告警修复（见流程图 Fatal 分支）。

### 2.3 数据页损坏与副本修复

- 页 checksum 失败时标记页损坏，禁止继续写；若 WAL/本地备份无法修复，触发从 Raft 副本重建：作为落后副本请求 InstallSnapshot（或管理员触发从 Leader 拉取快照替换本地目录）。第一版实现重建接口与测试，运维自动检测可后续增强。
- 磁盘 EIO/ENOSPC：存储进入不可用状态，停止接受写与 apply；返回明确错误并告警，禁止静默丢弃日志。

## 3. Raft 恢复

- 重启加载 `raft_meta` 与日志；仅截断尾部损坏/未完整记录（未提交尾部可能被覆盖，符合 Raft）。
- 已提交区域（≤ 已知 snapshot/committed 边界）若发现 CRC 错误/索引缺口视为致命错误，不能简单截断（可能丢失已提交数据），节点拒绝启动/服务，通过快照安装/副本拷贝修复。
- `commit_index` 易失，重启后设为 snapshot_index，等待 Leader 告知；在此之前不服务强一致读（ReadIndex 需要 leadership/commit 推进），成为 Candidate 时按 Raft 规则选举。
- Snapshot 元数据/目录不完整：回退上一个有效快照（保留多个编号），清理临时目录；若所有快照损坏且有本地数据损坏则从副本安装。
- 日志截断：Snapshot 安装或创建后删除 `last_included_index` 之前的段；恢复时日志第一条 index 应为 `snapshot_index+1`（允许连续），若不连续需检查损坏/快照版本。

## 4. 故障场景预期行为与测试方法

| 场景 | 预期行为 | 测试注入与断言 |
|---|---|---|
| Leader 崩溃（kill -9） | 多数派选举新 Leader；已提交写不丢；未提交客户端事务丢失并返回可重试错误；读写短暂不可用 | 写入并确认提交后 kill Leader；新 Leader 选出时间 < 配置上限（测试不依赖具体数值，断言最终可用）；读取已提交数据一致；用集群客户端持续探测提交线性一致性 |
| Follower 崩溃/重启 | 集群多数派仍可用；重启后日志追平并 apply；落后多时 InstallSnapshot | kill Follower，持续写，重启，等待 applied_index == leader commit_index，状态哈希一致 |
| 多数派丢失（隔离 ≥ N/2+1） | 写与强一致读不可用（超时/不可用错误）；不返回假成功；恢复后一致 | 网络代理隔离节点，发起写/读验证失败与无数据可见；恢复网络后验证追平与线性一致性检查器无误 |
| 网络分区（对称/非对称、单向） | 多数派侧继续；少数派旧 Leader 无法完成 ReadIndex/commit；分区恢复后收敛 | 注入分区/延迟/丢包/重放；检查 term 不异常暴涨（PreVote）、无脑裂提交、日志收敛 |
| 日志冲突（旧 Leader 写入未提交分支） | 新 Leader 已提交日志保留；旧分支被截断覆盖；旧 Leader 降级 | 控制时序让旧 Leader 在分区时 Propose 未提交，分区恢复触发冲突；断言新 Leader 日志与全集群一致 |
| 节点重启 | 本地 WAL 恢复 + Raft 对齐；已提交状态完好；不影响多数派 | 在 WAL/apply/raft 持久化各点崩溃注入，重启后状态校验 |
| 快照安装 | 落后 Follower 流式接收、校验、原子安装；期间不影响 Leader；失败保留旧状态重试 | 截断 Leader 日志迫使 InstallSnapshot；注入中途崩溃/校验损坏，验证回退与最终追平 |
| 磁盘 IO 失败 | 返回错误并停止相关服务，不产生部分成功/静默损坏 | 故障注入层模拟 EIO/ENOSPC，断言 Status 错误、无日志缺口、重启可恢复 |
| Coordinator 故障 | 已提交分片事务不受影响；未提交事务在 Leader 超时后中止；客户端重连可继续 | kill Coordinator，重连后验证已提交数据与未提交事务不存在；Leader 会话清理 |
| 客户端断线 | 未提交事务最终超时中止；已提交结果已持久 | 断线后等待 TTL，验证锁释放/版本不可见；已提交查询可见 |

## 5. 故障注入设计

- `CrashPoint` 全局/注入器接口（仅测试构建或运行时开关启用）：在指定带标签位置 `CrashPoint::Hit("wal.write.before_fsync")` 触发 `_exit(9)`（模拟 kill -9，不运行析构，不刷写用户缓冲）或返回 IO 错误。
- 注入点清单：
  - Storage：`wal.append.before_write`、`wal.write.after_write_before_fsync`、`wal.fsync.after`、`apply.before_page_modify`、`apply.after_page_modify`、`buffer.evict.before_write`、`buffer.evict.after_write`、`checkpoint.begin/end`、`snapshot.copy.mid`；
  - Raft：`raft.meta.before_fsync`、`raft.meta.after_fsync`、`raft.log.append.before_fsync`、`raft.log.after_fsync`、`raft.commit.before_apply`、`raft.snapshot.install.mid`；
  - Network：延迟、丢包、重复、乱序、分区、连接断开、消息截断（测试网络代理/InMemoryTransport）。
- 可重放测试：固定随机种子，记录事件序列；恢复测试子进程崩溃后父进程拉起并做一致性校验（模型/页哈希/查询结果对比）。不虚构性能结果。

## 6. 备份与灾难恢复边界

- 第一版不提供完整在线备份工具；提供 Snapshot 目录导出/导入能力用于测试与人工恢复；跨节点数据修复依赖 Raft 副本/快照；Meta Raft Group 数据同样经快照保存。
- 多副本默认 3 可容忍 1 节点故障；测试配置可单副本但明确不提供 HA；多数派永久丢失时系统拒绝服务，不进行自动数据猜测。

## 7. 恢复测试验收要点

1. 任意崩溃注入后重启，已提交数据可查询且版本/索引一致（与原状态哈希一致）。
2. 重复 apply 不产生额外版本/重复索引。
3. 崩溃后 `applied_index` 单调且 ≤ commit_index；恢复补 apply 完成前不返回强一致读。
4. 分区/旧 Leader 场景中无已提交日志丢失、无两个 Leader 同时提交。
5. Snapshot 安装/创建失败可回退，不损坏现有状态。
6. 所有故障路径均有明确 ErrorCode 与日志，无静默失败。
