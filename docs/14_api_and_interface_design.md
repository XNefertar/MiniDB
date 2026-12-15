# 核心 API 与接口设计

> 本文件只定义接口与类声明（接近真实可编译的 C++20 头文件形态），不包含函数实现。所有实现细节、错误码、格式与语义以专题文档为准。命名空间根为 `minidb`，子命名空间按模块：`common`, `storage`, `catalog`, `sql`, `tx`, `network`, `raft`, `repl`, `sharding`, `coordinator`, `node`。

## 1. Common 基础类型

```cpp
namespace minidb::common {

class Status {
 public:
  static Status Ok();
  static Status InvalidArgument(std::string message);
  static Status IOError(std::string message, int system_errno = 0);
  static Status NotFound(std::string message);

  bool ok() const noexcept;
  ErrorCode code() const noexcept;
  std::string_view message() const noexcept;
  int system_errno() const noexcept;

 private:
  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
  int system_errno_{0};
};

template <class T>
class Result {
 public:
  Result(T value);                 // NOLINT(google-explicit-constructor) 按需
  Result(Status status);           // 仅 !ok
  bool ok() const noexcept;
  T& value() &;
  const T& value() const&;
  T&& value() &&;
  const Status& status() const&;
  Status&& status() &&;
};

using PageIdValue = uint64_t;
struct PageId {
  PageIdValue value{0};
  uint32_t file_id() const noexcept;
  uint32_t page_no() const noexcept;
  bool valid() const noexcept;
  static PageId Make(uint32_t file_id, uint32_t page_no) noexcept;
  bool operator==(const PageId&) const = default;
};

using LSN = uint64_t;
using FrameId = uint32_t;
using ShardId = uint32_t;
using NodeId = uint32_t;
using PartitionId = uint32_t;
using RaftTerm = uint64_t;
using RaftIndex = uint64_t;
using CommitTs = uint64_t;
using ReadTs = uint64_t;
using TxnId = uint64_t;
using TableId = uint64_t;
using IndexId = uint64_t;

struct RID {
  PageId page_id;
  uint32_t slot_id{0};
  bool operator==(const RID&) const = default;
};

class Clock {
 public:
  virtual ~Clock() = default;
  virtual uint64_t NowMicros() const = 0;
  virtual int64_t SteadyMicros() const = 0;
};

}  // namespace minidb::common
```

## 2. Storage Engine 接口

```cpp
namespace minidb::storage {

enum class PageType : uint16_t {
  kData = 1, kBTreeLeaf = 2, kBTreeInternal = 3, kMeta = 4,
  kFreeList = 5, kSystem = 6,
};
enum class PageLatchMode : uint8_t { kNone, kShared, kExclusive };

class Page {
 public:
  static constexpr size_t kPageSize = 16 * 1024;
  std::span<uint8_t> Data() noexcept;
  std::span<const uint8_t> Data() const noexcept;
  PageHeader& Header() noexcept;
  const PageHeader& Header() const noexcept;
  uint64_t PageLsn() const noexcept;
  void SetPageLsn(LSN lsn) noexcept;
  uint32_t Checksum() const noexcept;
};

class DiskManager {
 public:
  virtual ~DiskManager() = default;
  virtual Result<Page> ReadPage(PageId id) = 0;
  virtual Status WritePage(PageId id, const Page& page) = 0;
  virtual Result<PageId> AllocatePage() = 0;
  virtual Status FreePage(PageId id) = 0;
  virtual Status SyncFile(uint32_t file_id) = 0;
  virtual Status SyncAll() = 0;
  virtual Result<PageIdStats> Stats() const = 0;
};

class PageGuard {
 public:
  PageGuard() noexcept = default;
  PageGuard(BufferPoolManager* bpm, FrameId frame, PageLatchMode mode) noexcept;
  PageGuard(PageGuard&& other) noexcept;
  PageGuard& operator=(PageGuard&& other) noexcept;
  PageGuard(const PageGuard&) = delete;
  PageGuard& operator=(const PageGuard&) = delete;
  ~PageGuard();  // unlock latch -> unpin

  Page* GetPage() noexcept;
  const Page* GetPage() const noexcept;
  PageLatchMode Mode() const noexcept;
  explicit operator bool() const noexcept;
  void Drop() noexcept;

 private:
  BufferPoolManager* bpm_{nullptr};
  FrameId frame_{kInvalidFrameId};
  PageLatchMode mode_{PageLatchMode::kNone};
  bool held_{false};
};

class BufferPoolManager {
 public:
  BufferPoolManager(size_t num_frames, DiskManager* disk, WALManager* wal);
  ~BufferPoolManager();
  Result<PageGuard> FetchPage(PageId id, PageLatchMode mode = PageLatchMode::kShared);
  Result<PageGuard> NewPage(PageId* out_id, PageLatchMode mode = PageLatchMode::kExclusive);
  Status FlushPage(PageId id);
  Status FlushAll();
  Result<PageId> EvictOne(bool flush_dirty);
  BufferPoolStats Stats() const;
  // 非拷贝/移动；线程安全接口
};

class TableHeap {
 public:
  Result<RID> InsertTuple(const Tuple& tuple);
  Result<std::optional<Tuple>> GetTuple(RID rid) const;
  Status DeleteTuple(RID rid);
  Result<TableIterator> BeginScan();
  explicit TableHeap(BufferPoolManager* bpm, PageId first_page_id);
};

class BPlusTree {
 public:
  BPlusTree(BufferPoolManager* bpm, PageId root_page_id);
  Result<std::optional<RID>> Search(const IndexKey& key) const;
  Status Insert(const IndexKey& key, RID rid);
  Status Erase(const IndexKey& key, RID rid);
  Result<BTreeIterator> BeginScan(const std::optional<IndexKey>& lower,
                                  const std::optional<IndexKey>& upper) const;
  PageId RootPageId() const;
};

class BTreeIterator {
 public:
  Result<std::pair<IndexKey, RID>> Next();
  bool Valid() const noexcept;
  // 不可拷贝；移动构造；析构释放 PageGuard
};

class WALManager {
 public:
  Result<LSN> Append(const WalRecord& record);
  Status FlushUpTo(LSN lsn);
  LSN FlushedLsn() const noexcept;
  Status Checkpoint();
  Status TruncateBefore(LSN checkpoint_lsn);
};

class RecoveryManager {
 public:
  Result<RecoveryState> Recover();  // 读取 checkpoint + 重做 WAL，返回 applied_index 等
  Status RedoIndex(RaftIndex index, RaftTerm term, const std::vector<WalRecord>& records);
};

}  // namespace minidb::storage
```

## 3. Catalog 接口

```cpp
namespace minidb::catalog {

struct ColumnInfo {
  std::string name;
  DataType type;
  bool nullable{true};
  uint16_t max_length{0};
};
struct IndexInfo {
  IndexId index_id{0};
  TableId table_id{0};
  std::vector<uint32_t> key_columns;
  bool unique{false};
  PageId root_page_id;
};
struct TableInfo {
  TableId table_id{0};
  std::string name;
  Schema schema;
  std::vector<uint32_t> shard_key_columns;
  std::vector<IndexInfo> indexes;
};
struct CatalogSnapshot {
  uint64_t schema_version{0};
  std::unordered_map<std::string, TableInfo> tables_by_name;
  std::unordered_map<TableId, TableInfo> tables_by_id;
  const TableInfo* FindTable(std::string_view name) const;
  const TableInfo* FindTable(TableId id) const;
};

class Catalog {
 public:
  Result<std::shared_ptr<const CatalogSnapshot>> GetSnapshot() const;
  Result<CreateTableResult> CreateTable(const CreateTableSpec& spec);
  Result<IndexId> CreateIndex(const CreateIndexSpec& spec);
  Status DropTable(TableId table_id);
  Result<TableInfo> GetTable(TableId table_id) const;
};

class MetaCatalogService {
 public:
  Result<std::shared_ptr<const CatalogSnapshot>> LoadSnapshot();
  Result<DdlResult> ProposeDdl(const DdlCommand& command);
};

}  // namespace minidb::catalog
```

## 4. SQL 编译与执行接口

```cpp
namespace minidb::sql {

class Parser {
 public:
  Result<std::unique_ptr<Statement>> Parse(std::string_view sql);
};

class Binder {
 public:
  Binder(std::shared_ptr<const catalog::CatalogSnapshot> catalog);
  Result<BoundStatement> Bind(const Statement& statement);
};

class Optimizer {
 public:
  Optimizer(const CatalogSnapshotProvider& catalog, const StatisticsProvider& stats);
  Result<std::unique_ptr<LogicalPlanNode>> CreateInitialPlan(const BoundStatement& bound);
  Result<std::unique_ptr<PhysicalPlanNode>> OptimizeAndPlan(LogicalPlanNode& logical);
};

struct ExecutorContext {
  tx::TxnContext* txn{nullptr};
  std::shared_ptr<const catalog::CatalogSnapshot> catalog;
  ShardId shard_id{0};
  std::optional<CommitTs> read_ts;
  QueryId query_id{0};
  int64_t deadline_steady_micros{0};
  CancellationToken cancel;
  std::vector<Value> params;
};

class AbstractExecutor {
 public:
  explicit AbstractExecutor(ExecutorContext* ctx) : ctx_(ctx) {}
  virtual ~AbstractExecutor() = default;
  virtual void Init() = 0;
  // 返回 nullopt 表示执行完成（EndOfStream）；错误通过 Status 返回
  virtual Result<std::optional<Tuple>> Next(ExecutorContext* ctx,
                                            const Tuple* input = nullptr) = 0;
  virtual const Schema& GetOutputSchema() const = 0;

 protected:
  ExecutorContext* ctx_;
};

Result<std::unique_ptr<AbstractExecutor>> CreateExecutor(const PhysicalPlanNode& plan,
                                                         ExecutorContext* ctx);

class LocalExecutor {
 public:
  explicit LocalExecutor(node::ShardRuntime* shard);
  Result<RowStream> ExecuteFragment(ExecutorContext* ctx, const PhysicalPlanNode& fragment);
};

}  // namespace minidb::sql
```

## 5. Transaction / MVCC 接口

```cpp
namespace minidb::tx {

enum class IsolationLevel : uint8_t { kReadCommitted, kRepeatableRead, kSerializable };
enum class TxnState : uint8_t { kActive, kCommitting, kCommitted, kAborting, kAborted };
enum class LockMode : uint8_t { kShared, kExclusive };

struct TxnContext {
  TxnId txn_id{0};
  ShardId shard_id{0};
  IsolationLevel isolation{IsolationLevel::kReadCommitted};
  std::optional<CommitTs> statement_read_ts;
  bool auto_commit{false};
};
struct LockTag {
  TableId table_id;
  std::string encoded_key;
  bool table_level{false};
};
struct LockHandle {
  LockTag tag;
  LockMode mode;
  TxnId txn_id;
};
struct CommitResult {
  CommitTs commit_ts{0};
  RaftIndex raft_index{0};
  RaftTerm raft_term{0};
};

class TransactionManager {
 public:
  Result<TxnHandle> Begin(IsolationLevel isolation);
  Result<LockHandle> AcquireLock(TxnId txn, const LockTag& tag, LockMode mode,
                                 std::chrono::milliseconds timeout);
  Result<CommitTs> AcquireStatementSnapshot(TxnId txn); // ReadIndex + wait applied
  Status StageWrite(TxnId txn, const WriteOp& op);
  Result<CommitResult> Commit(TxnId txn);
  Status Abort(TxnId txn, std::string_view reason);
  Result<TxnStatusInfo> GetStatus(TxnId txn) const;
  void OnLeadershipLost(RaftTerm new_term_or_zero);
};

class LockManager {
 public:
  Result<LockHandle> Lock(TxnId txn, const LockTag& tag, LockMode mode,
                          std::chrono::milliseconds timeout);
  void Unlock(const LockHandle& handle);
  void UnlockAll(TxnId txn);
};

class MVCCManager {
 public:
  Result<std::optional<Tuple>> ReadVisible(const ReadContext& ctx, TableId table,
                                           const EncodedKey& key, ReadTs read_ts);
  Result<std::vector<Tuple>> ScanVisible(const ReadContext& ctx, TableId table,
                                         const ScanBounds& bounds, ReadTs read_ts);
  Result<RID> ApplyVersion(ApplyContext& actx, const VersionWrite& write, CommitTs commit_ts);
  Status CollectGarbage(CommitTs oldest_active_ts, const std::vector<RID>& candidates);
};

class ITransactionCoordinator {  // 预留跨分片 2PC
 public:
  virtual ~ITransactionCoordinator() = default;
  virtual Result<GlobalTxnId> BeginGlobal() = 0;
  virtual Status Prepare(const GlobalTxnId& id, ShardId shard, const WriteSet& writes) = 0;
  virtual Status Commit(const GlobalTxnId& id, CommitTs global_ts) = 0;
  virtual Status Abort(const GlobalTxnId& id) = 0;
};

}  // namespace minidb::tx
```

## 6. Raft 与 StateMachine 接口

```cpp
namespace minidb::raft {

enum class RaftRole : uint8_t { kFollower, kCandidate, kLeader };
enum class EntryType : uint16_t { kNormal = 1, kNoOp = 2, kConfig = 3 };

struct LogEntry {
  RaftIndex index{0};
  RaftTerm term{0};
  EntryType type{EntryType::kNormal};
  uint64_t command_id{0};
  std::string payload;
};

struct RaftConfig {
  NodeId node_id{0};
  ShardId shard_id{0};
  std::vector<NodeId> peers;
  std::chrono::milliseconds heartbeat_interval{100};
  std::chrono::milliseconds election_timeout_min{300};
  std::chrono::milliseconds election_timeout_max{600};
  bool enable_prevote{true};
  bool enable_check_quorum{false};
};

struct SnapshotMeta {
  RaftIndex last_included_index{0};
  RaftTerm last_included_term{0};
  uint64_t checksum{0};
};

class IStateMachine {
 public:
  virtual ~IStateMachine() = default;
  virtual Status Apply(RaftIndex index, RaftTerm term, std::string_view command) = 0;
  virtual Result<SnapshotData> TakeSnapshot() = 0;
  virtual Status RestoreSnapshot(const SnapshotData& snapshot) = 0;
  virtual RaftIndex AppliedIndex() const = 0;
};

class RaftTransport {
 public:
  virtual ~RaftTransport() = default;
  virtual void SendRequestVote(NodeId peer, const RequestVoteRequest& req,
                               std::function<void(Result<RequestVoteResponse>)> cb) = 0;
  virtual void SendAppendEntries(NodeId peer, const AppendEntriesRequest& req,
                                 std::function<void(Result<AppendEntriesResponse>)> cb) = 0;
  virtual void SendInstallSnapshot(NodeId peer, const InstallSnapshotRequest& req,
                                   std::function<void(Result<InstallSnapshotResponse>)> cb) = 0;
};

class RaftLogStore {
 public:
  Result<LogEntry> Get(RaftIndex index) const;
  Result<std::vector<LogEntry>> GetRange(RaftIndex from, size_t max_count, size_t max_bytes) const;
  Status Append(const std::vector<LogEntry>& entries);
  Status TruncateSuffix(RaftIndex from_index);
  Status Flush();
  RaftIndex LastIndex() const noexcept;
  RaftTerm LastTerm() const noexcept;
  Status CompactBefore(RaftIndex index);  // snapshot 后截断
};

struct ProposedEntry {
  RaftIndex index{0};
  RaftTerm term{0};
};
struct AppliedEntry {
  RaftIndex index{0};
  RaftTerm term{0};
};

class RaftNode {
 public:
  RaftNode(const RaftConfig& config, RaftLogStore* log, RaftStableStore* stable,
           IStateMachine* state_machine, RaftTransport* transport);
  ~RaftNode();
  Status Start();
  Status Stop();

  // 成功返回表示条目已被 Leader 本地接受并持久化（尚未提交）；
  // 调用方通过 WaitCommitted 等待多数派提交并本地 apply 完成。
  Result<ProposedEntry> Propose(const Command& command,
                                std::optional<uint64_t> command_id = {});
  Result<AppliedEntry> WaitCommitted(const ProposedEntry& entry,
                                     std::chrono::milliseconds timeout);
  Result<ReadTs> ReadIndex(std::chrono::milliseconds timeout);
  Result<SnapshotData> TakeSnapshot();
  Result<RaftStatus> Status() const;

  // RPC handlers（由 RaftService 调用；线程安全，回投事件队列）
  RequestVoteResponse HandleRequestVote(const RequestVoteRequest& req);
  AppendEntriesResponse HandleAppendEntries(const AppendEntriesRequest& req);
  InstallSnapshotResponse HandleInstallSnapshot(const InstallSnapshotRequest& req);
};

}  // namespace minidb::raft
```

## 7. StateMachine / Sharding / Distributed 接口

```cpp
namespace minidb::repl {

enum class ReplicatedCommandType : uint16_t {
  kTxnCommit = 1, kDdlApply = 2, kGc = 3, kNoOp = 4,
};

struct TxnCommitCommand {
  TxnId txn_id{0};
  // 写集按（table_id, encoded_key）确定性排序
  std::vector<TxnWrite> writes;
};

class DBStateMachine : public raft::IStateMachine {
 public:
  DBStateMachine(node::ShardRuntime* runtime);
  Status Apply(RaftIndex index, RaftTerm term, std::string_view command) override;
  Result<raft::SnapshotData> TakeSnapshot() override;
  Status RestoreSnapshot(const raft::SnapshotData& snapshot) override;
  RaftIndex AppliedIndex() const override;
  Status WaitApplied(RaftIndex index, std::chrono::milliseconds timeout);
};

}  // namespace minidb::repl

namespace minidb::sharding {

struct RoutingTable {
  uint64_t version{0};
  uint32_t num_partitions{256};
  std::vector<ShardId> partition_to_shard;
  std::unordered_map<ShardId, ShardRoute> shards;
};
struct ShardRoute {
  std::vector<NodeId> replicas;
  std::optional<NodeId> leader_hint;
  RaftTerm leader_term{0};
};
struct PredicateInfo {
  std::vector<Value> equality_keys;
  std::vector<std::vector<Value>> in_keys;
  // 预留范围/多列组合
};

class ShardRouter {
 public:
  Result<ShardId> RoutePoint(TableId table, const EncodedKey& key) const;
  Result<std::vector<ShardId>> RoutePredicate(TableId table, const PredicateInfo& pred) const;
  Result<NodeId> LeaderOf(ShardId shard, bool force_refresh = false);
  void UpdateRoutingTable(std::shared_ptr<const RoutingTable> table);
  void ReportNotLeader(ShardId shard, NodeId actual_leader, RaftTerm term);
};

}  // namespace minidb::sharding

namespace minidb::coordinator {

struct Fragment {
  uint32_t fragment_id{0};
  ShardId shard_id{0};
  sql::PhysicalPlanNode plan;
  ExchangeSpec exchange;
};
struct DistributedPlan {
  QueryId query_id{0};
  std::vector<Fragment> fragments;
  std::optional<AggregateSpec> final_aggregate;
};

class DistributedExecutor {
 public:
  explicit DistributedExecutor(sharding::ShardRouter* router, RemoteExecutorClient* client);
  Result<DistributedPlan> Plan(sql::PhysicalPlanNode plan, const sharding::RoutingTable& routing);
  Result<ResultStream> Execute(const DistributedPlan& plan, QueryContext ctx);
  Status Cancel(QueryId query_id);
};

class RemoteExecutorClient {
 public:
  virtual ~RemoteExecutorClient() = default;
  virtual Result<RowStream> ExecuteFragment(NodeId node, ShardId shard,
                                            const Fragment& fragment,
                                            const QueryContext& ctx) = 0;
  virtual Status Cancel(NodeId node, QueryId query_id) = 0;
};

}  // namespace minidb::coordinator
```

## 8. Network / Cluster / Node 顶层接口（摘要）

```cpp
namespace minidb::network {

class RpcServer {
 public:
  Status Listen(const Endpoint& endpoint);
  Status RegisterService(ServiceId id, std::shared_ptr<RpcService> service);
  Status Start();
  void Stop();
};
class RpcClient {
 public:
  Result<RpcResponse> Call(const Endpoint& endpoint, uint16_t msg_type,
                           std::string_view request_payload,
                           std::chrono::milliseconds timeout,
                           std::optional<uint64_t> idempotency_key = {});
};
class RpcDispatcher { /* Register(msg_type, handler); OnFrame(...) */ };

}  // namespace minidb::network

namespace minidb::node {

class StorageNode {
 public:
  Status Init(const ClusterConfig& config, const std::string& data_dir);
  Status Start();
  Status Stop();
  Result<ShardRuntime*> GetShard(ShardId id);
};

class ShardRuntime {
 public:
  StorageEngine* Storage();
  tx::TransactionManager* Transactions();
  sql::LocalExecutor* Executor();
  raft::RaftNode* Raft();
  repl::DBStateMachine* StateMachine();
  catalog::ShardCatalog* Catalog();
  bool IsLeader() const;
  Result<ReadTs> ReadIndex(std::chrono::milliseconds timeout);
};

}  // namespace minidb::node
```

## 9. 接口不变式与错误语义

1. 任何 `Result<T>` 错误必须返回非 `kOk` `ErrorCode`；禁止部分对象返回。`AbstractExecutor::Next` 以 `nullopt` 表示流结束，非错误。
2. `PageGuard` 移动后源对象失效；析构不抛异常；`FetchPage` 返回的 PageGuard 持有有效 pin，调用方不得保存裸 `Page*`。
3. `BPlusTree::Insert` 在内部保证锁顺序与页分裂原子；`BeginScan` 返回迭代器后续 `Next` 每次只短时持有页 latch。
4. `TransactionManager::Commit` 返回 `CommitResult` 代表 Raft 提交且本地 apply 完成；结果未知返回可重试错误（`kNotLeader` 等），不得返回假成功。
5. `RaftNode::Propose` 成功返回 `ProposedEntry{index, term}` 仅表示条目已被 Leader 追加并本地持久化（进入复制），**不代表已提交**；调用方必须通过 `WaitCommitted(proposed, timeout)` 等待多数派提交且本地 apply 完成（返回 `AppliedEntry`）。`TransactionManager::Commit` 必须等待 `WaitCommitted` 成功后才能返回 `tx::CommitResult` 成功。
6. `ShardRouter` 路由失败返回 `kNotFound/kShardUnavailable/kStaleRoutingTable`，不得返回无效 ShardId 0。
7. `DistributedExecutor::Execute` 返回流式结果；任一分片错误整体失败并取消其他分片，不返回部分成功结果（第一版只读查询）。
8. 所有接口的线程安全边界：不可变对象共享只读；可变管理器接口文档需注明并发安全（如 BufferPool/RaftNode/TransactionManager 线程安全，Parser/ExecutorContext 非线程安全）。
