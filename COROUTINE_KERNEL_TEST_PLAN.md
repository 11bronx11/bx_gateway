# 协程内核框架测试计划

日期：2026-09-16

本计划针对 Bronx 的协程内核和运行时框架。当前轮次已经执行了首轮基线，后续提交和发布检查按本文的分层、命令和准入条件进行。网关、IP-ban、`gw`/`hub` 进程、业务 YAML、数据库和 Demo 均不在本轮范围内。

## 1. 范围和事实边界

直接测试范围：

- `src/bronx/core`：`BxCtx`、`BxFiber`、`BxScheduler`、`BxIoManager`、epoll 事件、hook、timer、stack pool、FiberMutex/FiberCondition、`BxFiberQueue`、TaskScope/TaskQueue、CPU pool 和 offload。
- 直接支撑内核的 `src/bronx/env`、`src/bronx/misc` 和 `src/bronx/net` 路径：线程、errno、应用停止、socket/stream、TCP listener 生命周期。
- `test/bronx` 直执行测试和 `check_core.mjs`、`check_scheduler.mjs`；本项目不依赖 CTest 注册测试。

当前 CMake 的 `bronx_core` 静态库仍会编译 gateway/IP-ban translation units，这是构建布局事实，不等于本计划覆盖了网关行为。所有结论只针对实际运行的内核测试进程。

核心契约：

1. 上下文切换保持 AArch64 ABI/寄存器、栈地址终生固定、保护页、栈池复用和 Fiber 状态转换；嵌套、异常、reset 和跨 worker 恢复不能破坏 caller/errno。
2. `shared`（共享 FIFO）与 `work_stealing` 两种调度模式都保持投递一次、执行一次、固定 worker 任务不越界、注入队列可见、公平性和停止计数收敛。
3. Reactor 的 arm/drop/abort/close 必须按 fd owner 路由；同一 fd 同一方向只允许一个 waiter，取消要唤醒协程，pending event、scheduled task 和 active worker 最终归零。
4. hook 的阻塞式调用在启用 hook 的 IoManager Fiber 中让出线程，在就绪、超时、取消、跨 worker 恢复后保持 POSIX 返回值和 Fiber errno 语义。
5. 同步原语和队列在通知与取消竞争、持锁迁移、关闭、外部线程投递、join/self-join 下不能丢通知、死锁或重复执行。CPU offload 的结果/异常由 mutex 建立可见性，eventfd 只作为完成唤醒。
6. stop/drain 是协作式排空：已接受任务必须完成，等待中的 I/O/offload 要得到取消恢复；框架不强杀任意 CPU 函数。

## 2. 测试分层和映射

| 层级 | 目标 | 主要直测目标 | 通过条件 |
| --- | --- | --- | --- |
| L0 上下文和栈 | ABI、寄存器、Fiber 状态、栈边界/复用 | `test_ctx`、`test_stack_pool`、`test_fiber`、`test_fiber_sanitizer` | 所有断言通过；栈布局和 reset 结果符合固定地址契约；预期故障探针命中指定诊断 |
| L1 调度和迁移 | FIFO、注入、steal、pin、公平性、唤醒、配置快照、跨 worker Fiber/errno | `test_scheduler_basic`、`test_scheduler_stealing`、`test_scheduler_config`、`test_fiber_migration`、`test_fiber_errno` | 两种模式均无丢任务/重复执行/错误 worker；队列统计和迁移断言满足测试要求 |
| L2 Reactor、hook、timer | epoll 注册/所有权/取消、foreign-thread close、超时、定时器重排、socket 语义 | `test_core_lifecycle`、`test_iomanager_cancel`、`test_iomanager_drain`、`test_timer`、`test_socket_stream_semantics`、`test_tcp_server_lifecycle`、`test_hook_fortify` | 返回码（`EINVAL/EEXIST/EBUSY/ECANCELED/ETIMEDOUT`）正确；无悬挂 waiter、fd 泄漏或计数残留 |
| L3 同步和工作队列 | FiberMutex/Condition 的通知-取消仲裁、MPMC 队列、TaskScope join/close、线程投递 | `test_fiber_sync`、`test_fiber_sync_races`、`test_fiber_queue`、`test_task_queue` | 关闭前后 accepted/completed 一致；通知不丢；self-join 被拒；取消后可再次 join；每个 payload 恰好一次 |
| L4 CPU offload 和停止 | move-only 结果、异常、void、迁移、晚到完成、FD 复用保护、综合 stop | `test_cpu_pool`、`test_offload_migration`、`test_offload_fd_leak`、`test_iomanager_drain`、`test_app_shutdown`、`test_app_lifecycle` | CPU 不运行在 reactor；取消返回 `ECANCELED`；晚到任务保留 capture 并最终释放；stop 后 pending/active 为零 |
| L5 重复和 SAN | 竞态窗口、地址/生命周期错误、UB、数据竞争 | `check_scheduler.mjs`、`check_core.mjs` | deadline 内完成；无非预期非零退出、超时或 sanitizer 诊断；负向探针必须命中预期报告而非“仅退出非零” |

## 3. 构建矩阵

每个构建目录独立配置，普通 Debug/RelWithDebInfo 由于共享根目录 `lib/`，应串行构建和链接。SAN 构建使用独立的 `lib-address-undefined`/`lib-thread` 与 `bin-*` 输出。

| 配置 | 编译器/选项 | 用途 |
| --- | --- | --- |
| Debug | GCC 13，`-DBRONX_BUILD_TESTS=ON` | 断言、L0-L4、故障路径和调试日志 |
| RelWithDebInfo | GCC 13，`-O2 -g1 -DNDEBUG` | 优化后跨 worker、停止和时间窗口回归 |
| ASan/UBSan | Clang 18，`-DBRONX_SANITIZE=address,undefined` | 栈越界、UAR、FD/对象生命周期、UB |
| TSan | Clang 18，`-DBRONX_SANITIZE=thread` | 同步和跨线程数据竞争；不得和 ASan/LSan 合并 |

`FiberSanitizer` 只为受管 `BxFiber` 的栈切换提供 ASan/TSan 上下文。原始 `BxCtx::jump`/汇编调用者没有自动获得该生命周期，因此 `test_ctx` 的 ABI/寄存器测试在普通构建执行；SAN 下不把它误判为协程栈适配覆盖。

## 4. 可复现命令和准入门槛

### 4.1 普通全量内核检查

```bash
cmake -S . -B build-bx-hardening -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DBRONX_SANITIZE=
cmake --build build-bx-hardening --parallel 1
node test/bronx/check_core.mjs build-bx-hardening 1
```

准入：shared/steal 双模式共 56 个直执行进程全部通过，包含 `test_ctx` 和 `test_stack_pool`。

### 4.2 Debug/优化重复稳定性

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --parallel 1
node test/bronx/check_scheduler.mjs build-bx-tests 30 \
  build-bx-tests/core-lifecycle-checks-20260916.json lifecycle

cmake -S . -B build-bx-sync-rel -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-sync-rel --parallel 1
node test/bronx/check_scheduler.mjs build-bx-sync-rel 30 \
  build-bx-sync-rel/core-lifecycle-checks-20260916.json lifecycle
```

准入：每个配置 318 个进程全部通过，FIFO/steal 各 159 个；其中五个新增生命周期目标各执行 31 次/模式，四个既有专项回归各执行 1 次/模式。

### 4.3 ASan/UBSan 和 TSan

```bash
cmake -S . -B build-bx-hardening-asan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=address,undefined
cmake --build build-bx-hardening-asan --parallel 1
node test/bronx/check_core.mjs build-bx-hardening-asan 1

cmake -S . -B build-bx-hardening-tsan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=thread
cmake --build build-bx-hardening-tsan --parallel 1
node test/bronx/check_core.mjs build-bx-hardening-tsan 1
```

准入：

- ASan/UBSan：52 个正常双模式检查通过；`asan-overflow`、`asan-uar`、`asan-io-overflow` 仅作为负向探针，以退出 1 且分别命中预期 ASan 报告计入通过，总计 55 项。
- TSan：52 个正常双模式检查通过；`tsan-race` 以退出 66 且命中源定位 data-race 报告计入通过，总计 53 项。
- 任何未预期的 sanitizer 报告、超时、崩溃或错误退出均失败。

脚本默认每个进程 45 秒并保存日志/`results.json` 到 `<build>/core-validation/`；测试必须直接运行构建树中的二进制，不依赖相对 `../` 路径或外部 HTTP 工具。

## 5. 本轮基线证据（2026-09-16）

| 运行 | 结果 | 证据 |
| --- | --- | --- |
| 无 SAN `check_core` | 56/56 通过，shared/steal 各 28 | `build-bx-hardening/core-validation/2026-09-16T01-10-10.428Z/results.json` |
| ASan/UBSan `check_core` | 55/55 通过（52 正常 + 3 预期探针） | `build-bx-hardening-asan/core-validation/2026-09-16T00-56-59.455Z/results.json` |
| TSan `check_core` | 53/53 通过（52 正常 + 1 预期探针） | `build-bx-hardening-tsan/core-validation/2026-09-16T00-58-49.547Z/results.json` |
| Debug lifecycle 重复 | 318/318 通过，FIFO/steal 各 159 | `build-bx-tests/core-lifecycle-checks-20260916.json` |
| RelWithDebInfo lifecycle 重复 | 318/318 通过，FIFO/steal 各 159 | `build-bx-sync-rel/core-lifecycle-checks-20260916.json` |
| TSan lifecycle 重复 | 318/318 通过，FIFO/steal 各 159 | `build-bx-hardening-tsan/core-lifecycle-checks-20260916.json` |
| 格式检查 | `git diff --check` 通过 | 工作树命令结果 |

首轮与 ASan 并行启动的完整 TSan 中曾出现一次 `test_fiber_sync-steal-1` 逻辑断言（`sum=120`，预期 `190`），没有 TSan race 报告；随后该目标在 steal 模式单独重复 20 次、TSan lifecycle 双模式 30 轮全部通过，完整 TSan `check_core` 重跑也 53/53 通过。该事件暂按“未复现的调度时序风险”记录，不得从计划中删除；后续稳定性门槛应增加重复次数或保留失败日志做对比。

构建期间还观察到 `test_socket_stream_semantics.cpp:44` 忽略 `write()` 返回值的 GCC warning。它没有造成当前失败，但应作为独立 warning debt 处理，不能用“测试通过”覆盖。

## 6. 后续执行顺序

1. 每次修改 `fiber/exec/reactor/io_hook/timer/sync/queue/offload`：先执行对应 L0-L4 目标，再执行 Debug 和 RelWithDebInfo 的 lifecycle 30 轮。
2. 修改栈、上下文、hook 或对象生命周期：追加完整 ASan/UBSan `check_core`；修改锁、队列、跨线程路由或 stop：追加完整 TSan `check_core`。
3. 合并前保持四个矩阵均为绿：普通全量、普通重复、ASan/UBSan、TSan；所有 negative probe 必须检查诊断类型和源位置。
4. 发布前将 lifecycle 重复提高到至少 100 轮/模式；对 TSan 可先运行生命周期子集，再运行完整核心集，保留每轮 JSON 和失败进程日志。
5. 单独安排 Linux AArch64 之外的 x86-64 native、不同 worker 数、高 FD/内存压力、FD exhaustion、时钟回拨、长时间 soak 和故障注入；这些不应被当前单机结果代替。

## 7. 未覆盖边界和风险

- 当前证据只来自 Linux AArch64、GCC 13 普通构建和 Clang 18 SAN 构建；没有 x86-64 native ABI 结果。
- raw `BxCtx` 调用方、信号/异步回调中的任意栈切换不属于 `FiberSanitizer` 适配范围。
- 一个 fd 的一个方向只支持一个 waiter；调用方必须避免独立关闭/复用仍在操作中的原始 fd 整数。
- offload 和 stop 都是协作式的；框架不会强制终止任意阻塞或 CPU 函数，CPU pool 需要单独 drain。
- eventfd 只负责唤醒/完成提示，结果和异常可见性依赖状态 mutex；不能把 eventfd 当作业务数据同步原语。
- 本计划不声明网关进程、生产部署、HA/failover、容量或性能认证；scheduler performance bench 另行建立基线。

## 8. 内核压测和性能实测

### 8.1 环境和测量方法

本轮使用当前工作树 HEAD `7f120543f9828cf0fbe8fe2e219a92661a2d3e85` 的源码，在 Linux AArch64、4 个在线 CPU（0-3）、单 NUMA 节点上执行。编译器为 GCC 13.3，C++20，`RelWithDebInfo`；scheduler_perf 独立工程使用 `-fno-omit-frame-pointer`，worker 开启 `bindWorkers=true`，SAN 不参与性能计时。执行时系统 load 较低，cgroup 没有配置 `cpu.max` 限额；仍不能排除宿主机其它任务的影响。

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-perf-20260916 \
  -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-scheduler-perf-20260916 --parallel 1
node test/bronx/scheduler_perf/check_fixed.mjs \
  build-bx-scheduler-perf-20260916 \
  build-bx-scheduler-perf-20260916/fixed-checks-20260916.json
```

`run.mjs` 每组先丢弃 1 次 warmup，再把 workload 和模式确定性打乱后串行执行；每个结果包含 wall time、吞吐、`getrusage` CPU 时间、每 31 个操作采样的 p50/p99 延迟、进程上下文切换、stop 时间和 4 个 CPU 的执行计数。任务完成后逐项校验恰好执行一次。此次没有用 `perf stat` 归因：主机 `perf_event_paranoid=4` 拒绝 PMU 访问，未修改系统安全配置。

### 8.2 负载定义和规模

| 负载 | 含义 | scale=1 的工作量 | scale=8/16 的工作量 |
| --- | --- | ---: | ---: |
| `external` | 管理线程逐条注入 callback | 131,072 tasks | 1,048,576 / 2,097,152 tasks |
| `batch` | 管理线程每批 64 个 callback | 131,072 tasks | 1,048,576 / 2,097,152 tasks |
| `fanout` | 32 个父 Fiber 派生短任务 | 131,072 tasks | 1,048,576 / 2,097,152 tasks |
| `skew` | 单个父 Fiber 派生全部短任务 | 131,072 tasks | 1,048,576 / 2,097,152 tasks |
| `cpu` | 每任务约 12,000 次 xorshift | 16,384 tasks | 131,072 / 262,144 tasks |
| `mixed` | 99% 短计算 + 1% 长计算 | 16,384 tasks | 131,072 / 262,144 tasks |
| `yield` | 128 Fiber 自投递并 yield | 131,072 resumes | 1,048,576 / 2,097,152 resumes |
| `timer` | 128 Fiber hooked `usleep(1000)` | 8,192 waits | 8,192 waits |
| `socket` | 128 socketpair 一字节读写回显 | 32,768 round trips | 262,144 / 524,288 round trips |

### 8.3 当前源码实际结果

以下均为 FIFO 与 work-stealing 的正式运行中位数：scale=1/8 为 1/2/4 worker 各 3 次，scale=16 为 1/2/4 worker 各 5 次。`steal/FIFO` 大于 1 表示吞吐提升，小于 1 表示该负载下退化。

| 负载 | w | scale=1 FIFO/steal ops/s | steal/FIFO | scale=8 FIFO/steal ops/s | steal/FIFO |
| --- | ---: | ---: | ---: | ---: | ---: |
| external | 1 | 2.93M / 2.92M | 0.997 | 2.96M / 2.87M | 0.969 |
| external | 2 | 2.26M / 2.93M | 1.292 | 2.25M / 3.22M | 1.429 |
| external | 4 | 2.61M / 3.64M | 1.397 | 2.88M / 4.09M | 1.419 |
| batch | 1 | 3.36M / 3.39M | 1.010 | 3.50M / 3.48M | 0.994 |
| batch | 2 | 2.96M / 3.48M | 1.174 | 2.75M / 3.46M | 1.259 |
| batch | 4 | 3.27M / 4.93M | 1.509 | 3.31M / 4.77M | 1.441 |
| fanout | 1 | 3.20M / 3.19M | 0.998 | 3.17M / 3.15M | 0.994 |
| fanout | 2 | 2.26M / 3.63M | 1.608 | 2.37M / 4.08M | 1.721 |
| fanout | 4 | 2.47M / 3.50M | 1.415 | 2.47M / 4.61M | 1.864 |
| skew | 1 | 2.61M / 2.48M | 0.949 | 3.23M / 3.21M | 0.994 |
| skew | 2 | 1.96M / 2.00M | 1.021 | 2.44M / 2.32M | 0.947 |
| skew | 4 | 2.42M / 2.23M | 0.925 | 2.48M / 2.25M | 0.906 |
| cpu | 4 | 156k / 158k | 1.012 | 152k / 160k | 1.052 |
| mixed | 4 | 148k / 157k | 1.066 | 161k / 161k | 1.000 |
| yield | 4 | 2.96M / 7.83M | 2.646 | 3.13M / 13.45M | 4.304 |
| timer | 4 | 95.6k / 102.5k | 1.072 | 82.9k / 88.2k | 1.065 |
| socket | 4 | 369k / 381k | 1.033 | 402k / 406k | 1.009 |

scale=16、5 次正式样本的完整矩阵如下，先列不同 worker 数的吞吐比，再列 4-worker 的吞吐和采样延迟：

| 负载 | 1-worker steal/FIFO | 2-worker steal/FIFO | 4-worker steal/FIFO |
| --- | ---: | ---: | ---: |
| external | 1.002 | 1.339 | 1.281 |
| batch | 0.990 | 1.236 | 1.374 |
| fanout | 1.002 | 1.665 | 1.807 |
| skew | 1.084 | 0.941 | 0.947 |
| cpu | 0.999 | 0.990 | 0.991 |
| mixed | 0.997 | 0.996 | 1.013 |
| yield | 0.994 | 3.569 | 4.326 |
| timer | 1.009 | 1.012 | 1.022 |
| socket | 0.993 | 0.986 | 0.996 |

| 负载 | FIFO ops/s | Steal ops/s | steal/FIFO | FIFO p50/p99 us | Steal p50/p99 us |
| --- | ---: | ---: | ---: | ---: | ---: |
| external (2,097,152) | 2.85M | 3.65M | 1.281 | 87,463 / 135,408 | 4,680 / 19,820 |
| batch (2,097,152) | 3.43M | 4.71M | 1.374 | 293,346 / 468,972 | 167,529 / 249,961 |
| fanout (2,097,152) | 2.42M | 4.37M | 1.807 | 433,580 / 491,397 | 187,265 / 343,243 |
| skew (2,097,152) | 2.24M | 2.12M | 0.947 | 147,537 / 246,875 | 232,942 / 291,198 |
| cpu (262,144) | 157k | 155k | 0.991 | 823,627 / 1,614,726 | 835,161 / 1,632,709 |
| mixed (262,144) | 151k | 153k | 1.013 | 827,163 / 1,664,044 | 818,898 / 1,639,216 |
| yield (2,097,152) | 2.96M | 12.79M | 4.326 | 40.4 / 76.4 | 6.6 / 22.9 |
| timer (8,192) | 87.0k | 88.9k | 1.022 | 1,536 / 2,221 | 1,530 / 2,299 |
| socket (524,288) | 406k | 405k | 0.996 | 315.7 / 482.4 | 320.6 / 514.6 |

### 8.4 稳定性和资源观察

- scale=1、scale=8 的全矩阵各 216 个 benchmark 进程，scale=16 的完整 5 样本矩阵 324 个进程，早期主结果共 756 个性能进程且没有超时、非零退出、重复任务或缺失任务。随后为扩大样本执行的 scale=16/4-worker、20 次矩阵在第 20 轮 `socket/fifo` 进程出现 1 次 `SIGABRT`，所以不能把这轮写成全通过；原始记录保存在 `build-bx-scheduler-perf-20260916/perf-scale16-w4-r20/raw.jsonl`。此前的 scale=16/4-worker 2 样本探索另有 54 个进程，均保留为历史材料。
- 扩展 `check_fixed` 执行 414 个进程，FIFO/steal 各覆盖 scheduler、I/O cancel、timer、Fiber sync、Fiber errno，以及 100 轮取消和 migration stage。取消恢复 FIFO/steal 中位数为 19/22 us，P99 为 36/38 us，最大 50/47 us；`cancel_after_migration` 阶段中位数 1.478/1.461 ms，P99 1.619/1.608 ms，最大 1.701/1.631 ms；没有接近 5 秒 fallback。
- scale=16 代表性资源样本（`/usr/bin/time -v`）的最大常驻内存：FIFO/steal fanout 255,760/225,384 KB，CPU 34,856/33,712 KB，yield 7,680/7,424 KB，socket 5,632/5,632 KB。fanout 内存主要来自同时排队的 2,097,152 个短任务，不能当作固定框架常驻内存。
- 同一批代表性样本的进程 CPU 利用率约 254%-395%；steal fanout 自愿上下文切换 5,415 次，FIFO 69,245 次；steal yield 170 次，FIFO 141,512 次。它们支持“本地队列减少同步/切换”的方向，但不是 PMU 级因果证明。
- scale=16 每组 5 次正式样本，多数 CPU/mixed/单 worker 组的 CV 在约 0-4% 内；4-worker steal external/batch/fanout/yield 的 CV 仍为 8.9-13.9%，因此应看中位数和完整范围，不能取最快值。扩展到 20 次后，4-worker 正式样本的吞吐 CV 约为 external FIFO/steal 15.5%/19.3%、fanout 14.2%/16.7%、yield 9.1%/21.5%、socket 17.6%/16.4%；这个环境的短进程基准噪声明显，性能门槛应以中位数、完整范围和失败率共同判断。100 轮是短进程重复稳定性证据，不是数小时单进程 soak。

### 8.5 高规模 20 次矩阵和异常记录

命令：

```bash
node test/bronx/scheduler_perf/run.mjs \
  build-bx-scheduler-perf-20260916 20 \
  build-bx-scheduler-perf-20260916/perf-scale16-w4-r20 \
  16 4 fifo,steal
```

该命令先完成 1 次 warmup，再执行 20 次正式 round；9 个 workload、2 个 scheduler mode 原本应产生 360 条正式记录。实际产生 374 条成功记录和 1 条 failure 记录：失败发生在 `round=20/workload=socket/workers=4/mode=fifo`，进程收到 `SIGABRT`，stderr 为 `client read`，当时内核日志为：

```text
io_hook.cpp:185 read: armEvent(42, 1)
```

失败前的诊断版 benchmark 尚未打印 Fiber-local errno，因此这一次不能从现有日志确定是 `EEXIST`、`EBADF` 还是 `EBUSY`；它应被视为需要定位的真实内核时序失败，而不是 harness 超时。该失败发生在同一 build、同一 scale/worker/mode/workload 下，不能用后续补跑覆盖。

对同一二进制分别做了隔离专项，首个失败立即停止并保留诊断：

| 专项 | 次数 | 结果 | 吞吐中位数 | P99 延迟中位数 | 最大停止耗时 |
| --- | ---: | --- | ---: | ---: | ---: |
| `bench_fifo socket 4 16` | 100 | 100/100 通过 | 361,229 ops/s | 680 us | 0.573 ms |
| `bench_steal socket 4 16` | 100 | 100/100 通过 | 330,332 ops/s | 943 us | 1.575 ms |

隔离通过只能说明故障频率低、当前未稳定复现，不能撤销矩阵中已经观察到的失败。20 次矩阵成功样本的 4-worker 中位数（`external`、`fanout`、`skew`、`cpu`、`mixed`、`yield`、`timer` 各 20 个正式样本；`batch` 和 `socket` 各 19 个）为：`external` FIFO/steal 2.94M/3.74M ops/s（1.273x），`batch` 2.97M/4.64M（1.561x），`fanout` 2.24M/4.33M（1.937x），`skew` 2.31M/2.12M（0.915x），`cpu` 152.1k/152.9k（1.006x），`mixed` 156.1k/156.8k（1.004x），`yield` 2.90M/12.55M（4.326x），`timer` 88.4k/91.9k（1.040x）。`socket` 只可报告 19 个完整 FIFO/steal 正式样本，不能与无失败的 20 样本组等价使用。

### 8.6 性能结论和验收建议

1. 当前 work-stealing 在多 worker 的 external、batch、fanout 和持续 yield 负载上有可重复方向；scale=16 的 2/4-worker fanout 为 1.665/1.807x，yield 为 3.569/4.326x。收益对应本地队列和更少共享同步的方向，不能外推为 Gateway QPS。
2. `skew` 在 scale=16 的 2/4 worker 为 0.941/0.947x，是当前明确的反例；应保留为回归门槛，不能只用 fanout/yield 宣称 stealing 通用更快。
3. scale=16 的 CPU/mixed、timer、socket 约为 0.99-1.02x，当前只能报告基本持平。4-worker socket 的 p99 从 482.4 us 增至 514.6 us（约 +6.7%），虽然未超过建议门槛，仍不能把 socket 0.996x 描述成性能收益。
4. 以相同机器、相同绑核和 5 次正式样本为基线：核心收益负载中位数不低于 FIFO 的 1.2x，`skew` 不低于 0.85x，socket p99 增幅不超过 25%。早期 5 样本性能值满足这些建议门槛，但高规模 20 次矩阵出现 1 次 socket/fifo 失败，因此当前状态只能判定为“性能方向有数据、稳定性未闭环”，不能作为 work-stealing 发布准入。
5. 后续先定位 `socket/fifo` 的低频 `armEvent` 失败：让 benchmark 在断言前记录返回值和 Fiber-local errno，使用同一输入保留最小复现；同时检查 fd 复用、epoll 事件摘除与 `FdContext::events` 的一致性。修复或解释前，不应放宽失败率门槛。
6. 仍未覆盖数小时单进程/持续到达率 soak、独立压力环境、x86-64、高 FD/内存压力、FD exhaustion、真实 TCP/TLS，以及主机允许时的 `perf stat`/采样分析；当前 100 轮短进程不能替代这些验证。

结果目录：

- `build-bx-scheduler-perf-20260916/perf-scale1-r3/`
- `build-bx-scheduler-perf-20260916/perf-scale8-r3/`
- `build-bx-scheduler-perf-20260916/perf-scale16-r5/`
- `build-bx-scheduler-perf-20260916/perf-scale16-w4-r2/`
- `build-bx-scheduler-perf-20260916/perf-scale16-w4-r20/`
- 100 次 socket 隔离专项为命令行直接执行，未覆盖旧结果目录；失败时会在 stdout/stderr 保留完整诊断。
- `build-bx-scheduler-perf-20260916/fixed-checks-20260916.json`
- `build-bx-scheduler-perf-20260916/fixed-checks-20260916-100.json`
- `build-bx-scheduler-perf-20260916/resource-samples/`
