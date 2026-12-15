# 系统总体架构

## 1. 总体架构

MiniDB 采用 **Shared-Nothing** 架构：每个 Storage Node 拥有独立 CPU、内存与磁盘，节点间不共享数据页、Buffer Pool 或锁；跨节点协作只通过 TCP RPC 与 Raft 复制完成。

```mermaid
flowchart TB
    C[SQL Client]
    subgraph COORD[SQL Coordinator 进程]
        CS[Connection/Protocol<br/>请求管理]
        L[Lexer]
        P[Parser]
        B[Binder / Semantic Analyzer]
        OPT[Query Optimizer<br/>Rule + Cost]
        DPL[Distributed Planner<br/>Fragment/Exchange]
        SR[Shard Router<br/>Partition/Leader 路由]
        DE[Distributed Executor<br/>结果合并/最终聚合]
        CATC[Catalog Cache]
        CM[Cluster Metadata Client]
        CS --> L --> P --> B --> OPT --> DPL --> SR --> DE
        CATC --> B
        CM --> SR
    end

    subgraph N1[Storage Node 1]
        N1NET[TCP Server / RPC Dispatcher]
        N1CL[Local Query Executor<br/>Volcano]
        N1SHARD[Shard Manager]
        N1S1[Shard S1<br/>Raft Group + StateMachine<br/>+ StorageEngine + Tx]
        N1S2[Shard S2<br/>Raft Group + StateMachine<br/>+ StorageEngine + Tx]
        N1NET --> N1CL --> N1SHARD
        N1SHARD --> N1S1
        N1SHARD --> N1S2
    end

    subgraph N2[Storage Node 2]
        N2NET[TCP Server / RPC Dispatcher]
        N2SH1[Shard S1 副本<br/>Raft Follower]
        N2SH2[Shard S3 Leader<br/>Raft Leader + Tx]
        N2NET --> N2SH1
        N2NET --> N2SH2
    end

    subgraph N3[Storage Node 3]
        N3NET[TCP Server / RPC Dispatcher]
        N3SH1[Shard S1 副本]
        N3SH2[Shard S2 副本]
        N3SH3[Shard S3 副本]
    end

    C -->|SQL Request/Result| CS
    DE -->|RemoteScan/LocalFragment RPC| N1NET
    DE -->|RPC| N2NET
    DE -->|RPC| N3NET
    N1S1 <-->|Raft AppendEntries/Vote<br/>Replication RPC| N2SH1
    N1S1 <--> N3SH1
    N2SH2 <--> N3SH3

    subgraph META[Meta Raft Group / 控制面]
        MR[(元数据 Raft Group Shard 0<br/>sys_catalog + cluster metadata)]
    end
    COORD <-->|读取/更新 Catalog 与路由元数据| MR
```

### 1.1 设计边界

- **Coordinator 不做页级存储、不持有 B+Tree、不直接执行本地存储读写**；它可以把单分片执行片段下发到 Shard Leader 的 Local Query Executor，也可以只通过 RemoteScan 拉取元组。
- **Storage Node 不解析完整 SQL**（只有调试/测试接口），只执行 Coordinator 生成的物理执行片段与 Raft 命令。
- **每个 Shard 与一个 Raft Group 一一对应**；`ShardId == RaftGroupId`。Shard 0 固定为 Meta Group，普通数据分片从 1 开始。
- **每个表的数据按主键/分片键映射到逻辑分区，再映射到 Shard**；一个 Shard 内的数据属于该 Shard 的 Raft Group。
- **控制面**：节点注册、静态配置、分片/副本映射、Leader 信息缓存、Catalog 元数据、健康检查。  
  **数据面**：SQL 执行、事务锁、MVCC 读写、B+Tree/WAL 页操作、Raft 日志复制与快照。控制面不参与每条事务的提交路径；数据面不负责全局成员变更。

## 2. 进程内部架构

### 2.1 SQL Coordinator

```mermaid
flowchart LR
    subgraph Front[接入层]
        Net[TCP Server<br/>epoll Reactor]
        Proto[Request Decoder<br/>Session/Txn Handle]
    end
    subgraph Compile[编译期]
        Lex[Lexer]
        Par[Parser]
        Ast[AST]
        Bind[Binder]
        Bound[Bound AST]
        Log[Logical Plan]
        Opt[Optimizer]
        Phys[Physical Plan]
        Dist[Distributed Plan<br/>Exchange/Fragment]
    end
    subgraph Runtime[运行时]
        Router[Shard Router]
        DExec[Distributed Executor]
        Merger[Result Merger]
        TxnCoord[Txn Coordinator Handle<br/>单分片 Txn 路由]
    end
    Net --> Proto --> Lex --> Par --> Ast --> Bind --> Bound --> Log --> Opt --> Phys --> Dist
    Dist --> Router --> DExec --> Merger
    DExec --> TxnCoord
    DExec <-->|StorageService RPC| SN[(Storage Nodes)]
```

Coordinator 会话保存：会话 ID、当前事务句柄（`TxnHandle{shard_id, txn_id, leader_node_id, state}`）、预编译语句缓存（可选）、请求幂等 ID。Coordinator 无本地持久化状态；客户端断线或 Coordinator 故障不会改变已提交分片事务的状态，未提交事务由 Shard Leader 在会话超时/Leader 变更时中止。

### 2.2 Storage Node

```mermaid
flowchart TB
    subgraph Node[Storage Node]
        RPC[RPC Dispatcher / Service Registry]
        RaftSvc[RaftService<br/>Vote/AppendEntries/InstallSnapshot]
        ShardSvc[ShardService<br/>ExecuteFragment/RemoteScan/TxnRpc]
        Admin[AdminService<br/>Health/Config]
        TP[Worker Thread Pool]
        IOP[IO Thread Pool]
        NodeMeta[NodeRuntime<br/>NodeId, Config, ClusterView]
        SM[ShardManager]
        subgraph Shard[Shard Instance x N]
            RaftNode[RaftNode<br/>Election/Log/Commit]
            LogStore[RaftLogStore<br/>Segments + StableMeta]
            SMachine[DBStateMachine<br/>Command Apply]
            TxnMgr[TransactionManager<br/>LockManager/VersionGC]
            Exec[LocalExecutor<br/>Volcano]
            Engine[StorageEngine<br/>BufferPool/DiskManager]
            WAL[WALManager<br/>Group Commit/Redo]
            Cat[ShardCatalog<br/>Schema Cache]
            Engine --> WAL
            Engine --> Disk[(Data Files)]
            WAL --> WALFiles[(WAL Segments)]
            LogStore --> RaftFiles[(Raft Log Segments)]
            SMachine --> Engine
            SMachine --> TxnMgr
            Exec --> Engine
            Exec --> TxnMgr
            Exec --> Cat
            RaftNode --> LogStore
            RaftNode --> SMachine
        end
        RPC --> RaftSvc --> Shard
        RPC --> ShardSvc --> Shard
        RPC --> Admin
        Shard --> TP
        Engine --> IOP
        WAL --> IOP
    end
    PeerNodes[(其他 Storage Nodes)] <-->|RPC| RPC
    CoordinatorExt[Coordinator] <-->|RPC| RPC
```

关键原则：

- 每个 Shard 拥有独立的 `RaftNode`、`RaftLogStore`、`StorageEngine` 和 `WALManager`，数据目录完全隔离：`data/shard_<id>/`、`raft/shard_<id>/`、`wal/shard_<id>/`。
- `TransactionManager` 的活跃事务表与锁表在 Shard Leader 内存中；**Follower 不持有用户事务状态**，仅按 Raft 顺序 apply 已提交命令。
- `LocalExecutor` 在 Shard Leader 上执行 Coordinator 下发的物理片段，并必须通过 `ShardRuntime` 获取当前 `TxnContext`、快照时间戳与锁。

## 3. 模块划分与依赖方向

### 3.1 逻辑模块

```
common ──► storage ──► catalog ──► transaction ──► replication ──► shard/server
   │          │            │             │               ▲
   ├──► network ───────────┴─────────────┴──► raft ─────┘
   │                                             ▲
   └──► sql(parser/optimizer/execution) ─────────┘ (coordinator / storage node local executor)
```

更精确的库级依赖（单向，禁止循环）：

```mermaid
flowchart TD
    common[minidb_common]
    storage[minidb_storage]
    catalog[minidb_catalog]
    tx[minidb_tx]
    network[minidb_network]
    raft[minidb_raft]
    repl[minidb_replication]
    sharding[minidb_sharding]
    sql[minidb_sql]
    coord[minidb_coordinator]
    node[minidb_storage_node]
    proto[minidb_proto]
    server[minidb_server]

    storage --> common
    catalog --> common
    catalog --> storage
    tx --> common
    tx --> storage
    tx --> catalog
    network --> common
    network --> proto
    raft --> common
    raft --> network
    raft --> proto
    repl --> common
    repl --> storage
    repl --> tx
    repl --> catalog
    repl --> raft
    sharding --> common
    sharding --> catalog
    sharding --> network
    sql --> common
    sql --> catalog
    sql --> storage
    sql --> tx
    coord --> common
    coord --> sql
    coord --> sharding
    coord --> network
    coord --> catalog
    node --> common
    node --> storage
    node --> catalog
    node --> tx
    node --> network
    node --> raft
    node --> repl
    node --> sql
    server --> coord
    server --> node
```

说明：`sql` 库中的编译与执行接口不依赖 `network`；Coordinator 的 RPC 调用通过 `sharding`/`coordinator` 层组合。`raft` 只依赖抽象的 `StateMachine` 接口（`IStateMachine` 声明在 `raft` 的接口头或 common 中），具体 `DBStateMachine` 在 `repl` 实现，避免 `raft ↔ replication` 循环。`storage` 不依赖 `catalog/transaction`；记录/索引层通过 `Tuple`/`RID`/`Page` 原语工作，上层负责 schema 与 MVCC 解释。

### 3.2 为什么这样切分

- `storage` 保持“无 SQL、无事务语义”的可测试内核。
- `tx` 拥有 MVCC 可见性、锁、事务状态；它对 storage 只调用 Record/Index 接口。
- `raft` 只负责共识与日志，不感知数据库表；通过 `IStateMachine::Apply(Command)` 与 `Snapshot` 接口解耦。
- `replication` 负责命令编码、确定性 apply、`applied_index` 与 WAL 协同。
- `sql` 编译器与本地执行器分离于 Coordinator 网络层，便于单机测试与复用。

## 4. 核心数据流

### 4.1 SQL 查询流（单分片点查询）

```mermaid
sequenceDiagram
    participant C as Client
    participant CO as Coordinator
    participant SR as ShardRouter
    participant L as Shard Leader
    participant E as LocalExecutor
    participant BP as BufferPool/B+Tree
    C->>CO: ExecuteSQL("SELECT ... WHERE pk=?", txn?)
    CO->>CO: Parse/Bind/Optimize
    CO->>SR: Route(table, key)
    SR-->>CO: ShardId + LeaderHint
    CO->>L: ShareSnapshot/ReadIndex(Shard, read_ts?) or FragmentRequest
    L->>L: ReadIndex 确认领导权，等待 applied_index >= read_index
    L-->>CO: read_ts
    CO->>L: ExecuteFragment(plan, read_ts, txn_ctx)
    L->>E: Init/Next
    E->>BP: IndexScan/SeqScan + MVCC Visibility(read_ts)
    BP-->>E: Visible Tuple
    E-->>CO: Result rows
    CO-->>C: ResultSet
```

### 4.2 事务写流（单分片）

```mermaid
sequenceDiagram
    participant C as Client
    participant CO as Coordinator
    participant L as Shard Leader
    participant TM as TransactionManager
    participant R as RaftNode
    participant F as Follower(s)
    participant SM as StateMachine
    participant W as WALManager

    C->>CO: BEGIN
    CO->>L: BeginTxn(shard)
    L->>TM: allocate TxnId(term,seq), state=Active
    L-->>CO: TxnHandle
    C->>CO: UPDATE/DELETE/INSERT in txn
    CO->>L: ExecuteFragment(write txn_ctx, stmt_snapshot)
    L->>L: ReadIndex -> read_ts, check row lock
    L->>TM: acquire X lock on key, buffer write in TxnWorkspace
    Note over L,TM: 未提交修改不写共享页；读操作合并 workspace
    C->>CO: COMMIT
    CO->>L: CommitTxn(txn_id)
    L->>TM: freeze write_set, build Raft Command(TxnCommit)
    L->>R: Propose(entry: TxnCommit, cmd_id)
    R->>R: append+fsync Raft Log (leader)
    R->>F: AppendEntries
    F->>F: append+fsync Raft Log, 持久化成功返回
    F-->>R: Majority ACK -> commit_index = entry.index
    R->>SM: Apply(entry, commit_ts=index)
    SM->>W: append WAL redo records(raft_index,term,page updates)
    W->>W: append+fsync (group commit 可合并)
    SM->>L: page modifications through BufferPool + applied_index durable
    L->>TM: release locks, txn state=Committed
    L-->>CO: CommitResult(commit_ts)
    CO-->>C: OK
```

要点：`COMMIT` 成功返回的充分条件是 Raft 多数派持久化且 Leader 本地 apply 完成；Follower 可以稍后 apply。Leader 崩溃时，已提交但未 apply 的日志由新 Leader 继续 apply；未进入提交的暂存事务丢失并视为 Abort/Unknown，客户端通过幂等重试与事务状态查询处理。

### 4.3 分布式查询流（多分片扫描 + 聚合）

```mermaid
flowchart LR
    SQL[SQL] --> P[Parser/Binder/Optimizer]
    P --> DP[Distributed Plan]
    DP -->|Fragment F0: Final Aggregate| CE[Coordinator Executor]
    DP -->|Fragment F1 per Shard| R1[Shard Leader 1<br/>Partial Aggregate]
    DP -->|Fragment F1 per Shard| R2[Shard Leader 2<br/>Partial Aggregate]
    DP -->|Fragment F1 per Shard| R3[Shard Leader N<br/>Partial Aggregate]
    R1 -->|Partial Rows| CE
    R2 -->|Partial Rows| CE
    R3 -->|Partial Rows| CE
    CE --> RES[Result Merge / Final Agg / Sort / Limit]
```

第一版分布式查询优先：分片键点查询直接路由单分片；多分片并行扫描 + 结果合并；局部聚合 + 全局聚合。Shuffle Join 与 CBO 分布式代价模型属于后续扩展，接口已通过 `Exchange`/`Fragment` 预留。

## 5. 控制面与数据面

| 维度 | 控制面 | 数据面 |
|---|---|---|
| 职责 | 静态集群配置、节点/分片/副本映射、健康、Leader 信息、Catalog 元数据、DDL 协调 | SQL 执行计划执行、事务、锁、MVCC、B+Tree/Page、WAL、Raft 日志复制与 apply |
| 持久化 | Meta Raft Group（Shard 0）保存 Catalog/配置版本；本地配置文件只读引导 | 每 Shard 的 Raft Log、本地 WAL、数据页、快照 |
| 一致性 | 元数据经 Meta Raft 提交；节点配置静态且版本化 | 每 Shard Raft 线性一致日志；本地 WAL 保证页恢复 |
| 故障域 | Coordinator/控制面故障不丢已提交数据；静态配置支持离线修复 | 单节点故障由 Raft 多数派接管；多数派丢失则只读不可用（拒绝写与强一致读） |
| 通道 | AdminService / Metadata RPC（非提交路径） | StorageService / ShardService / RaftService RPC（提交与查询路径） |

**边界约束**：健康检查与 Leader 提示可能短暂陈旧；任何路由错误必须以 Storage Node 返回的 `NotLeader`/`ShardMoved` 为准，不允许 Coordinator 根据陈旧缓存直接决定提交结果。

## 6. Storage Node 内部调用关系

```mermaid
flowchart LR
    In[Inbound RPC] --> Dispatcher[RPC Dispatcher]
    Dispatcher -->|ShardQuery| LE[LocalExecutor]
    Dispatcher -->|TxnControl| TM[TransactionManager]
    Dispatcher -->|Raft RPC| RN[RaftNode]
    RN --> RL[RaftLogStore]
    RN --> AP[Apply Loop]
    AP --> DSM[DBStateMachine]
    DSM --> TMV[MVCC/Version Writer]
    TMV --> RM[RecordManager + B+Tree]
    RM --> BP[BufferPoolManager]
    BP --> DM[DiskManager]
    BP --> WALM[WALManager]
    LE --> TM
    LE --> CAT[ShardCatalog]
    LE --> RM
    TM --> LM[LockManager]
    TM --> MVCC[MVCCVisibility/GC]
    MVCC --> RM
```

调用约束：

1. RPC 线程不得直接持有页面 latch 做阻塞网络 IO；IO/业务通过线程池与异步回调完成。
2. `LocalExecutor` 只在 Shard Leader 上执行需要锁或强一致读的查询；纯只读的 Follower 副本查询仅在显式 Stale Read 模式下允许，且不参与第一版默认路径。
3. Raft Apply 是单线程/单队列按 index 顺序执行，禁止并发 apply 同一 Shard（除非未来证明分区独立）；apply 中不得执行阻塞网络调用。
4. 事务提交路径上的锁顺序：`TxnTable lock -> LockTable lock -> Raft propose`，apply 路径不获取事务锁表（除必要的元数据），避免锁反转。

## 7. 分片与 Raft Group 对应关系

```mermaid
flowchart LR
    subgraph Tables[逻辑表]
        T1[orders<br/>partition key: user_id]
    end
    subgraph Partitions[固定逻辑分区 P=256]
        P0[P0]
        P1[P1]
        P2[P2]
        P3[P3]
        Pn[P255]
    end
    subgraph Shards[Shards / Raft Groups]
        S1[Shard 1<br/>Leader Node A<br/>Follower Node B,C]
        S2[Shard 2<br/>Leader Node B<br/>Follower Node A,C]
        S3[Shard 3<br/>Leader Node C<br/>Follower Node A,B]
    end
    T1 --> P0 & P1 & P2 & P3 & Pn
    P0 --> S1
    P1 --> S1
    P2 --> S2
    P3 --> S2
    Pn --> S3
```

- 路由函数：`partition = hash64(encoded_shard_key) % NumPartitions`；`shard_id = StaticPartitionMap[partition]`。
- 第一版 `StaticPartitionMap` 与副本映射来自配置文件/Cluster Metadata，修改需停写/版本升级。
- 每个 Shard 的副本数默认 3（可配置为 1 用于单机测试）；Leader 由 Raft 选举产生，非配置字段。
- 一个 Storage Node 可以托管多个 Shard 的副本；不同 Shard 的 Raft group 互相独立，故障域由部署决定（默认每个 Shard 的副本跨节点分布）。

## 8. 技术选型对架构的约束

| 选型 | 架构影响 |
|---|---|
| C++20 + RAII | `PageGuard`、`PageLatchGuard`、`TxnGuard` 等资源生命周期确定；不裸 new/delete |
| epoll + 线程池 | 网络层非阻塞；磁盘 IO 由 IO 线程池执行，回调/队列回到业务线程 |
| Protobuf | 仅用于 RPC 与 Raft 命令 payload/元数据消息；Page/WAL/日志段使用手写固定布局以可控、零拷贝/低开销、含 CRC |
| 16 KiB Page | 减少 B+Tree 高度与 IO 次数，Buffer Pool 帧按 16 KiB 对齐；测试中不动态变更页大小（格式常量） |
| Raft Log 与 WAL 分离 | 两套日志物理独立；通过 `(raft_index, raft_term)` 与 `applied_index` 绑定；恢复顺序为“本地 WAL 重做 → 对齐 Raft 提交并补 apply” |
| 单分片事务 | Coordinator 只路由到单一 Shard Leader；Shard 本地 LockManager 完整负责冲突；跨分片写直接拒绝并返回 `CROSS_SHARD_TXN_UNSUPPORTED` |
| 静态集群配置 | ClusterManager 只读加载配置 + Meta Raft 元数据；Leader 发现依赖 RPC 重定向；无需额外 Etcd/Consul 依赖 |
