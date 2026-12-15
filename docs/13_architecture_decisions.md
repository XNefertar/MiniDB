# 架构决策记录（ADR）

每个 ADR 记录背景、问题、候选方案、最终选择、原因、优缺点与后续调整条件。编号用于后续引用；实现阶段若改变决策，需更新对应 ADR 并新增记录。

---

## ADR-001：采用 B+Tree 作为核心索引与表组织

**背景**：项目已有 C++ LSM Tree 开发经验，本项目的目标是补齐数据库经典页式存储与事务能力，SQL 需要点查、范围扫描与有序索引。  
**问题**：存储索引选用 B+Tree、LSM Tree 还是 Hash 索引组合？  
**候选**：
- A. B+Tree（页式、原地更新、范围扫描友好、成熟 Buffer Pool 模型）
- B. LSM Tree（顺序写优、压缩、写放大/读放大/Compaction 复杂、与已有经验重复）
- C. Hash Index（点查 O(1)、无范围/排序支持、需要额外索引结构）

**决策**：B+Tree 作为主索引与表组织基础（表堆 + B+Tree 索引，第一版不实现聚簇复杂布局）；Hash 仅作为后续可选内存索引，不作主方案。  
**原因**：与 Page/Buffer Pool/WAL 教学与内核目标匹配；范围扫描与 SQL 排序/谓词下推自然；调试与正确性验证清晰；避免重复 LSM 项目。  
**优点**：读写均衡、范围查询高效、树高可控（16 KiB 页）。  
**缺点**：随机写导致页分裂与写放大，需 latch 并发协议；碎片与合并复杂。  
**后续调整**：高写入负载场景可评估 LSM 或批量导入优化；Merge 策略可按测试调整（当前第一版删除后可选延迟合并）。

---

## ADR-002：采用 Buffer Pool 与 Clock 页替换

**背景**：B+Tree/记录页必须缓存在内存并通过固定页接口访问，需要 page pin、淘汰、刷盘、并发保护与 WAL 协同。  
**问题**：是否引入 Buffer Pool？替换算法选 LRU 还是 Clock？  
**候选**：
- A. 直接 mmap/让 OS 缓存（失去页级 pin/latch/WAL-before-data 控制，难以精确测试崩溃）
- B. 自管 Buffer Pool + LRU（命中率高、需要链表/哈希维护与锁开销，并发淘汰复杂）
- C. 自管 Buffer Pool + Clock（ref bit 近似 LRU、O(1) 扫描、实现/并发简单，可配 LRU 对比）

**决策**：自管 Buffer Pool + 默认 Clock（提供 LRUReplacer 作为可选实验实现）。  
**原因**：页级生命周期（PageGuard pin/latch）、淘汰与 WAL 顺序必须由数据库控制；Clock 足够近似 LRU 且低开销，适合第一版正确性与性能平衡。  
**优点**：显式并发/恢复语义；可实现单一加载与可预测测试；Clock 实现简单。  
**缺点**：Clock 命中率可能低于精确 LRU；全局 page table 锁在极高并发下需优化（分片/无锁表后续）。  
**后续调整**：基准显示锁竞争/命中率问题时可切换 LRU/分片 page table/更优替换策略；但必须保持 WAL-before-data 与 PageGuard 契约。

---

## ADR-003：采用 Volcano 执行模型（第一版）

**背景**：需要执行 Scan/Filter/Projection/Join/Aggregate/Sort/写算子，团队熟悉迭代器模型，后续考虑向量化。  
**问题**：第一版选择 Volcano（`Init/Next`）还是 Vectorized Batch Execution？  
**候选**：
- A. Volcano 逐行迭代器：接口简单、算子独立易测试、内存占用可控，但虚函数/逐行开销高
- B. Vectorized 批执行：吞吐高、缓存友好，但类型/表达式/内存/Join/Aggregate 实现复杂度高，第一版范围风险大
- C. 混合（部分算子批量）

**决策**：第一版 Volcano；接口设计保留 `NextBatch` 扩展点，后续按基准热点逐步向量化。  
**原因**：先打通 SQL 语义与正确性，降低并发/内存调试复杂度；向量化优化需在执行器正确性基线上进行。  
**优点**：结构清楚、测试容易、适合教学/原型。  
**缺点**：吞吐/CPU 效率有限，表达式逐行解释开销。  
**后续调整**：Phase 6 或后续版本对 Scan/Filter/Projection/Aggregate 增加批处理接口，保持 Volcano 语义与结果一致。

---

## ADR-004：采用 MVCC + 行级锁（Read Committed 第一版）

**背景**：需要事务提交/回滚、读不阻塞写、分布式复制下版本确定性与崩溃恢复。纯两阶段锁（2PL）或纯 MVCC 各有取舍。  
**问题**：第一版隔离与并发控制方案？  
**候选**：
- A. 严格 2PL + 读写阻塞（无版本链简单；读阻塞写、并发差；死锁处理已有；实现锁与回滚复杂）
- B. MVCC（已提交快照读 + 写锁串行化写）：读不阻塞写，版本链/GC 复杂；与 Raft 提交顺序天然结合（commit_ts 由日志索引决定）
- C. OCC（提交时验证）：冲突高时重试多，写集暂存已有，可后续引入

**决策**：第一版采用 **MVCC 版本可见性 + 行级 X 写锁（Read Committed）**；未提交写不落共享页（Leader workspace），提交经 Raft 提交后 apply 创建带 `commit_ts` 版本。2PL/SSI 作为 RR/Serializable 扩展方向。  
**原因**：只读并发好；快照时间戳可由 Raft 索引确定，多副本一致；回滚无需物理 undo（只丢 workspace）；与 WAL redo-only 恢复简化契合。  
**优点**：隔离语义清晰、读扩展好、崩溃恢复简单、与分布式提交统一。  
**缺点**：版本链/GC 与长事务水位管理；大事务 workspace 内存/命令大小限制；RC 允许不可重复读需明确文档。  
**后续调整**：支持 RR（固定快照 + 版本保留）、Serializable（SSI/严格 2PL）；跨分片事务需全局时间戳与 2PC。

---

## ADR-005：采用 Raft 共识（每 Shard 独立 Raft Group）

**背景**：Shared-Nothing 多副本需要容错一致复制；静态集群规模适中，需要理解并实现完整安全性而非黑盒。  
**问题**：共识协议选 Raft、Multi-Paxos、还是依赖外部协调服务（etcd/ZooKeeper）？  
**候选**：
- A. Raft（易理解/工程化成熟、强 leader、日志复制清晰、快照/成员变更文档完善）
- B. Multi-Paxos（理论强但工程实现复杂、日志空洞/选主/学习复杂）
- C. 外置 etcd 仅做元数据（不解决数据复制与提交顺序；引入外部依赖）
- D. 3PC/2PC 无容错（不满足）。

**决策**：每 Shard 独立 Raft Group（默认 3 副本），自行实现完整 Raft 安全规则（持久化顺序、当前 term 提交、日志匹配、快照安装、PreVote 可配）。  
**原因**：满足线性一致复制与故障容错；与 SQL 单分片事务边界天然对应；可复用同一实现给 Meta Group；便于测试/控制故障。  
**优点**：安全可证明、实现可验证、无外部共识依赖；每个分片互不影响。  
**缺点**：Raft 与数据库状态机/WAL/快照集成复杂；单分片吞吐受 leader/fsync 限制；多 Raft group 资源管理需注意。  
**后续调整**：动态成员变更 Joint Consensus、Learner/Witness、多 Raft 共享传输批处理、ReadIndex lease 优化；若需跨地域可引入专门共识优化但保持安全规则。

---

## ADR-006：Raft Log 与本地数据库 WAL 的职责分离与绑定

**背景**：Raft 需要持久化复制命令日志，本地存储需要页级 redo 日志；若两者混合或各自决定提交，会产生语义冲突/重复恢复问题。  
**问题**：Raft Log 是否作为权威日志？本地 WAL 是否独立存在？如何保证 apply/快照/恢复一致？  
**候选**：
- A. 仅用 Raft Log（状态机 apply 直接改页不写本地 WAL；崩溃后靠重放全部已提交 Raft 日志，但日志被快照截断/重放代价高，且页部分修改无生理 redo 保护）
- B. Raft Log 与数据库 WAL 完全合并为同一日志（格式混合，复制/本地恢复耦合，快照/截断语义冲突）
- C. **Raft Log 作为复制与提交权威日志；本地 WAL 作为 apply 产生的物理 redo 日志**，通过 `(raft_index, raft_term)` 和 `APPLY_COMMIT` 绑定 `applied_index`；快照与 checkpoint 对齐。

**决策**：采用 C。具体规则：
1. Raft Log 决定提交顺序与 `commit_ts`（= log index）；客户端提交成功必须 Raft 多数派 fsync + Leader 本地 apply 完成。
2. 本地 WAL 由 `DBStateMachine::Apply` 为已提交 Raft 命令生成（生理 redo 记录 + `APPLY_COMMIT`），仅在本地用于崩溃恢复；每个 Raft index 的 PAGE_WRITE + APPLY_COMMIT 作为持久化原子批次（同批 fsync 后才更新 applied_index；页刷盘遵守 WAL-before-data 并等待批次完成）。
3. 恢复：先本地 WAL 重做到最后完整 APPLY_COMMIT → 与 Raft commit_index 对齐 → 重放/继续 apply `index > applied_index` 的已提交日志；重复 apply 按 index 幂等跳过。
4. Snapshot 记录 `last_included_index/term` 与本地 checkpoint 一致状态，创建/安装时与 `applied_index` 原子对齐；旧日志/WAL 按各自安全点截断（Raft 按 snapshot index，WAL 按 checkpoint LSN）。
5. 不允许本地 WAL/其他机制独立决定事务提交成功时间。

**原因**：职责清晰（复制提交 vs 本地物理恢复）；恢复快速且幂等；快照/日志截断各自独立；与 MVCC 的提交时间戳统一。  
**优点**：提交语义单一、崩溃恢复可验证、apply 确定性。  
**缺点**：两套日志带来磁盘/实现成本；apply/快照/checkpoint 需要严格同步；大事务单 Raft 命令大小限制。  
**后续调整**：大事务分片预写协议（Prepare+Commit 日志）需重新审视绑定；增量快照/并行 apply；本地 WAL 仍保持 redo-only（若引入物理 undo 需新 ADR）。

---

## ADR-007：第一版事务边界——单分片事务，预留 2PC

**背景**：跨分片原子事务需要分布式协调、全局时间戳、协调者故障恢复、参与者 Prepare 锁持久化，复杂度极高；第一版需在有限阶段内完成内核+分布式闭环。  
**问题**：第一版是否实现跨分片事务？边界如何定义？  
**候选**：
- A. 第一版实现完整 2PC + 全局 TSO（范围/风险大，阻塞核心目标完成）
- B. 只支持单分片事务，跨分片写直接拒绝；预留 `ITransactionCoordinator`/Prepare/CommitPrepared 命令与持久化状态接口
- C. 不定义事务边界，任意分片写（语义错误/不可恢复）

**决策**：采用 B。事务必须路由到单一 Shard Leader；写多分片或无法路由分片键返回明确错误；跨分片只读查询按每分片独立快照执行并在文档标注语义。  
**原因**：与每分片 Raft Group 对齐；MVCC commit_ts 使用分片日志索引即可，无需全局时钟；保证第一版正确性与可交付性。  
**优点**：提交协议简单、恢复清晰、无跨分片锁/协调者状态；为未来扩展明确接口。  
**缺点**：业务受限（跨分片写需应用层处理或拆表）；未来 2PC 需改造时间戳/状态机/Participant 持久化。  
**后续调整**：设计文档 05 已预留 2PC 接口与恢复/超时/协调者故障方案；引入时新增 ADR 与全局时间戳方案（TSO/HLC）。

---

## ADR-008：采用固定逻辑分区 + Hash 分片与静态映射

**背景**：Shared-Nothing 需数据分布与路由；第一版要求可落地、可测试，后续可演进扩容。  
**问题**：分片方案选 `hash % N`、一致性哈希、Range 还是固定逻辑分区？  
**候选**：
- A. `hash(key) % N`：简单但扩缩容重映射几乎所有 key
- B. 一致性哈希：扩缩容移动少但虚拟节点/元数据/负载均衡复杂
- C. **固定逻辑分区（默认 256）+ partition→shard 静态映射**：扩容迁移分区粒度，路由简单
- D. Range 分片：范围查询裁剪好但热点/分裂合并复杂

**决策**：第一版 C（表默认按主键或指定 shard key 哈希到 256 逻辑分区，静态映射到 Shard；元数据经 Meta Raft/配置版本管理）。预留 Range/一致性哈希与在线迁移扩展。  
**原因**：实现简单、键映射稳定、扩容路径清晰、测试容易；避免引入不必要分布式协调；256 分区对小集群足够且支持后续迁移。  
**优点**：路由快、可分区裁剪等值/IN；扩容无需重算 key 哈希。  
**缺点**：哈希分区无法裁剪范围查询；热点分区可能倾斜；分区数固定限制极端规模；迁移需后续实现双写/切换。  
**后续调整**：支持可配置分区器/Range Sharding、一致性哈希、二级索引全局/局部策略、迁移状态机与双写。

---

## ADR-009：自研 TCP RPC + Protobuf，而非引入 gRPC/成熟框架

**背景**：项目目标包含 Linux 网络编程/epoll/线程池；需要 RPC 满足超时、重试、幂等、快照分块、Raft 传输与故障注入。  
**问题**：网络层选成熟 RPC 框架还是自研？  
**候选**：
- A. gRPC：功能全但 HTTP/2/依赖/线程模型重，调试与教学价值偏离
- B. brpc/Thrift：成熟但引入大依赖、定制故障注入/分帧/调度受限
- C. **自研 TCP + epoll + 长度/CRC 分帧 + Protobuf RPC**：完全控制、依赖少、契合需求
- D. 裸 TCP 自定义无 Protobuf（手写序列化易错/维护差）

**决策**：C。Protobuf 负责消息 payload 与部分持久化命令（Raft command），固定头负责分帧/路由/校验；RPC 层实现超时、幂等缓存、连接池、背压。  
**原因**：掌握完整系统栈；减少不必要依赖；故障注入与测试可控；满足性能与安全需求（在严格测试下）。  
**优点**：轻量可控、可学习/可验证、分帧与校验清晰。  
**缺点**：需自行保证流控/超时/连接管理/兼容性；功能不如成熟框架丰富（无现成负载均衡/TLS 等）。  
**后续调整**：需要 TLS/服务发现/复杂流式时可引入传输层增强或选型替换（保持 RPC 接口抽象）；始终保留分帧/校验/幂等契约。

---

## ADR-010：默认 Leader Read（ReadIndex），不默认 Follower 本地读

**背景**：Raft 下 Leader 可能网络分区但仍自认为 Leader（未启用 lease/CheckQuorum 时），Follower 可能落后；强一致读需确认领导权与已提交进度。  
**问题**：第一版读一致性方案？  
**候选**：
- A. Leader 本地直接读（无确认）→ 可能返回过期/脑裂旧数据，不安全
- B. ReadIndex（Leader 记录 commit_index，向多数派确认领导权，等待 applied_index >= read_index）→ 线性一致、不依赖时钟
- C. Lease Read（依赖有时钟漂移假设，性能好）
- D. Follower 本地读（可能 stale，仅适合显式 stale read）
- E. Follower Read 转发 ReadIndex 到 Leader 并等待 applied（强一致但多一跳）

**决策**：第一版默认 **Leader Read + ReadIndex**（可批量合并）；Follower 本地读仅在显式 Stale Read 接口启用且返回的 read_ts 明确标注过期语义；Lease Read/Follower Read 作为后续优化（必须保证安全条件）。  
**原因**：ReadIndex 无时钟假设、实现与 Raft 兼容、安全清晰；Leader Read 与写路由一致。  
**优点**：线性一致可验证；避免脑裂旧读；实现不复杂。  
**缺点**：每次读需多数派确认（可批量合并降低开销），延迟受网络影响；Follower 无读扩展能力。  
**后续调整**：实现 Lease Read（有界时钟/心跳）与 Follower Read（转发 ReadIndex + wait applied）并在基准达标后作为可选开关；默认安全策略不变。

---

## ADR-011：Page Size 固定 16 KiB

**背景**：页大小影响 B+Tree 高度、IO 放大、缓存帧大小、WAL 记录与格式。  
**问题**：4/8/16 KiB 如何选？  
**候选**：4 KiB（低写放大但树高/页数多）；8 KiB（折中）；16 KiB（低树高/IO 次数少，写放大高）。  
**决策**：固定 16 KiB 编译期常量（见 00 术语与 15 格式），不运行时可变。  
**原因**：减少 B+Tree 层数与 IO 请求数，适合行数据批量/索引键；简化格式与测试；现代 SSD/顺序 WAL 可接受写放大。  
**优点**：树更矮、缓存页管理效率高、单页容纳更多记录。  
**缺点**：小记录浪费空间、单次写回成本高、内存受限时帧数少。  
**后续调整**：若大记录/小内存场景基准显示劣势，可做页大小编译选项的独立格式版本（需版本化格式/迁移，不默认更改）。

---

## ADR-012：统一错误模型：Status/Result 为主，异常仅限不可恢复程序错误

**背景**：C++ 异常在并发/网络/回调/RPC 边界难以一致处理；数据库大量可预期错误（IO、锁、语法、NotLeader）。  
**问题**：错误处理选异常还是错误码？  
**候选**：异常（可能被忽略/跨线程复杂/性能不确定）；错误码全局变量；**Status/Result<T> 显式返回 + 异常仅用于不变量/构造失败**。  
**决策**：采用 Status/Result<T>（`[[nodiscard]]`），错误码分类；异常不用于正常控制流、不跨边界；顶层捕获未知异常转内部错误/致命日志。  
**原因**：强制调用方处理、性能可预测、跨线程/RPC 易序列化、测试可断言错误码。  
**优点**：显式、可组合、调试清晰、适合系统层。  
**缺点**：样板代码（宏/辅助缓解）、错误上下文需谨慎避免热路径分配。  
**后续调整**：引入轻量 `StatusOr`/错误上下文改进，但保持错误码模型与跨边界规则。

---

## ADR-013：Snapshot 与本地 Checkpoint 原子对齐

**背景**：Raft 快照需包含状态机在 `last_included_index` 的精确状态；本地数据页/WAL/checkpoint 是异步刷盘的。  
**问题**：如何生成/安装快照并与本地存储/WAL 对齐？  
**候选**：
- A. 逻辑导出当前内存态（一致性难保证/慢/需覆盖所有结构）
- B. **暂停/屏障 apply，触发 Storage Checkpoint（flush 页 + meta），原子写入 snapshot 目录与元数据，记录 index/term/checkpoint_lsn/checksum，再截断 Raft 日志**；安装时流式接收→临时目录→校验→原子替换/更新 meta 与 applied_index。
- C. 仅拷贝 Raft 日志不截断（日志无限增长，不可行）。

**决策**：B（第一版在 apply 间隙暂停并完成快照，后续可增量/无停顿）。  
**原因**：保证快照与 `applied_index` 精确对应；利用已有 checkpoint/recovery 路径；安装原子可回退。  
**优点**：状态一致可验证；恢复简单；快照可独立校验。  
**缺点**：快照创建有短时 apply 停顿；全量快照 IO/空间开销；安装需处理失败回退。  
**后续调整**：增量快照/COW 页快照、后台快照减少停顿、快照压缩/并行传输。

---

## ADR-014：DDL 由 Meta Raft Group 协调并广播到各数据 Shard

**背景**：SQL DDL 需在分布式 Catalog 与所有数据分片上一致生效；Catalog 查询需低延迟。  
**问题**：元数据存哪里、DDL 如何跨 Shard 原子/幂等？  
**候选**：
- A. 仅 Coordinator 本地文件（多 Coordinator/故障不一致，无法复制）
- B. 每 Shard 独立 Catalog 无全局权威（schema 不一致/ID 冲突）
- C. **Meta Raft Group（Shard 0）权威 Catalog + DDL 协调：Meta 提交 Prepare/Commit，向各 Shard 发幂等 ApplyDdl Raft 命令，Coordinator 缓存不可变 Schema 快照与 schema_version**

**决策**：C。第一版 DDL 串行化（同一时间一个 DDL 操作），幂等键 `DdlOperationId`，失败可重试/补偿；普通查询携带 schema_version 校验。  
**原因**：统一权威、可复制、与 Shard 存储/快照恢复一致。  
**优点**：多节点 Catalog 一致；DDL 可恢复重试；schema 版本校验防旧计划执行。  
**缺点**：DDL 实现与测试复杂（部分失败/重试）；Meta Group 成为元数据写瓶颈；schema 变更在线并发需额外协调。  
**后续调整**：并行/异步 DDL、在线 schema 演进、多 Meta Group 分片、统计信息独立管理。

---

## ADR-015：集群管理第一版采用静态配置 + Meta 元数据，不基于健康状态自动变更成员

**背景**：动态成员变更/服务发现复杂且易误触发脑裂；第一版聚焦数据复制正确性。  
**问题**：节点/分片成员如何管理？  
**候选**：静态配置文件 + 启动校验 + 健康/Leader hint 缓存；或引入动态选主/成员变更/外部服务发现。  
**决策**：静态配置 + Meta Raft 持久化元数据；健康仅用于路由提示/告警，不作为 Raft 成员变更依据；配置变更需受控离线/后续 Joint Consensus。  
**原因**：避免健康误判导致错误成员变更/数据丢失；实现简单可测试；Raft 自身处理副本故障选举。  
**优点**：安全边界清晰、部署可预测、无外部依赖。  
**缺点**：扩容/替换节点不自动；运维需改配置重启/后续工具。  
**后续调整**：Joint Consensus 成员变更、动态注册/服务发现、分区迁移协调器。

---

## 决策索引

| ADR | 主题 | 主要相关文档 |
|---|---|---|
| 001 | B+Tree | 03, 13 |
| 002 | Buffer Pool/Clock | 03 |
| 003 | Volcano | 04 |
| 004 | MVCC RC | 05 |
| 005 | Raft | 06 |
| 006 | Raft Log vs WAL | 03, 06, 09 |
| 007 | 单分片事务边界 | 05, 07 |
| 008 | 固定逻辑分区 Hash | 07 |
| 009 | 自研 TCP RPC + Protobuf | 08 |
| 010 | Leader Read/ReadIndex | 06, 05 |
| 011 | 16 KiB Page | 03, 15 |
| 012 | Status/Result 错误模型 | 02, 12 |
| 013 | Snapshot/Checkpoint | 06, 09 |
| 014 | Meta Catalog DDL | 02, 04 |
| 015 | 静态集群配置 | 02, 08 |
