# MiniDB

MiniDB 是一个从零设计的分布式关系型数据库系统，目标是在 C++20 / Linux 环境下实现完整的数据库内核与分布式复制、分片查询能力。

> 当前状态：**Phase 0 架构设计完成，Phase 1 基础存储引擎开发中**。已完成 `common` 基础模块（Status/Result、CRC32C、Clock、Config、Logger、CrashPoint 等）、DiskManager 页读写/分配释放/同步/恢复认领、Page 布局与 Slotted Page、BufferPoolManager/PageGuard/ClockReplacer（pin/unpin、并发单次加载、Clock 淘汰、脏页 WAL-before-data 写回与刷盘）、Record/Tuple 编解码与 TableHeap（RecordHeader、页链、插入/读取/更新/删除、页内空间复用与扫描迭代器）；当前 106 个单元测试全部通过（common 49 + storage 57）。B+Tree、WAL 与恢复、并发/恢复测试与基准骨架尚待实现。

## 项目目标

MiniDB 采用 Shared-Nothing 架构，由两类进程组成：

- **SQL Coordinator**：SQL 接入、词法/语法解析、Binder、Catalog 缓存、查询优化、分布式计划、Shard Router 与结果合并。
- **Storage Node**：承载多个 Shard（每 Shard 对应独立 Raft Group），负责事务、MVCC、B+Tree/Page/Buffer Pool/WAL、Raft 复制与状态机 apply。

核心设计目标：

- 16 KiB Page + Slotted Page + Buffer Pool（Clock）+ B+Tree
- WAL（Group Commit / Checkpoint / Redo）+ 崩溃恢复
- MVCC + 行级锁，第一版 Read Committed
- 每分片独立 Raft Group；完整 Raft 安全性与快照/恢复
- Raft Log 作为复制/提交权威日志，本地 WAL 作为 apply 物理 redo 日志
- 固定逻辑分区 + Hash Sharding；单分片事务；预留 2PC
- Leader Read + ReadIndex 线性一致读
- SQL Lexer/Parser/AST/Binder/Optimizer/Volcano Executor
- 自定义 TCP/epoll + Protobuf RPC

## 总体架构

```mermaid
flowchart TB
    C[SQL Client] --> CO[SQL Coordinator]
    CO -->|SQL/RPC| SN1[Storage Node 1]
    CO -->|SQL/RPC| SN2[Storage Node 2]
    CO -->|SQL/RPC| SN3[Storage Node 3]

    subgraph COORD[SQL Coordinator]
        P[Lexer/Parser/Binder]
        O[Optimizer]
        D[Distributed Planner]
        R[Shard Router]
        E[Distributed Executor]
        P --> O --> D --> R --> E
    end

    subgraph SN1G[Storage Node 1]
        S1[Shard 1 Raft Group]
        S2[Shard 2 Raft Group]
        S3[Storage Engine / Tx / MVCC / WAL]
        S1 --> S3
        S2 --> S3
    end

    SN1 <-->|Raft RPC| SN2
    SN2 <-->|Raft RPC| SN3
    SN3 <-->|Raft RPC| SN1

    CO <-->|Catalog/Metadata| MG[(Meta Raft Group<br/>Shard 0)]
```

详细架构见 [docs/01_system_architecture.md](docs/01_system_architecture.md)。

## 核心设计决策

| 领域 | 选择 |
|---|---|
| 存储索引 | B+Tree（Page / Slotted Page / Buffer Pool / Clock） |
| 持久化 | Raft Log = 复制提交权威；本地 WAL = apply 物理 redo；WAL-before-data |
| 事务 | MVCC + 行级写锁，第一版 Read Committed；单分片事务，预留 2PC |
| 共识 | 每 Shard 独立 Raft Group，完整安全规则、ReadIndex、快照/安装 |
| 分片 | 固定逻辑分区（默认 256）+ Hash + 静态映射 |
| 查询 | 手写 SQL 前端 + 规则/基础代价优化 + Volcano 执行模型 |
| 分布式查询 | 单分片点查、多分片并行扫描、局部 + 全局聚合 |
| 网络 | 自定义 TCP（epoll Reactor）+ 24B 帧 + Protobuf RPC |
| 错误模型 | Status / Result<T>；异常仅用于不可恢复程序错误 |

完整权衡与替代方案见 [docs/13_architecture_decisions.md](docs/13_architecture_decisions.md)。

## 文档目录

所有架构设计文档位于 `docs/`：

- [00_project_overview.md](docs/00_project_overview.md)：项目背景、定位、非目标、技术栈、统一术语表
- [01_system_architecture.md](docs/01_system_architecture.md)：总体架构、Coordinator/Storage Node、模块依赖、数据流
- [02_module_design.md](docs/02_module_design.md)：模块 A–N 详细设计
- [03_storage_engine.md](docs/03_storage_engine.md)：DiskManager、Page、Buffer Pool、B+Tree、WAL、恢复
- [04_sql_and_query_engine.md](docs/04_sql_and_query_engine.md)：SQL 前端、Catalog、优化器、Volcano 执行器
- [05_transaction_and_mvcc.md](docs/05_transaction_and_mvcc.md)：事务生命周期、锁、死锁、MVCC、GC、隔离级别
- [06_raft_and_replication.md](docs/06_raft_and_replication.md)：Raft 选举/复制/提交/快照/ReadIndex 与 WAL 协同
- [07_sharding_and_distributed_query.md](docs/07_sharding_and_distributed_query.md)：Sharding、Shard Router、分布式查询与聚合
- [08_network_and_cluster.md](docs/08_network_and_cluster.md)：TCP/epoll/Protobuf/RPC、超时/重试/幂等、集群管理
- [09_recovery_and_fault_tolerance.md](docs/09_recovery_and_fault_tolerance.md)：崩溃恢复、快照、故障场景与故障注入
- [10_project_roadmap.md](docs/10_project_roadmap.md)：Phase 0–6 开发路线、依赖、验收与时间估算
- [11_testing_and_benchmark.md](docs/11_testing_and_benchmark.md)：单元/集成/并发/恢复/故障测试与 Benchmark 方案
- [12_engineering_standards.md](docs/12_engineering_standards.md)：C++20/CMake/Git/日志/错误处理/CI/文档规范
- [13_architecture_decisions.md](docs/13_architecture_decisions.md)：ADR-001 ~ ADR-015
- [14_api_and_interface_design.md](docs/14_api_and_interface_design.md)：核心 C++20 接口声明
- [15_data_formats_and_protocols.md](docs/15_data_formats_and_protocols.md)：Page/WAL/Raft Log/Snapshot/TCP/Protobuf 格式
- [project_design_review.md](docs/project_design_review.md)：Phase 0 架构审查、未决问题与编码前验收清单

## 开发阶段

| 阶段 | 内容 | 状态 |
|---|---|---|
| Phase 0 | 架构设计与文档 | 已完成 |
| Phase 1 | 基础存储引擎（Common/Page/Buffer Pool/B+Tree/WAL） | 进行中（Common、DiskManager、Page/SlottedPage、BufferPool/PageGuard/Clock、Record/TableHeap 已完成；B+Tree、WAL 与恢复待开始） |
| Phase 2 | 关系型数据库（Catalog/SQL/Parser/Optimizer/Executor） | 待开始 |
| Phase 3 | 事务系统（Transaction/MVCC/Lock/Recovery） | 待开始 |
| Phase 4 | 分布式基础设施（RPC/Cluster/Raft/StateMachine） | 待开始 |
| Phase 5 | 分布式数据管理（Sharding/Distributed Query） | 待开始 |
| Phase 6 | 性能与工程优化（Benchmark/Fault Injection/Docker/CI） | 待开始 |

详细路线见 [docs/10_project_roadmap.md](docs/10_project_roadmap.md)。

## 当前范围

**第一版实现范围**：单机存储引擎与事务内核、Read Committed MVCC、单分片事务、每分片 Raft Group、Leader Read/ReadIndex、固定逻辑分区 Hash Sharding、多分片并行扫描与局部/全局聚合、WAL 崩溃恢复与 Raft 快照/故障恢复。

**明确不在第一版**：跨分片原子事务（预留 2PC）、动态扩缩容/在线迁移、动态 Raft 成员变更、向量化/MPP 执行、Follower 强一致读、分布式 CBO。

## 文档约定与一致性

- 术语与类型定义统一参见 [docs/00_project_overview.md](docs/00_project_overview.md) 末尾术语表；
- 磁盘固定格式统一小端，TCP 帧头统一网络字节序，CRC 统一 CRC32C；
- 实现阶段若发现设计偏差，需先更新文档/ADR 再改代码，保持文档与实现一致；
- 文档中不虚构 Benchmark 数据，不宣称未实现功能已完成。
