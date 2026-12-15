# MiniDB Phase 0 架构设计与审查报告

## 1. 本次完成的设计工作

1. 检查工作目录：`/home/xl/repositories/MiniDB` 初始为空目录，无已有项目/docs/README/设计文档，创建 `docs/` 输出全部设计文档（未创建任何 C++ 业务代码文件）。
2. 完成 MiniDB Shared-Nothing 分布式关系型数据库的总体架构、Coordinator/Storage Node 边界、模块划分、单向依赖、控制面/数据面、数据流设计。
3. 完成全部核心模块 A–N 的详细设计（Common、Storage Engine、Catalog、Parser、Optimizer、Execution、Transaction Manager、MVCC、Network/RPC、Raft、Replicated State Machine、Sharding、Distributed Query、Cluster Manager）。
4. 重点统一并论证了最关键的跨子系统语义：
   - **Raft Log 与本地 WAL 的职责分离与绑定**（权威提交日志 vs 本地物理 redo；Apply 原子批次与 `applied_index`；快照/checkpoint 对齐；恢复时序与幂等）；
   - **MVCC 与 Raft 的提交顺序协同**（CommitTs = Raft log index，确定性 apply，不依赖本地时钟；未提交只存在 Leader workspace）；
   - **单分片事务边界与 2PC 预留接口**；
   - **读一致性**（默认 Leader Read + ReadIndex + 等待 applied；Follower 本地读不作为强一致读）；
   - **固定逻辑分区哈希 Sharding + 静态映射 + 分布式只读查询/两阶段聚合**。
5. 完成接近真实代码形态的 C++20 核心接口声明、字节级数据格式（Page/Slotted Page/Record/Index/WAL/Raft Log/Stable Meta/Snapshot）、Protobuf RPC 消息与 TCP 分帧规范。
6. 完成开发阶段路线（Phase 0–6，含依赖、交付、验收、风险与保守时间估算）、测试体系（单元/集成/并发/崩溃恢复/分布式故障/Benchmark 指标，不含虚构数据）、工程规范与 15 条 ADR。

## 2. 生成的文档清单

| 文件 | 内容 | 状态 |
|---|---|---|
| `00_project_overview.md` | 项目背景、定位/非目标、技术栈、阶段、术语表 | 完成 |
| `01_system_architecture.md` | 总体/Coordinator/Storage Node 架构图、Shared-Nothing、模块依赖、数据流、控制/数据面、Shard-Raft 映射 | 完成 |
| `02_module_design.md` | 模块 A–N 的 15 项设计要素 | 完成 |
| `03_storage_engine.md` | DiskManager、Page/Slotted Page、Buffer Pool/PageGuard/Clock、RecordManager、B+Tree、WAL/Checkpoint/Redo | 完成 |
| `04_sql_and_query_engine.md` | Lexer/Parser/AST/Binder/Catalog/Logical/Physical Plan/优化规则/代价/Volcano Executor | 完成 |
| `05_transaction_and_mvcc.md` | 事务生命周期、锁、死锁、MVCC/版本链/可见性/GC、隔离级别、Raft 协同、2PC 预留 | 完成 |
| `06_raft_and_replication.md` | Raft 状态/选举/复制/提交/安全/快照/安装/重启/ReadIndex、Raft Log vs WAL 时序 | 完成 |
| `07_sharding_and_distributed_query.md` | 固定逻辑分区 Hash、路由、分布式计划、局部/全局聚合、扩展 Join/迁移 | 完成 |
| `08_network_and_cluster.md` | TCP/epoll/分帧/Protobuf/RPC/超时重试幂等/连接池/背压、集群静态管理 | 完成 |
| `09_recovery_and_fault_tolerance.md` | WAL/Raft/状态机崩溃恢复、快照、故障场景预期行为、故障注入 | 完成 |
| `10_project_roadmap.md` | Phase 0–6 目标/交付/验收/测试/风险/时间估算 | 完成 |
| `11_testing_and_benchmark.md` | 测试分层、用例清单、崩溃/分布式故障测试、Benchmark 指标方案 | 完成 |
| `12_engineering_standards.md` | C++20/CMake/Git/错误处理/日志/测试/CI/文档规范 | 完成 |
| `13_architecture_decisions.md` | ADR-001~015（B+Tree、Buffer Pool/Clock、Volcano、MVCC、Raft、Raft Log/WAL、事务边界、Sharding、RPC、ReadIndex、页大小、错误模型、Snapshot、DDL、静态集群） | 完成 |
| `14_api_and_interface_design.md` | Common/Storage/Catalog/SQL/Tx/Raft/StateMachine/Sharding/Distributed/Network/Node 接口声明 | 完成（含待细化点见第 6 节） |
| `15_data_formats_and_protocols.md` | Page/Record/Index/WAL/Raft Log/Stable Meta/Snapshot/TCP 帧/Protobuf/版本兼容 | 完成 |
| `project_design_review.md` | 本审查报告 | 完成 |

## 3. 最终系统架构总结

- **进程角色**：SQL Coordinator（解析/绑定/优化/分布式计划/路由/结果合并，不直接访问数据页）与 Storage Node（每 Shard 独立 Raft Group + 状态机 + 存储引擎 + Leader 侧事务管理器；LocalExecutor 执行下推物理片段）。
- **写入路径**：客户端 → Coordinator 路由到单 Shard Leader → 事务写集暂存 workspace + 行级锁 → COMMIT 封装单条 Raft 命令 → Raft 多数派持久化提交 → Leader 状态机 apply（产生 MVCC 版本/索引/页修改）→ 本地 WAL 原子批次（PAGE_WRITE + APPLY_COMMIT）fsync → 更新 applied_index → 释放锁并返回 CommitTs（= Raft index）。
- **读取路径**：默认 Leader Read：ReadIndex（多数派确认领导权）→ 等待 `applied_index >= read_index` → 以 `read_ts=read_index` 做 MVCC 可见性读取；Follower 仅显式 stale read。
- **持久化与恢复**：Raft Log 是复制/提交权威；本地 WAL 是 redo-only 物理恢复日志；启动先重做本地 WAL 到最后一个完整 APPLY_COMMIT，再与 Raft commit_index 对齐并补 apply；Snapshot 与 checkpoint/applied_index 原子对齐，支持分块安装。
- **分布式数据**：固定逻辑分区（默认 256）哈希映射到 Shard；每 Shard 独立 Raft；第一版单分片事务，跨分片写拒绝并预留 2PC；分布式只读支持点查路由、多分片并行扫描、局部+全局聚合，后续扩展 Shuffle/Broadcast Join 与迁移。

## 4. 核心技术选型总结

| 领域 | 选型 | 核心理由 |
|---|---|---|
| 语言/构建 | C++20 + CMake/Ninja | 系统级控制/RAII；模块化库与多配置 Presets |
| 存储 | 16 KiB Page、Slotted Page、Buffer Pool + Clock、B+Tree | 经典数据库内核、范围扫描友好、避免重复 LSM 项目 |
| 持久化 | WAL Redo-only + Group Commit + Checkpoint | 未提交写不落共享页；简化回滚；WAL-before-data 可验证 |
| SQL | 手写 Lexer/Parser/AST/Binder + Rule/Cost Optimizer + Volcano | 教学/可控；接口支持后续向量化 |
| 事务 | MVCC + 行级写锁，第一版 Read Committed | 读不阻塞写；CommitTs 来自 Raft 索引保证副本一致；2PL/SSI 留作扩展 |
| 共识 | 自研完整 Raft（每 Shard 独立 Group，静态成员） | 安全可验证、与分片事务边界匹配、无外部依赖 |
| 复制状态机 | 确定性命令 + 原子 apply 批次 + 快照 | 明确与本地 WAL 边界，幂等恢复 |
| 分片 | 固定逻辑分区 + Hash + 静态映射 | 实现简单、扩容迁移分区粒度、预留 Range/一致性哈希 |
| 网络 | 自研 TCP（epoll Reactor）+ 24 B 帧 + Protobuf RPC | 掌握完整系统栈、依赖少、故障注入/背压可控 |
| 读一致性 | Leader Read + ReadIndex | 线性一致且不依赖时钟假设；Lease/Follower Read 后续可选 |

## 5. 重要架构决策（详见 ADR）

1. ADR-001：B+Tree 索引；ADR-002：Buffer Pool + Clock。
2. ADR-003：第一版 Volcano；ADR-004：MVCC RC + 写锁；ADR-005：每 Shard Raft。
3. **ADR-006（核心）**：Raft Log 作为复制/提交权威，本地 WAL 作为 apply 的物理 redo，通过 `(raft_index, raft_term)`/`APPLY_COMMIT`/`applied_index` 绑定；每 index apply 原子批次；任何机制不得独立决定提交成功时间。
4. ADR-007：第一版单分片事务，跨分片写拒绝，预留 2PC 接口与恢复设计。
5. ADR-008：固定逻辑分区 Hash + 静态映射。
6. ADR-009：自研 TCP RPC + Protobuf；ADR-010：默认 Leader Read（ReadIndex）。
7. ADR-011~015：16 KiB 页、Status/Result 错误模型、Snapshot/Checkpoint 原子对齐、Meta Raft DDL 协调、静态集群配置。

## 6. 尚未解决的问题与实现前需细化的点

以下问题已在文档中给出候选方案/方向，但明确标记为未最终定稿，编码前需通过原型/评审落实（不静默假设已解决）：

1. **已在本轮审查中定稿（后续实现须遵守）**：
   - `AbstractExecutor::Next` 统一为 `Result<std::optional<Tuple>>`（`nullopt` 表示结束），已在 04/14 更新；
   - `RaftNode::Propose` 返回 `ProposedEntry{index, term}` 仅表示本地持久化接受；新增 `WaitCommitted` 返回 `AppliedEntry` 等待 Raft 提交且本地 apply；`TransactionManager::Commit` 必须等待之；
   - 流式响应在帧层的映射已明确：`ExecuteFragment` 为同一 `request_id` 的多个 `RowBatch` 响应帧，`eos=true` 结束；`InstallSnapshot` 采用多个 unary chunk RPC（`done=true` 完成）；`raft_meta` 与快照元数据布局已清理为最终表格；
   - 09 文档 WAL apply 原子规则已精简定稿：每 Raft index 的 PAGE_WRITE + APPLY_COMMIT 为持久化原子批次，批次持久前禁止对应脏页刷盘，恢复只重做到最后完整 APPLY_COMMIT 并丢弃尾部不完整记录由 Raft 重放。
2. **本地 WAL apply 原子批次的工程实现细节（实现前原型验证）**：规则已定稿，但 BufferPool/WALManager 需要实现“页所属 apply 批次在 APPLY_COMMIT 持久前禁止刷盘”的刷页守卫，具体数据结构与锁顺序需在 Phase 1/4 原型验证并补测试（不得破坏规则语义）。
3. **事务提交结果未知的精确幂等协议**：当前定义 `client_request_id`/`TxnId` 与有限 TTL 状态查询，但“未提交/未知”边界、去重表持久性（内存 vs Raft 状态机）、客户端重试整个事务还是查询状态的 API 需在 Phase 3/4 细化并补测试。
4. **DDL 跨 Shard 部分失败与并发查询一致性**：Meta Group `Prepare/CommitDdl` + 各 Shard 幂等 `ApplyDdl` 的整体事务性/补偿/在线并发 schema 校验细节仍需原型验证；第一版选择 DDL 串行化并限制事务内 DDL。
5. **GC 的复制方式**：`GcCommand` 需要 Leader 先只读扫描候选 RID 再通过 Raft 提交确定性删除集，候选量/命令大小/与长事务水位/快照的交互需实现验证；后续可考虑基于确定水位在 apply 中自动 GC（需证明各副本一致）。
6. **列类型/Decimal/字符串排序规则**：第一版固定类型集合与 UTF-8 字节序排序/比较规则需在实现前冻结（尤其索引键编码与 SQL 语义一致性）；文档中 DECIMAL 暂以整数定点占位。
7. **Follower Read / Lease Read / 动态成员变更 / 2PC / 迁移**：已设计接口与扩展路径，但属于后续版本；若未来启用需新增 ADR、安全证明/时钟假设与恢复测试。
8. **性能相关参数**：election timeout、心跳、Group Commit 批次、RPC 帧/队列上限、连接池大小、内存限制等当前为默认建议值，需通过 Phase 6 基准测量调整并记录。

## 7. 已知技术风险

| 风险 | 影响 | 缓解 |
|---|---|---|
| Raft/状态机/WAL 协同实现错误导致重复 apply/丢提交 | 数据不一致/不可恢复 | 严格原子批次规则、崩溃注入覆盖所有阶段、确定性校验和、线性一致性测试、代码审查 |
| B+Tree 并发 latch crabbing/合并死锁 | 死锁/损坏/性能退化 | 固定锁序、第一版延迟合并、TSan+压力测试、超时检测、设计简化优先 |
| Buffer Pool 淘汰与 pin/加载竞争、刷页 WAL 顺序 | 数据损坏/崩溃不一致 | single-flight 加载、锁序文档、WAL-before-data 断言、故障注入 |
| 网络自研 RPC 流控/超时/幂等缺陷 | OOM/重复提交/误判失败 | 有界缓冲/背压、幂等键、重试分类、bad frame 测试、连接池隔离 |
| 锁等待/死锁检测/事务未知结果语义 | 事务错误/客户端体验/数据安全 | 等待图+超时、异步等待不阻塞网络、明确幂等与错误码、失败返回不可假成功 |
| 分布式多分片查询语义边界（无全局快照/无跨分片事务） | 用户误解一致性 | 文档/接口显式标注、错误码拒绝跨分片写、测试验证每分片独立快照语义 |
| 开发范围过大/工作量低估 | 延期/半成品 | 严格功能冻结、阶段验收、优先正确性/核心路径、非目标明确、时间估算含缓冲 |
| 大规模/性能未达预期 | 基准不理想 | 先正确后优化、Profile 驱动、保留向量化/锁优化/批量路径扩展点，不虚构结果 |

## 8. 下一阶段建议（Phase 1 进入编码前）

1. 先冻结并修订第 6 节中的接口细节（Executor 结束语义、Propose/WaitCommitted、stream 映射、WAL 批次刷页守卫），同步更新 03/04/06/09/14/15 文档。
2. 建立仓库骨架（CMake Presets、`.clang-format`、`.clang-tidy`、第三方依赖获取脚本、GoogleTest/Google Benchmark 空测试接入），但本轮 Phase 0 不创建业务代码；骨架可在 Phase 1 开始后立即提交。
3. Phase 1 实现顺序建议：Common 类型/Status/CRC → Page/SlottedPage + DiskManager（Mock）→ BufferPool/PageGuard/Clock（并发+淘汰测试）→ WAL（格式/Group Commit/模拟磁盘恢复）→ Record/TableHeap → B+Tree（单线程正确性→并发 latch crabbing）→ Checkpoint/Recovery 整合与崩溃注入。
4. 每个模块先写格式/语义测试；建立故障注入点命名规范并纳入测试构建。
5. 阶段里程碑与风险评审：Phase 1 结束前进行一次接口与故障恢复设计复核，若实现发现 WAL 批次/快照规则需调整，先更新 ADR 与文档再继续。

## 9. 正式编码前验收清单

- [x] 总体架构、Coordinator/Storage Node 边界、Shared-Nothing、控制面/数据面、Shard-Raft 对应关系明确。
- [x] 模块 A–N 全部有职责、输入输出、数据结构、类/接口、流程、算法、并发、异常、持久化、依赖、测试、难点、扩展设计。
- [x] 存储引擎（Disk/Page/Slotted/BufferPool/PageGuard/Clock/Record/B+Tree/WAL/Recovery）设计完整。
- [x] SQL 与查询引擎（Lexer/Parser/AST/Binder/Catalog/Plan/Optimizer/Executor）设计完整。
- [x] 事务与 MVCC（生命周期/锁/死锁/隔离级别/版本链/可见性/GC）设计完整。
- [x] Raft 完整安全规则、状态机、快照、恢复与 **Raft Log/WAL 协同写入/提交/刷盘/恢复时序** 明确。
- [x] Sharding、Shard Router、分布式查询/局部与全局聚合/扩展 Join 设计完整。
- [x] 网络（TCP/epoll/分帧/Protobuf/RPC/超时/重试/幂等/连接池）与集群管理/健康/元数据设计。
- [x] 故障恢复与故障注入方案、测试体系与 Benchmark 方案（无虚构数据）。
- [x] Phase 0–6 路线、依赖、交付、验收、风险与保守时间估算。
- [x] ADR 覆盖要求的重要技术选型与取舍，明确优缺点/后续调整。
- [x] C++20 核心接口声明与字节级数据格式/协议（Page/Record/Index/WAL/Raft Log/Snapshot/Protobuf/TCP 帧）完成。
- [x] 文档术语/类名/数据结构跨文档一致性检查（见下文审查记录）。
- [x] 未编写任何 C++ 业务实现代码、未创建空代码文件、未虚构 Benchmark 结果。
- [x] 未解决问题与实现前细化项已明确列出（第 6 节），无静默假设。

### 交叉一致性审查记录

- **依赖方向检查**：`common` 最底；`storage` 不依赖 tx/catalog/sql；`raft` 通过 `IStateMachine` 解耦，`repl` 实现；`sql` 不依赖 network（RemoteScan 通过抽象客户端）；未发现循环依赖设计。
- **职责/数据所有权检查**：页/记录/索引归 StorageEngine；事务表/锁/workspace 归 Leader TransactionManager；版本可见性语义归 tx/MVCC，物理版本存储在 storage；命令/apply/snapshot 归 repl；提交日志归 raft；路由/Catalog 权威在 Meta Group，缓存不可变快照。未发现重复决定提交或数据所有歧义。
- **持久化顺序检查**：Raft term/vote/log fsync 先于对外响应/提交；WAL-before-data；APPLY_COMMIT 批次后才更新 applied_index；Snapshot/checkpoint 与 applied_index 对齐；客户端 COMMIT 成功需 Raft 提交 + 本地 apply。已修正/明确 09 文档中 WAL 批次边界的表述要求实现前清理。
- **Raft 与事务语义检查**：CommitTs=Raft index 且同时写入命令/日志，所有副本一致；无本地时钟生成一致性时间戳；未提交不进入共享页/Raft；Leader failover 未提交事务 abort、已提交由新 Leader 继续 apply；结果未知语义已明确为可重试/幂等查询而非假成功。
- **接口缺失/歧义检查**：已识别 Executor 结束语义、Propose 提交语义、stream 映射、幂等去重状态持久性等，列入第 6 节待编码前细化。
- **文档格式与接口一致性检查**：已清理 `15_data_formats_and_protocols.md` 6.1 为最终 40 B `raft_meta` 布局并明确流式/快照分块帧语义；`14` 与 `04` 已统一 `Next` 返回 `std::optional<Tuple>` 与 `Propose/WaitCommitted` 语义；`09` 2.2 已精简为单一 WAL apply 原子批次规则。跨文档类名/术语/格式检查通过。

> 结论：Phase 0 架构设计达到本次任务验收标准，系统设计可作为 Phase 1 起所有开发的统一基线；上述第 6 节事项需在对应模块编码前完成接口/文档定稿。
