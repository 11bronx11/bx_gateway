# Bronx 内核框架重新测试计划

状态：修订审阅稿，仅修改计划，尚未执行本轮构建或测试。
日期：2026-09-20。

## 1. 本轮约定与目标

按本轮审阅意见确定：

- 覆盖整个内核框架及 L5 支撑层：`src/bronx/core`、`env`、`net`、`misc` 和这些组件实际调用的直接依赖。
- 普通 Debug、优化构建、ASan/UBSan、TSan 都要执行。已有 Fiber SAN 适配作为被测实现，不再把手工栈切换作为整体跳过 SAN 的理由。
- SharedFifo、WorkStealing 都验证正确性及集成稳定性；不修改默认模式，不另做模式性能优劣评审。
- 最终压力总计 **10 分钟**：同一压力场景顺序运行 FIFO 5 分钟、steal 5 分钟，不再安排 30 分钟/2 小时长压。
- 只测当前 Linux AArch64 环境，x86 不安排，也不作为本轮待完成事项。
- 移除上一版的吞吐回退 10%、p99 增长 25% 性能准入及其待确认项。吞吐/延迟作为运行观测，正确性、进展、排空和资源平衡作为准入。
- 本次交付仅为计划修订，具体补测和执行在后续实施阶段进行。

覆盖不能停在“测试了 Fiber、队列、停止”这样的模块级描述。完整编号、输入、预期、已有入口及待补场景见：

**[内核框架测试覆盖明细](KERNEL_FRAMEWORK_COVERAGE_2026-09-20.md)**

明细目前列出 26 个测试域、207 项单元/组件测试义务、14 个受控竞争窗口、12 条完整框架链路和 8 类压力内容。它们是待验证清单，不是已实现或已通过的测试数量。

主计划和覆盖明细共同构成执行范围。需要回答的具体目标如下：

| 测试域 | 本轮必须回答的问题 |
|---|---|
| CTX / FIB | ABI、寄存器、栈对齐、transfer、嵌套、异常、生命周期、reset、早唤醒和迁移是否正确 |
| STK | 尺寸归一、非法大小、保护页、需求分页、跨线程回收、池复用和失败回滚是否正确 |
| SCH / WAK | 单条/批量接纳、指针转移、pin、注入/本地/steal、公平性、idle 唤醒与停止交接是否正确 |
| FD / REA | 元数据发布、owner、取消代次、epoll 各方向、drop/abort/close 竞争及复用是否一致 |
| HK / ERR | Hook 表内各接口、短读写、非阻塞标志、EINTR、超时、取消、fortify 与 Fiber errno 是否逐项符合契约 |
| TIM | 一次性/循环、同期限、cancel/refresh/reset、条件对象失效、最早唤醒和时间边界是否可靠 |
| MTX / CON | owner、try_lock、递归/错误解锁、谓词等待、通知时机、取消交接和重获锁迁移是否正确 |
| FQ / TQ / SCP | 队满/队空、各生产消费模型、异常、close、consumer 退出、join/self-join、句柄寿命与创建关闭竞争是否正确 |
| CPU / OFF | CPU 线程隔离、限时背压、drain、默认池替换、结果/异常/取消、晚到完成和资源回收是否正确 |
| NET / STR | socket 各族/协议、listener admission、连接 hook、短读写、IOV_MAX、Stream 所有权和 drain 是否正确 |
| BA / ADR | 编解码边界、畸形输入、游标/iovec、地址类型/长度/掩码/路径是否正确 |
| BASE / CFG | 原生线程/锁/信号量、单例、Env/Config、listener 并发和配置生效时机是否正确 |
| LOG / APP | MPSC、TLS 缓冲、异步落盘、reload、FATAL、shutdown、启动失败、进程信号和停止顺序是否正确 |
| SAN | 适配在正常切换下无误报，同时越界、UAR、数据竞争和 UB 探针确实能被检出 |
| 完整框架链路 | 上述组件同时运行、故障恢复、部分启动失败和带积压停止时是否仍能完成操作并回收资源 |
| 最终稳定性/压力 | 连续混合负载中是否保持数据正确、各组件有进展、错误可解释、停止收敛且无持续资源增长 |

测试只能给出相应源码快照、平台、负载和时长下的证据。需要给出“内核框架在本轮条件下整体可用、稳定”的结论时，必须先通过单点、SAN、完整链路及最后压力四道检查。

## 2. 范围与契约边界

直接源码按覆盖明细逐 API 登记，目标以 `test/bronx/CMakeLists.txt` 和实际测试实现为准。框架整体测试允许使用 BxApplication/BxTcpServer 测试子类、真实 loopback TCP/UDP/UDS 和独立测试子进程。

排除 gateway/IP-ban 业务、`test/gateway`、`test/ipban`、`test/api_gw`、k6、网关 fuzz、Demo、生产 YAML/数据库和真实 `gw/hub/banctl` 运行。当前顶层 `bronx_core` 明确包含 gateway/IP-ban translation units 和 `tools/pool.cpp` 的网关 GwPool；构建该归档不构成业务测试覆盖，也不因此把 GwPool 纳入本轮。

必须保留以下实际契约：

- Fiber 可按 N:M 模式在 worker 间迁移；不得靠固定单 worker 或禁止迁移让测试变绿。
- 一个 fd 同一方向只有一个 waiter；`dropEvent` 不通知，`abortEvent/abortAll` 才取消并唤醒。原始 fd 的无同步 close/reuse 不被当作合法并发接口。
- `GetFiberErrno` 承担迁移后取错误值的契约；裸 libc errno 地址不提供跨 worker 保证。
- `requestClose` 不等待任务完成，`join` 等待已接受任务终结及 consumer 退出；任务抛异常后的 completed 是终结计数。
- 调度器 stop、连接 drain、scope join、CPU drain 不是同一个动作。先停止外部生产者，再保持依赖设施存活并排空，最后销毁。
- server drain 当前会取消 socket，不保证任意请求都成功完成；测试应区分成功、预期取消、明确拒绝及真正失败。
- 一次性 timer 参与停止判据；循环 timer 不强求在 stop 时容器已为空，必须验证不拖住停止且 manager 销毁后资源回收。
- offload 等待取消不终止 CPU 函数。测试只提交有限任务，单独等待晚到任务完成；不要求强制抢占任意 CPU 代码。
- 对公开 API 未定义的并发使用先登记契约缺口，不把 UAF/无定义行为写成“应该被安全拒绝”。

## 3. 分层执行范围

| 层级 | 必测内容 | 现有入口与补齐方向 |
|---|---|---|
| L0 单点与边界 | CTX 至 SAN 各测试域的适用接口、参数、失败分支 | 使用明细表关联的 test target，补足缺失断言/参数 |
| L1 调度集成 | 双模式、pin/迁移/早唤醒、空闲通知、停止交接 | scheduler/fiber migration/errno，以及 scheduler_perf 的正确性检查 |
| L2 I/O 集成 | Reactor + fd + Hook + timer + socket/stream | cancel/drain/core_lifecycle/Hook 参数化测试 |
| L3 同步与队列 | FiberMutex/Condition/FiberQueue/TaskQueue/Scope | 对 R-01 至 R-14 指定窗口控制先后次序 |
| L4 CPU 与应用生命周期 | offload/CPU pool/app/server/manager 销毁 | 结果、异常、取消、带积压停止、信号子进程 |
| L5 支撑层，必测 | 线程/原生锁/工具/单例、地址/ByteArray、Env/Config、日志/MPSC/crash | 包括全部相关 test_log_*、test_util、两个 chain 测试；不再仅做 smoke |
| L6 完整框架稳定性 | 覆盖附件 I-01 至 I-12 的混合链路与重复生命周期 | 扩展现有集成入口或增加 test_core_integration |
| L7 最终压力 | 单个持续工作的混合 harness，双模式合计 600 秒 | P-01 至 P-08；不能用反复启动短测试替代 |

`test_chain_integration` 是框架 Env/Config/Logger 测试；`test_chain_e2e` 是框架 TCP echo。二者均纳入。旧 echo 的固定端口、部分旧测试的固定路径/外部 DNS、基准的固定 CPU 0..3 假设，需要实施前修正为隔离资源和实际可用 CPU 集。

所有普通功能 target 逐项纳入映射；`bench_async_log` 等性能工具无需照默认参数全跑，复用其中有意义的边界/正确性场景。不存在的拟新增 target 不计为现成资产。

## 4. 先补齐的测试基础设施

这部分是计划中的实施工作，本次尚未改代码：

1. 核对现有 `check_core.mjs`（普通默认 28 个 target、SAN 26 个）与完整覆盖明细的差集。补充 manifest/runner，使 L5、新增 contract 和集成用例都被调度。
2. `check_scheduler.mjs` 的重复集合是子集，其他目标不能借用其运行轮数。逐 case 写清轮次、真实 mode/worker，纯函数不制造虚假的双模式覆盖。
3. 核心竞争使用 barrier、受控 eventfd 和现有 `FiberWaitObserver/OffloadWaitObserver`。需新增观察点时限制在测试构建，记录被强制到达的窗口。
4. 统一非零退出、信号、断言、SAN 诊断和输出完整性检查；预期故障检查类型、位置及期望退出原因。现有 `check_core` 对负向探针主要做正则匹配，仍需补足严格退出/定位判定。
5. 所有子进程有 deadline 和进程组清理；45 秒是短功能进程的默认上限，可按具体负载显式调整。压力另设上限，不套用 45 秒。超时要保留最后进展、线程栈等诊断，不能当作普通结束。
6. 动态 loopback 端口、专用 `/tmp/bronx_kernel_<run>/<case>`、测试自建 YAML/日志/数据；RAII 和父进程共同保证失败时回收，只删除本轮资源。
7. 对 allocation/eventfd/epoll/accept 失败采用局部测试注入或隔离子进程限制。时间边界使用测试时间来源，不改系统时钟；不制造宿主 OOM、满盘或全局 fd 耗尽。
8. 补一个按固定 seed 工作的混合框架 harness，贯穿 TCP/队列/offload/同步/timer/日志和最后 drain；短模式用于 SAN，持续模式用于最终压力。

## 5. 构建与 SAN 矩阵

配置、构建、测试各 profile 顺序进行，避免共享 `lib/` 归档被多配置并发写。使用新 build 目录、`--parallel 1`，仅构建纳入的 target，不执行默认全部产品构建。

| Profile | 选项 | 覆盖 |
|---|---|---|
| Debug | GCC，Debug，SAN 为空 | 全部普通单点/边界、控制时序、L5、完整框架 |
| RelWithDebInfo | GCC，-O2 -g1 -DNDEBUG | 同一功能矩阵、优化后迁移/竞争，最终 10 分钟压力 |
| ASan/UBSan | Clang，-O1 -g1 -DNDEBUG，address,undefined | 受管 Fiber、全部适用组件/L5/集成、越界/UAR/UB 正负探针 |
| TSan | Clang，-O1 -g1 -DNDEBUG，thread | 全部适用并发组件/L5/集成、控制时序及真实 race 探针 |

计划命令示例，**本轮未执行**：

```bash
cmake -S . -B build-kernel-debug -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=

cmake -S . -B build-kernel-rel -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DBRONX_SANITIZE= \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O2 -g1 -DNDEBUG'

cmake -S . -B build-kernel-asan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=address,undefined

cmake -S . -B build-kernel-tsan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=thread
```

每个 profile 配置后使用清单目标构建。例如现有核心 runner 会自行以 `--parallel 1` 构建精选 target：

```bash
node test/bronx/check_core.mjs build-kernel-debug 1
cmake --build build-kernel-debug --target \
  test_chain_integration test_chain_e2e test_app_env_config \
  test_scheduler_config test_socket test_socket_smoke \
  test_sync test_thread_caps test_singleton test_util \
  test_log_defaults test_log_json test_log_layer test_log_sampling \
  test_log_async fatal_barrier_async_log --parallel 1
```

这段仅示范现有入口，不能作为完整覆盖命令。完整 manifest 加入补测后按同样方式执行。项目不注册 CTest，直接运行 `<build>/test/bronx/<target>`，所有 profile 都保存编译及运行证据。

SAN 特殊处理必须精确到用例：

- raw `test_ctx` 普通构建必测，不把缺少受管生命周期的裸 jump 误当 SAN adapter 用例。
- `test_stack_pool` 当前 runner 在 SAN 下整体省略；本轮拆分非故障的池化/回收/并发部分纳入 SAN，guard/death/RLIMIT_AS 只在适用普通子进程验证。
- `test_fiber/test_fiber_migration` 的物理 mmap 栈地址断言按现有方式关闭 UAR fake stack；专用 adapter 和集成测试保持 UAR 检查开启。
- `_exit()` 结束的子用例没有完整退出泄漏检查。增加正常退出的生命周期/集成检查，在 ASan profile 开启 LSan，区分设计上的存活单例与泄漏。
- 不添加全局 race suppression、不关闭整模块插桩。若报错先判断产品问题、探针预期或 runtime 适配问题，均需留存。
- ASan/UBSan 与 TSan 严格分离；核对 sanitizer 负向探针未被优化掉，普通二进制不依赖 SAN runtime。

## 6. 执行顺序与稳定性轮次

| 顺序 | 动作 | 最低要求 |
|---|---|---|
| 1 | 固化源码/工具链/资源基线，核对覆盖缺口，补齐用例与 runner | 每个必测编号都有 case；未实现项不能计入通过 |
| 2 | Debug/优化全量功能与 L5 | 所有适用接口和错误分支各至少一次 |
| 3 | 双模式竞争与迁移 | 普通构建关键用例 30 轮；R-01 至 R-14 可控制窗口各方向累计至少 100 次 |
| 4 | ASan/UBSan 全量适用功能/L5/集成 | 正向清洁、负向检出；迁移/同步/队列/offload/close 关键集 10 轮 |
| 5 | TSan 全量适用功能/L5/集成 | 同上，核对受保护数据与真实 race 负向对照 |
| 6 | 无网关的完整框架稳定性 I-01 至 I-12 | Debug/优化各 10 轮；SAN 各至少一次，关键生命周期按上述 10 轮要求 |
| 7 | 最终优化构建混合压力 | 两模式顺序各 300 秒，总计 600 秒 |
| 8 | 回收资源、覆盖账本、结果报告 | 首次失败、补测、限制、最终结论全部可追溯 |

轮次指确实触发的 case 或受控窗口，不简单把重复 executable 的数量乘给所有测试。不同阶段已满足同一矩阵格时复用证据，避免无意义重复。10 分钟限定最终压力阶段，编译、单点及 SAN 验证另计耗时。

失败先定位并保留复现；不直接扩大压力掩盖问题。需要修复时实施阶段只处理内核/测试及必要联动，修复后重跑受影响矩阵，最后压力必须来自最终源码快照。

## 7. 最终 10 分钟混合压力

### 7.1 时间安排

使用无 SAN 优化构建，两个模式顺序运行，共 600 秒。每个 300 秒窗口含以下阶段，构建和事前连通检查不占窗口：

| 每模式时间 | 场景 |
|---|---|
| 0-30 秒 | 低负载与资源预热，采集稳定基线 |
| 30-120 秒 | TCP/队列/offload/锁/timer/日志持续混合运行 |
| 120-210 秒 | 有界 burst、慢读写、队满拒绝、主动取消、组件周转 |
| 210-270 秒 | 恢复常态输入，检查积压消退与所有组件继续推进 |
| 270-300 秒 | 停止新输入、关闭 scope/server、排空 CPU/I/O/日志并采集最终资源 |

提前排空可保持空闲到窗口结束，不能压测尚未满时长就退出计成功。排空超过该窗口则判失败，由父进程终止并清理；外层 watchdog 只留清理宽限，不把宽限算成成功。两模式任一失败，整轮压力不通过。

### 7.2 同时参与的组件

实际路径：`框架配置 -> 应用 -> listener -> TCP 分片帧 -> ByteArray -> bounded TaskQueue -> offload -> FiberCondition -> 响应`。同时运行定时器、FiberMutex 竞争、socketpair、外部/批量/派生任务、yield/迁移、日志 flush/局部配置 reload。

并发按主机实测余量设置，建议连接 32 -> 128 -> 256、活跃 Fiber 128 -> 1024、队列容量 1/64/256、CPU pool 有界积压；执行前锁定具体参数并记录。不能在主机吃紧时继续无界放大；未达到最高档记录实际档位。worker=1/2/可用多核的功能验证在前序完成，最终压力取可用多核档。

压力中周期性销毁/重建独立组件实例；全局 logger/application 按其实际生命周期使用，不假设支持反复 restart。最终 drain 顺序由有限任务依赖决定，I/O manager 和 CPU pool 必须活到使用它们的任务结束。

### 7.3 数据与进展断言

- 每个任务/请求携带唯一 ID、长度、序号和内容校验；按接纳集合核对终态，不只检查总和。
- 每个已接受任务最终成功或因计划内故障明确终结；拒绝项不能被执行。TaskQueue 的 completed 与业务成功数分开。
- 注入错误有明确阶段和预算，超出注入范围的错误立即失败；不能把所有 EAGAIN/超时都归为“压力正常”。
- 每个 worker、timer、consumer、CPU worker、日志 writer 都有进展计数。持续输入期间若超过 5 秒无预期进展，先采集诊断再失败。
- 每秒采集实际吞吐、p50/p95/p99、队列积压、RSS/PSS、FD、线程、活跃 Fiber 和 pending work；SAN 不用于吞吐比较。
- drained 静止点任务/消费者/事件计数归零；FD/线程按存活设施精确对账，全部销毁后回到基线。
- 栈池/allocator 缓存允许预热后保留；RSS 不机械要求等于启动值，需结合 mmap/munmap、栈池、FD、对象析构及多轮静止点判断。无法解释的持续增长不能判稳定。

不另外安排九 workload × scale × worker 的性能矩阵，也不要求 work-stealing 比 FIFO 快。现有 scheduler_perf 的唤醒/公平性/取消检查可复用作前序正确性检查。

## 8. 验收与覆盖要求

必须同时满足：

1. 覆盖附件每个适用编号都有明确 case、断言和本轮证据；需要补充的项不能因现有 runner 已 PASS 而省略。
2. 普通/优化、ASan/UBSan、TSan 各自的适用矩阵通过，双模式有实际 mode 和迁移 TID 记录。
3. SAN 正向无非预期报告，负向探针命中要求的诊断类型和位置。runtime 内部失败不能计作通过。
4. R-01 至 R-14 的竞争时序、I-01 至 I-12 的完整链路，以及最终 600 秒压力全部完成。
5. 无未解释崩溃、死锁、重复执行、数据损坏、丢任务、取消漏唤醒、提前 join 或资源泄漏。
6. 停止排空完成，所有测试子进程、线程、FD、UDS 和本轮临时资源已回收；用户数据与运行配置未被改变。

通过率按“用例/矩阵格”报告，另列断言数和 executable 次数，不混用。可以补普通构建的行/分支覆盖以查漏，但不以百分比替代状态机和竞争验证。未完成的必测项标为缺口，不能宣称完整通过。

x86、网关业务、跨机部署、数小时长稳均为已确定的范围外项目，不作为本轮必须补齐项。10 分钟结果只支持该时长的稳定性判断。

## 9. 失败处理与证据

固化 HEAD、dirty diff 摘要/哈希、纳入的未跟踪源码哈希、编译器/CMake 版本、实际 flags、CPU affinity/cgroup、内存/FD 限制。只记录测试相关环境，不转储密钥或无关运行配置。仅凭 HEAD 无法标识当前脏工作树的被测版本。

每条结果至少包含：

`coverage_id / case / profile / mode / workers / seed / input / expected / actual / exit / signal / duration / log`

失败保留首次日志、时序轨迹和运行参数。区分产品失败、测试断言错误、预期负向探针、工具链/环境阻塞；后续偶然通过不撤销未解释失败。历史文档中的 socket/armEvent 低频失败和同步总和异常作为复现线索，本轮不沿用其旧通过结果。

输出独立结果报告：单元与组件覆盖、SAN 结果、完整框架稳定性、10 分钟压力、资源收尾和剩余缺口。报告明确哪些新测试已落地、实际命令和执行次数；源码修复与测试修正分开说明。

本次仅更新本计划及覆盖附件，保留旧历史计划和报告，未开始实施或测试。
