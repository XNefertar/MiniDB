# 模块详细设计

本文档逐一说明模块 A–N。为避免与专题文档重复，接口声明以 `14_api_and_interface_design.md` 为准，字节布局以 `15_data_formats_and_protocols.md` 为准；本文档重点给出职责边界、数据所有权、调用流程与跨模块约束。

## 模块 A：Common 基础模块

1. **职责**：统一错误模型、基础类型、ID、配置、日志、时钟、字节序/编码、序列化辅助、生命周期与断言。
2. **位置**：最底层库 `minidb_common`，所有模块依赖它，它不依赖任何业务模块。
3. **输入/输出**：输入为配置键、错误上下文、日志字段；输出为 `Status`/`Result<T>`、基础类型、配置快照、日志事件。
4. **核心数据结构**：`Status`、`Result<T>`、`ErrorCode`、`PageId/LSN/ShardId/NodeId/RaftTerm/RaftIndex/CommitTs/TxnId`、`RID`、`Config`、`Clock`。
5. **核心类**：`Status`、`Result<T>`、`ConfigManager`、`Logger`、`Clock`（`SystemClock`/`MonotonicClock`/`FakeClock`）、`IdAllocator`、`CrashPoint`（故障注入）。
6. **接口**：`Status::OK()`、`Status::InvalidArgument(msg)`、`Status::IOError(...)`；`Result<T>::Value()/Status()`；`Clock::NowMicros()`；`Logger::Log(level, module, fields...)`。
7. **流程**：模块入口校验参数并返回 `Status`；深调用链返回 `Result<T>`；顶层 RPC/CLI 统一映射为错误码与消息。
8. **算法**：错误码分层（0 成功，1xxx 通用，2xxx 存储/IO，3xxx SQL，4xxx 事务，5xxx 网络，6xxx 分布式/Raft）；CRC32C 校验；endian 转换工具。
9. **并发**：`Status`/`Result` 值语义、可拷贝/移动；Logger 内部无锁队列或线程本地缓冲 + 后台 flush；Clock 线程安全；IdAllocator 用原子计数或由所属 Leader 串行分配。
10. **异常**：业务可预期错误一律用返回值 `Status/Result`；异常仅用于违反内部不变量（`CHECK` 失败）、构造失败、不可恢复的 `std::bad_alloc` 边界；禁止异常跨越 RPC/线程边界；线程入口捕获并转换为致命日志/退出。
11. **持久化**：Common 本身不持久化；提供可变长整数、CRC、固定宽度整数编解码工具供 WAL/Page/Raft 使用。
12. **依赖**：无业务依赖；可依赖标准库与可选的日志格式化库。
13. **测试**：错误码映射、Result 移动语义、配置解析/默认值/非法值、FakeClock、编码往返、日志脱敏。
14. **难点**：错误分类边界与信息量平衡；避免 `Status` 字符串拼接导致热路径分配（使用静态消息或 `std::string` 仅在错误路径）。
15. **扩展**：结构化日志、指标导出（Prometheus 风格可选）、`std::format` 适配、异步 profiling hook。

## 模块 B：Storage Engine 存储引擎

1. **职责**：管理数据页与磁盘文件、缓冲池与页替换、记录与 B+Tree 索引、WAL 持久化与本地恢复。存储层不理解 SQL；以 `Page`、`RID`、`Tuple`、字节键为接口。
2. **位置**：`minidb_storage`，被 `catalog/tx/repl/sql` 依赖；不反向依赖事务或 SQL。
3. **输入/输出**：输入 `PageId`、`Tuple`、编码后的索引键、WAL 记录；输出 `PageGuard`、`Tuple`/`RID`、索引迭代器、`LSN`。
4. **核心数据结构**：`Page`（16 KiB）、`PageHeader`、`Slot`、`RecordHeader`、`PageGuard`、`Frame`、`BufferPool`、`BPlusTree` 节点页、`WalRecord`。
5. **核心类**：`DiskManager`、`Page`、`SlottedPage`、`BufferPoolManager`、`PageGuard`、`RecordManager`、`TableHeap`、`BPlusTree`、`BTreeIterator`、`WALManager`、`RecoveryManager`。
6. **接口**：`FetchPage(PageId, PageLatchMode)`、`NewPage()`、`DeletePage(PageId)`、`InsertTuple/GetTuple/UpdateTuple/DeleteTuple`、`BPlusTree::{Search,Insert,Erase,BeginScan}`、`WAL::Append/Flush`。
7. **流程**：
   - 读页：BufferPool lookup → miss 时 Clock 选帧/淘汰并等待磁盘 IO → 安装页 → 返回 PageGuard（pin + 可选 latch）。
   - 修改：在 page latch 下修改页并 `page_lsn = max(page_lsn, wal_lsn)`；脏页标记；WAL-before-data 在刷页前强制完成。
   - B+Tree：latch crabbing 下降；叶节点插入/分裂/合并；维护兄弟链与 root page。
8. **关键算法**：Clock 替换（reference bit + dirty bit）；Slotted Page 压缩/回收；B+Tree 分裂 50% 分配/合并阈值；WAL 记录 CRC32C + LSN + 重做；Group Commit 合并 fsync。
9. **并发**：Buffer Pool 全局 `page_table` latch 仅保护映射与 pin 计数；每帧 `PageLatch`（shared/exclusive）保护页内容；B+Tree 使用 crabbing 协议（读/写 latch 释放规则）；WAL 追加由单写线程/队列串行化，flush 等待者按 LSN 唤醒。锁顺序：禁止持有 page latch 再等待全局 buffer latch；`PageGuard` 析构自动 unpin + unlock。
10. **异常**：IO 错误返回 `Status` 并将页标记为 `PageState::Error` 不重复使用；校验失败触发恢复/报错；磁盘满在 NewPage/Append 时返回 `NO_SPACE`；进程崩溃由 WAL 重做处理。
11. **持久化**：数据页文件持久化；WAL 段持久化；checkpoint 元数据页记录 checkpoint LSN 与已刷页信息；强制规则：页落盘前其 `page_lsn` 对应的 WAL 必须已 fsync。
12. **依赖**：`minidb_common`；SQL 层通过 Record/TableHeap/Tuple 使用，事务层负责版本解释。
13. **测试**：Page/扩容/校验、Slotted Page 随机增删、Buffer Pool pin/淘汰/并发 fetch 单一加载、B+Tree 随机操作对比有序 map、WAL 编码与恢复、崩溃点注入。
14. **难点**：同一 Page 并发加载只加载一次；淘汰与 pin 竞争；B+Tree 分裂/合并死锁与 latch 释放；Page 写回与 WAL LSN 顺序；脏页并发 flush。
15. **扩展**：压缩页、校验分片、异步 io_uring、批量页预取、B+Tree 变长键优化、列存页（非第一版）。

## 模块 C：Catalog 元数据管理

1. **职责**：维护 Database/Table/Column/Schema/Index/分片路由元数据及系统表；提供 Schema 版本、ID 分配、DDL 校验与持久化。
2. **位置**：Coordinator 侧 `CatalogCache` 与元数据服务客户端；Storage Node 侧每 Shard `ShardCatalog`；权威数据在 Meta Raft Group（Shard 0）的系统表中。
3. **输入/输出**：输入 DDL 操作、Schema 查询、`SchemaVersion`；输出不可变 `CatalogSnapshot`、`TableInfo/IndexInfo`、分配好的 TableId/IndexId。
4. **核心数据结构**：`TableInfo{TableId, name, Schema, partition_key, shard_key_columns, indexes}`、`ColumnInfo{name,type,nullable,default}`、`IndexInfo{IndexId, table_id, key_columns, unique, root_page}`、`CatalogSnapshot{schema_version, tables}`。
5. **核心类**：`Catalog`、`CatalogCache`、`MetaCatalogService`、`ShardCatalog`、`DdlCoordinator`。
6. **接口**：`GetTable(name/TableId)`、`CreateTable(spec)`、`DropTable(table_id)`、`CreateIndex(spec)`、`ListTables()`、`InstallSnapshot(snapshot)`。
7. **流程**：
   - 读取：Coordinator 用本地缓存快照（按 `schema_version` 校验），未命中/过期向 Meta Group 拉取。
   - DDL：Coordinator 生成 `DdlOperationId` → Meta Raft 提交 `PrepareDdl`/记录目标 schema_version 与 TableId → 向所有相关 Shard 提交 `ApplyDdl` Raft 命令（幂等，幂等键 `DdlOperationId`）→ 全部成功后在 Meta Group 提交 `CommitDdl`，提升 `schema_version`；失败可重试/补偿删除。
   - 存储：系统表 `sys_tables/sys_columns/sys_indexes/sys_shards/sys_partitions` 本身由 General Storage 页存储，经 Meta Raft 复制。
8. **关键算法**：Schema 快照不可变 + RCU/原子指针替换；确定性 ID 分配；DDL 两阶段（prepare/commit）与幂等 apply；schema_version 比较拒绝旧节点执行。
9. **并发**：读取使用不可变快照无锁；DDL 串行化（Meta Group 单一提交顺序 + Coordinator 逻辑锁）；ShardCatalog 在 DDL apply 时通过写锁替换快照，执行中的语句持有旧快照并在需要时检查版本冲突。
10. **异常**：重名/列不存在返回明确错误；DDL 部分失败通过 `DdlOperationId` 幂等重试；schema 版本不一致返回 `SCHEMA_VERSION_MISMATCH` 促使刷新；Meta 多数派丢失拒绝 DDL。
11. **持久化**：系统表经 Meta Raft Log 复制与快照；Shard 本地元数据随 `ApplyDdl` 进入 Raft Log，重建时按 apply 恢复；B+Tree root 页信息作为 IndexInfo 随 DDL 持久化。
12. **依赖**：`common`、`storage`（系统表存储）、`raft`（Meta Group/Shard 复制）；被 `sql/tx/replication` 读取。
13. **测试**：创建/删除表、索引、重名、schema 缓存失效、DDL 中断重试、不同 SchemaVersion 兼容读取、Catalog 快照恢复。
14. **难点**：多分片 DDL 与在线查询并发的 schema 一致性；部分失败补偿；列类型变更对已存记录的兼容；Meta Group 与数据 Shard 的提交顺序。
15. **扩展**：在线 Schema 演进（加列/类型迁移）、多版本 Schema、视图/约束、分布式统计信息表。

## 模块 D：SQL Parser

1. **职责**：SQL 文本 → Token → AST；仅做语法层处理，不访问 Catalog 与 Storage Engine。
2. **位置**：`minidb_sql` 编译前端；Coordinator 调用，也可用于单元测试。
3. **输入/输出**：输入 SQL 字符串（UTF-8）；输出 `Result<Statement>` AST 或带行列号的 `Status`。
4. **核心数据结构**：`Token{kind, lexeme, line, column}`、AST 节点 `CreateTableStmt/DropTableStmt/InsertStmt/SelectStmt/UpdateStmt/DeleteStmt/CreateIndexStmt/BeginStmt/CommitStmt/RollbackStmt`、表达式 `Expr` 层次。
5. **核心类**：`Lexer`、`Parser`、`AstNode` 族、`ParserError`、`StatementPrinter`（调试）。
6. **接口**：`Lexer::NextToken()`、`Parser::ParseStatement()`、`Parser::ParseExpression()`。
7. **流程**：字符扫描（关键字表、标识符、数字、字符串、运算符、注释）→ Token 流 → 递归下降/Pratt 表达式解析 → 构造 AST → 错误恢复仅在顶层捕获并返回行号列号。
8. **关键算法**：关键字/标识符大小写规则（标识符转小写或保留双引号）；Pratt 解析表达式优先级；最大嵌套深度限制防栈溢出；字符串转义与长度限制。
9. **并发**：Parser 实例非线程安全、每次请求独立创建；无全局可变状态（关键字表只读）。
10. **异常**：语法错误通过 `Result<Statement>` 返回 `SYNTAX_ERROR`，错误信息包含位置；不抛异常（内存分配失败除外）。
11. **持久化**：无。
12. **依赖**：`minidb_common`（类型/状态）；不依赖 catalog/storage/tx/network。
13. **测试**：每种语句正常/错误用例、边界（空 SQL、超长、非法字符、嵌套深度）、fuzz 测试不崩溃、AST 打印快照。
14. **难点**：SQL 语法歧义（JOIN/别名/括号）、表达式优先级、错误恢复与清晰位置提示、后续语法扩展的可维护性。
15. **扩展**：JOIN/GROUP BY/ORDER BY/HAVING/LIMIT（AST 已预留）、CTE、子查询、预处理语句、SQL 标准化/参数绑定。

## 模块 E：Query Optimizer

1. **职责**：Bound AST → Logical Plan → 规则优化/代价优化 → Physical Plan；选择访问路径、连接顺序与物理算子。
2. **位置**：`minidb_sql`；依赖 Catalog（schema/索引/统计）与代价模型，不接触存储页。
3. **输入/输出**：输入 `BoundStatement` 与 `CatalogSnapshot`/统计信息；输出 `PhysicalPlan`（含 Estimate）。
4. **核心数据结构**：`LogicalPlanNode`（Get/Filter/Project/Join/Aggregate/Sort/Limit/Modify/Ddl）、`PhysicalPlanNode`、`ColumnRef`、`Estimate{rows, bytes, cost}`、`OptimizerRule`、`Statistics`。
5. **核心类**：`Binder`、`LogicalPlanner`、`RuleBasedOptimizer`、`CostBasedOptimizer`、`CardinalityEstimator`、`PhysicalPlanner`、`StatisticsProvider`。
6. **接口**：`Binder::Bind(Statement, CatalogSnapshot)`、`Optimizer::Optimize(LogicalPlan)`、`PhysicalPlanner::Plan(LogicalPlan)`。
7. **流程**：名称解析/类型检查/列绑定 → 逻辑计划 → 规则迭代（恒定折叠、谓词下推、投影裁剪、limit 下推、join 条件提取、简单子查询展开）→ 枚举/启发式 join 顺序 → 索引选择 → 物理算子生成 → 附加分布式属性（分片键/分区裁剪信息）。
8. **关键算法**：
   - 规则：`PushFilterBelowProjection`、`PushdownPredicateToGet`（只保留本表列）、`PushdownProjection`、`IndexSelection`（等值/范围/排序匹配最左前缀）、`JoinReorder`（小表先做，第一版仅基于行数启发式，后续 DP）。
   - 代价：`cost = rows * cpu_tuple_cost + pages * io_page_cost + index_lookup_cost`；基数估计：等值 `rows/distinct`，范围 `rows*selectivity`，AND 相乘，OR 取并集，默认选择性常量可配置。
9. **并发**：优化器无共享状态，每查询独立；Catalog/Statistics 以不可变快照传入。
10. **异常**：未绑定列/类型不匹配返回绑定错误；无统计信息时退化为规则选择；计划超过阈值/无可行索引回退 SeqScan；不支持的特性返回 `UNSUPPORTED`。
11. **持久化**：不直接持久化；统计信息可存入系统表（后续）并随 Catalog 版本。
12. **依赖**：`common`、`catalog`；被 `coordinator` 调用；不依赖 storage 具体实现（通过抽象 StatisticsProvider）。
13. **测试**：规则逐条树变换断言、绑定错误、索引选择场景、代价估算单调性、EXPLAIN 输出一致性、无统计/极端 selectivity。
14. **难点**：谓词下推与 NULL 语义、连接重排搜索空间、估计误差导致计划退化、分布式属性（分片键过滤）与本地优化协同。
15. **扩展**：更细直方图/NDV 统计、DP/贪心 Join 重排、物化视图、分布式 CBO、向量化算子代价模型、缓存命中率参数。

## 模块 F：Query Execution

1. **职责**：以 Volcano 模型执行物理计划；从存储/事务层读取可见元组并产生结果；支持本地执行与分布式片段。
2. **位置**：`minidb_sql` 的 executor 库，Storage Node 的 `LocalExecutor` 与 Coordinator 的合并执行器复用。
3. **输入/输出**：输入 `PhysicalPlan` + `ExecutionContext`；输出按 `Next(Tuple&)` 拉取的 `Tuple`/`Row`。
4. **核心数据结构**：`AbstractExecutor`、`ExecutorContext`（TxnContext、CatalogSnapshot、ShardId、ReadTs、params、timeout）、`Tuple`、`Schema`、`Value`、`Expression`。
5. **核心类**：`SeqScanExecutor`、`IndexScanExecutor`、`FilterExecutor`、`ProjectionExecutor`、`InsertExecutor`、`UpdateExecutor`、`DeleteExecutor`、`NestedLoopJoinExecutor`、`HashJoinExecutor`、`AggregateExecutor`、`SortExecutor`、`LimitExecutor`、`RemoteScanExecutor`、`MergeAggregateExecutor`。
6. **接口**：`Init(ExecutorContext&)`、`Next(ExecutorContext&, Tuple&)`、`Schema()`；表达式 `Evaluate(const Tuple&, ExprCtx&)`。
7. **流程**：`Init` 流水线递归初始化（扫描器获取 read_ts 与 catalog 版本）；`Next` 逐行拉取；写算子通过 `TxnContext` 访问 TransactionManager 的 workspace/锁，不直接提交 Raft；读取通过 Record/Index API + MVCC Visibility。
8. **关键算法**：索引扫描按 `BTreeIterator` 游标范围扫描；Hash Join 构建/探测（build side 选择小表）；Aggregate 使用 `unordered_map<GroupKey, Accumulator>`；Sort 外部归并（超过内存阈值时落临时文件，第一版可限制内存并报错）；Limit 提前终止。
9. **并发**：单查询执行默认单线程（除 Coordinator 并行拉取多分片）；`ExecutorContext` 非线程安全，每执行线程一个；底层存储并发由 Page latch/Buffer Pool 处理；扫描返回的 Tuple 为值拷贝，不持有 PageGuard 到 `Next` 返回后。
10. **异常**：Txn 已中止/冲突返回 `TXN_ABORTED`/`WRITE_CONFLICT`；读取过期 Schema 返回 `SCHEMA_VERSION_MISMATCH`；算子错误向上返回 `Status` 并中止查询；资源限制（内存/行数/超时）返回对应错误码。
11. **持久化**：算子本身不持久化；写操作修改事务 workspace（Leader 内存，溢出到事务私有临时文件可选），提交时由 TransactionManager 生成 Raft 命令。
12. **依赖**：`common`、`catalog`、`storage`、`tx`；不依赖网络（`RemoteScanExecutor` 通过抽象 `RemoteExecutorClient` 接口，由 coordinator 实现）。
13. **测试**：每个算子单测、EXPLAIN 计划执行、写算子事务语义、NULL/类型比较、空表/大表、取消/超时、与内存基线结果对比。
14. **难点**：执行器与 MVCC 可见性解耦、写算子的读己之写 overlay、生命周期/资源释放、后续向量化的接口兼容。
15. **扩展**：向量化批执行 `NextBatch`、并行算子、Spill-to-disk、Runtime Filter、自适应执行。

## 模块 G：Transaction Manager

1. **职责**：管理事务生命周期、TxnId、状态机、锁获取/释放、提交/回滚、死锁检测、隔离级别与快照获取；协调事务写集与 Raft 提交命令。
2. **位置**：每个 Shard Leader 的 `TransactionManager`；Follower 仅由状态机 apply 维护 MVCC 版本，不维护事务表。
3. **输入/输出**：输入 BEGIN/执行写/COMMIT/ABORT RPC、`TxnContext`；输出 `TxnHandle`、`RowLock`、`CommitResult{commit_ts}`、锁等待/冲突事件。
4. **核心数据结构**：`Transaction{txn_id, state, isolation, read_ts/snapshot, write_set, held_locks, start_time}`、`TxnState{Active, Committing, Committed, Aborting, Aborted}`、`LockTable`、`WaitForGraph`。
5. **核心类**：`TransactionManager`、`Transaction`、`TxnWorkspace`、`LockManager`、`DeadlockDetector`、`IsolationLevel`。
6. **接口**：`Begin(isolation)`、`AcquireLock(txn, lock_tag, mode)`、`StageWrite(txn, table, rid/key, new_tuple)`、`Commit(txn)`、`Abort(txn)`、`GetStatus(txn)`、`GC()`。
7. **流程**：
   - Begin：分配 `TxnId=(term_low32<<32)|seq`，初始化状态/锁集合。
   - 写：Leader ReadIndex 获取语句快照；按锁规则获取 X 锁（可能等待）；把修改写入 `TxnWorkspace`（不触碰共享页）；读路径合并 workspace。
   - Commit：验证状态 → 冻结写集 → 构造单个 `TxnCommit` Raft 命令 → Propose → 等待 commit_index ≥ entry.index → **等待本地 applied_index ≥ entry.index** → 释放锁、状态 Committed、返回 commit_ts（=entry.index）。失败/超时则 Abort。
   - Abort：丢弃 workspace、释放锁、状态 Aborted；不产生 Raft 日志。
8. **关键算法**：锁兼容矩阵（S/S 兼容，S/X、X/X 冲突）；等待队列 FIFO 防饥饿；死锁检测使用 waits-for graph 环检测（事务为节点，等待边），选择最年轻/回滚代价小的事务作为 victim；第一版 Read Committed 每条语句取新 read_ts（调用 ReadIndex），事务内写锁持有到事务结束；事务超时自动 abort。
9. **并发**：事务表使用分片锁或 `shared_mutex`；锁表按 lock key 哈希分桶；死锁检测周期性（如 50ms）或等待超时触发，持等待图锁，避免与锁释放锁序反转；Commit 顺序由 Raft 单日志排序，apply 不依赖事务表锁。
10. **异常**：写冲突/死锁返回 `WRITE_CONFLICT`/`DEADLOCK`；事务已中止返回 `TXN_ABORTED`；Leader 变更使所有 Active 事务失效（客户端收到 `NOT_LEADER` 并重试）；锁等待超时返回 `LOCK_TIMEOUT`；Commit 结果未知时客户端可按 `TxnId`/请求幂等键查询状态。
11. **持久化**：事务表与锁只在 Leader 内存；事务的持久化结果只由已提交的 Raft 命令体现。TxnId 由 term 隔离，旧 Leader 未提交事务不可能与新 Leader 冲突。客户端可见的提交状态经由 Raft apply 与查询状态接口恢复。
12. **依赖**：`common`、`catalog`、`storage`、`raft` 接口（提交 `Command`）；被 `sql/execution`、`replication`、`node` 使用。
13. **测试**：状态转换、锁兼容/等待/超时、死锁检测、事务提交/回滚、读己之写、并行事务冲突、Leader 变更中止语义、幂等提交。
14. **难点**：锁等待不阻塞网络线程（异步等待/回调）；Commit 过程中 Leader 变更的结果不确定性；锁表内存与死锁检测开销；Read Committed 语句级快照与并发写的交互。
15. **扩展**：Repeatable Read（事务级固定 snapshot）、Serializable（SSI 或 2PL）、跨分片 2PC（见 05 文档接口预留）、事务优先级与超时策略。

## 模块 H：MVCC

1. **职责**：维护元组版本、版本链、时间戳可见性、写冲突版本检查、快照与版本垃圾回收。
2. **位置**：版本格式与可见性逻辑属于 `minidb_tx`（`MVCCManager`/`Visibility`），版本存储复用 `storage` 的 RecordManager/B+Tree；apply 由 `DBStateMachine` 调用。
3. **输入/输出**：输入 `(TableId, key/RID, read_ts, txn_id)` 或 `ApplyVersion`；输出可见 `Tuple` 或 `NOT_FOUND`、新版本 RID、GC 删除数量。
4. **核心数据结构**：`RecordHeader{begin_ts, end_ts, prev_version_rid, flags}`（`begin_ts` 为版本创建 commit_ts；`end_ts=0` 表示当前版本；deleted 标记表示墓碑）；版本链由新到旧连接；每个版本索引条目 `(key, begin_ts, RID)` 供可见性过滤。
5. **核心类**：`MVCCManager`、`VersionChain`、`VisibilityChecker`、`VersionGC`、`Snapshot`。
6. **接口**：`CreateVersion(txn_ctx, table, key, tuple, commit_ts)`、`ReadVisible(read_ctx, table, key, read_ts)`、`ScanVisible(...)`、`SetEndTs(rid, commit_ts)`、`IsVisible(header, read_ts)`、`CollectGarbage(oldest_active_ts)`。
7. **流程**：
   - 版本创建（apply 时）：找到同 key 的当前可见/最新版本 → 设其 `end_ts = commit_ts`（若更新/删除）→ 插入新版本，`begin_ts = commit_ts, end_ts = 0`，写入 tuple 数据与索引条目（删除时为 deleted 版本）；全部在一个 Raft apply 批次内完成。
   - 读可见性：沿版本链从新到旧找第一个 `begin_ts <= read_ts` 的版本；若该版本 `end_ts != 0 && end_ts <= read_ts` 则继续找更旧版本；若 `deleted` 或越界返回不存在；插入后未提交的版本不在共享页。
   - 写冲突：写操作在 Leader 锁管理器获取行级 X 锁，并在 workspace 基于语句快照校验冲突（第一版 Read Committed 同一行串行化写）。
   - GC：计算 `oldest_active_ts`（活跃事务最小 snapshot/read_ts，无事务则当前 commit_ts）→ 版本 `end_ts != 0 && end_ts <= oldest_active_ts` 可回收；删除对应索引条目与记录槽；墓碑版本在更旧版本可删时一并回收；更新表统计。
8. **关键算法**：可见性公式：
   ```
   visible(v, read_ts) = (v.begin_ts <= read_ts) && (v.end_ts == 0 || v.end_ts > read_ts) && !v.deleted
   ```
   版本链遍历 O(链长)，热点 key 链过长通过 GC 与可选版本跳表/索引时间戳剪枝控制；GC 使用低水位线守卫（活跃事务注册/注销）避免误删。
9. **并发**：共享页中的版本只会由 apply 单线程追加/更新；读者在 Page latch shared 下读取并拷贝 tuple，版本链/索引查找并发安全；GC 与读者通过 ReadTs 水位 + 页/记录 latch 协调；Leader workspace 归属单事务，仅其执行线程访问（会话串行化同一事务命令）。
10. **异常**：版本不存在返回 `NOT_FOUND`；可见性无匹配返回 `NOT_FOUND`；GC 遇到读页失败返回 `Status` 且不推进水位；长事务阻止 GC 时记录告警并触发事务超时/强制中止策略（可配置）；快照恢复后重建版本链。
11. **持久化**：版本即堆页中的记录 + 索引页条目，全部经 apply 产生的本地 WAL 重做持久化；Raft Snapshot 是某个 `applied_index==commit_ts` 的完整页/记录状态，包含版本链；恢复时无需重建已持久化版本的 begin/end_ts。
12. **依赖**：`common`、`storage`、`catalog`、`transaction`（快照/TxnId 生命周期）。
13. **测试**：可见性矩阵（读已提交/快照时间）、更新/删除版本链、回滚不产生版本、GC 水位与长事务、崩溃恢复后版本一致、并发读写数据竞争（TSan）。
14. **难点**：MVCC 与 Raft commit 顺序绑定（commit_ts 必须来自 Raft 索引且所有副本一致）；版本链膨胀与热点写；GC 与活跃读者并发；墓碑清理与索引一致性；未来跨分片事务的时间戳。
15. **扩展**：Undo-based 版本迁移为内存/持久化分离、可串行化 MVCC（SSI）、分布式时间戳（TSO/HLC）、列式版本存储。

## 模块 I：Network / RPC

1. **职责**：提供 TCP Server/Client、epoll Reactor、消息分帧、Protobuf 编解码、RPC Dispatcher、超时/重试/连接池与基本流控。
2. **位置**：`minidb_network`；被 Coordinator 与 Storage Node RPC 层使用，Raft 与业务 RPC 共用传输但独立 service/message。
3. **输入/输出**：输入字节流/业务请求对象；输出 `Result<Response>` 或异步回调 `Status + Response`。
4. **核心数据结构**：`Endpoint`、`Connection{fd, read_buffer, write_queue, state, last_active}`、`FrameHeader`（24 B）、`RpcRequest/Response` Protobuf 包装、`PendingCall`。
5. **核心类**：`EventLoop`（epoll）、`TcpServer`、`TcpClient`、`Connection`、`Codec`、`RpcDispatcher`、`RpcServiceRegistry`、`ConnectionPool`、`TimerWheel`/定时器队列。
6. **接口**：`RpcServer::RegisterService`、`RpcServer::Start`、`RpcClient::Call(method, request, timeout)`、`RpcClient::CallAsync(...)`；`Connection::SendFrame`。
7. **流程**：
   - Accept/Connect 设置非阻塞 + `TCP_NODELAY` + keepalive；epoll 边缘触发/水平触发（采用 LT 简化读写事件，配合 EPOLLIN/EPOLLOUT）。
   - 读事件：`recv` 入 read_buffer → 循环解析完整帧（半包等待，长度上限校验，CRC32C 校验）→ 反序列化 → Dispatcher 查 service/method → 投递 Worker 线程池。
   - 写事件：业务响应入 write_queue → 可写时批量 `send`；写满注册 EPOLLOUT；连接关闭清理未完成调用并回调错误。
8. **关键算法**：帧格式 `magic(4) | version(1) | flags(1) | msg_type(2) | length(4) | request_id(8) | checksum(4) | payload(length)`，总头 24 字节，网络字节序；CRC32C 覆盖 header（除 checksum）+ payload；最大帧 64 MiB 可配置；请求 ID 单连接递增；超时由定时器触发回调 `DEADLINE_EXCEEDED`；重试按错误类型与幂等键控制。
9. **并发**：每连接读写状态由所属 EventLoop 线程串行访问（或加连接 mutex）；Worker 回调不得直接阻塞 EventLoop，发送通过投递任务回 EventLoop；连接池线程安全；请求/响应对象所有权明确（unique_ptr/shared_ptr 转移）。
10. **异常**：网络错误不等同业务失败：`CONNECTION_CLOSED`/`TIMEOUT` 可重试（只读或带幂等键的写）；`INVALID_FRAME` 断开连接；未注册方法返回 `UNIMPLEMENTED`；业务错误在响应体 `Status` 中返回不关闭连接；背压：write_queue 超阈值拒绝新请求/延迟读；禁止在错误路径无限重试。
11. **持久化**：无。
12. **依赖**：`common`、`proto`；被 `raft`（Raft transport）、`sharding`、`coordinator`、`storage_node` 使用。
13. **测试**：分帧粘包/半包/坏 CRC/超大包、超时、连接断开与重连、并发请求响应乱序按 request_id 匹配、背压、回环吞吐与延迟基准。
14. **难点**：epoll 与业务线程池交互、半关闭连接、写缓冲内存上限、RPC 超时与幂等语义、消息分片/大快照传输。
15. **扩展**：TLS、连接多路复用（HTTP/2 风格）、io_uring 零拷贝、流式 RPC（快照块传输）、心跳与负载均衡。

## 模块 J：Raft Consensus

1. **职责**：在每 Shard 副本间实现标准 Raft：选举、日志复制、提交索引推进、快照与安装、持久化状态与安全规则。
2. **位置**：`minidb_raft`；每个 Shard 一个 `RaftNode`，底层使用 `RaftLogStore` 与 RPC transport 抽象（`RaftTransport`），不直接依赖数据库存储。
3. **输入/输出**：输入 `RequestVote/AppendEntries/InstallSnapshot/Propose` 与定时器事件；输出持久化日志、`commit_index`、按序 `Apply(entry)` 通知、重定向 `NotLeader`。
4. **核心数据结构**：`RaftRole`、持久化 `{current_term, voted_for, log[]}`、volatile `{commit_index, last_applied, role, leader_id}`、Leader `{next_index[], match_index[]}`、`LogEntry{index, term, type, command_id, payload}`、`SnapshotMeta{last_included_index, last_included_term}`。
5. **核心类**：`RaftNode`、`RaftLogStore`、`RaftStableStore`、`RaftTransport`、`ElectionTimer`、`ProgressTracker`、`RaftSnapshotStore`。
6. **接口**：`RaftNode::Start()`、`Propose(Command, DoneCallback)`、`OnRequestVote`、`OnAppendEntries`、`OnInstallSnapshot`、`ReadIndex(callback)`、`TakeSnapshot(index)`、`Status()`。
7. **流程**：
   - 选举：Follower 超时（随机 300–600ms）→ PreVote（可选增强）→ 自增 term、persist `current_term/voted_for` 后再投自己并 fsync → 发送 RequestVote → 多数派选票成为 Leader → 追加当前 term NoOp 条目并启动心跳（100ms）。
   - 复制：Leader 按 `next_index` 发送 AppendEntries(prev_log_index/term, entries, leader_commit)；Follower 日志一致性检查失败返回冲突提示；Leader 回退 `next_index` 重试；成功则更新 `match_index` 与 `next_index`。
   - 提交：Leader 取多数派 `match_index` 的中位数 N，仅当 `log[N].term == current_term` 时更新 `commit_index=N`（通过当前 term 条目间接提交旧 term 条目）；通知 apply loop。
   - 快照：对 `applied_index` 状态做一致快照，持久化 SnapshotMeta 后截断该索引之前的日志；InstallSnapshot 分块发送/接收，校验后原子安装并更新 applied/log。
   - 重启：加载 StableMeta（term/vote）与日志段，校验尾部完整记录并截断损坏尾；角色 Follower；commit_index 初始为 SnapshotIndex（或 0），由 Leader 后续 AppendEntries 推进；apply 从持久化的 `applied_index` 继续。
8. **关键算法**：RequestVote 仅当 `term > current_term`、voted_for 为空或自身、且 candidate 日志至少一样新（last_log_term, last_log_index 比较）才投票；AppendEntries 校验 `prev_log_index/term`；冲突回退优化（返回冲突 term 的首个 index）；日志持久化顺序：先写日志/StableMeta 并 fsync 再响应/推进；Commit 规则严格遵守 Figure 8 约束；Snapshot 携带 term/index。
9. **并发**：每 RaftNode 单个事件线程串行处理状态机（或加锁串行化），避免锁复杂度；RPC 收发异步经 transport/线程池，回投 Raft 事件队列；磁盘日志写经日志持久化线程组批量 fsync；apply 由独立 apply 线程顺序执行并通过 `applied_index` 反馈；定时器驱动选举/心跳。
10. **异常**：网络分区少数派无法当选/提交；旧 Leader 收到更高 term 立即降级；RPC 失败按退避重试；磁盘 IO 失败进入不可用时状态（停止服务/退出），宁可停写不破坏安全；日志 CRC 损坏视为尾部截断并记录，若在中间损坏则拒绝启动并告警；快照损坏不安装保留旧状态。
11. **持久化**：`raft_meta`（current_term、voted_for、snapshot meta）写临时文件+fsync+rename+目录 fsync；日志段追加写 + 记录 CRC + 批量 fsync；快照目录原子切换（`snapshot_<index>` + `CURRENT` 指针）；持久化必须先于任何对外承诺（投票响应、复制确认、提交提议返回）。
12. **依赖**：`common`、`network`、`proto`（或抽象 transport）；不依赖 storage/tx；`replication` 依赖它。
13. **测试**：选举安全性（同 term 单 leader）、日志一致性、随机网络分区/丢包/延迟模拟、leader crash/restart、snapshot 安装与日志截断、Raft 论文场景（Figure 8 等）、混沌测试与线性一致性检查器。
14. **难点**：Raft 安全边界（commit 仅当前 term、prevLog 检查、持久化顺序）、快照并发与日志截断、日志尾部损坏恢复、异步 RPC 与状态机串行化、性能（批处理 AppendEntries/Group fsync）。
15. **扩展**：PreVote/CheckQuorum（可选项，第一版实现但可配置）、动态成员变更 Joint Consensus、Learner/Witness、Multi-Raft 共享网络/线程池、ReadIndex Lease 优化。

## 模块 K：Replicated State Machine

1. **职责**：把数据库状态机与 Raft 连接：定义复制命令、确定性 apply、快照生成/恢复、`applied_index` 持久化与幂等 apply；协调 Raft Log 与本地 WAL。
2. **位置**：`minidb_replication`；持有 `DBStateMachine`，依赖 `storage/tx/catalog`，实现 `IStateMachine` 供 `RaftNode` 调用。
3. **输入/输出**：输入已提交 `LogEntry.index/term/Command`；输出状态变更（页/索引/版本/WAL）、`SnapshotData`、`applied_index`。
4. **核心数据结构**：`Command{type, command_id, payload}`（类型：`TxnCommit`、`DdlApply`、`NoOp`、`MetaUpdate` 等）、`ApplyBatch`、`SnapshotMeta{last_included_index, last_included_term, applied_index, wal_checkpoint_lsn, checksum}`。
5. **核心类**：`DBStateMachine`、`CommandCodec`、`ApplyLoop`、`SnapshotManager`、`ApplyContext`。
6. **接口**：`Apply(index, term, command)`、`TakeSnapshot()`、`RestoreSnapshot(snapshot)`、`AppliedIndex()`、`WaitApplied(index)`。
7. **流程（apply）**：
   - 检查 `index == applied_index + 1`（重复/过期条目跳过；严格递增防漏）。
   - 解码命令；确定性执行 `TxnCommit`：按 key 顺序遍历写集，更新记录与索引，生成物理页修改；所有页修改写入本地 `WALManager`，记录包含 `(raft_index, raft_term)`。
   - 追加 `ApplyCommit{raft_index,raft_term}` 记录并确保 WAL 持久化（可 group commit），然后更新持久化 `applied_index`（WAL 记录 + 内存原子值）；最后通知等待者。
   - 若 apply 中崩溃：本地 WAL 恢复重做未刷页的物理修改，并将 `applied_index` 恢复到最后完整 `ApplyCommit`；之后从 Raft Log 继续 apply 后续 index。
8. **关键算法**：确定性约束：命令 payload 包含所有影响状态的值（不得读取本地时间/随机/本地配置分叉）；写集按主键规范化排序；ID/时间戳来自命令或索引；重复 apply 通过 `index <= applied_index` 幂等跳过；Snapshot 与 AppliedIndex 一致性：只在 apply loop 到达某 index 且 WAL checkpoint 完成后生成快照，SnapshotMeta 记录 `last_included_index = index` 与校验和，先写快照目录再截断 Raft 日志。
9. **并发**：apply loop 单线程顺序执行（每 Shard）；快照生成与 apply 协调（短暂 quiesce 或基于页快照/COW，第一版在 apply 间隙暂停新 apply 完成快照，避免一致性撕裂）；`WaitApplied` 使用条件变量/回调队列；`applied_index` 原子读。
10. **异常**：命令解码失败视为不可恢复（记录错误、停止服务，不能跳过以免状态分叉）；本地 IO 失败停止 apply 并进入不可用状态；快照恢复校验失败回滚到旧快照目录；若发现本地 `applied_index` 超过 Raft commit_index（异常），报警并拒绝服务，人工/工具修复。
11. **持久化**：本地 WAL（redo）+ 数据页（WAL-before-data）+ checkpoint 元数据；`applied_index` 持久化于 WAL `ApplyCommit` 记录及 checkpoint 元数据；Raft Snapshot 包含数据页/元数据一致性快照与 `SnapshotMeta`。
12. **依赖**：`common`、`storage`、`tx`、`catalog`、`raft`（接口）；被 `node` 组装。
13. **测试**：命令 apply 幂等、重复/乱序 apply 拒绝、apply 崩溃恢复（各阶段注入）、快照生成/安装后状态一致、跨副本状态哈希一致、DDL apply。
14. **难点**：两套日志的一致性边界（Raft Log 权威提交 vs WAL 物理恢复）；apply 与快照原子性；确定性（浮点/排序/哈希迭代顺序）；大批量事务命令大小；未来跨分片 prepare/commit。
15. **扩展**：并行 apply（分区内有序）、增量快照、状态校验和（Merkle/页哈希）、命令批处理与 Compression。

## 模块 L：Sharding

1. **职责**：逻辑分区、分片映射、路由计算、副本/Leader 映射查询、分区键提取；第一版静态配置。
2. **位置**：`minidb_sharding` 的 `ShardRouter/PartitionMetadata`；Coordinator 使用路由，Storage Node 使用本地分片元数据校验请求。
3. **输入/输出**：输入 SQL 计划的表/分区键谓词；输出目标 `ShardId` 列表（单分片/多分片/全分片）、`LeaderHint`、分区路由表版本。
4. **核心数据结构**：`PartitionMap{num_partitions, partition_to_shard[]}`、`ShardInfo{shard_id, replicas[], leader_hint, raft_group}`、`RoutingTable{version, tables{bucket_column->partition_key}}`、`ShardKey{type, columns}`。
5. **核心类**：`ShardRouter`、`PartitionMetadata`、`HashPartitioner`、`RangePartitioner`（扩展）、`ShardDirectory`。
6. **接口**：`Route(TableId, key) -> ShardId`、`RouteScan(TableId, predicates) -> vector<ShardId>`、`LeaderOf(ShardId)`、`RefreshRoutingTable()`、`ResolvePartition(raw_key)`。
7. **流程**：从谓词提取分片键等值/IN/范围：等值 → 单分区/单分片；IN → 去重分区；无分片键 → 全部涉及 Shard；结合表的分区方案（默认主键/指定 shard key 的编码字节做 hash64 % NumPartitions）。查询时先查缓存路由表，RPC 返回 NotLeader 后用返回 hint 刷新并重试。
8. **关键算法**：`hash64` 使用稳定哈希（如 xxHash64/自实现 FNV-1a 可复现），编码必须与排序/类型无关歧义（规格化编码：type tag + 值字节）；`partition = hash64(key_bytes) % NumPartitions`；固定 256 分区使后续扩容可将分区迁移到新 Shard，而不改变 `hash % P` 逻辑。
9. **并发**：路由表不可变快照，更新通过原子指针替换；ShardRouter 多线程只读安全；刷新请求合并（single-flight）避免风暴。
10. **异常**：路由表版本过期返回 `STALE_ROUTING_TABLE` 触发刷新；未知表/无分片键的写事务返回 `SHARD_KEY_REQUIRED`；目标 Shard 无 Leader 返回 `SHARD_UNAVAILABLE`；NotLeader 自动重试其他副本/刷新 hint（有限次数）。
11. **持久化**：路由元数据持久化于 Meta Raft Group 系统表；分区→分片映射来自静态配置并带 config_version；本地节点缓存可重建。
12. **依赖**：`common`、`catalog`、`network`（获取元数据/健康提示）。
13. **测试**：哈希稳定性（不同平台/字节序）、单键/范围/IN 路由、分区边界、路由表刷新、NotLeader 重试、静态配置解析。
14. **难点**：Hash % N 扩容数据移动问题（通过固定逻辑分区缓解）、倾斜（热点分区）与一致性哈希权衡、谓词提取正确性（类型/转义）、动态迁移时的双写与切换（后续）。
15. **扩展**：一致性哈希、Range 分区、多列分片键、二级索引局部/全局索引、分区在线迁移与双写切换、动态路由变更。

## 模块 M：Distributed Query

1. **职责**：把优化后的物理计划切分为分布式片段（Fragment/Exchange），路由到 Shard Leader 执行，合并结果并支持局部/全局聚合。
2. **位置**：Coordinator 的 `DistributedPlanner/DistributedExecutor` 与 Storage Node 的 `LocalExecutor` 协作。
3. **输入/输出**：输入 `PhysicalPlan` + `RoutingTable`；输出 `DistributedPlan`（Fragment 图）和最终结果流/错误。
4. **核心数据结构**：`Fragment{fragment_id, shard_id, plan, exchange_spec}`、`ExchangeSpec{type: GATHER/BROADCAST/HASH_SHUFFLE, partition_keys}`、`RemoteScanSpec{table_id, columns, predicates, read_ts}`、`PartialAggSpec`、`ResultStream`。
5. **核心类**：`DistributedPlanner`、`FragmentScheduler`、`DistributedExecutor`、`RemoteScanExecutor`、`RemoteFragmentClient`、`MergeAggregateExecutor`、`ExchangeClient`。
6. **接口**：`Plan(PhysicalPlan, RoutingTable) -> DistributedPlan`、`Execute(DistributedPlan, QueryContext) -> ResultStream`、`Cancel(query_id)`、StorageService RPC `ExecuteFragment/RemoteScan`。
7. **流程**：
   - 单分片点查：路由到单 Shard Leader，以 `ExecuteFragment` 执行完整计划（条件下推、索引扫描、投影），返回结果或流式批次。
   - 多分片扫描：Coordinator 生成每 Shard 片段（Scan/Filter/PartialAggregate），并行 RPC 到各 Shard Leader；每个片段使用相同 `ReadTs` 协调方式（各 Shard 独立 ReadIndex 得到各自 read_ts，记录在 QueryContext；无跨分片事务）；Coordinator 的 MergeAggregate 进行全局聚合/排序/LIMIT。
   - 并行控制：限制并发分片数/流水线批次大小；支持取消传播；任一 Shard 失败按错误策略返回（读可重试/查询失败）。
8. **关键算法**：两阶段聚合：局部聚合输出 `(group_key, partial_state)`，全局合并使用可合并状态（COUNT/SUM/MIN/MAX/AVG 的 sum+count 表示）；结果合并使用 k 路归并（排序）；广播连接把小白表广播到各分片（扩展），Hash Shuffle 按 join key 分区（扩展）；`Exchange` 抽象便于后续算子下推。
9. **并发**：Coordinator 使用有界线程池/RPC 异步并行请求分片；结果流有背压（每分片缓冲上限）；取消标志经 RPC 传播；每分片片段执行在 Leader 执行器上下文中单线程，多个分片片段可并行。
10. **异常**：单分片失败（NotLeader）刷新路由重试；超时返回 `QUERY_TIMEOUT` 并取消其他分片；结果合并发现 partial 状态类型不匹配报内部错误；部分结果不返回（保证查询原子性语义，不返回半截成功）。
11. **持久化**：查询不持久化；分片物理执行只读（第一版分布式查询为只读；写事务限定单分片由 Coordinator 直接执行单分片写路径），临时交换数据可在内存/临时文件（后续 shuffle）。
12. **依赖**：`common`、`sql`、`sharding`、`network`、`catalog`；Storage Node 侧需要 `sql` executor 与 `tx`。
13. **测试**：单/多分片查询结果与单机基线对比、局部/全局聚合、空分片、分片故障/超时/取消、并发查询隔离、路由切换重试。
14. **难点**：多分片快照一致性语义（第一版每分片独立快照，不做全局快照）、大结果集内存控制、错误重试与部分执行取消、后续 Shuffle 的数据倾斜与容错。
15. **扩展**：Hash Shuffle Join、 Broadcast Join、分布式 CBO、跨分片两阶段提交、分布式快照/TSO、流式 Exchange 与 Spill。

## 模块 N：Cluster Manager

1. **职责**：管理节点注册/元数据、健康检查、分片与副本映射、Leader 信息、静态集群配置版本；不参与事务提交路径。
2. **位置**：`minidb_replication` 之外的 `minidb_sharding`/节点 Admin 服务；权威集群元数据在 Meta Raft Group（配置/节点表）与本地静态配置。
3. **输入/输出**：输入节点心跳/健康报告、配置加载、查询路由与 Leader；输出 `ClusterView{config_version, nodes[], shards[], replicas[], leaders_hint}`、健康状态事件。
4. **核心数据结构**：`NodeInfo{node_id, host, rpc_port, status, last_heartbeat, shards[]}`、`ShardConfig{shard_id, replicas[], partition_range/map}`、`ClusterConfig{version, nodes, shards, replication_factor}`、`LeadershipHint{shard_id, leader_node_id, term}`。
5. **核心类**：`ClusterManager`、`NodeRegistry`、`HealthChecker`、`ConfigLoader`、`MetadataClient`、`LeaderDirectory`。
6. **接口**：`LoadConfig(path)`、`GetClusterView()`、`GetShardLeader(shard_id)`、`ReportHeartbeat(node_id, status, leaders)`、`WatchClusterView(callback)`、`ValidateConfig()`。
7. **流程**：启动加载本地配置并校验 NodeId/端口/Shard 副本分布；节点周期心跳（AdminService）或被动检测（RPC 失败计数）；leader hint 由各 Shard Raft 上报/客户端 NotLeader 响应更新；配置变更第一版离线修改 + 重启（预留 Meta Raft 提交配置变更接口）。
8. **关键算法**：健康判定：连续 N 次心跳超时或 RPC 失败标记 Suspect/Unavailable；leader hint 带 term/version 仅接受更新版本；静态配置校验副本数、不重复副本、主键分区映射完整性；节点故障不自动触发成员变更（Raft 自身选举处理）。
9. **并发**：ClusterView 不可变快照原子替换；NodeRegistry 锁保护心跳时间；健康检查单线程定时器；订阅者队列异步通知。
10. **异常**：配置无效拒绝启动；节点不可达标记不健康但不删数据；多数派丢失时控制面只能报告，不自动降级写；心跳抖动做去抖避免路由风暴；配置版本不一致节点拒绝接收请求并提示升级。
11. **持久化**：静态配置从文件读取；节点/集群元数据在 Meta Raft Group 的系统表中可持久化；心跳等临时健康状态不持久化。
12. **依赖**：`common`、`network`、`catalog`（元数据）、`sharding`（路由结构）；被 `coordinator`/`storage_node` 启动使用。
13. **测试**：配置校验、健康状态转换、心跳超时/恢复、leader hint 更新、节点不可达 RPC 重试、静态配置多节点启动。
14. **难点**：静态配置与动态 Raft leader 信息的融合、脑裂/陈旧 hint 的安全处理、节点健康与 Raft 成员安全边界（不基于健康自动变更成员）、后续动态成员变更的一致性。
15. **扩展**：动态节点注册、Meta Raft 管理成员变更（Joint Consensus）、服务发现、分区迁移协调器、多数据中心拓扑。
