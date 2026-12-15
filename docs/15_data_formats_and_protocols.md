# 数据格式与协议规范

> 本文档定义所有持久化与网络格式的字节布局。**磁盘固定格式统一小端（little-endian）**；**TCP 帧头统一网络字节序（大端）**；Protobuf 按其标准 wire format（varint 小端基 128）。所有 CRC 统一使用 **CRC32C（Castagnoli）**，初始值/多项式与标准 CRC32C 一致，软件实现与硬件指令结果需测试验证。未列出的保留字段必须写 0，读取时忽略但不得依赖其值。

## 1. Page 与 Slotted Page 布局

Page 固定大小 **16384 字节**。校验和覆盖 `PageHeader` 除 checksum 字段外（0..27 与 32..16383）。

### 1.1 PageHeader（32 B，偏移从 0 开始，小端）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 8 | `page_id` | `PageId` 数值 `(file_id<<32)|page_no` |
| 8 | 8 | `page_lsn` | 最近修改对应的 WAL LSN；redo 幂等依据 |
| 16 | 2 | `page_type` | 1=Data, 2=BTreeLeaf, 3=BTreeInternal, 4=Meta, 5=FreeList, 6=System |
| 18 | 2 | `flags` | bit0 dirty 仅内存含义不持久化；bit1 compacted 等；持久化保留 0 |
| 20 | 2 | `slot_count` | slot directory 项数 |
| 22 | 2 | `free_space_offset` | 记录区起始偏移（最低地址）；空闲区为 `[32 + slot_count*8, free_space_offset)` |
| 24 | 1 | `format_version` | 当前 1 |
| 25 | 3 | `reserved` | 写 0 |
| 28 | 4 | `checksum` | CRC32C(header[0..27] + page[32..16383]) |

### 1.2 Slot（8 B，位于 32 之后连续排列）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 2 | `offset` | 记录数据在页内的字节偏移 |
| 2 | 2 | `length` | 记录字节长度（含 RecordHeader） |
| 4 | 2 | `flags` | bit0=deleted；其余保留 |
| 6 | 2 | `reserved` | 写 0 |

- `RID = {page_id: u64, slot_id: u32}`，`slot_id` 为 0-based slot directory 下标；`slot_id` 不得指向 slot_count 之外。
- 记录区从页尾向低地址增长；插入空间不足时 compact：按 offset 顺序从页尾重新紧凑，保持 slot_id 不变并更新 offset。记录最大长度建议 ≤ 8192 B，超限返回 `kRecordTooLarge`。

## 2. Record / Tuple 布局（行存）

每个元组版本 = 32 B `RecordHeader` + 行数据（MVCC header 见下）。

### 2.1 RecordHeader（32 B，小端）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 8 | `begin_ts` | 版本创建 CommitTs |
| 8 | 8 | `end_ts` | 被覆盖 CommitTs；0 表示当前版本 |
| 16 | 8 | `prev_version_page_id` | 旧版本 PageId；无旧版本为 0 |
| 24 | 4 | `prev_version_slot_id` | 旧版本 slot_id |
| 28 | 4 | `flags` | bit0=deleted/tombstone；其余保留 |

### 2.2 行数据（Row Payload）

按 `Schema` 列顺序编码：

`null_bitmap[ceil(num_cols/8)]` + 固定长度列值（按 schema 顺序仅非 NULL 固定列）+ 变长列（按 schema 顺序，仅非 NULL 变长列：`u32 length + bytes[length]`）。

固定类型编码：`BOOL` 1 B（0/1）；`INT32` 4 B 小端二进制补码；`INT64` 8 B；`FLOAT`/`DOUBLE` IEEE-754 小端 4/8 B；`VARCHAR` 变长 UTF-8 字节（长度上限由列定义约束）；`DECIMAL` 第一版可用 INT64 定点（scale 存 schema），后续扩展。NULL 位为 1 时不编码该列值。行刷新/更新必须生成新版本记录，不原地覆盖旧版本。

## 3. 索引布局（B+Tree 页）

B+Tree 页在 `PageHeader`(32 B) 后紧跟 `BTreePageHeader`(24 B)：

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 32(页内 0) | 1 | `is_leaf` | 1 叶，0 内部 |
| 33 | 1 | `level` | 叶为 0，根层最大（可选调试） |
| 34 | 2 | `key_count` | 条目数（内部页含分隔键数量） |
| 36 | 2 | `reserved` | 0 |
| 38 | 2 | `reserved2` | 0 |
| 40(页内 8) | 8 | `prev_leaf_page_id` | 叶节点前驱，无则 0 |
| 48(页内 16) | 8 | `next_leaf_page_id` | 叶节点后继，无则 0 |
| 56 起 | 变长 | 条目区 | 见下 |

### 3.1 条目格式

**索引键 bytes**：`key_bytes` = 规范化编码（按列类型保序编码，变长字符串原字节、长度信息由结构提供；比较使用显式 `KeyComparator` 字节字典序 + 类型规则，文档统一为字典序）。`key_len` 为 `key_bytes` 长度（u16，上限 4096 B；过长返回 `kRecordTooLarge`/不支持）。

**Leaf Entry（页内从 56 起，每条按 `entry_len` 连续）**：

| Size | 字段 |
|---|---|
| 2 | `key_len` |
| 2 | `flags`（bit0=reserved/tombstone 预留） |
| 8 | `begin_ts`（版本时间戳；非 MVCC 索引填 0） |
| 8 | `page_id`（指向 Tuple Version 的 PageId） |
| 4 | `slot_id` |
| 4 | `reserved` |
| key_len | `key_bytes` |

共 28 + key_len 字节。条目排序：`(key_bytes 升序, begin_ts 降序, page_id 升序, slot_id 升序)`。

**Internal Entry**：页头后先放 `child[0]` 作为 8 B `first_child_page_id`；随后对 `i = 0..key_count-1` 连续存放：

| Size | 字段 |
|---|---|
| 8 | `child_page_id`（键区间右子节点 `child[i+1]`） |
| 2 | `key_len` |
| 6 | reserved（写 0） |
| key_len | `key_bytes`（分隔键） |

语义：`child[i]` 覆盖键 < `key_i`，`child[key_count]` 覆盖键 ≥ `key_{key_count-1}`；内部页查找对其 `key_i` 有序。实现可用独立数组/偏移优化，但持久化布局/顺序不可歧义；每页可容纳条目上限由空间检查决定。

## 4. WAL 记录与段格式

### 4.1 WAL 段文件头（32 B）

| Offset | Size | 字段 |
|---|---|---|
| 0 | 4 | magic `0x4D444257` ("MDBW" 小端约定数值) |
| 4 | 2 | version = 1 |
| 6 | 2 | reserved |
| 8 | 4 | shard_id |
| 12 | 8 | start_lsn（该段第一条记录的 LSN） |
| 20 | 8 | reserved |
| 28 | 4 | header_crc（前 28 字节 CRC32C） |

Segment 文件命名：`wal_<shard_id>_<start_lsn>.wal`，最大 64 MiB 可配。

### 4.2 WAL Record Header（48 B，小端）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | `magic` | `0x4D444C57`（固定记录 magic，解析校验） |
| 4 | 2 | `version` | 1 |
| 6 | 2 | `record_type` | 1=PAGE_WRITE, 2=APPLY_COMMIT, 3=CHECKPOINT_BEGIN, 4=CHECKPOINT_END, 5=META_UPDATE |
| 8 | 8 | `lsn` | 全局单调 LSN |
| 16 | 8 | `raft_index` | 所属 apply 的 Raft index；非 apply 记录 0 |
| 24 | 8 | `raft_term` | 所属 term；无则 0 |
| 32 | 8 | `page_id` | PAGE_WRITE 目标页；其他为 0 |
| 40 | 4 | `payload_len` | 后续 payload 字节数 |
| 44 | 4 | `crc32c` | CRC32C(header[0..43] + payload[0..payload_len-1]) |

**Payload**：

- `PAGE_WRITE`：`offset_in_page: u32` + `redo_bytes[payload_len-4]`（直接写入页内该偏移后的字节；page_lsn 更新为记录 lsn；生理日志由 apply 生成）。
- `APPLY_COMMIT`：`payload_len = 0`；表示其 `raft_index/raft_term` 的本地 WAL 修改完整结束，是恢复时 `applied_index` 的提交边界。
- `CHECKPOINT_BEGIN` / `CHECKPOINT_END`：payload 为 `CheckpointMeta`：`checkpoint_lsn: u64`、`applied_index: u64`、`schema_version: u64`、`reserved: u64`（32 B）。
- `META_UPDATE`：载荷为固定 meta 变更（如 root page/work dir 信息），格式由 meta 版本定义，包含 `key u32 + len u32 + bytes` 列表，仅用于 checkpoint/meta 页信息，不参与普通事务提交语义。

**Apply 原子批次约定**：一个 Raft index 的全部 `PAGE_WRITE` 记录后跟一条 `APPLY_COMMIT` 记录；这些记录在 WAL 中连续，并以 `APPLY_COMMIT` 的 lsn 为完成边界。恢复扫描只承认最后完整 CRC 的 `APPLY_COMMIT` 之前的记录组；尾部不完整/无 APPLY_COMMIT 的记录不得用于重做页（对应脏页必须在批次刷盘前等待该 APPLY_COMMIT 持久化，见 09 文档）。段头 CRC 校验失败视为整段不可用（若为最后一段且无有效记录则截断/报错；若含已确认记录则进入不可用告警，按恢复策略处理）。

## 5. Raft 日志格式

### 5.1 段文件头（16 B）

`magic(4: "MDRA") | version(u16=1) | reserved(u16) | shard_id(u32) | start_index(u64)`；段名 `log_<start_index>.seg`，单段上限 64 MiB 可配。

### 5.2 Log Entry 记录（44 B header + payload）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | `magic` | "MDRE" 固定常量 |
| 4 | 2 | `version` | 1 |
| 6 | 2 | `entry_type` | 1=NORMAL, 2=NOOP, 3=CONFIG, 4=SNAPSHOT_POINTER |
| 8 | 4 | `flags` | 保留 0 |
| 12 | 4 | `payload_len` | payload 字节数（上限如 8 MiB，可配；超限由上层事务限制） |
| 16 | 8 | `index` | RaftIndex，必须连续递增 |
| 24 | 8 | `term` | RaftTerm |
| 32 | 8 | `command_id` | 命令幂等 ID（0 表示无/NOOP） |
| 40 | 4 | `crc32c` | 覆盖 bytes 0..39 + payload |
| 44 | payload_len | `payload` | 命令编码（Protobuf `ReplicatedCommand` 或 NOOP 空） |

- 记录必须按 index 严格连续（`next.index = prev.index + 1`）；启动扫描遇到 CRC 错/截断/不连续时，若位于尾部且超出已知提交/快照范围则截断；否则致命错误。
- `log[0]` 为空/snapshot prev 语义：`Get(index)` 对已被快照截断的 index 返回 `kNotFound`；Leader 用 snapshot 转发/安装。

## 6. Raft Stable Meta 与 Snapshot 元数据

### 6.1 `raft_meta`（40 B，小端，写入走临时+fsync+rename 或双槽）

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | `magic` | `"MDRM"`（固定 4 字节标识） |
| 4 | 2 | `version` | 1 |
| 6 | 2 | `flags` | 保留写 0 |
| 8 | 8 | `current_term` | 当前任期 |
| 16 | 4 | `voted_for` | NodeId；0 表示未投票 |
| 20 | 8 | `snapshot_index` | 已持久快照的最后索引 |
| 28 | 8 | `snapshot_term` | 快照最后任期 |
| 36 | 4 | `crc32c` | 覆盖 bytes 0..35 |

总长度 40 字节。所有 Raft 节点实现必须按本表读写，禁止直接映射结构体。

### 6.2 Snapshot 目录与元数据

目录结构：`snapshot/snapshot_<last_included_index>/`，包含：

- `meta.bin`（如下）；
- 数据页镜像/checkpoint 文件（由 SnapshotManager 生成，文件清单在 meta 中）；
- `files/` 下数据文件与必要元数据；
- `CURRENT` 文本/二进制指针（父目录）指向最后有效 snapshot 名；切换采用写临时 `CURRENT.tmp` + fsync + rename + dir fsync。

`meta.bin` 固定头（64 B）+ 文件清单：

| Offset | Size | 字段 |
|---|---|---|
| 0 | 4 | magic "MDSM" |
| 4 | 2 | version = 1 |
| 6 | 2 | flags |
| 8 | 8 | `last_included_index` |
| 16 | 8 | `last_included_term` |
| 24 | 8 | `applied_index`（应等于 last_included_index） |
| 32 | 8 | `checkpoint_lsn` |
| 40 | 8 | `schema_version` |
| 48 | 4 | `file_count` |
| 52 | 4 | `manifest_len` |
| 56 | 4 | `overall_crc32c`（覆盖 header[0..55] + manifest） |
| 60 | 4 | reserved |
| 64 | manifest | 每项：`name_len u16 | name UTF-8 | file_size u64 | file_crc32c u32`（name 不能含路径穿越字符；仅相对 files/ 下文件名） |

## 7. TCP 消息分帧（大端网络字节序）

固定 **24 B 头**：

| Offset | Size | 字段 | 说明 |
|---|---|---|---|
| 0 | 4 | `magic` | `0x4D444231` ("MDB1") |
| 4 | 1 | `version` | 1 |
| 5 | 1 | `flags` | bit0 压缩（第一版必须 0），其他保留 |
| 6 | 2 | `msg_type` | 服务/方法路由 ID（Protobuf Service 枚举常量） |
| 8 | 4 | `length` | payload 长度，0..64 MiB（可配上限） |
| 12 | 8 | `request_id` | 连接内请求 ID；响应回带；0 可用于无响应/通知（保留） |
| 20 | 4 | `checksum` | CRC32C(header[0..19] + payload) |
| 24 | N | `payload` | Protobuf 序列化消息 |

- 帧尾无额外填充；半包/粘包按长度解析；读取时先检查 magic/version/flags/length 上限，CRC 校验失败关闭连接；`msg_type=0` 保留。`request_id` 由客户端连接内单调递增（u64），服务端响应必须携带相同 `request_id`；超时后迟到响应按 tombstone 丢弃。
- 大 Snapshot RPC 使用应用层分块（每块消息 payload ≤ 1 MiB 建议值），由 Protobuf 字段 `offset/done/total_size/checksum` 组织；不以扩大单帧到超大值作为流式方案。

## 8. Protobuf 消息（`proto/`）

`package minidb.rpc.v1;` 所有 RPC 请求/响应使用独立消息；版本演进规则：新增字段用新 field number，废弃字段标 `reserved` 不重用，不修改已有字段类型/语义；枚举新增只追加；必填逻辑在应用层校验（proto3 无 required）。

### 8.1 公共

```proto
syntax = "proto3";
package minidb.rpc.v1;

message StatusProto {
  uint32 code = 1;          // minidb::common::ErrorCode
  string message = 2;
  bool retryable = 3;
  uint64 leader_hint = 4;   // 可选 NodeId（NotLeader 时）
  uint64 leader_term = 5;
}

message Endpoint { string host = 1; uint32 port = 2; }
message TxnContextProto {
  uint64 txn_id = 1;
  uint32 shard_id = 2;
  uint32 isolation = 3;
  uint64 statement_read_ts = 4; // 0=未获取
  bool has_read_ts = 5;
  bool auto_commit = 6;
}
message ReadIndexResponse { StatusProto status = 1; uint64 read_ts = 2; uint64 term = 3; }
message RowBatch { repeated bytes rows = 1; bool eos = 2; uint64 rows_count = 3; }
```

### 8.2 StorageService

```proto
service StorageService {
  rpc ReadIndex(ReadIndexRequest) returns (ReadIndexResponse);
  rpc BeginTxn(BeginTxnRequest) returns (BeginTxnResponse);
  rpc ExecuteFragment(ExecuteFragmentRequest) returns (stream RowBatch);
  rpc CommitTxn(CommitTxnRequest) returns (CommitTxnResponse);
  rpc AbortTxn(AbortTxnRequest) returns (AbortTxnResponse);
  rpc GetTxnStatus(GetTxnStatusRequest) returns (GetTxnStatusResponse);
  rpc CancelQuery(CancelQueryRequest) returns (CancelQueryResponse);
  rpc GetShardStatus(GetShardStatusRequest) returns (GetShardStatusResponse);
}
message ReadIndexRequest {
  uint32 shard_id = 1;
  uint64 request_timeout_ms = 2;
  uint64 config_version = 3;
}
message BeginTxnRequest {
  uint32 shard_id = 1;
  uint32 isolation = 2;
  uint64 client_request_id = 3; // 幂等键
}
message BeginTxnResponse {
  StatusProto status = 1;
  uint64 txn_id = 2;
  uint32 leader_node_id = 3;
  uint64 leader_term = 4;
}
message ExecuteFragmentRequest {
  uint64 query_id = 1;
  uint32 shard_id = 2;
  uint64 schema_version = 3;
  TxnContextProto txn = 4;
  bytes physical_plan = 5;        // Protobuf 编码的 PhysicalPlan
  repeated bytes params = 6;
  uint64 deadline_epoch_ms = 7;   // 客户端相对/绝对截止时间约定见协议注释
  uint64 client_request_id = 8;
}
message CommitTxnRequest {
  uint32 shard_id = 1;
  uint64 txn_id = 2;
  uint64 client_request_id = 3;   // 幂等键
}
message CommitTxnResponse {
  StatusProto status = 1;
  uint64 commit_ts = 2;
  uint64 raft_index = 3;
  uint64 raft_term = 4;
}
message AbortTxnRequest { uint32 shard_id = 1; uint64 txn_id = 2; string reason = 3; }
message AbortTxnResponse { StatusProto status = 1; }
message GetTxnStatusRequest { uint32 shard_id = 1; uint64 txn_id = 2; }
message GetTxnStatusResponse { StatusProto status = 1; uint32 state = 2; uint64 commit_ts = 3; }
message CancelQueryRequest { uint64 query_id = 1; uint32 shard_id = 2; }
message CancelQueryResponse { StatusProto status = 1; }
message GetShardStatusRequest { uint32 shard_id = 1; }
message GetShardStatusResponse {
  StatusProto status = 1;
  uint32 role = 2;
  uint64 term = 3;
  uint32 leader_node_id = 4;
  uint64 commit_index = 5;
  uint64 applied_index = 6;
  uint64 last_log_index = 7;
  uint64 snapshot_index = 8;
  uint32 config_version = 9;
}
```

### 8.3 AdminService / RaftService

```proto
service AdminService {
  rpc Health(HealthRequest) returns (HealthResponse);
  rpc GetClusterView(GetClusterViewRequest) returns (GetClusterViewResponse);
  rpc GetShardLeader(GetShardLeaderRequest) returns (GetShardLeaderResponse);
}
message HealthRequest { uint32 node_id = 1; }
message HealthResponse {
  StatusProto status = 1;
  uint32 node_id = 2;
  uint64 config_version = 3;
  repeated uint32 hosted_shards = 4;
  repeated ShardLeaderHint leaders = 5;
  bool ready = 6;
}
message ShardLeaderHint { uint32 shard_id = 1; uint32 leader_node_id = 2; uint64 term = 3; }
message GetClusterViewRequest { uint64 known_version = 1; }
message GetClusterViewResponse { StatusProto status = 1; uint64 config_version = 2; bytes cluster_view = 3; }
message GetShardLeaderRequest { uint32 shard_id = 1; }
message GetShardLeaderResponse { StatusProto status = 1; ShardLeaderHint hint = 2; }

service RaftService {
  rpc RequestVote(RequestVoteRequest) returns (RequestVoteResponse);
  rpc AppendEntries(AppendEntriesRequest) returns (AppendEntriesResponse);
  // 每个 chunk 为一次 unary RPC；done=true 的 chunk 完成安装并返回最终结果
  rpc InstallSnapshot(InstallSnapshotChunk) returns (InstallSnapshotResponse);
}
message RequestVoteRequest {
  uint64 term = 1; uint32 candidate_id = 2;
  uint64 last_log_index = 3; uint64 last_log_term = 4;
  bool pre_vote = 5; uint32 shard_id = 6;
}
message RequestVoteResponse {
  StatusProto status = 1; uint64 term = 2; bool vote_granted = 3;
}
message AppendEntriesRequest {
  uint64 term = 1; uint32 leader_id = 2; uint32 shard_id = 3;
  uint64 prev_log_index = 4; uint64 prev_log_term = 5;
  repeated RaftEntryProto entries = 6; uint64 leader_commit = 7;
}
message RaftEntryProto {
  uint64 index = 1; uint64 term = 2; uint32 type = 3;
  uint64 command_id = 4; bytes payload = 5;
}
message AppendEntriesResponse {
  StatusProto status = 1; uint64 term = 2; bool success = 3;
  uint64 match_index = 4; uint64 conflict_index = 5; uint64 conflict_term = 6;
}
message InstallSnapshotChunk {
  uint64 term = 1; uint32 leader_id = 2; uint32 shard_id = 3;
  uint64 last_included_index = 4; uint64 last_included_term = 5;
  uint64 offset = 6; bytes data = 7; bool done = 8;
  uint64 total_size = 9; uint32 chunk_crc = 10;
}
message InstallSnapshotResponse { StatusProto status = 1; uint64 term = 2; bool installed = 3; }
```

**流式响应在帧层的映射**：`StorageService.ExecuteFragment` 使用服务端推送流：Client 发送一个 `ExecuteFragmentRequest` 帧（`request_id=R`）；Server 在同一连接上回发 1..N 个 `RowBatch` 响应帧，全部携带 `request_id=R` 与同一 `msg_type`；每个 `RowBatch` 由流控窗口限制大小（如 64 KiB–1 MiB 可配），`eos=true` 结束流并作为最终响应；客户端取消时发送 `CancelQuery`（新请求 ID），服务端在有限时间内发送 `eos=true`/错误响应结束该 `request_id` 流。任何 `request_id` 允许多个响应帧（仅流式方法）；非流式方法每个 `request_id` 恰好一个响应帧。`InstallSnapshot` 采用多个 unary chunk RPC（客户端串联或以有限并发按 offset 顺序发送，服务端按 `shard_id+last_included_index+offset` 重组；`done=true` 的 chunk 返回最终安装结果，失败可重传或重启安装）。所有 response 的第一字段 `status` 携带业务错误，网络层错误使用帧/连接错误不混入业务 Status（除明确的 transport 错误映射）。Protobuf 消息中不包含明文密码/密钥。

## 9. 版本兼容与校验规则汇总

| 格式 | 版本字段 | 不兼容处理 | 校验 |
|---|---|---|---|
| Page | format_version=1 | 拒绝加载未知版本（只读工具可支持） | PageHeader CRC32C |
| WAL record/segment | version=1 | 拒绝启动/报不可恢复 | 每条记录 CRC32C + segment header CRC |
| Raft log | version=1 | 拒绝/尾部截断规则 | 每条记录 CRC32C |
| Raft meta | version=1 + CRC | 双槽/原子写，校验失败回退/报错 | CRC32C |
| Snapshot meta | version=1 + CRC | 校验失败不安装、回退旧 snapshot | header+manifest CRC + 文件 CRC |
| TCP frame | version=1 | 返回 `UNSUPPORTED_VERSION` 并断开 | magic + length 限制 + CRC32C |
| Protobuf | 字段编号演进 | 保留字段、未知字段按 Protobuf 规则忽略 | 由帧 CRC 与消息校验（enum/范围校验） |

字节序/对齐：所有磁盘固定结构按文中偏移逐字节读写，不直接 `reinterpret_cast` 结构体；如定义 struct 必须 `static_assert(sizeof)` 且仅在已确认端序/打包（`#pragma pack` 不推荐，统一显式序列化）。字符串长度均为字节数（UTF-8 不拆分多字节字符需由上层校验）；数组/记录数量/长度均需上限检查防止恶意输入溢出。
