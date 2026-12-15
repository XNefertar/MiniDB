# MiniDB 项目总体介绍

> 文档版本：Phase 0 架构基线 v1.0  
> 适用语言：C++20 / Linux / Ubuntu 24.04  
> 本文档与 `01_system_architecture.md` ~ `15_data_formats_and_protocols.md` 构成统一设计基线，术语定义见本文末尾术语表。

## 1. 项目背景

MiniDB 是一个从零设计并实现的分布式关系型数据库，定位为具备完整内核与分布式能力的个人系统性工程。项目重点在于通过真实实现理解数据库核心问题：

- 基于 Page / Buffer Pool / B+Tree 的存储引擎；
- WAL 持久化与崩溃恢复；
- SQL 解析、绑定、优化与 Volcano 执行；
- 事务管理、锁管理、MVCC 与隔离级别；
- Raft 共识、复制状态机、日志复制与快照；
- Shared-Nothing 分片、路由与分布式查询。

开发者已有 C++ 系统编程、LSM Tree、异步日志、epoll、线程池、RPC、Go 分布式缓存等经验，因此本项目**不重复 LSM Tree**，而是补齐数据库经典存储架构、事务内核与共识复制能力。Phase 0 只产出架构设计文档和接口契约，不实现业务代码。

## 2. 项目定位与设计目标

### 2.1 定位

一个“可运行、可验证、可解释”的教学级到工业原型级的分布式关系型数据库：

- 单机内核完整：存储、索引、事务、SQL、恢复闭环。
- 分布式能力渐进：先单分片事务与独立 Raft Group，再扩展分片查询与跨分片事务。
- 每个设计决策都有明确的正确性边界、失败模型和验证方案。
- 优先正确性与可测试性，其次性能；性能优化以可观测指标和基准测试驱动。

### 2.2 设计目标（Phase 1–6 验收范围）

1. 支持固定 16 KiB 页、Slotted Page、Buffer Pool、PageGuard、Clock 替换算法。
2. 支持 B+Tree 索引、范围扫描与迭代器，具备并发 latch 协议。
3. 支持 WAL 记录、LSN、Group Commit、Checkpoint、Redo-only 崩溃恢复。
4. 支持基础 SQL：CREATE/DROP TABLE、INSERT、SELECT、UPDATE、DELETE、CREATE INDEX、BEGIN/COMMIT/ROLLBACK。
5. 支持 Volcano 执行模型、规则优化与基础代价优化。
6. 支持 Read Committed 事务、行级锁、死锁检测、MVCC 版本可见性。
7. 支持单分片事务与每分片独立 Raft Group，Leader Read 强一致读。
8. 支持固定逻辑分区 + 静态分片映射的 Shard Router、多分片并行扫描与两阶段聚合。
9. 提供单元、集成、并发、崩溃恢复、分布式故障与性能基准测试体系。
10. 支持 Linux 环境下的 CMake/Ninja 构建、Sanitizer、基础 Docker 部署。

### 2.3 明确的非目标（第一版不做）

- 不实现跨分片原子事务（预留 2PC 接口与恢复设计，不在 Phase 1–5 启用）。
- 不实现动态扩缩容与在线数据迁移（预留分区迁移元数据与双写切换设计）。
- 不实现 Raft 动态成员变更（仅静态配置；预留 Joint Consensus 接口）。
- 不实现 Follower 强一致读、Lease Read 的默认启用（仅设计并受开关控制）。
- 不实现向量化执行、MPP 执行、列式存储、HTAP。
- 不实现存储过程、触发器、外键约束、复杂类型、窗口函数。
- 不实现多版本并发控制下的写偏斜串行化（Serializable 仅作为研究/扩展项）。
- 不实现高可用自动元数据迁移的服务发现组件（第一版静态配置）。
- 不追求完整 SQL 标准兼容，不实现 ORM 或客户端生态。

### 2.4 非功能目标与边界

| 维度 | 目标 |
|---|---|
| 正确性 | 已提交事务不丢失；已应用状态机可重放；崩溃后不出现部分应用 |
| 隔离性 | 第一版 Read Committed；单分片事务内语句级快照 + 写锁 |
| 一致性读 | 默认 Leader Read Linearizable（ReadIndex 确认 + 等待 apply） |
| 持久化 | Raft Log 多数派 fsync 后提交；WAL-before-data 保证本地页恢复 |
| 性能 | 以 P50/P95/P99、QPS、吞吐、CPU、I/O、Cache Hit 为指标，不预设虚假数值 |
| 可测试性 | 关键路径可注入 IO/崩溃/网络故障；所有随机性可播种 |
| 可维护性 | 单向依赖、RAII 资源管理、Status 显式错误、接口与实现分离 |

## 3. 技术栈

| 分类 | 选择 | 说明 |
|---|---|---|
| 开发语言 | C++20 | 模块化、RAII、concepts/ranges、`std::jthread` 可选 |
| 操作系统 | Linux / Ubuntu 24.04 | epoll、pread/pwrite、fdatasync、perf |
| 构建 | CMake + Ninja | 多目标 library、Presets、Sanitizer 配置 |
| 网络 | TCP + 自定义消息分帧 | 非阻塞 epoll Reactor + 线程池 |
| 序列化 | Protobuf | RPC 消息与命令持久化 payload；固定二进制格式用于 Page/WAL/日志头 |
| IO 模型 | epoll + 线程池 | IO 线程负责事件，Worker 线程负责业务与磁盘 IO 异步提交 |
| 存储索引 | B+Tree | Page、Slotted Page、Buffer Pool |
| 并发控制 | 锁管理 + MVCC | Read Committed，行级写锁，版本可见性 |
| 共识 | Raft | 完整安全性：持久化、多数派、快照、冲突回退 |
| SQL 执行 | Volcano Model | 统一 `AbstractExecutor` 接口 |
| 测试 | GoogleTest | 单元/集成/并发/恢复/故障 |
| 性能 | Google Benchmark + perf/FlameGraph | 基准测试只定义方案与指标 |
| 内存检测 | ASan / UBSan / TSan | CI 与本地 Presets |
| 部署 | Docker | 单节点多进程与多节点 Compose |

## 4. 系统组成与核心决策摘要

系统由两类进程组成：

1. **SQL Coordinator**：连接管理、SQL 解析与优化、Catalog 查询、Shard Router、分布式执行计划与结果合并。Coordinator 不直接读写数据页。
2. **Storage Node**：承载若干 Shard（Raft Group），每个 Shard 拥有本地 Storage Engine、Transaction Manager（Leader 侧）、Replicated State Machine 与 RaftNode。

核心架构决策（详见 ADR 文档）：

- 存储引擎：Page + Buffer Pool + B+Tree + Slotted Page，页大小固定 16 KiB。
- 持久化分层：**Raft Log 是复制与提交的权威逻辑日志**；**本地 WAL 是状态机 apply 产生的物理 redo 日志**，仅用于本地页崩溃恢复。两者职责分离、通过 `(raft_index, raft_term)` 与 `applied_index` 绑定。
- 事务提交：事务写集在 Leader 本地暂存并加写锁；COMMIT 封装为单个 Raft 命令，Raft 提交并应用后返回成功；`commit_ts = Raft log index`（每分片单调），不依赖本地时钟。
- MVCC：未提交版本不进入共享页；apply 时原子创建带 `commit_ts` 的版本。撤销事务只需丢弃暂存写集，恢复以重做已提交 Raft 命令 + 本地 WAL redo 为主。
- 分布式：固定逻辑分区（默认 256）+ 静态映射到 Shard；每个 Shard 一个独立 Raft Group；第一版只支持单分片事务，保留 2PC 扩展点。
- 读一致性：默认 Leader Read，通过 ReadIndex（多数派心跳确认）+ 等待 `applied_index >= read_index` 实现线性一致读。
- 控制面/数据面：控制面负责配置、节点/分片元数据、健康状态、Leader 提示；数据面负责 SQL 执行、数据页读写、Raft 复制。Catalog 元数据由独立 Meta Raft Group 持久化。

## 5. 开发阶段概览

| 阶段 | 内容 | 主要交付 |
|---|---|---|
| Phase 0 | 架构设计 | docs/ 全部文档与本基线 |
| Phase 1 | 基础存储引擎 | Common、DiskManager、Page、SlottedPage、BufferPool、PageGuard、B+Tree、WAL |
| Phase 2 | 关系型数据库 | Value、Schema、Catalog、Lexer、Parser、AST、Binder、Plan、Executor |
| Phase 3 | 事务系统 | TransactionManager、LockManager、Deadlock Detection、MVCC、Crash Recovery |
| Phase 4 | 分布式基础设施 | TCP/Protobuf/RPC、ClusterManager、Raft、StateMachine、Log Replication |
| Phase 5 | 分布式数据管理 | Sharding、ShardRouter、Multi-Shard Query、Distributed Aggregate |
| Phase 6 | 性能与工程优化 | Benchmark、perf、Batch、锁优化、故障注入、Docker、CI |

详细计划、依赖、验收标准与风险见 `10_project_roadmap.md`。

## 6. 代码与第三方依赖边界

### 自主实现
Common、DiskManager、Page/BufferPool、RecordManager、B+Tree、WAL、Catalog、SQL Lexer/Parser/Binder、Optimizer、Executor、Transaction/MVCC、Raft、状态机、Shard Router、网络分帧与 RPC Dispatcher、集群静态管理、测试与故障注入框架。

### 使用第三方库
Protobuf（RPC/命令序列化）、GoogleTest、Google Benchmark、CMake/Ninja；可选 `fmt` 仅用于日志格式化（若标准库 `std::format` 在目标编译器稳定可用则可不引入）。不引入 gRPC、RocksDB、LevelDB、absl 全量依赖，避免技术栈膨胀。

### 参考设计思想（不复制代码）
CMU BusTub（Buffer Pool/B+Tree/Executor 教学结构）、RocksDB（WAL/Group Commit/缓存）、DuckDB（优化器/执行接口）、etcd（Raft 工程化/快照/集群）、TiDB（分布式 SQL 分层）、Raft Paper（安全性与证明）。

## 7. 统一术语表（跨文档强制一致）

| 术语 | 类型/定义 |
|---|---|
| Page | 固定 16 KiB（16384 B）的数据/索引/元数据页；PageId 为 `uint64_t` |
| PageId | 高 32 位 `file_id` + 低 32 位 `page_no`；0 为无效页 |
| LSN | 本地 WAL 日志序列号，`uint64_t` 单调递增 |
| Frame / FrameId | Buffer Pool 中的缓存槽位，`FrameId = uint32_t` |
| RID | `{PageId page_id; uint32_t slot_id;}`，定位 Slotted Page 中记录 |
| ShardId | `uint32_t`；一个 Shard 对应一个 Raft Group；Shard 0 保留给 Meta Group |
| PartitionId | 逻辑分区编号，`uint32_t`，默认 0..255 |
| NodeId | `uint32_t`，静态配置中的节点标识 |
| RaftTerm | `uint64_t`，Raft 任期 |
| RaftIndex | `uint64_t`，Raft 日志索引 |
| CommitTs / ReadTs | 每分片内的 MVCC 时间戳，`uint64_t`；第一版 CommitTs = 事务提交命令的 RaftIndex，ReadTs 为 ReadIndex 得到的提交索引 |
| TxnId | `uint64_t`；Leader 按 `(term_low32 << 32) | seq` 分配，分片内唯一 |
| TableId / IndexId | `uint64_t`，由 Meta Raft Group 提交时分配的确定性 ID |
| SchemaVersion | `uint64_t`，Catalog 变更单调版本 |
| CommandId | `uint64_t`，复制命令去重/幂等标识，通常等于提交 Raft 索引 |
| AppliedIndex | 状态机已持久应用的 Raft 索引，持久化于本地 WAL/Meta |
| SnapshotIndex/Term | Raft 快照包含的最后一个日志索引与任期 |
| `Status` / `Result<T>` | 统一返回值错误模型；异常仅用于不可恢复的程序错误 |

## 8. 文档清单

- `00_project_overview.md` 项目总体介绍（本文件）
- `01_system_architecture.md` 系统总体架构
- `02_module_design.md` 模块详细设计
- `03_storage_engine.md` 存储引擎
- `04_sql_and_query_engine.md` SQL 与查询引擎
- `05_transaction_and_mvcc.md` 事务与 MVCC
- `06_raft_and_replication.md` Raft 与复制
- `07_sharding_and_distributed_query.md` 分片与分布式查询
- `08_network_and_cluster.md` 网络与集群
- `09_recovery_and_fault_tolerance.md` 恢复与容错
- `10_project_roadmap.md` 开发路线
- `11_testing_and_benchmark.md` 测试与基准
- `12_engineering_standards.md` 工程规范
- `13_architecture_decisions.md` 架构决策记录
- `14_api_and_interface_design.md` 核心接口
- `15_data_formats_and_protocols.md` 数据格式与协议
- `project_design_review.md` 架构审查与阶段验收报告
