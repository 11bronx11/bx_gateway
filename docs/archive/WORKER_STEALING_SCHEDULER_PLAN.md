# Bronx Worker-Stealing Scheduler Plan

> 2026-09-15：正式内核已加入构造时可选的 WorkStealing，默认仍为共享 FIFO。
> 当前实现、与计划的接口差异和普通验证见
> [实现报告](WORKER_STEALING_IMPLEMENTATION_REPORT.md)。下文保留实施前的设计与原型依据。

## 2026-09-15 公平与唤醒修复复测后的调整

已完成当前 FIFO、共享 deque、修复后 LIFO 对照和公平 stealing 原型的真实框架测试，
详见[性能报告](WORKER_STEALING_PERFORMANCE_REPORT.md)。生产调度器仍为共享 FIFO。

此前暴露的两个问题都已在隔离原型中处理并复测：

1. owner 改为 FIFO 后，128 个 Fiber 首次执行 P99 为 **0.966 ms**，当前共享 FIFO 为
   **1.391 ms**；同唤醒协议的 LIFO 对照为 **103.936 ms**。专项公平性测试中，公平版
   的 `max_start_step=0`，LIFO 对照为 `8192` 并按预期失败。
2. 约 5 秒延迟实际发生在取消前的多 worker rendezvous。共享 ET pipe 的通知可能被错误
   worker 消费，导致拥有本地任务的 worker 等待 5000 ms `epoll_wait` 兜底。修复版改为
   每 worker 独立 eventfd，并采用“发布 waiting -> 复查全部可运行来源 -> poll 私有
   eventfd 与共享 epoll fd”的顺序。公平 stealing 连续 30 次取消到恢复中位数为
   **21 us**、最慢 **61 us**；完整取消阶段最慢 **2.408 ms**，40 轮 rendezvous 最慢
   **0.249 ms**。

修复后的 4-worker 测量中，批量投递为 FIFO 的 **2.469 倍**，多 worker 派生小任务为
**3.309 倍**，yield 为 **6.179 倍**。计算、混合、timer 和 socket 未测出稳定差异；
外部逐条投递中位数仍下降 **18.6%**，每任务 CPU 从 2.210 us 增至 2.637 us。

因此继续保留共享 FIFO 为生产默认模式。生产实施必须把公平 owner FIFO、定向唤醒协议
和共享外部 injection queue 一起落地，再按相同测试复测；当前原型不能直接替换生产代码，
也不能把合成负载结果外推为 Gateway QPS。

## 结论

当前调度器改成 worker stealing 是可行的，难度为中等。改动跨越 `BxScheduler` 和
`BxIoManager` 的等待/唤醒协议，不能只把 `std::list` 换成 `std::deque`：任务路由、
定向线程语义、Fiber 的原子占用、epoll 唤醒和停止条件必须一起调整。

建议先实现“每 worker 一个可窃取双端队列”的正确性版本，使用短临界区锁保护队列，
完成真实多 worker 回归后再考虑无锁 Chase-Lev 队列。当前代码已经有跨 worker Fiber
恢复所需的 `tryActivate()`，因此不需要先改 Fiber 上下文 ABI。

第一版的代码范围可控制在 `src/bronx/core/include/exec.h`、
`src/bronx/core/src/exec.cpp`、`src/bronx/core/src/reactor.cpp` 和 scheduler 专项测试，
属于中等规模的框架并发改造；`fiber.cpp`、fcontext 汇编、Gateway 协议和运行配置不应
随第一版一起改。真正困难的部分是并发协议和停止边界，而不是 deque 容器本身。

## 当前实现核查

- `src/bronx/core/include/exec.h:16-19` 和 `:149-161` 表明所有任务都进入一个全局
  `std::list<ScheduleTask>`，由一个 `BxMutex` 保护。
- `src/bronx/core/src/exec.cpp:129-175` 中每个 worker 都从队首扫描全局队列；遇到别的
  `thread` 只跳过并触发唤醒。这是共享 FIFO，不是按 worker 所有的队列。
- `post()` 的目标参数是 OS thread id（`exec.h:49-60`、`exec.cpp:137-141`），已有调用
  点和 IO 事件恢复依赖它，改造必须保持这个 API 和“定向任务不跑到别的 worker”语义。
- `BxFiber::tryActivate()` 在 `fiber.cpp:120-124` 用 CAS 从 `SUSPENDED` 变为 `ACTIVE`；
  `resumeActive()` 在 `:134-143` 保存 continuation 后才发布 `SUSPENDED/FINISHED`。窃取
  只能发生在 Fiber 已入队且处于可运行状态时，不能窃取正在运行或尚未发布续点的 Fiber。
- `BxIoManager::FdContext::fireEvent()`（`reactor.cpp:332-347`）把 IO 恢复任务重新
  `post()`；`reactor.cpp:350-360` 的 pipe 唤醒是共享 ET 通道。改为多队列后仍需保证
  有任务时至少一个可运行 worker 被唤醒，并处理 idle 计数与进入 `epoll_wait` 的竞态。
- 当前停止判断在 `exec.cpp:70-74` 只检查全局队列和 active 数；改造后必须聚合所有
  worker 队列，否则可能提前退出或永远等待。

普通构建产物的当前基线已经实跑通过：

```text
cmake --build build-bx-tests --target test_scheduler_basic test_fiber_migration test_fiber_errno --parallel 1
./build-bx-tests/test/bronx/test_scheduler_basic   -> ALL PASS: 7 checks
./build-bx-tests/test/bronx/test_fiber_migration  -> ALL PASS: 25 checks (3 consecutive runs)
./build-bx-tests/test/bronx/test_fiber_errno      -> ALL PASS: 1317 checks
```

构建缓存确认 `CMAKE_BUILD_TYPE=Debug`、`BRONX_BUILD_TESTS=ON`、`BRONX_SANITIZE=`；
串行重建后上述二进制与当前源码一致。此前已有的旧二进制结果未作为当前基线证据。

这些结果只证明当前 FIFO 和跨 worker 恢复基线，不证明 stealing 的负载均衡、窃取竞争
或新的停止协议。

## 目标设计

### 1. Worker 状态与队列

新增内部 `Worker` 结构，至少包含：

- 稳定的 worker index；
- 启动后登记的 OS thread id；
- 本 worker 的 runnable deque；
- 队列锁和可选的统计计数。

增加 scheduler 的 thread-local worker index，`run()` 启动时设置，退出时清理。保留
现有 `threadIds_` 对外行为，并建立 OS thread id 到 worker index 的只读映射。

第一版队列建议使用 `std::deque<ScheduleTask>` + `BxMutex`：

- 所有本地任务从队尾入队，owner 从队首取最旧的可运行任务，保持 FIFO 公平性；
- thief 也从队首扫描并取未定向任务，跳过 pinned 任务；
- 每次只在队列操作期间持锁，绝不在锁内执行 Fiber 或 callback。

这样先降低内存生命周期和 ABA 风险。只有在普通回归和基准确认锁竞争确实成为瓶颈
后，才单独设计无锁 Chase-Lev 队列；无锁化不应和调度语义迁移放在同一阶段。

### 2. 任务路由

- worker 内产生的未定向任务优先进入当前 worker 的 owner 端。
- 管理线程或没有 scheduler TLS 的线程把未定向任务写入共享 FIFO injection queue；
  worker 在本地执行达到公平预算或本地队列为空时，从 injection queue 批量领取。批量
  上限和检查频率由基准确定，不能让持续本地任务饿死外部任务。
- `post(fiber, threadId)` 先通过 thread id 映射到目标 worker，进入该 worker 的
  pinned 队列或带 `pinnedWorker` 标志的任务。
- pinned 任务不能被其他 worker steal，目标 worker 停止前必须继续 drain；无效 thread
  id 保持现有行为，需定义为回退到普通队列还是拒绝，并加测试固定下来。
- 未定向任务允许被 steal。worker 在本地队列和 injection queue 都没有可运行任务时，
  按确定的轮询或伪随机顺序尝试其他 worker，避免所有线程同时撞同一个队列。

当前单 worker 下的提交顺序应继续保持 FIFO 兼容。多 worker 下现有实现本来就没有全局
顺序保证；改为每 worker FIFO 加跨队列窃取后，文档和测试应明确只保证每个任务最终一次
执行，不保证跨 worker 全局顺序。

### 3. Fiber 与 callback 生命周期

- 保留出队时 `tryActivate()` 的 CAS；只有成功占用的 Fiber 才能调用 `resumeActive()`。
- Fiber 从一个 worker yield 后再次入队时可落到当前 worker，也可被其他 worker steal；
  不能把 `caller_fctx_`、当前 Fiber TLS 或运行中的栈地址复制到队列元数据。
- `cb_fiber` 继续作为每个 worker 的本地复用壳，不能在线程间共享或被窃取。
- 队列节点拥有 `ScheduleTask` 的 `shared_ptr`，任务从队列移出后再释放节点，避免 thief
  观察到已析构 Fiber。

### 4. 唤醒、idle 和停止

- 为每个 worker 建立稳定的定向唤醒句柄；Linux `BxIoManager` 使用非阻塞 eventfd。
  普通任务优先唤醒所属 worker，否则只唤醒一个可偷取任务的 worker；pinned 任务只唤醒
  目标 worker；外部批量投递按可领取任务数唤醒，stop 才唤醒全部。
- worker 必须先原子发布 waiting，再复查本地队列、injection queue 和可窃取队列，最后
  才进入 `poll(private eventfd + shared epoll fd)`。只有对应 worker 消费自己的 eventfd；
  Reactor 随后用非阻塞 `epoll_wait` 提取共享 I/O 事件。
- 生产实现移除共享 pipe 的 scheduler 唤醒职责，不能同时保留两套含义重叠的通知协议；
  不允许依赖 5000 ms 固定超时才能发现已入队任务。
- `stopped()` 聚合 injection queue 和所有 worker deque 是否为空、active 数是否为零，
  再叠加 `BxIoManager` 的 pending IO 和 one-shot timer 条件。
- stop/join 的管理线程约束保持不变；停止期间不再接收新任务，已接受任务先 drain，
  各 worker 退出时接力唤醒剩余 worker。
- `getTaskCount()` 改为读取 injection queue 与所有 worker 队列的快照；统计允许轻微瞬时
  误差，但不能破坏停止判断。

### 5. 可观测性与回滚

建议增加 scheduler 内部 debug 统计：本地执行数、steal 尝试数、成功数、每 worker
最大队列深度和 pinned 任务数。统计只用于测试/基准，不进入业务 API。

首个落地版本可保留一个 scheduler 配置开关或构造期模式，使同一测试进程能在 FIFO 和
stealing 间切换。切换点应只影响任务选择，不改变 Fiber、IO、Timer 或 shutdown API；
确认稳定后再决定是否移除兼容开关。

## 分阶段实施

### 阶段 0：基线与接口冻结

1. 保留并重复运行 `test_scheduler_basic`、`test_fiber_migration`、`test_fiber_errno`。
2. 明确 pinned thread id 的无效值行为和多 worker 顺序不保证。
3. 不改 `api_gw/bin/*.yml`、数据库或 Demo 运行状态。

### 阶段 1：队列和 worker 路由

1. 在 `exec.h/exec.cpp` 引入 Worker、TLS worker index、thread id 映射、每 worker deque
   和共享 injection queue。
2. 实现公平 owner FIFO、外部批量领取和 thief steal；先使用锁保护队列。
3. 保持 `post()` 两种重载、`thread` 参数、`getTaskCount()` 和 `BxScheduler` 生命周期。
4. 加入调度 debug 统计和可选 FIFO/stealing 模式。

### 阶段 2：IO、Fiber 和 shutdown 联动

1. 调整 `run()` 的任务选择、CAS 占用、定向 tickle 和 idle 进出计数。
2. 逐项验证 Timer、hook sleep、socket readiness、跨 worker cancel 和
   `TaskScope::requestClose/join`。
3. 在 `reactor.cpp` 接入私有 eventfd 与共享 epoll fd 的联合等待，修正 aggregate stopped
   判断，覆盖“任务已在某队列但所属 worker 正在 idle”和“发布 waiting 时并发 post”。

### 阶段 3：普通回归与压力验证

1. 新增 stealing 专项测试，使用真实两 worker/多 worker 调度，不把 worker 数降为 1。
2. 普通 Debug 和 RelWithDebInfo 分开构建，目标和测试串行链接，避免共享 `lib/` 产物
   竞争。
3. 连续重复跨 worker 测试，记录失败次数、任务重复/丢失、停止耗时和 steal 成功率。
4. 用独立 benchmark 对比 FIFO 与 stealing 的吞吐、尾延迟和空闲 worker 利用率；
   benchmark 结果不作为正确性通过条件。

### 阶段 4：是否无锁化

只有阶段 1-3 稳定且基准显示队列锁是主要瓶颈时，才评估 Chase-Lev：明确 owner/thief
内存序、动态扩容、任务对象生命周期和 shutdown 期间的最后一个 steal。该阶段是可选的，
不应为了追求“worker stealing”名称而提前引入无锁并发风险。

## 必须新增的普通测试

- **偷取发生**：让一个 worker 产生大量未定向任务，另一个 worker 空闲；断言任务至少
  在两个 worker 执行，全部恰好一次。
- **本地优先**：从 worker 内连续提交任务，验证 owner 优先取得且不出现系统性饥饿。
- **定向隔离**：提交到指定 thread id，断言只在目标 worker 执行；覆盖目标 worker 同时
  有普通任务和 thief 活跃的情况。
- **Fiber 迁移**：保留现有 `test_fiber_migration` 的强制跨 worker、重复 dispatch、
  early wakeup 和 cancel-after-migration 场景，并增加 stealing 路径触发。
- **唤醒竞态**：所有 worker 进入 idle/epoll 后投递任务，限时断言任务被执行，不允许靠
  5 秒 epoll 超时通过。
- **外部注入**：单线程逐条 post 与批量 post 都必须覆盖；断言共享 injection queue 的
  FIFO、公平领取和恰好一次，并把吞吐与每任务 CPU 成本同当前 FIFO 比较。
- **停止 drain**：多队列有待执行任务、active Fiber、pending timer/IO 时 stop，断言
  全部已接受任务完成且 worker 都 join；重复 stop 保持幂等。
- **计数一致性**：并发 post、steal、执行和 stop 期间读取 `getTaskCount()`，只要求快照
  合理，最终必须为零。

建议的直接执行入口仍是 build tree 下的测试二进制，不使用 CTest。

## 验收标准

1. 现有普通调度、Timer、hook socket、Fiber errno、migration、cancel 和 gateway 基础
   回归全部通过。
2. 新增 stealing 测试在至少两 worker、多轮重复运行下无任务丢失、重复执行、死锁或
   偶发超时。
3. pinned 任务没有跨 worker 执行；未定向任务可以跨 worker 执行并能观测到成功 steal。
4. stop/join 在有任务、有 IO 等待和有 TaskScope consumer 时都能完成，且不依赖超时兜底。
5. Debug 与 RelWithDebInfo 的普通构建通过；报告中明确吞吐/延迟测量的机器和参数。
6. 公平性专项测试保持 `max_start_step=0`；跨 worker rendezvous 和取消阶段设置 1 秒
   硬超时，不能靠 5000 ms epoll 超时通过，并单独报告实际最慢值。
7. 外部逐条投递的吞吐和每任务 CPU 成本相对 FIFO 退化均不超过 5%；未达到前不切换
   生产默认调度器。

本计划不安排 ASan、UBSan、TSan，也不把 sanitizer 结果作为验收条件。当前 fcontext
手工栈切换尚未做 sanitizer 适配，后续若要补做应另开独立任务，不与本次 stealing
改造混合。

## 主要风险

- **Fiber 双重恢复**：错误的 steal 入队或重复 IO wakeup 会绕过 `tryActivate()`，导致同一
  栈并发执行；CAS 和“只从队列取 SUSPENDED Fiber”必须保留。
- **定向任务饥饿**：pinned 队列不能被偷，目标 worker 长时间阻塞时需要清晰的唤醒和
  关闭策略；不能为了均衡而偷偷改变 thread 参数语义。
- **定向唤醒丢失**：waiting 发布、二次扫描和 `poll` 的顺序错误会让任务滞留；必须用
  限时测试覆盖该竞态，并证明通知由目标 worker 消费，而不是放宽等待时间。
- **停止计数错误**：只检查某个队列会提前退出，过度依赖全局 pending 计数又可能让
  `TaskScope` 或定时器无法结束；所有状态必须在同一停止协议下收敛。
- **性能收益不确定**：任务很短或 worker 数较少时，队列锁和 steal 扫描成本可能超过
  FIFO；先测量再决定是否推进无锁队列。
