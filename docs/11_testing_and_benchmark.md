# 测试体系与 Benchmark 设计

> 本文档只定义测试方案、输入、断言与度量方法，**不包含也不虚构任何性能结果**。所有结果必须在实现后于明确硬件/配置下实测记录。

## 1. 测试分层与目录

| 层级 | 目标 | 目录 | 运行方式 |
|---|---|---|---|
| Unit | 单模块/单函数语义、边界、错误码 | `tests/unit/` | 快速，每次提交/CI |
| Integration | 模块组合：SQL 端到端、持久化、事务、节点通信 | `tests/integration/` | CI 必跑 |
| Concurrency | 并发正确性、数据竞争、死锁、压力 | `tests/concurrency/` | TSan 配置运行 |
| Recovery | 崩溃/IO 故障后恢复一致性 | `tests/recovery/` | 故障注入构建/子进程 |
| Distributed | 多节点 Raft/分片/故障/网络异常 | `tests/distributed/` | 可控制网络/时钟的模拟集群与多进程 |
| Benchmark | 性能指标与回归 | `benchmarks/` | 手动/夜间/受控环境 |

约定：GoogleTest 测试用 `TEST/TEST_F`；需要外部进程/网络时使用 Test Fixture 管理端口与临时目录；测试随机种子可打印/重放；临时文件清理；测试不 sleep 依赖脆弱时序（使用条件变量/最终一致性轮询+超时）。

## 2. 单元测试

### 2.1 覆盖清单

| 模块 | 关键用例 |
|---|---|
| Common | Status/Result 移动/拷贝/错误码；配置解析默认/非法；FakeClock；CRC/编解码固定向量；日志级别过滤 |
| Page/SlottedPage | header 字段布局与 checksum；插入/删除/随机操作/compact 后 slot/RID 稳定；页满/记录过大错误；损坏页检测 |
| BufferPool | Fetch 命中/miss；pin 生命周期；Clock 替换顺序（ref/dirty）；同一页并发 Fetch 只触发一次读；PageGuard 移动/析构/Drop；淘汰脏页 WAL flush；FlushAll/FlushPage；模拟磁盘读/写错误 |
| Record/TableHeap | 类型编解码往返（NULL/整数/浮点/字符串/边界）；插入/删除/更新/扫描；页链扩展；删除槽处理 |
| B+Tree | 与 `std::map/multimap` 随机 Insert/Delete/Search 对比；分裂/根分裂；重复 key；范围扫描上下界/空/整树；迭代器失效规则；高扇出大量键 |
| WAL | 记录编码/解码/CRC；LSN 单调；Group Commit 批量 fsync 次数（mock）；WAL-before-data 断言；尾记录截断；checkpoint 边界；恢复重做幂等 |
| Catalog | 表/列/索引元数据；重名/非法类型；SchemaVersion 快照；DDL 幂等重放；Meta 快照恢复 |
| Parser/Binder | 每种语句正反例；表达式优先级/括号/别名；错误位置；fuzz 不崩溃；名称歧义/类型不匹配/未知列 |
| Optimizer | 每条规则变换前后语义等价树形断言；索引选择；谓词/投影/limit 下推；join 顺序启发式；统计缺失退化；分区裁剪 |
| Executor | 每算子与内存参考实现对比；NULL 三值逻辑；类型/除零错误；内存限制/取消；写算子 workspace 语义 |
| Transaction | 状态机；TxnId term 唯一；锁兼容/等待/超时/重入/释放；死锁环检测与 victim；事务 abort 无版本；ReadIndex 模拟 |
| MVCC | 可见性公式全组合；更新/删除版本链；索引版本条目；GC 水位/活跃快照/墓碑清理；长事务 |
| Network | 帧编解码/半包/粘包/坏 CRC/超长/版本；Protobuf 往返；超时/迟到响应；连接断开；幂等缓存；连接池 |
| Raft | 模拟 transport/时钟的选举安全；日志复制/冲突回退/commit 当前 term；快照/安装；持久化顺序断言；重启恢复；图 8 场景；PreVote |
| StateMachine | 命令解码/确定性；重复/乱序 apply 拒绝；apply 幂等；快照与 applied_index；DDL/GC 命令 |
| Sharding | 编码/hash 固定向量；分区映射；等值/IN/无键路由；NotLeader hint 单调；路由表版本刷新 |
| Distributed Query | Fragment 生成；局部/全局聚合状态合并（COUNT/SUM/AVG/NULL/空分组）；结果合并排序；取消/超时 |

### 2.2 模拟依赖策略

- 时间为可注入 `Clock`；随机为带种子 PRNG；网络使用 `InMemoryTransport`（可注入延迟/丢包/重复/乱序/分区）；磁盘为 `DiskManager` 接口注入 `MockDisk`（可注入错误、延迟、截断写）。
- 禁止测试直接访问私有成员（除白盒 friend 测试且标注），以接口/可观察行为断言。

## 3. 集成测试

| 场景 | 步骤 | 断言 |
|---|---|---|
| SQL 全流程 | 建表/插入/查询/索引/更新/删除；重启再次查询 | 结果与基线一致；重启数据完整 |
| 数据持久化 | 提交后 flush/checkpoint/重启；未提交重启 | 已提交可见；未提交不存在 |
| 事务提交/回滚 | 显式 BEGIN/COMMIT/ROLLBACK；自动提交 | 隔离可见性；回滚不改变数据；锁释放 |
| 索引查询 | 建索引后等值/范围查询、更新索引键、删除 | 计划使用 IndexScan 且结果一致；索引与表同步 |
| 节点通信 | 三节点/多进程 RPC 请求响应、大消息分块、错误路径 | 响应正确、连接恢复、超时/背压按契约 |
| 单分片事务全链路 | Coordinator BEGIN/Execute/COMMIT → Leader/Followers | 提交后所有副本 apply 一致（状态哈希/查询）；failover 后已提交可读 |
| DDL 分布式 | CREATE TABLE/INDEX/DROP 在 Meta+多 Shard 流程；中途重试 | schema_version 一致；幂等；查询可用 |
| 分布式只读查询 | 单分片点查/多分片扫描/局部+全局聚合 | 与单机 SQL 结果逐行一致（排序规范化后） |

## 4. 并发测试

- **目标**：数据竞争、死锁、原子性/一致性、内存安全。
- **Buffer Pool**：多线程随机 Fetch/Flush/Evict，PageGuard 随机 Drop/移动；断言无重复读页、无 pin 泄漏（最终 pin=0）、无死锁。
- **B+Tree**：多线程并发插入/删除/范围扫描，操作结果可线性化验证（按 key 最终集合/计数）；TSan 无数据竞争；Latch 超时监控无死锁。
- **事务**：多线程事务读写随机行（含热点行），断言隔离级别允许的异常之外无脏读/丢失更新；死锁检测总能终止（有限时间）；提交后可见性/持久性。
- **WAL/Apply**：并发 Append/Flush 等待者分组唤醒正确（LSN 单调，flush 后的所有 ≤ lsn 记录持久）；apply 与 checkpoint 并发无撕裂。
- **RPC**：多连接/多线程请求响应按 request_id 匹配，重复请求幂等，背压不丢/不 OOM。
- **Raft**：并发 Propose、心跳与选举竞争，断言状态机安全（Raft 安全属性）与无死锁；TSan。
- **工具**：TSan 配置主要运行并发测试集；ASan+UBSan 运行全部测试；压力测试支持时长/种子参数（CI 短压力、本地/夜间长压力）。

## 5. 崩溃恢复测试

### 5.1 崩溃注入框架

- 子进程执行目标操作序列并在 `CrashPoint` 指定位置 `_exit(9)`（不 flush 用户态缓冲/不运行析构），模拟真正进程崩溃；父进程检查退出、重启子进程并运行验证。
- 磁盘写入可能处于 OS page cache（fsync 后持久）——测试以“进程崩溃”为主（OS 不重启），并另设模拟断电模式（通过可注入块设备/文件系统层丢弃未 fsync 写入）验证 WAL-before-data 与 Raft fsync 规则。

### 5.2 崩溃点与断言

| 崩溃阶段 | 注入点 | 断言（重启后） |
|---|---|---|
| WAL Append | `wal.append.before_write` | 未提交/未完成 index 不产生可见效果；数据与恢复前一致 |
| WAL Flush | `wal.write.after_write_before_fsync`、`wal.fsync.after` | 最后完整 APPLY_COMMIT 之前的数据有效；尾部损坏安全截断；无重复版本 |
| Page Modification | `apply.before_page_modify`、`apply.after_page_modify`、`buffer.evict.before_write`、`buffer.evict.after_write` | WAL-before-data 正确；页与 redo 后一致；checksum 正确 |
| Raft Replication | `raft.log.append.before_fsync`、`raft.log.after_fsync` | 多数派已确认的日志不丢；未持久日志可被覆盖；无错误提交 |
| Raft Commit/Apply | `raft.commit.before_apply`、`state.apply.mid` | 已提交命令最终全部 apply；`applied_index` 单调；无重复 |
| Snapshot | 创建 copy 中途、安装中途、meta 切换前后 | 旧快照可回退；最终状态一致；AppliedIndex/SnapshotIndex 对齐 |
| Checkpoint | begin/end/meta 写入各阶段 | 从旧 checkpoint 重放正确；无丢失已提交更新 |

### 5.3 验证手段

- 与无崩溃基线比较：页/记录模型哈希、查询结果集合、索引完整性、版本数量。
- 重复 apply 幂等断言：同一 index 重复重放后状态不变。
- 恢复性能仅记录指标不设虚假阈值。

## 6. 分布式故障测试

### 6.1 测试基础设施

- 可控 `InMemoryTransport`/网络代理：延迟分布、丢包、重复、乱序、单向/双向分区、连接断开、消息截断、重放旧消息；可固定种子复现。
- 多进程模式：启动 3/5 个真实进程，使用 kill -9、暂停（SIGSTOP 模拟慢/不可达）、重启；为测试注入故障端点仅在测试构建启用。
- 集群测试驱动：客户端持续发起写/读，记录已确认提交结果与读结果，使用线性一致性检查器（如按注册/调用历史验证）和最终一致性对比。

### 6.2 场景矩阵

| 场景 | 注入 | 验证 |
|---|---|---|
| Leader Crash | kill -9 当前 Leader（提交确认后） | 新 Leader 选出；已确认写不丢；未确认事务结果符合语义；读线性一致 |
| Follower Crash | kill -9 Follower；持续写；重启 | 多数派可用；重启后日志/状态追平；状态哈希一致 |
| Multi-Follower Crash | 杀死 Follower，再恢复 | 容错边界；不足多数派时拒绝服务 |
| Network Partition | 隔离 1 节点/多数派侧/对称分区 | 少数派不提交；多数派推进；恢复收敛；无脑裂 |
| Packet Loss/Delay/Reorder/Duplicate | 细粒度网络注入 | 最终一致；Raft 安全属性成立；无超时误报假失败 |
| Node Restart | 在各持久化点重启 | 本地 WAL + Raft 恢复正确；applied_index 对齐 |
| Log Conflict | 分区旧 Leader 产生未提交日志，恢复后冲突 | 新 Leader 已提交日志不变；旧冲突后缀截断 |
| Snapshot Recovery | 截断 Leader 日志迫使安装；注入安装崩溃/损坏 | 快照安装成功或被回退；状态一致 |
| 快照与日志截断 | 大量写入触发快照/日志清理 | 落后副本仍可追上；无日志空洞 |
| Coordinator Crash | kill Coordinator | 已提交事务可读；未提交事务被中止/超时；客户端重连正常 |
| 大消息/背压 | 结果集/快照块流式传输慢消费者 | 内存有界；背压生效；无崩溃/泄漏 |

## 7. Benchmark 设计

### 7.1 基准类型与工作负载

| Benchmark | 描述 | 关键变量 |
|---|---|---|
| Point Lookup | 主键等值查询（单分片/本地存储） | 数据规模、缓存命中/未命中（working set > buffer）、并发线程数 |
| Range Scan | 不同选择度/长度范围扫描 | 范围大小、索引顺序、是否覆盖索引 |
| Sequential Insert | 递增主键批量插入 | 批大小、事务大小、WAL flush 策略 |
| Random Insert | 随机主键插入 | 数据集大小、B+Tree 分裂频率 |
| Concurrent Read | 多线程读混合点查/范围 | 线程数、读写比、隔离级别 |
| Concurrent Write | 多线程写事务混合热点/离散键 | 并发度、冲突率、组提交参数 |
| Transaction Throughput | 混合 RW 事务（含锁竞争/死锁率） | 事务规模、隔离级别 |
| Raft Write Throughput | 单分片三副本提交吞吐/延迟 | 客户端并发、批大小、网络延迟/丢包、fsync 策略 |
| Distributed Query Throughput | 多分片扫描/聚合查询并发 | 分片数、结果集大小、并发查询数、路由命中 |
| Buffer Pool / Cache | 不同 pool size 下 hit ratio/IO | pool 大小、访问分布 |

### 7.2 度量指标与记录规范

- **QPS / Throughput**（ops/s 或 rows/s、bytes/s）。
- **延迟**：P50、P95、P99（以及 max 可选），记录预热时间与统计窗口。
- **资源**：CPU（user/sys/核数）、内存（RSS/pool 使用）、磁盘 I/O（IOPS/带宽/fsync 次数）、网络 I/O、Cache Hit Ratio、WAL/Raft 日志量与压缩/截断频率。
- **规范**：Google Benchmark 输出原始数据 + 脚本汇总；每个结论附硬件（CPU 型号/核数、内存、SSD/文件系统）、操作系统/编译器版本、编译选项、运行参数、数据集规模、随机种子、重复次数（均值/方差或分位数）；禁止只报告最好一次；对比不同版本使用同环境同脚本。

### 7.3 性能分析工具

- `perf stat`（IPC/cycles/cache miss/context switch）、`perf record` + FlameGraph 定位热点；
- 自定义指标：Buffer Pool 命中/淘汰/flush 等待、B+Tree latch 等待时间、WAL group commit 批次/等待、RPC 队列/延迟、Raft 复制延迟、apply 积压、锁等待/死锁率、GC 开销；
- 优化原则：先建立正确性测试与基准，再 Profile 验证瓶颈，每次优化有前后对比与回归测试。

## 8. 测试与质量门禁（验收）

1. 单元 + 集成 + Recovery 测试全绿（Debug、ASan/UBSan 配置）。
2. 并发测试在 TSan 配置下不报数据竞争；压力测试有限时间内无死锁/泄漏。
3. 分布式故障测试矩阵关键场景全部通过，线性一致性检查通过。
4. 每个 Phase 交付物有对应测试；不允许“未测试但宣称完成”。
5. Benchmark 基准脚本可运行并记录原始数据；不虚构、不提前填写数值。
