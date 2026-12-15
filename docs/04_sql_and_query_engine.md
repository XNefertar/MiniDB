# SQL 与查询引擎设计

## 1. 处理流水线

```mermaid
flowchart LR
    S[SQL String] --> LX[Lexer]
    LX --> TK[Token Stream]
    TK --> PS[Parser]
    PS --> AST[Raw AST]
    AST --> BD[Binder / Semantic Analyzer]
    BD --> BAST[Bound AST]
    BAST --> LP[Logical Planner]
    LP --> LPlan[Logical Plan]
    LPlan --> RBO[Rule-Based Optimizer]
    RBO --> CBO[Cost-Based Optimizer / Physical Planner]
    CBO --> PPlan[Physical Plan]
    PPlan --> DP[Distributed Planner]
    DP --> EX[Executors<br/>Volcano]
```

硬约束：

- Lexer/Parser 只依赖 Common，不访问 Catalog/Storage。
- Binder 只访问 `CatalogSnapshot`（不可变）；不访问数据页。
- Optimizer 只访问 Catalog 与 Statistics，不访问 Storage。
- Executor 通过 `ExecutorContext` 获取事务上下文与 `CatalogSnapshot`，只通过 Storage/Transaction 接口访问数据。
- Coordinator 与 Storage Node 的 LocalExecutor 共用同一套 Executor 实现。

## 2. Lexer

- 输入：SQL 字符串（UTF-8，最大长度如 1 MiB 可配置）。
- Token 类型：关键字（大写归一化）、标识符（未加引号转小写/或按配置保留；双引号保留大小写）、整数/浮点字面量、字符串字面量（单引号，支持 `''` 转义）、运算符（`= <> != < <= > >= + - * /`）、标点（`(),;.*`）、注释（`--` 行注释、`/* */` 块注释，不嵌套）、EOF。
- 算法：单遍扫描，位置追踪 `line/column`；非法字符/未闭合字符串返回 `SYNTAX_ERROR`；数字溢出/非法转义明确错误。
- 并发：无状态对象，每语句创建；无静态可变状态。

## 3. Parser 与 AST

- 解析器采用递归下降 + Pratt 表达式解析；入口 `ParseStatement()` 支持以 `;` 结束的单条语句（第一版不批量多语句，预留 `ParseScript`）。
- 第一版语法：
  - `CREATE TABLE [IF NOT EXISTS] name (col type [NOT NULL], ..., PRIMARY KEY (cols))`
  - `DROP TABLE [IF EXISTS] name`
  - `CREATE INDEX [UNIQUE] name ON table (cols)`
  - `INSERT INTO table [(cols)] VALUES (...),[ (...)]`
  - `SELECT [DISTINCT] select_list FROM table [WHERE expr]`（后续 JOIN/GROUP BY/ORDER BY/LIMIT 语法预留）
  - `UPDATE table SET col=expr [WHERE expr]`
  - `DELETE FROM table [WHERE expr]`
  - `BEGIN [ISOLATION LEVEL READ COMMITTED]`、`COMMIT`、`ROLLBACK`
- AST 节点（原始）：

```cpp
struct Statement { virtual ~Statement() = default; };
struct CreateTableStmt : Statement { std::string name; bool if_not_exists; std::vector<ColumnDef> columns; std::vector<std::string> primary_key; };
struct SelectStmt : Statement { std::vector<SelectItem> items; TableRef from; std::unique_ptr<Expr> where; /* 预留 group_by/order_by/limit/joins */ };
struct InsertStmt : Statement { std::string table; std::vector<std::string> columns; std::vector<std::vector<std::unique_ptr<Expr>>> values; };
struct UpdateStmt : Statement { std::string table; std::vector<Assignment> assignments; std::unique_ptr<Expr> where; };
struct DeleteStmt : Statement { std::string table; std::unique_ptr<Expr> where; };
```

- 表达式 AST：`LiteralExpr`、`ColumnRefExpr`（支持表限定名）、`UnaryExpr`、`BinaryExpr`（算术/比较/逻辑/IS NULL/LIKE 预留）、`FunctionExpr`（聚合函数在后续阶段）。
- 错误：所有语法错误返回 `SYNTAX_ERROR` + `line:column` + expected token 信息；Parser 不抛业务异常；解析深度上限（如 512）防栈溢出。

## 4. Semantic Analyzer / Binder 与 Catalog

### 4.1 Binder 职责

1. 解析表名到 `TableInfo`（CatalogSnapshot），解析列名到列索引/类型；处理 `SELECT *` 展开。
2. 类型检查与隐式转换规则（整数/浮点/字符串比较/算术；禁止不安全隐式转换），常量折叠（安全部分）。
3. 绑定函数/聚合函数（后续启用）、检查 `WHERE` 必须为布尔表达式、UPDATE/DELETE 需要主键或可寻址表扫描。
4. 检查主键/唯一键索引存在（INSERT/UPDATE 唯一键定位）；生成 **Bound AST**，所有列引用带 `table_id/column_idx/type`，无名字歧义。
5. 注入分片键信息：解析表的分区键列（来自 `TableInfo::shard_key_columns`），供 Optimizer/Distributed Planner 裁剪分片。
6. 维护 schema_version：绑定时记录 `CatalogSnapshot::schema_version`，执行时传给 Storage Node 校验。

### 4.2 Catalog 查询与一致性

- Coordinator 持有 `CatalogCache`（不可变 `CatalogSnapshot` 原子指针）；查询开始时取快照，DDL 提交后通过 Meta Group 更新版本并替换快照。
- Shard 侧 `ShardCatalog` 随 DDL Raft 命令 apply，保存本 Shard 的 TableInfo/IndexInfo/Schema。
- Schema 变更影响：创建索引需在目标 Shard apply 中构建索引页；DROP TABLE 需删除数据页/索引页（通过 Raft 命令，支持 checkpoint/恢复）；加列等演进后续通过 schema_version 兼容读取。

## 5. Logical Plan 与 Physical Plan

### 5.1 逻辑计划算子

`LogicalGet(table_id, columns, predicate, pushdown)`、`LogicalFilter(predicate, child)`、`LogicalProjection(exprs, child)`、`LogicalJoin(type, on_condition, left, right)`（扩展）、`LogicalAggregate(group_keys, aggs, child)`（扩展）、`LogicalSort`、`LogicalLimit`、`LogicalInsert/Update/Delete`、`LogicalDdl(CreateTable/DropTable/CreateIndex)`。每个节点有 `output_schema` 与 `Estimate`。

### 5.2 物理计划算子

`SeqScan`、`IndexScan(index_id, range_keys)`、`Filter`、`Projection`、`Insert`、`Update`、`Delete`、`NestedLoopJoin`、`HashJoin`、`Aggregate`（HashAggregate）、`Sort`、`Limit`、`Ddl`。物理计划携带执行位置属性（单分片 / 多分片 Fragment）。

### 5.3 优化规则与触发条件

| 规则 | 执行条件 | 收益 |
|---|---|---|
| 常量折叠/常量传播 | 表达式全常量 | 减少运行时计算，暴露索引条件 |
| 谓词下推到 Get | Filter 仅引用 Get 输出列 | 在存储层过滤，减少行数与网络传输 |
| 投影下推 | 上层只需部分列 | 减少 Tuple 拷贝与内存 |
| Limit 下推 | Limit 下方无阻塞算子（无 Sort/Agg） | 提前终止扫描 |
| 索引选择 | WHERE 存在索引最左前缀等值/范围/排序匹配 | 避免全表扫描，降低 IO |
| 分区裁剪 | 谓词含分片键等值/IN/范围 | 只路由相关 Shard/分区 |
| Join 重排（启发式） | 多表 Join 且统计可用 | 减少中间结果；后续 DP |
| 子查询/OR 重写（预留） | 可安全改写为半连接/UNION | 提升优化空间 |

规则应用采用固定点迭代：每轮按确定性顺序应用，达到最大轮数或计划不再变化；规则需保证语义等价（NULL 三值逻辑、类型、副作用）。

### 5.4 代价模型与基数估计

- 统计信息：表行数 `cardinality`、每列 NDV（distinct count）、null 比例、可选简单等深直方图（后续）。第一版 DDL/批量写入后更新内存统计，持久化到系统表可后续实现。
- 估计：
  - `Selectivity(col = c) ≈ 1 / max(NDV,1)`；
  - 范围谓词默认 1/3 或基于直方图；
  - AND 选择率相乘（独立性假设），OR 取并集；
  - Join 输出行数：等值连接 `|L|*|R| / max(NDV_L,NDV_R)`，无统计用 max(|L|,|R|)。
- 代价：`cost = rows * cpu_tuple_cost + pages * seq_io_cost + index_lookup_cost + (index_scan_rows * random_io_cost)`；常量默认值可配置，不虚构结果，测试只断言相对选择。
- 索引选择：扫描各可用索引，匹配最左前缀（等值优先，范围其次），估算 `IndexScan` vs `SeqScan` 代价取最小；`ORDER BY` 匹配索引前缀时可避免排序（扩展）。

## 6. Volcano 执行引擎

### 6.1 统一接口与 Transaction Context

```cpp
class AbstractExecutor {
 public:
  explicit AbstractExecutor(ExecutorContext* ctx) : ctx_(ctx) {}
  virtual ~AbstractExecutor() = default;
  virtual void Init() = 0;
  virtual Result<std::optional<Tuple>> Next(ExecutorContext* ctx,
                                            const Tuple* input = nullptr) = 0;
  virtual const Schema& GetOutputSchema() const = 0;

 protected:
  ExecutorContext* ctx_;
};

struct ExecutorContext {
  TxnContext* txn;                // begin/commit 由 Coordinator/TransactionManager 管理
  std::shared_ptr<const CatalogSnapshot> catalog;
  ShardId shard_id;
  std::optional<CommitTs> read_ts; // 语句快照；写语句需先获取
  QueryId query_id;
  int64_t deadline_ms;
  CancellationToken cancel;
  std::vector<Value> params;
};
```

- **执行器获取事务上下文**：Coordinator 为每个语句创建/传递 `TxnContext`（包含 `txn_id`、`shard_id`、当前语句 `read_ts`、隔离级别）；执行器只通过 `ExecutorContext::txn` 调用 `TransactionManager`/`MVCC` 接口，不直接调用 Raft。
- **访问存储**：`SeqScanExecutor` 使用 `TableHeap` 迭代器读取 `Tuple+RID`，再调用 `MVCCManager::IsVisible(tuple, read_ts)`；`IndexScanExecutor` 使用 `BPlusTree::BeginScan` 返回 RID 再取记录并检查可见性；写算子调用 `TransactionManager::StageWrite` 写入 `TxnWorkspace`（同时获取锁），不修改共享页。
- **读己之写**：读路径先查事务 workspace overlay（同事务未提交写/删除），再查已提交快照；更新/删除定位行时也需考虑 workspace。
- **生命周期**：`Next` 返回 `Tuple` 值拷贝（或 `Row`），不泄漏 `PageGuard`；执行完或出错时析构释放扫描资源；支持 `Cancel` 检查。

### 6.2 执行器行为

| Executor | Init | Next | 备注 |
|---|---|---|---|
| SeqScan | 打开 TableHeap 迭代器，取 read_ts | 逐页/逐槽取记录，可见则返回 | 跳过非本语句快照可见版本 |
| IndexScan | 打开 BTree 范围迭代器 | 取 `(key,RID)` → GetTuple → 可见性检查 | 复合键/范围上下界 |
| Filter | Init child | 循环拉 child 直到 predicate 为 true | 三值逻辑：NULL 视为不通过 |
| Projection | Init child | 计算表达式输出 | 不改变行数 |
| Insert | 解析 values/子查询，准备写集 | 首调用执行插入（获取锁/写 workspace，也处理自动提交由上层） | 唯一键检查；返回值可为影响行数 |
| Update | 打开扫描定位目标行 | 对每行计算新值，StageWrite（旧版本 end_ts 由 apply 设置） | 需 X 锁；主键更新视为删旧+插新 |
| Delete | 打开扫描定位 | 对每行 StageDelete（tombstone 版本） | 幂等重复删除按不可见处理 |
| NestedLoopJoin | 初始化左右 child | 外层逐行，内层重置重扫；匹配条件 | 小数据/无等值条件 |
| HashJoin | 构建右（或小侧）哈希表（Key 规范化） | 探测左行，输出匹配；记录 NULL 不匹配（除 IS NOT DISTINCT） | 内存阈值超限返回/走 Spill 后续 |
| Aggregate | 初始化哈希表/累加器 | 首 `Next` 消费全部输入分组聚合，再逐行输出 | COUNT/SUM/MIN/MAX/AVG（AVG 保存 sum+count） |
| Sort | Init child 拉取全部并排序（可带 LIMIT top-k） | 输出有序行 | 超内存上限第一版报 `MEMORY_LIMIT`，后续外排 |
| Limit | Init child | 输出至 count 后结束 | 向 child 提前终止 |
| Ddl | 调用 Catalog/DdlCoordinator | 单次执行返回状态 | CREATE/DROP TABLE/INDEX |

### 6.3 写语句与事务流程

- 自动提交模式：单条 DML 由 Coordinator 隐式开启单分片事务，执行成功后 COMMIT（生成一个 Raft 命令），失败 ROLLBACK；事务块内语句共享一个 `TxnHandle`，每条语句取新的语句快照（Read Committed），写锁持有到事务结束。
- 跨分片写：Binder/Distributed Planner 核对所有写目标 Shard，若多于一个返回 `CROSS_SHARD_TXN_UNSUPPORTED`；若表没有分片键且写入无法路由返回 `SHARD_KEY_REQUIRED`。
- DDL 事务：DDL 内部自带隐式事务语义，不允许与普通事务混合（返回 `DDL_IN_TXN_UNSUPPORTED`，后续支持）。DDL 由 Coordinator 的 DdlCoordinator 流程提交，不经过本地 Executor 直接写页。

### 6.4 错误、异常与资源

- 执行器用 `Result<std::optional<Tuple>>` 返回行/结束（`nullopt` 表示结束）/错误；错误含 `ErrorCode`、消息、可选 RID/表信息。
- 超时/取消：`CancellationToken` 在扫描循环检查；RPC 层超时取消远端片段；取消不产生部分提交。
- 内存限制：HashJoin/Aggregate/Sort 使用内存跟踪器（MemTracker），超限返回 `MEMORY_LIMIT` 并释放；后续支持 spill。
- 类型错误/除零/溢出在表达式求值返回错误（不抛异常），写语句失败触发事务 abort（自动提交）或标记事务 aborted（显式事务）。

## 7. 与分布式层的接口边界

- `PhysicalPlan` 可被 `DistributedPlanner` 包装为 `Fragment`；Executor 实现不直接发送 RPC，`RemoteScanExecutor` 通过注入的 `RemoteExecutionClient` 接口拉取远端结果，Coordinator 提供基于 `minidb_network` 的实现。
- 执行片段请求带 `read_ts`（各 Shard 独立）、`schema_version`、`query_id`、`txn_ctx`、`shard_id`；Storage Node 校验 Shard 是否为 Leader（强一致读/写）以及 SchemaVersion 一致。
- 结果合并：Coordinator 使用相同 Executor 实现（`MergeAggregateExecutor`、`SortExecutor` 等）合并各分片流，保证与单机结果一致（按 SQL 语义，多分片查询仅只读，无跨分片快照事务）。

## 8. 测试与难点

- **单元**：Lexer/Parser 每种语法正反例与 fuzz；Binder 名称/类型/列歧义；每条优化规则的树变换；代价估计与索引选择场景；各 Executor 与手算结果对比、NULL 语义、空输入；EXPLAIN 快照测试。
- **集成**：完整 SQL 执行（建表→插入→查询/更新/删除→索引）、事务提交/回滚、schema 变更后查询、并发执行器。
- **难点**：三值逻辑与谓词下推正确性；索引选择估计误差；写算子与 MVCC/workspace 集成；执行器资源生命周期与取消；后续向量化接口兼容与分布式计划切分。
