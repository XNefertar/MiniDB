# 工程规范

## 1. C++20 编码规范

### 1.1 通用风格

- 标准：C++20；编译选项：`-std=c++20 -Wall -Wextra -Wpedantic -Wconversion -Wshadow`（第三方头文件可用 SYSTEM 包含）；Debug 默认开启 ASan/UBSan（Presets 区分）。
- 命名：类/结构体/枚举 `PascalCase`；函数/变量 `snake_case`；成员变量 `snake_case_`；编译期常量 `kPascalCase`；枚举值 `PascalCase`；文件/目录 `snake_case`。
- 头文件：`.h` / `.cc` 或 `.hpp` / `.cpp` 统一选择 `.h` + `.cpp`；每个头文件自我保护（`#pragma once` 或 include guard，项目统一 `#pragma once`）；头文件不 `using namespace`；仅包含必要头文件（IWYU），前置声明优先。
- 格式化：`clang-format`（Google 风格基础，2 空格缩进，列宽 100，指针/引用左靠 `Type* p`），仓库提供 `.clang-format`；保存/CI 检查。
- 静态检查：`clang-tidy` 核心规则集（bugprone/performance/modernize/cppcoreguidelines 子集），CI warning 不阻断新增规则但核心问题阻断。
- 禁止：裸 `new/delete`（容器/智能指针优先）、`malloc/free`（第三方 C API 封装除外）、隐式所有权转移、全局变量除只读常量与测试/日志单例外、将 `using namespace std` 放头文件、宏定义业务逻辑（宏仅用于 include guard/条件编译/测试辅助并 `#undef`）。
- 所有权与 RAII：资源（文件描述符、内存、锁、PageGuard、连接）必须由 RAII 类型管理；禁用拷贝时显式 `= delete`；移动构造/赋值 `noexcept` 并保证源对象有效但未指定状态；禁止在析构函数中抛出/阻塞长时间。
- 错误处理：业务错误返回 `Status`/`Result<T>`（见第 2 节）；`assert`/`CHECK` 仅用于程序不变量失败并在 Debug 触发，Release 不得依赖副作用；`[[nodiscard]]` 用于 Status/Result/重要查询返回值。
- 并发：明确线程归属并在头文件注释；共享数据用锁或原子，优先不可变快照（shared_ptr const）与消息传递；禁止持锁做磁盘/网络 IO；锁顺序文档化并用 TSan 验证；`std::jthread`/条件变量优先于裸 `pthread`。
- 类型：固定宽度整数用于磁盘/网络格式与 ID；`std::optional` 表达可空；`std::variant`/`std::visit` 替代类型标签+裸 union；避免隐式窄化转换；`size_t`/`uint64_t` 计算注意溢出（转换用 `checked` 辅助）。
- 字节序：磁盘/网络格式显式使用转换函数（`EncodeBigEndian/DecodeLittleEndian` 等），禁止直接 memcpy 结构体到字节流（除 POD 且带 `static_assert` 布局/端序说明）。
- 内存与生命周期：返回大对象用 `Result<std::unique_ptr<T>>` 或移动值；跨线程对象所有权清晰；禁止悬垂引用（异步回调捕获 `weak_ptr`/值）；`shared_ptr` 仅用于真正共享所有权（如不可变 Catalog 快照）。

### 1.2 目录与头文件组织

- 公共接口头放在目标目录 `include/` 或模块公开头；细节实现头放 `src/`/内部；例如 `src/storage/buffer/buffer_pool_manager.h` 暴露给其他模块的接口头在 `src/storage/include/minidb/storage/...`？统一规范：**每个 library 目录下 `include/minidb/<module>/xxx.h` 放公开接口，`.cpp` 放实现；仅本模块内部使用的头放 `<module>/internal/`**；测试只包含公开头，白盒测试例外。
- 接口与实现分离：纯虚接口用于跨层/可替换/测试模拟（`DiskManager` 可选接口、`IStateMachine`、`RaftTransport`、`RemoteExecutorClient`）；不滥用抽象——同模块内具体值类型直接使用。
- 禁止循环依赖：CMake 目标依赖单向；若出现双向需求，提取接口/类型到更低层（如 `common` 或独立 `interface` 目标）。

## 2. 错误处理规范

### 2.1 Status / Result

```cpp
enum class ErrorCode : uint16_t {
  kOk = 0,
  // 1xxx 通用
  kInvalidArgument = 1000, kNotFound, kAlreadyExists, kUnsupported,
  kInternal, kUnimplemented, kTimeout, kCancelled, kResourceExhausted,
  // 2xxx 存储
  kIOError = 2000, kNoSpace, kPageCorrupted, kBufferPoolExhausted,
  kRecordTooLarge, kWalError, kSchemaVersionMismatch,
  // 3xxx SQL
  kSyntaxError = 3000, kBindError, kTypeError, kConstraintViolation,
  // 4xxx 事务
  kTxnAborted = 4000, kWriteConflict, kDeadlock, kLockTimeout,
  kTxnNotFound, kTxnTooLarge, kCrossShardTxnUnsupported, kShardKeyRequired,
  // 5xxx 网络
  kConnectionClosed = 5000, kInvalidFrame, kUnimplementedMethod,
  kOverloaded, kUnsupportedVersion,
  // 6xxx 分布式
  kNotLeader = 6000, kShardUnavailable, kShardMoved, kStaleRoutingTable,
  kConfigVersionMismatch, kRaftUnavailable, kStateMachineDiverged,
};

class Status {
 public:
  static Status Ok();
  static Status InvalidArgument(std::string msg);
  static Status IOError(std::string msg, int errno_value = 0);
  bool ok() const noexcept;
  ErrorCode code() const noexcept;
  std::string_view message() const noexcept;
  // 可选上下文（模块/操作/路径），错误路径才分配
};

template <class T>
class Result {
 public:
  Result(T value);              // 隐式/显式按需
  Result(Status status);        // !status.ok()
  bool ok() const noexcept;
  T& value() &; const T& value() const&; T&& value() &&;
  Status status() const;
};
```

- 预期可恢复错误（IO 失败、解析错误、锁超时、NotLeader、连接断开等）**必须**用 `Status/Result` 返回，调用方显式处理（`ASSIGN_OR_RETURN`/`if (!s.ok())`）。
- **异常**：仅用于程序错误（越界不变量、`CHECK` 失败）与构造期无法返回 Status 的极少数情况（如初始化配置失败可返回 Status 则不用异常）；禁止用异常做正常控制流；禁止异常跨越线程/回调/RPC 边界；顶层入口捕获未知异常并记录 fatal 日志；`std::bad_alloc` 在可恢复边界（如单查询内存限制）应提前通过 MemTracker 限制而非依赖捕获。
- RPC 错误到业务错误映射：`StatusProto` 保留 `ErrorCode` 与消息；网络层失败映射为可重试类错误并附带是否幂等；业务错误原样传播不重试。
- 日志与错误：错误返回不代替日志，关键失败在模块边界记录含上下文日志（脱敏）；避免每条预期错误刷屏（使用 debug/采样）。

## 3. 日志规范

- 接口：`LOG_TRACE/LOG_DEBUG/LOG_INFO/LOG_WARN/LOG_ERROR/LOG_FATAL(module, fields...)`；线程安全；支持结构化键值（`txn_id`, `shard_id`, `raft_term`, `raft_index`, `page_id`, `request_id`, `node_id`）。
- 级别：FATAL 仅不可恢复并终止；ERROR 操作失败需关注；WARN 降级/重试/异常但可继续；INFO 生命周期/重要状态变化；DEBUG/TRACE 开发诊断，默认关闭。
- 禁止：记录密码/凭据/大块数据（Tuple 内容默认不打印，除非显式调试且截断）；日志中异步刷盘避免阻塞关键路径（可选后台线程）；测试中捕获/重定向日志可断言关键事件。
- 格式：时间戳（UTC 或本地带时区）、级别、模块、线程 id、消息、结构化字段；不依赖日志做正确性状态（日志失败不应导致业务失败，FATAL 除外）。

## 4. CMake 与构建规范

- 工具：CMake ≥ 3.24 + Ninja；`CMakePresets.json` 提供 `debug`, `debug-asan`, `debug-ubsan`, `debug-tsan`, `release`, `bench` 等配置；Sanitizer 通过 `-fsanitize=...` 与独立的构建目录。
- 目标：每个模块一个 `add_library(minidb_xxx STATIC/SHARED)`；可执行 `minidb_coordinator`, `minidb_storage_node`, `minidb_server`（或单二进制角色启动）、测试/基准；公开 include 用 `target_include_directories(... PUBLIC $<BUILD_INTERFACE:...>)`；依赖使用 `target_link_libraries(... PUBLIC/PRIVATE)` 精确表达。
- 第三方依赖管理：Protobuf（系统包或 FetchContent 固定版本/tag + hash）、GoogleTest、Google Benchmark；优先系统包检测 + 回退 FetchContent 固定版本；禁止未固定版本的远程抓取；生成 protobuf 使用 `protobuf_generate` 或自定义命令，生成物进构建目录不提交。
- 警告即错误策略：项目目标启用 `-Wall -Wextra -Wpedantic`；可选的 `-Werror` 在 CI 默认开启（第三方/生成代码除外）。
- 测试接入 CTest：`enable_testing()`，每个测试可执行注册；支持 `ctest --preset`；测试资源（临时目录/端口）隔离。
- Docker：多阶段构建（builder 编译 + runtime 精简镜像），运行非 root 用户；配置与数据目录挂载。

## 5. Git 与提交规范

- 分支：`main` 稳定，功能分支 `feat/<scope>`、修复 `fix/<scope>`、文档 `docs/<scope>`；合并前通过 CI。
- Commit message：Conventional Commits：
  ```
  <type>(<scope>): <summary>

  <body: 动机/变更/兼容性/测试>

  Co-authored-by: Copilot <223556219+Copilot@users.noreply.github.com>
  ```
  type：`feat`、`fix`、`refactor`、`perf`、`docs`、`test`、`build`、`ci`、`chore`；summary 用祈使句、≤ 72 字符；一个提交聚焦一个逻辑变更；不提交构建产物/临时文件/机密。
- 代码审查清单：接口/错误处理/锁与线程归属/持久化顺序/测试覆盖/文档与 ADR 更新。
- Phase 0 仅提交文档，不包含 `.cpp/.h` 业务实现文件。

## 6. 单元测试规范

- 框架 GoogleTest；测试命名 `ModuleTest.SubjectBehavior`；每个测试独立、可重复、无跨测试状态；随机测试固定/可配置种子并打印；异步测试使用超时条件变量而非固定 sleep（必要时短轮询并注明）。
- 断言明确具体（值/错误码/状态），避免只断言 not null；异常/错误路径必须断言 ErrorCode；并发测试断言可线性化结果与无泄漏/无竞争（TSan）。
- 测试辅助放 `tests/support/` 或模块测试目录；Mock 实现放在 `tests/`，不污染生产库。
- 测试覆盖率仅作参考，不追求数字而追求关键行为/边界/故障路径覆盖；每个 bug 修复附带回归测试。
- Sanitizer：ASan/UBSan 跑单测与集成；TSan 跑并发与关键栈；Sanitizer 报错视为阻断。

## 7. CI 规范

- 触发：push/PR；流水线阶段：格式/静态检查（clang-format --dry-run、clang-tidy 核心）→ 构建（Debug/Release）→ 单元/集成测试 → Sanitizer 测试 → 可选分布式/恢复测试（短时）→ 文档检查（链接/术语/必备文件存在）。
- 缓存：ccache 或构建缓存（不缓存生成物错误状态）；失败保留测试日志/核心转储/注入参数。
- 性能基准不在每次 PR 运行（或仅 smoke），夜间/手动在固定环境运行并记录。
- 文档检查：README/docs 链接有效、术语与文件名一致（可脚本检查必备文件与关键术语表）。

## 8. 文档规范

- 文档放 `docs/`，编号与清单见 `00_project_overview.md`；Markdown + Mermaid；中英文术语首次出现给英文/定义，全文术语遵循统一术语表。
- 架构决策必须记 ADR（`13_architecture_decisions.md` 或后续 `docs/adr/NNNN-*.md`）；接口变更同步更新 `14_api_and_interface_design.md` 与 `15_data_formats_and_protocols.md`；格式变更带版本/兼容性分析。
- 文档必须与实际实现一致；Phase 0 文档为基线，实现阶段发现偏差需先更新文档/ADR 再改实现（或同 PR 更新并说明）。
- 不允许在文档中写虚构性能数据或声称未实现功能已完成。
