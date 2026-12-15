# 网络与集群管理设计

## 1. 网络总体结构

网络库 `minidb_network` 为 Coordinator 与 Storage Node 提供统一的 TCP RPC 传输层：

```
Application Services (StorageService / AdminService / RaftService)
        │ 注册
RpcDispatcher ← Protobuf message codec
        │
Connection Manager (read buffer / write queue / request table)
        │
EventLoop (epoll, non-blocking fd) ⇄ Worker Thread Pool / IO Thread Pool
        │
TCP Socket (keepalive, TCP_NODELAY, SO_REUSEADDR)
```

- **Server**：每节点监听一个业务端口（可配 Raft 独立端口或复用业务端口；第一版复用同一端口，按 `msg_type` 分发到业务或 Raft service）。
- **Client**：Coordinator→Storage、Storage→Storage Raft 均使用 `RpcClient`；连接池按目标 `Endpoint` 复用长连接。
- **线程模型**：`EventLoop` 线程负责 epoll、accept、读写缓冲区；业务 handler 投递到 `WorkerThreadPool`（避免阻塞事件循环）；磁盘 IO 通过 `IOPool`；Raft 事件回投对应 `RaftNode` 的串行事件队列。所有回调都有所属线程约束。

## 2. 消息分帧（Message Framing）

### 2.1 帧格式

```
Offset Size Field
0      4    magic         0x4D444231 ("MDB1")
4      1    version       协议版本，当前 1
5      1    flags         位标志（压缩/分片等，第一版全 0）
6      2    msg_type      RPC 类型 / service 路由标识
8      4    length        payload 字节数（上限 64 MiB，可配置）
12     8    request_id    请求唯一 ID（连接内单调递增；0 可保留）
20     4    checksum      CRC32C( 前 20 字节 header 字段 + payload )
24     N    payload       Protobuf 序列化字节
```

- 所有整数字段使用**网络字节序（大端）**；payload 为 Protobuf 标准二进制编码（变长整型小端 VLQ 由 Protobuf 定义）。
- 长度上限检查在解析头部时立即执行，超限断开连接（防 OOM/畸形包）；`length == 0` 允许用于无 payload 心跳（若定义）。
- CRC32C 使用与 Page/WAL 相同的实现；校验失败返回 `INVALID_FRAME` 并关闭连接（不重试坏包）。
- 协议版本不兼容：服务端返回 `UNSUPPORTED_VERSION` 错误帧并关闭；版本字段为后续兼容预留。

### 2.2 粘包/半包处理

`Connection::OnReadable` 循环：

1. `recv` 追加到 `read_buffer_`（固定最大水位，超过背压/暂停读取）；
2. 循环 `ParseFrame(read_buffer_)`：若可读字节 < 24 则等待半包；读取 length 后若剩余 < length 等待半包；否则切出完整 payload 校验 CRC；
3. 完整帧交给 `RpcDispatcher`；循环处理缓冲区中多个帧（粘包）；
4. 若 `recv` 返回 0/错误：标记断开，取消所有 pending RPC 并回调 `CONNECTION_CLOSED`；写队列未发完的响应丢弃并记录。

## 3. RPC 框架

### 3.1 选择自研 RPC + Protobuf 的理由

| 方案 | 优点 | 缺点 | 结论 |
|---|---|---|---|
| gRPC | 生态成熟、流式、代码生成完整 | 依赖 HTTP/2、线程模型重、调试复杂、与自定义 epoll/线程池核心理念冲突，引入大量依赖 | 不选 |
| brpc/Thrift 等成熟框架 | 功能强、成熟 | 学习/依赖成本，偏离系统编程目标，定制控制弱 | 不选 |
| 自研 TCP RPC + Protobuf | 完全掌控 epoll/线程池/分帧/超时/背压；代码量可控；与 Raft/数据库需求契合；便于故障注入 | 需要自行保证正确性/性能（流控、错误处理、兼容） | **采用** |

Protobuf 仅用于消息 payload 与 Raft 命令序列化；帧头/磁盘格式使用固定手工布局以保证校验、兼容与低开销。接口层用 `RpcService`/`RpcMethod` 注册与反射简化分发：

```cpp
using RpcHandler = std::function<void(RpcContext&)>;
class RpcDispatcher {
 public:
  void Register(uint16_t msg_type, RpcHandler handler);
  void OnFrame(std::unique_ptr<Connection> conn, Frame frame); // 解析 request_id/解码/投递
};
```

### 3.2 超时、重试与幂等

- **超时**：Client 为每个调用设置 deadline（默认可配，如查询 RPC 5s、Raft RPC 500ms、Heartbeat 200ms）；`TimerQueue` 到期后以 `DEADLINE_EXCEEDED` 完成 promise，但仍保留 request_id tombstone 一段时间以忽略迟到响应（防误匹配）。
- **请求 ID**：每连接 `request_id` 单调递增（或全局原子 ID）；响应按 request_id 匹配 pending call；重连后新连接重新开始并与旧连接隔离。
- **重试策略**：
  - 连接错误/超时/`NOT_LEADER`/`SHARD_UNAVAILABLE`：可重试（有退避和最大次数/总 deadline），但需区分 **幂等性**：
    - 只读 RPC（Read/Scan/GetLeader/QueryStatus）默认可重试；
    - 写/提交 RPC 带 `client_request_id`（幂等键）；服务端对幂等键做有限 TTL 的结果缓存/去重（仅针对已提交结果，uncommitted 事务不缓存），只有显式幂等键允许自动重试；
    - 无幂等键的写请求失败向客户端返回错误，不自动重试。
  - 业务错误（如语法错误/约束冲突/事务中止）不重试。
- **重复请求**：服务端收到重复 request_id/幂等键时返回缓存结果（不重复执行写入）；Raft `AppendEntries` 幂等通过 prev_log_index/term 校验与重复条目截断规则天然处理；`Propose` 命令通过 `CommandId`/index apply 去重。
- **连接断开**：发送方将所有在途调用以 `CONNECTION_CLOSED` 完成（可重试类由上层决定）；服务端清理该连接关联的发送缓冲与（若有）会话绑定。
- **网络错误 ≠ 业务失败**：`Status` 错误码区分 `NETWORK_*`（可重试/未知）与业务码；上层不得把超时直接当成事务失败断言已中止。

### 3.3 连接池与流控

- `ConnectionPool` 按 `Endpoint` 缓存空闲连接（含 in-flight 计数），借用/归还 RAII；最大连接数、空闲超时回收；断线自动重建。
- 写背压：每连接 `write_queue` 字节上限（如 16 MiB），超限时拒绝/延迟新请求并返回 `OVERLOADED`；读缓冲上限同理；避免慢消费者耗尽内存。
- 大消息（快照块）：分块 RPC（每帧 ≤ 1 MiB 可配）+ 进度/校验，避免单帧 64 MiB 长期占用。
- Metrics：每连接 RPC 数、字节数、错误率、队列长度、超时数。

### 3.4 异常处理汇总

| 场景 | 处理 |
|---|---|
| 粘包/半包 | read_buffer 累积，完整帧后循环解析 |
| 坏 magic/CRC/超长 length | 记录错误，关闭连接，不崩溃 |
| 未注册 msg_type/method | 返回 `UNIMPLEMENTED` 响应（不关闭连接） |
| 反序列化失败 | 返回 `INVALID_ARGUMENT` 并记录，不崩溃 |
| Handler 抛未知异常 | 最外层 catch，返回 `INTERNAL`，记录日志（业务层应使用 Result 不抛） |
| 客户端超时 | 完成调用为 `DEADLINE_EXCEEDED`，迟到响应丢弃 |
| 对端关闭/半关闭 | 清理 pending，释放 fd，连接池标记失效 |
| 背压满 | 返回 `OVERLOADED`/暂停读，拒绝新任务，保证不 OOM |

## 4. RPC 服务定义

Protobuf 服务（完整消息见 15 文档）：

- `StorageService`（Coordinator ↔ Storage Node）
  - `BeginTxn`, `ExecuteFragment`（流式/分页返回行）, `CommitTxn`, `AbortTxn`, `GetTxnStatus`, `ReadIndex/GetSnapshot`（可合并到 fragment 上下文）, `RemoteScan`（第一版可复用 ExecuteFragment）, `CancelQuery`, `GetShardStatus`。
- `AdminService`：`Health`, `GetClusterViewHint`, `GetShardLeader`, `Metrics`（可选）。
- `RaftService`（Storage Node ↔ Storage Node）：`RequestVote`, `AppendEntries`, `InstallSnapshot`（多个 unary chunk RPC，带 offset/done/校验，`done=true` 完成安装）, `TimeoutNow`（预留）。
- 服务方法映射到 `msg_type` + Protobuf service/method 标识；请求/响应外层统一包含 `StatusProto{code, message}`。

## 5. 集群管理（Cluster Manager）

### 5.1 职责与边界

- 管理静态集群配置、节点元数据、分片/副本映射、健康状态、Leader 提示与路由版本；**不参与事务提交路径**，不主动替代 Raft 选主。
- 第一版采用静态配置（文件加载 + 启动校验）；Meta Raft Group 在运行期持久化 Catalog 与配置元数据（配置变更通过 Meta Raft 提交，预留动态更新）。

### 5.2 配置结构（示例 JSON/YAML，启动解析并转换为强类型）

```yaml
cluster:
  config_version: 1
  num_partitions: 256
  replication_factor: 3
nodes:
  - { node_id: 1, host: "node1", rpc_port: 7000 }
  - { node_id: 2, host: "node2", rpc_port: 7000 }
  - { node_id: 3, host: "node3", rpc_port: 7000 }
shards:
  - shard_id: 1
    replicas: [1, 2, 3]
  - shard_id: 2
    replicas: [2, 3, 1]
partition_to_shard: { default: 1 }   # 或显式数组，长度=num_partitions
```
Meta Group Shard 0 副本由同一配置指定（通常所有/三个控制节点）。

### 5.3 节点注册、健康与 Leader 元数据

- **NodeRegistry**：静态配置中的节点启动后向本地 ClusterManager 注册自身监听地址与承载的 Shard；ClusterManager 维护 `NodeInfo{node_id, endpoint, status, last_heartbeat, shards}`。
- **HealthChecker**：定时（如 1s）向各节点 AdminService 发 `Health` RPC；失败计数达到阈值（如连续 3 次/3s）标记 `SUSPECT/UNAVAILABLE`；恢复心跳后转 `ALIVE`。健康状态只用于路由/告警/调试，不作为 Raft 成员变更依据。
- **LeaderDirectory**：缓存各 Shard 当前 Leader hint（`node_id, term`）；来源：Storage Node 主动上报 Admin RPC/心跳字段，以及 Coordinator 收到 `NotLeader` 更新；仅接受 term 更大或同 term 一致的信息，防止旧信息覆盖。
- **ClusterView**：不可变快照 `{config_version, nodes, shards, replicas, leaders, health}`，原子替换；订阅者（ShardRouter）获得变更通知（异步合并）。

### 5.4 静态配置校验与启动流程

1. 加载配置文件并校验：NodeId 唯一；端口/地址有效；ShardId 唯一且 ≥1；副本 NodeId 存在且无重复；replication_factor 与副本数匹配；每个 Node 至少承载？不强制；`partition_to_shard` 完整；Shard 0 Meta Group 副本数多数派可用。
2. 创建本地 Node 承载的 Shard 实例；对每个本地 Shard，校验数据/raft 目录存在或初始化空状态。
3. 启动网络服务与 AdminService；连接集群节点；等待 Raft 选举出各 Shard Leader（若有 Shard 无多数派则保持不可用并在管理接口报告）。
4. Coordinator 加载 ClusterView 与 Catalog 快照后开始接受 SQL；准备就绪探测返回 `Ready` 需所有本地 Shard 初始化完成（不要求全集群可用，但路由查询会反映不可用分片）。

### 5.5 健康、分区与安全边界

- 节点不可达不自动从配置中移除（避免误删导致数据不可恢复/脑裂）；Raft 自身容忍少数派故障。
- 多数派丢失时，ClusterManager 报告 `DEGRADED`，Coordinator 对受影响 Shard 返回不可用；不接受绕过 Raft 的本地写。
- 配置版本不一致：RPC 请求携带 `config_version`（或由 Storage Node 检查本地配置），不一致返回 `CONFIG_VERSION_MISMATCH`，提示滚动升级配置后重试。
- 节点重启：重新注册由 ClusterManager 更新健康与 Leader hint（由 Raft 恢复后上报）；不清理旧日志/数据。

## 6. 测试方案

- **网络单元**：帧解析半包/粘包/坏 CRC/超长/版本不匹配；protobuf 编解码往返；超时定时器精度；连接断开取消 pending；连接池复用与重建；背压上限。
- **集成**：RPC 请求/响应（含大 payload 分块）、并发请求乱序匹配 request_id、重复请求幂等缓存、NotLeader 重试、Handler 异常转换为 INTERNAL。
- **性能/压力**：回环延迟/吞吐（仅定义基准，不预填结果）、慢消费者/高并发连接、内存增长与 fd 泄漏检查。
- **集群**:配置校验错误用例、节点健康转换、Leader hint 更新、节点不可达重启、静态配置版本不一致拒绝。
