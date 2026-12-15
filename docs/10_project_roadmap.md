# 项目开发路线图（Phase 0–6）

> 时间估算假设：单人投入、具备题述 C++/系统基础、按全职约 30–35 有效小时/周计；含设计复查、测试编写、调试与文档维护，不含不可预见个人事务。估算偏保守并含缓冲，不为了好看低估。实际可按单元缩小实现范围但不得跳过验收项。

## 1. 总览与依赖

```mermaid
flowchart LR
    P0[Phase 0<br/>架构设计] --> P1[Phase 1<br/>基础存储引擎]
    P1 --> P2[Phase 2<br/>关系型数据库]
    P1 --> P3[Phase 3<br/>事务系统]
    P2 --> P3
    P1 --> P4[Phase 4<br/>分布式基础设施]
    P3 --> P4
    P4 --> P5[Phase 5<br/>分布式数据管理]
    P2 --> P5
    P5 --> P6[Phase 6<br/>性能与工程优化]
    P3 --> P6
```

| 阶段 | 预计工作量（人周） | 说明 |
|---|---|---|
| Phase 0 架构设计 | 2–3 周（本次已完成） | 文档 + 审查；不写业务代码 |
| Phase 1 基础存储引擎 | 8–10 周 | Common + Page/Buffer/WAL/B+Tree + 基础恢复 |
| Phase 2 关系型数据库 | 8–10 周 | Value/Schema/Catalog/SQL 前端/计划/执行器 |
| Phase 3 事务系统 | 8–10 周 | TxManager/Lock/MVCC/恢复整合 + 隔离语义 |
| Phase 4 分布式基础设施 | 10–12 周 | Network/RPC/Cluster/Raft/StateMachine/复制 |
| Phase 5 分布式数据管理 | 5–7 周 | Sharding/Router/分布式查询与聚合 |
| Phase 6 性能与工程优化 | 6–8 周 | Benchmark/perf/优化/故障注入/CI/Docker |
| **合计（串行单人不含返工）** | **约 47–60 周（11–14 个月）** | 建议每阶段结束做里程碑评审与风险缓冲；并行/简化可改变但需显式记录范围裁剪 |

## 2. Phase 0：架构设计（本次）

- **前置依赖**：无。
- **开发目标**：完成可落地的系统架构、模块边界、接口、数据格式、协议、测试/路线规划与一致性审查。
- **交付模块**：`docs/` 下 00–15 文档 + `project_design_review.md`。
- **验收标准**：全部文档存在且交叉一致；核心决策有取舍；接口接近可编译的 C++ 声明；无业务代码文件。
- **测试范围**：文档交叉检查（术语/接口/格式一致性）；评审问题清单。
- **主要风险**：Raft/WAL/MVCC 协同语义遗漏；接口定义与实际实现脱节；范围膨胀。
- **时间**：2–3 周（已完成主要撰写，后续随实现反馈迭代文档 ADR）。

## 3. Phase 1：基础存储引擎

- **前置依赖**：Phase 0 文档基线。
- **开发目标**：完成可独立验证的页式存储引擎与 WAL 恢复闭环。
- **交付模块**：
  1. `minidb_common`：Status/Result、ErrorCode、配置、日志、Clock、编码/CRC。
  2. DiskManager：文件管理、页分配/释放、pread/pwrite、fsync。
  3. Page/SlottedPage：16 KiB 布局、slot directory、compact、checksum。
  4. BufferPoolManager + PageGuard + Clock + 并发加载/淘汰/flush。
  5. RecordManager/TableHeap：Tuple/RID/记录编解码/页链扫描。
  6. B+Tree：Search/Insert/Delete/RangeScan/Iterator、latch crabbing、分裂（合并可作为 Phase1 后期）；root 元数据。
  7. WALManager：记录格式、LSN、Group Commit、WAL-before-data、checkpoint、redo-only 恢复。
  8. 单机测试/基准骨架与 Sanitizer Preset。
- **验收标准**：
  - B+Tree 随机操作与 `std::map` 对比一致（含重复键版本语义接口）；并发测试无 TSan 数据竞争与死锁。
  - Buffer Pool pin/unpin/淘汰无泄漏，同一页并发加载仅一次 IO；脏页写回遵守 WAL-before-data。
  - 在 WAL/页修改/刷盘注入崩溃后可恢复到最后完整 checkpoint/APPLY 边界，恢复后数据与模型一致。
  - 单机吞吐/延迟基准脚本可运行（只记录环境与结果，不预填数值）。
- **测试范围**：单元（Page/Buffer/B+Tree/WAL/Recovery）、并发（TSan）、崩溃恢复（子进程注入）、基础性能基准。
- **主要风险**：B+Tree 并发 latch 正确性与死锁；Buffer Pool 淘汰竞争；WAL 原子边界与恢复语义；先写代码后补测试导致返工。
- **时间**：8–10 周（含 1–2 周缓冲）。里程碑 M1：存储引擎可独立作为库使用并有恢复演示。

## 4. Phase 2：关系型数据库

- **前置依赖**：Phase 1 完成（Record/TableHeap/B+Tree/Transaction 上下文接口占位）。
- **开发目标**：支持单机 SQL 创建表、增删改查、索引与基础优化执行。
- **交付模块**：Value/类型系统与表达式；Schema/Catalog（先本地持久化，后续接入 Meta Raft）；系统表；SQL Lexer；Parser/AST；Binder；Logical/Physical Plan；Rule Optimizer + 基础统计/代价；Volcano Executor（SeqScan/IndexScan/Filter/Projection/Insert/Update/Delete/NestedLoopJoin/HashJoin/Aggregate/Sort/Limit/Ddl）；EXPLAIN（调试用）。
- **验收标准**：
  - 第一版语法全通过正反例测试；Binder 报错清晰；解析器 fuzz 不崩溃。
  - 单机 SQL 端到端测试（建表/插入/索引查询/更新/删除/JOIN/聚合/排序）结果与内存基线一致。
  - 索引选择在构造数据上按代价选择 IndexScan（测试只断言计划类型与结果，不虚构性能数值）。
  - 所有执行器错误/取消/内存限制处理有测试。
- **测试范围**：单元（Parser/Binder/Rules/Executors）、集成（SQL 全流程、持久化重启）、基准方案。
- **主要风险**：SQL 语义（NULL/类型/排序）；优化器规则引入错误；执行器与存储接口设计不匹配导致重构；范围扩张到 JOIN/窗口等过多语法。
- **时间**：8–10 周。里程碑 M2：单机关系型数据库可执行第一版 SQL 并持久化。

## 5. Phase 3：事务系统

- **前置依赖**：Phase 1 存储/WAL + Phase 2 Catalog/Executor（写路径）。
- **开发目标**：完成 Read Committed 事务、MVCC、锁与死锁检测、崩溃恢复整合。
- **交付模块**：TransactionManager 状态机/TxnId；TxnWorkspace 与写集；LockManager（行级 S/X 锁、等待/超时）；DeadlockDetector；MVCC 版本格式/版本链/可见性/索引版本条目/GC（先单机）；Executor 写路径合并 workspace/读己之写；本地提交器（单机模拟 commit_ts，可先用 WAL 序号占位，Phase 4 切换为 Raft index）；恢复流程与崩溃注入扩展；隔离级别 API（RR/Serializable 设计预留）。
- **验收标准**：
  - 事务 ACID（单机）集成测试：提交持久、回滚无副作用、读己之写、并发隔离（RC 下不可见未提交）、死锁检测终止。
  - MVCC 可见性矩阵单测全覆盖；GC 不删除活跃快照版本；长事务水位测试。
  - 在事务提交/apply/页刷盘各点崩溃恢复后无部分事务、无重复版本、索引一致。
  - 已预留 `ITransactionCoordinator`/2PC 命令接口（不启用）。
- **测试范围**：单元（锁/MVCC/状态机）、并发（TSan、死锁压力）、恢复（事务崩溃）、集成（SQL + 事务）。
- **主要风险**：锁等待与网络/执行线程交互；GC 与快照/长事务正确性；提交边界与 WAL/日志整合（为 Phase 4 Raft 埋接口）；试图提前实现跨分片事务导致范围失控。
- **时间**：8–10 周。里程碑 M3：单机事务型 MiniDB 完成。

## 6. Phase 4：分布式基础设施

- **前置依赖**：Phase 1–3（本地存储/事务/状态机接口）。
- **开发目标**：实现 TCP/Protobuf RPC、静态集群管理、Raft、复制状态机与本地 WAL/Raft Log 协同，形成可复制单分片（及 Meta Group）集群。
- **交付模块**：
  1. `minidb_proto` Protobuf 消息与服务定义。
  2. Network：epoll EventLoop、TCP Server/Client、分帧、RPC Dispatcher、超时/幂等缓存、连接池、背压。
  3. ClusterManager：静态配置加载/校验、NodeRegistry、HealthCheck、LeaderDirectory/ClusterView。
  4. Raft：RaftLogStore/StableStore、选举/PreVote、AppendEntries、commit、snapshot/install、ReadIndex、重启恢复；故障注入传输。
  5. Replication：Command 编码、DBStateMachine 确定性 apply、applied_index/本地 WAL 协同、SnapshotManager。
  6. StorageNode 服务：多 Shard 运行时、LocalExecutor 接入 TransactionManager/Raft 提交路径、ShardService/AdminService/RaftService。
- **验收标准**：
  - Raft 安全性与故障注入测试（选举安全、日志一致、分区/崩溃/重启/快照安装/图 8 场景）全部通过；无已提交丢失/双 Leader 提交。
  - 单 Shard 三副本写提交只在多数派持久后成功；Leader 切换后已提交数据可读；ReadIndex 线性一致性测试通过。
  - Raft Log 与本地 WAL 恢复组合测试：从任意注入崩溃点重启后状态机一致、applied_index 正确追平、无重复 apply。
  - Meta Raft Group（Shard 0）可持久化 Catalog/配置元数据并通过 RPC 访问。
  - 网络层粘包/半包/超时/重试/幂等/背压测试通过。
- **测试范围**：单元（Raft 状态机、日志格式、帧解析、集群配置）、集成（RPC/节点通信）、分布式故障（分区/丢包/延迟/崩溃/快照/冲突）、并发。
- **主要风险**：Raft 安全细节遗漏（持久化顺序/旧 term 提交/日志回退）；Raft Log 与 WAL 原子 apply 边界；线程/异步模型复杂度；状态机非确定性；网络/快照大对象传输；工作量最易低估，需严格按测试验收。
- **时间**：10–12 周（建议优先完成 Raft + 状态机核心，再完善网络/集群管理；风险最高阶段）。里程碑 M4：具备 HA 的复制分片存储节点与分布式提交基础。

## 7. Phase 5：分布式数据管理

- **前置依赖**：Phase 2 SQL/Executor + Phase 4 Raft/多 Shard/StorageService。
- **开发目标**：支持分片路由、Coordinator 完整分布式查询（点查/并行扫描/局部+全局聚合）与静态集群部署。
- **交付模块**：ShardRouter/PartitionMetadata/哈希编码/路由缓存与 NotLeader 重试；Catalog Meta Group 集成与 DDL 协调流程；Coordinator 完整链路（会话/事务句柄/SQL 编译/分布式计划/结果合并）；Storage Node LocalExecutor 片段执行/RemoteScan/取消/ReadIndex 协调；多分片并行扫描与两阶段聚合；分布式查询测试与故障测试；单机多进程/多节点运行脚本。
- **验收标准**：
  - 分片键点查仅访问单 Shard Leader；无分片键查询按路由到所有相关 Shard 并合并结果与单机基线一致。
  - 局部/全局聚合（COUNT/SUM/MIN/MAX/AVG/GROUP BY）结果正确，含空表/NULL；多分片故障/超时/取消行为符合设计。
  - 单分片事务从 Coordinator 到 Shard Leader 全链路正确（包括自动提交与显式事务、锁、Leader failover 结果语义）；跨分片写被明确拒绝并返回正确错误码。
  - DDL（建表/删表/建索引）在多 Shard 场景可重试、幂等、schema_version 一致。
  - 3 节点以上集群集成测试（单副本/三副本模式）通过。
- **测试范围**：单元（路由/hash/计划切分/聚合状态合并）、集成（分布式 SQL/事务）、分布式故障（Leader 切换/分区/重启）、并发查询。
- **主要风险**：分布式查询语义边界（全局快照未支持需明确）；DDL 跨分片部分失败恢复；路由缓存陈旧与重试风暴；Coordinator 故障后客户端事务清理；并行调度与内存背压。
- **时间**：5–7 周。里程碑 M5：完整可演示的分布式关系型数据库（第一版功能范围）。

## 8. Phase 6：性能与工程优化

- **前置依赖**：Phase 1–5 功能正确性基线。
- **开发目标**：以测量驱动优化，建立可靠的工程/CI/部署体系。
- **交付模块**：
  1. Google Benchmark 全集与 perf/FlameGraph 脚本（Point Lookup、Range Scan、顺序/随机插入、并发读写、事务吞吐、Raft 写吞吐、分布式查询吞吐）。
  2. 性能优化：热点路径 profile（Buffer Pool 锁、B+Tree latch、WAL Group Commit 参数、RPC 批处理/连接复用、执行器批处理/内存、Raft 批量复制/日志压缩）。
  3. 故障注入平台完善、混沌测试脚本。
  4. Docker/Compose 多节点部署、配置与运行脚本。
  5. CI：CMake Presets、Debug/Release/ASan/UBSan/TSan 测试矩阵、静态检查/格式检查、文档一致性检查。
  6. 技术债清理与文档更新（ADR 补充、接口与实现对齐）。
- **验收标准**：
  - 所有基准测试可重复运行并输出环境/参数/指标（QPS、吞吐、P50/P95/P99、CPU、内存、磁盘/网络 IO、Cache Hit Ratio），不虚构数据。
  - 每个优化有前后对比记录与回归测试；Sanitizer 全通过；无已知数据竞争/内存泄漏。
  - 故障/恢复测试集稳定通过；Docker 三节点集群可启动并执行测试查询。
- **测试范围**：全量单元/集成/并发/恢复/分布式故障/基准回归；CI 自动运行。
- **主要风险**：过早优化引入正确性回归；基准环境噪声导致误判；Docker/多节点调试复杂；范围持续蔓延（向量化/跨分片事务等应作为后续版本而非 Phase 6 硬塞）。
- **时间**：6–8 周。里程碑 M6：可复现性能报告与稳定工程交付。

## 9. 开发顺序建议与范围控制

1. 严格按依赖实现，每阶段内部按“数据结构/格式 → 单线程正确性 → 并发 → 故障/恢复 → 性能”顺序。
2. 每个模块先写单元测试与格式测试，再集成；崩溃注入测试至少覆盖每阶段关键状态转换。
3. 第一版功能冻结清单：Phase 1–5 列出的模块；JOIN/GROUP BY/ORDER BY 中 JOIN/聚合按 Phase 2 设计实现（若时间不足，优先保证基础 DML + 聚合/排序，JOIN 可延后但接口保留，需更新路线并明确验收范围）。
4. 跨分片事务、动态扩容、向量化、Follower Read 等不纳入 Phase 1–5 验收，只在接口/ADR 预留。
5. 每周记录实际进度与风险，若某阶段超过估算 20%，收缩范围内非验收项并明确记录，不牺牲正确性测试。
