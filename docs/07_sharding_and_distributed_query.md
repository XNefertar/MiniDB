# 分片与分布式查询设计

## 1. 分片模型

### 1.1 核心概念与第一版选择

| 概念 | 定义 |
|---|---|
| 逻辑分区 Partition | `0..NumPartitions-1`，默认 `NumPartitions = 256` 固定不变 |
| Shard | 数据归属与复制单位，对应一个 Raft Group；`ShardId=1..M`，0 为 Meta Group |
| PartitionMap | 静态映射表 `partition_to_shard[256]` → ShardId |
| 分片键（Shard Key） | 表的 1 列或多列（默认主键；建表可指定），经规范化字节编码后哈希 |
| Replica | Shard 在某 NodeId 上的副本；默认 replication_factor=3 |
| Leader | Raft 选举产生的该 Shard 当前 Leader 节点 |

**第一版采用固定逻辑分区 + 哈希 + 静态配置**：

```
partition_id = hash64(canonical_key_bytes) % NumPartitions   // 256
shard_id     = partition_to_shard[partition_id]
```

优点：分区总数固定，集群扩缩时可通过**移动整个逻辑分区**而不是重算 `hash % N` 来重新分布数据；同键映射稳定；无需全局分布式协调。

### 1.2 Hash Sharding 方案对比

| 方案 | 优点 | 缺点 | 适用 |
|---|---|---|---|
| `hash(key) % N` | 简单、均匀 | N 变化时几乎所有 key 重映射，迁移成本高 | 分片数永久固定的小规模 |
| 固定逻辑分区 + partition→shard 映射 | 扩容只迁移分区；路由与数据键解耦；实现简单 | 需维护 partition map；初始分区数要足够（如 256/1024）；分区粒度决定迁移粒度 | **第一版采用** |
| 一致性哈希（虚拟节点环） | 节点增删只移动相邻区间 | 实现/元数据复杂，负载均衡依赖虚拟节点数量；跨多副本配置需额外设计 | 后续扩展 |
| Range Sharding | 支持范围查询裁剪/有序扫描；业务语义直观 | 容易热点；自动分裂/合并复杂；分布不均 | 后续扩展（表级可选） |

### 1.3 Sharding Key 编码与哈希

- 编码必须**确定性、类型无歧义、与字节序无关**：`type_tag(u8) + null flag(u8) + value bytes`（整数大端定长；字符串前置长度）; 多列依次拼接，整体 `hash64` 使用稳定实现（如 xxHash64 固定 seed，或 FNV-1a 64，文档选定 xxHash64 自实现/内联固定算法并在测试中固定向量）。
- NULL 分片键：建表要求分片键列 NOT NULL（或定义 NULL 单独路由但第一版禁止，返回 `SHARD_KEY_NULL`）。
- 分区裁剪：WHERE 对分片键等值 → 单 partition；`IN` → 去重 partitions；范围 → 需 Range 分区或全扫描（哈希分区无法裁范围，改进点列为扩展）; 无分片键 → 全部分区/Shard。

## 2. 元数据与 Shard Router

### 2.1 元数据

- `PartitionMetadata`：`config_version`、`num_partitions`、`partition_to_shard[]`、`shard_replicas[shard_id] = [NodeId...]`、表到分片键映射 `TableSharding{TableId, shard_key_columns, num_partitions}`。
- 权威位置：Meta Raft Group 系统表 `sys_shards/sys_partitions/sys_shard_tables` + 启动静态配置文件；内存中按 `config_version` 不可变快照缓存。
- 副本映射静态：配置校验每个 Shard 的副本 NodeId 唯一、节点存在、默认 3 副本尽量分布不同节点；测试允许 1 副本。

### 2.2 ShardRouter 接口与行为

```cpp
struct RoutingTable {
  uint64_t version;
  uint32_t num_partitions;
  std::vector<ShardId> partition_to_shard;
  std::unordered_map<ShardId, ShardRoutingInfo> shards; // replicas, leader_hint{node_id, term}
};
class ShardRouter {
 public:
  Result<ShardId> RoutePoint(TableId table, const EncodedKey& key) const;
  Result<std::vector<ShardId>> RoutePredicate(TableId table, const PredicateInfo& pred) const;
  Result<NodeId> LeaderOf(ShardId shard, bool force_refresh = false);
  void UpdateRoutingTable(std::shared_ptr<const RoutingTable> table);
  void ReportNotLeader(ShardId shard, NodeId actual_leader, RaftTerm term);
};
```

- 路由缓存刷新：读取不可变快照，无锁；`ReportNotLeader` 更新 hint（只接受更大 term 或明确 leader 提示，避免旧响应覆盖新 hint）；`force_refresh` 向 Meta/Cluster 拉取并 single-flight 合并。
- 权限边界：Coordinator 只做路由；Storage Node 收到片段请求时校验 `shard_id` 属于本地 Shard 且自己为 Leader（强一致读/写），否则返回 `NOT_LEADER{leader_hint, term}`。

### 2.3 路由图

```mermaid
flowchart TB
    SQL[Query on orders WHERE user_id=?] --> Extract[Extract Shard Key / Predicate]
    Extract -->|equality user_id=42| Hash[canonical encode + hash64 % 256]
    Hash --> P[partition 173]
    P --> Map[partition_to_shard[173] = Shard 3]
    Map --> Leader[LeaderHint Shard 3 -> Node C]
    Leader --> RPC[Send Fragment to Node C]
    RPC -->|NotLeader hint Node A| Update[Update hint + retry Node A]
    SQL2[Scan orders no shard key] --> All[All Shards 1..M]
```

## 3. 分布式查询计划

### 3.1 Fragment 与 Exchange

- **Fragment**：可在单个 Shard Leader 上执行的物理计划片段（可包含 Scan/Filter/Projection/PartialAggregate/PartialJoin），由 Coordinator 的 `DistributedPlanner` 生成。
- **Exchange**：片段间数据交换描述：`GATHER`（汇总到 Coordinator）、`BROADCAST`（广播小表）、`HASH_SHUFFLE`（按 key 分区到目标片段，后续）。第一版实现 GATHER 与基于 Coordinator 的合并；接口预留 Broadcast/Hash Shuffle。
- **QueryContext**：`query_id`、每个 Shard 的 `read_ts`（各 Shard 独立 ReadIndex）、`schema_version`、deadline、cancel token、并发度限制。

### 3.2 第一版执行模式

1. **分片键点查询**：谓词包含完整分片键等值 → 单 Shard 路由；Coordinator 向 Leader 发起 `ShareRead`/`ReadIndex` 获取 `read_ts`（或让远端片段在 Leader 内部执行 ReadIndex 并返回 read_ts），下发单片段执行完整计划（过滤/投影/索引扫描下推），直接返回结果流。
2. **多分片并行扫描**：无分片键或 `IN` 多分区 → Coordinator 对目标 Shard 并行发送 Remote Scan/Fragment；各 Shard Leader 独立 ReadIndex 获取各自 `read_ts`（记录在各 ShardReadTs 映射），在其本地快照上执行 Scan/Filter/Projection；Coordinator 按查询语义合并（投影拼接、去重可选）。
3. **多分片局部聚合 + 全局聚合**：`SELECT COUNT/SUM/MIN/MAX/AVG FROM t WHERE ... GROUP BY g` 在分片侧执行 Partial Aggregate（按组输出可合并状态：`COUNT=count`, `SUM=sum`, `MIN=min`, `MAX=max`, `AVG={sum,count}`），Coordinator 的 `MergeAggregateExecutor` 做 Final Aggregate。无 GROUP BY 时每个分片返回单行 partial state。
4. **跨分片写**：第一版拒绝（`CROSS_SHARD_TXN_UNSUPPORTED`）；单分片写由 Coordinator 路由到相应 Shard Leader 走单分片事务路径。

### 3.3 分布式查询流程图

```mermaid
sequenceDiagram
    participant C as Client
    participant CO as Coordinator
    participant DP as DistributedPlanner
    participant R as ShardRouter
    participant L1 as Shard1 Leader
    participant L2 as Shard2 Leader
    participant M as Merge(GlobalAgg/Sort)

    C->>CO: SELECT g, SUM(v) ... (无分片键)
    CO->>CO: Parse/Bind/Optimize -> PhysicalPlan
    CO->>DP: Plan(PhysicalPlan, RoutingTable)
    DP->>R: RoutePredicate -> [S1,S2]
    DP-->>CO: F0[Gather/FinalAgg] <- F1[S1 PartialAgg] + F2[S2 PartialAgg]
    par 并行
        CO->>L1: ExecuteFragment(S1, plan, schema_version)
        L1->>L1: ReadIndex -> read_ts1, PartialAgg
        L1-->>CO: partial rows (stream)
    and
        CO->>L2: ExecuteFragment(S2, plan, schema_version)
        L2->>L2: ReadIndex -> read_ts2, PartialAgg
        L2-->>CO: partial rows
    end
    CO->>M: FinalAggregate(partial streams)
    M-->>CO: final rows
    CO-->>C: ResultSet
```

### 3.4 结果合并与取消

- Coordinator 使用有界并发调度（线程池 + 异步 RPC），每个分片结果有缓冲上限形成背压；禁止无限制拉取全部结果。
- 合并逻辑必须保证 SQL 语义：聚合结合律、NULL 处理、类型；第一版分布式查询只读，因此结果合并无事务回滚问题。错误处理：任一 Shard 失败则取消其他 Shard 并返回整体查询失败；若仅为 NotLeader 可刷新路由重试该分片（重试前保证幂等，因为只读可重试）。
- 超时：`query_deadline` 经 `QueryContext` 传递，Coordinator 到期发 Cancel RPC 并终止合并；远端片段在执行器循环检查取消令牌。

## 4. 局部/全局聚合设计

- `PartialAggregateSpec`：分组键表达式、聚合函数集合、输出 schema；分片本地使用 HashAggregate 产生 `(group_key, partial_state)`。
- 聚合状态序列化必须可合并且确定：`COUNT(int64)`、`SUM(int64/decimal/double)`、`MIN/MAX(typed)`、`AVG -> (sum,count)`；空分组（无 GROUP BY）即使输入为空也输出 COUNT=0/SUM=NULL 等符合 SQL 语义的 partial 行。
- Coordinator 最终聚合按 `group_key` 哈希合并 partial state，输出最终值（AVG = sum/count，count=0 时 NULL）；可后续做两阶段/多级聚合（Shard 内多线程、Coordinator 树形 reduce）。

## 5. 分布式 Join 扩展设计（后续）

- **广播连接（Broadcast Join）**：小表全量读取（或按过滤后小表）广播到各分片，与大表分片做本地 Join（可下推过滤），适合维度表连接。
- **Shuffle Join**：对大表按 join key 做 `HASH_SHUFFLE` 到与另一表相同分区数的目标分片（可通过 Coordinator/Shard 间 Exchange 传输）；要求两表同分区键或引入重分区算子；结果可能需要再次 GATHER / 与聚合组合。
- **路由与代价**：需要分片统计信息与网络/数据量代价；第一版不实现分布式 CBO；接口保持 `ExchangeSpec`/`Fragment` 可扩展。

## 6. 分片数据迁移与扩容（后续）

第一版固定分区映射；后续扩展方案：

1. 增加新 Shard（新 Raft Group）并更新 `partition_to_shard` 版本；需要迁移受影响分区：
   - 迁移状态机：`PartitionMigration{partition_id, from_shard, to_shard, state: SnapshotCopy/Catchup/Cutover/Done}`。
   - 通过 Leader 生成分区一致快照（apply 暂停/checkpoint）传输到目标 Shard 副本，再回放增量日志（可基于快照后的 Raft 命令或 WAL 捕获）；元数据切换前保持双写/转发（或短暂停写）。
   - 切换 `config_version` 经 Meta Raft 提交；旧数据延迟清理；失败可回退（保留旧目录/旧映射版本）。
2. 一致性哈希/Range 分区作为可选分区器；Range 分区需分裂/合并并维护边界元数据。
3. 迁移的幂等与审计：迁移 ID、校验和、进度持久化（Meta 系统表），Coordinator 路由在版本切换期间返回 `STALE_ROUTING_TABLE` 重试。

## 7. 失败与一致性语义

- 多分片查询的快照语义：第一版**每 Shard 独立快照**（各自 ReadIndex 得到的 read_ts），不提供跨分片全局一致性快照；分布式只读查询的可见性语义在文档/接口中明确标注；未来引入全局时间戳/全局快照。
- 分片不可用：少数派不可用分片上的查询返回 `SHARD_UNAVAILABLE`/超时；若查询可裁剪到可用分片则成功，否则整体失败（不静默返回不完整结果）。
- 路由陈旧：NotLeader/ShardUnavailable 触发有限重试与刷新，避免无限风暴；重试的读请求幂等安全。

## 8. 测试方案

- 单元：规范化编码固定测试向量、hash 分布/确定性、partition→shard 映射、谓词（等值/IN/NULL/多列）裁剪、路由表版本更新/NotLeader hint 单调。
- 集成：单/多分片查询与单机结果逐行对比；局部/全局聚合（含空分组、NULL、COUNT/AVG）；分片失败/超时/取消；路由过期刷新重试；Schema 变更下的查询版本校验。
- 分布式故障：Leader 切换期间查询重试；部分分片网络分区；节点重启后查询一致；并发多查询资源/背压。
- 性能基准（仅方案）：单分片点查 QPS、多分片扫描吞吐、聚合延迟 P50/P95/P99、网络与 CPU 利用率。
