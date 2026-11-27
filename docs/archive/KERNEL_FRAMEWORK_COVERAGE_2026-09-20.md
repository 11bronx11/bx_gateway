# 内核框架测试覆盖明细

本文是 [重新测试计划](KERNEL_FRAMEWORK_RETEST_PLAN_2026-09-20.md) 的执行清单，状态为待审阅、未执行。范围为当前 Linux AArch64 的 `src/bronx` 及其直接依赖，包含 L5 框架支撑层，不包含网关/IP-ban 业务，不安排 x86。

## 1. 清单如何验收

- 每个编号是一项独立的测试义务，不等同于一个 executable 或一次断言。执行时要记录编号、子用例、参数、预期、实际、模式、构建类型及日志。
- `复核`：已经有相关测试入口，仍须核对该行全部参数和断言；不足的部分必须补齐。不是已覆盖或已通过。
- `补充`：本轮需要补充的独立场景、参数或 harness；不表示同模块其他行为从未测过。拟新增 target 均须在实施阶段落地，当前不提供虚构的执行命令。
- 同步、调度、I/O、队列的每个适用用例都运行 FIFO/steal。纯编解码、原生线程等不随调度模式变化的用例无需机械重复两遍。
- 不把环境变量换成 `steal` 就算双模式：测试必须实际读取模式或显式构造相应模式，并在结果中输出 manager 的 `getMode()`。现有显式覆盖两种模式的 executable 按内部用例记录。
- 默认普通 Debug/优化构建均运行；SAN 按主计划执行。架构/原始上下文/故障探针等不适用的矩阵格必须说明原因，不得静默跳过。
- 断言在 `-DNDEBUG` 下仍必须有效。竞争窗口使用 barrier、受控事件或现有 test observer；sleep 只能充当负载/超时，不能证明“对方已进入某个阶段”。

## 2. 单元与组件契约

### CTX：原始上下文和 ABI

源码：`core/include/ctx.h`、`core/src/ctx.cpp`、`core/asm/ctx_a64.S`，均位于 `src/bronx`。
入口：`test_ctx` 的 `test_context_roundtrip`、`test_callee_saved_registers`。raw context 在普通构建验证，不借用受管 Fiber 的 SAN 结论。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| CTX-01 | 首次 make/jump、传入指针与整数哨兵 | 入口收到正确 transfer 数据，回跳位置正确 | 复核 |
| CTX-02 | 双向交替 jump、多轮参数变化 | 每次返回值、执行序列和栈局部值一致 | 复核 |
| CTX-03 | AArch64 callee-saved 通用寄存器 | 切换前后的寄存器哨兵无损 | 复核 |
| CTX-04 | ABI 规定保存的浮点/SIMD 寄存器部分 | 精确按 ABI 比较，不要求保存 caller-saved 状态 | 复核 |
| CTX-05 | 初次进入、深层调用、恢复后的 SP | 每个采样点满足 ABI 栈对齐且位于可用范围 | 复核 |
| CTX-06 | 多个 context 轮转与不同栈内容 | 不串栈、不覆盖其他 context 的局部数组 | 补充 |

### FIB：受管 Fiber 生命周期

入口：`test_fiber`、`test_fiber_migration`、`test_fiber_sanitizer`；对应 `fiber.h/.cpp`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| FIB-01 | 原生线程首次/再次 `Current()` | 主 Fiber 身份稳定、无私有栈，不同线程隔离 | 复核 |
| FIB-02 | 新建、首次 resume、yield、多次恢复、结束 | 状态序列和执行点正确，结束后不重跑回调 | 复核 |
| FIB-03 | 多层嵌套 resume/yield | `Current/CurrentId` 和 caller 逐层恢复 | 复核 |
| FIB-04 | 局部对象、深调用、跨 yield 的大数组 | 数据不损坏，正常返回/异常时析构恰好一次 | 复核 |
| FIB-05 | 回调抛标准和非标准异常 | Fiber 终结和捕获资源释放，后续任务可继续执行 | 复核 |
| FIB-06 | 未启动/已完成 reset，与 live suspended reset | 合法 reset 换回调；悬挂中的活栈拒绝丢弃 | 复核 |
| FIB-07 | 同一 Fiber 提前唤醒、重复投递、并发激活 | 任意时刻最多一个 worker 执行该 Fiber | 复核 |
| FIB-08 | 受控跨 worker 交接、嵌套后继续迁移 | 记录真实线程变化，栈地址和 caller 链正确 | 复核 |
| FIB-09 | 反复创建/完成/reset/销毁以及 worker 退出 | AliveCount 回到对应存活主 Fiber 的基线；无残留 capture | 复核 |

### STK：栈分配与池化

入口：`test_stack_pool`、`test_fiber`；对应 `stack_pool.h/.cpp`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| STK-01 | 最小值、默认值、页边界前后、自定义大小 | NormalizeSize、Fiber 栈大小和池 key 一致 | 复核 |
| STK-02 | 0、低于最小值、SIZE_MAX/加法溢出 | 区分 Fiber 的默认参数与 allocator 的非法值；不错误分配 | 复核 |
| STK-03 | 新匿名映射、逐页触碰、可用区两端 | demand paging 与可写范围正确，地址从不搬迁 | 复核 |
| STK-04 | 新栈/复用栈的保护页、深递归越界 | 隔离子进程命中预期故障；复用不丢 guard | 复核 |
| STK-05 | 同尺寸复用、不同尺寸、池满、禁用池 | mmap/reuse/munmap 差分符合操作，不按总 RSS 猜测 | 复核 |
| STK-06 | A 线程分配、B 线程释放、线程退出 | TLS 池归属与析构回收正确，不 double unmap | 补充 |
| STK-07 | Configure 首次调用、重复调用、配置冲突 | 用独立进程验证一次性配置，后续调用不污染结果 | 复核 |
| STK-08 | 分配失败、构造/reset 回滚 | 普通构建受控失败，无对象/计数泄漏；SAN 不压缩 shadow 地址空间 | 复核 |

### SCH：调度、接纳和任务所有权

入口：`test_scheduler_basic`、`test_scheduler_stealing`、`test_scheduler_config`；对应 `exec.h/.cpp`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| SCH-01 | callback/Fiber、值/指针/批量 post | accepted 集合逐 ID 恰好执行一次 | 复核 |
| SCH-02 | 空 callback、空 Fiber、空/含空元素的批次 | 返回值与实际接纳项一致，不生成空执行任务 | 补充 |
| SCH-03 | 指针投递成功、非法目标拒绝、关闭后拒绝 | 仅接受时转移所有权，被拒绝对象仍属调用者 | 复核 |
| SCH-04 | 单 worker 连续和批量任务 | 在已承诺的范围内保持 FIFO，区分开始顺序和完成顺序 | 复核 |
| SCH-05 | 多个外部生产线程与 worker 内派生任务 | 本地/注入路径都有实际执行证据，没有遗漏 | 复核 |
| SCH-06 | pinned 使用有效 OS TID、无效 TID/worker 序号 | pin 不越界，无效目标拒绝；不能把序号误当 TID | 复核 |
| SCH-07 | stealing、ACTIVE Fiber、pinned 与普通任务混合 | 只迁移合法任务；stolen 计数与真实线程轨迹相符 | 复核 |
| SCH-08 | 连续自投递、单 worker 偏载、外部注入 | 其他有限任务仍能推进，无饥饿或无限延迟 | 复核 |
| SCH-09 | post 与 stop/quiescence 竞争 | 停止后 accepted 集合已完成，拒绝项未执行，计数收敛 | 复核 |
| SCH-10 | start/stop 重入、并发管理 stop、worker 自调用 | 按公开契约完成或明确拒绝，不能自等待；不默认支持 restart | 补充 |

### WAK：唤醒与 Reactor 到调度器的交接

入口：`test_scheduler_stealing`、`scheduler_perf/check_wakeup`、`check_fairness`、`check_migration_stages`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| WAK-01 | 全部 worker 睡眠后外部投递 | 被唤醒并完成，不靠下一次定时轮询兜底 | 复核 |
| WAK-02 | empty 检查、设置 waiting、进入 poll 前后投递 | 三个边界均不丢唤醒 | 补充 |
| WAK-03 | 多生产者通知合并、反复 idle/busy | eventfd 合并不丢任务，idle 无持续忙转 | 复核 |
| WAK-04 | sleeping pinned worker 与其他 worker 忙碌 | 通知能到指定 TID，不被其他 worker 消耗后遗失 | 复核 |
| WAK-05 | 摘除 I/O/timer 后、post 前触发 stop | batch pending 保护有效，不提前退出或丢 continuation | 补充 |
| WAK-06 | 最后一个 event drop/abort、最早 timer 变化 | stop 和 epoll timeout 重新计算，无旧等待拖住关闭 | 复核 |

### FD：描述符元数据与所有权

入口：`test_core_lifecycle`、`test_offload_fd_leak`、`test_iomanager_cancel`；补充独立 fd contract 用例。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| FD-01 | 负 fd、无效 fd、get 不创建、get 自动创建 | 不错误索引或发布未初始化对象 | 补充 |
| FD-02 | socket、普通文件、显式托管 eventfd | 类型、hook 标志和底层非阻塞状态匹配 | 补充 |
| FD-03 | 多线程首次获取同一 fd、高 fd 索引扩容 | 有效登记唯一，不丢失相邻 fd 状态 | 补充 |
| FD-04 | 用户/系统非阻塞标志、读/写 timeout 更新 | 并发可见性和各方向独立性正确 | 补充 |
| FD-05 | read/write 取消代次独立递增 | 读取消不污染写等待；旧代次不取消新等待 | 补充 |
| FD-06 | manager A 持有、线程/manager B 关闭 | 取消路由到 owner，退役后 owner 不悬空 | 复核 |
| FD-07 | close 完成后强制复用同一 fd 数字 | 新 ctx 无旧超时、owner、取消代次；晚到通知不写入新对象 | 复核 |

### REA：epoll 事件生命周期

入口：`test_core_lifecycle/reactor-registration`、`test_iomanager_cancel`、`test_iomanager_drain`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| REA-01 | IN/OUT、callback/Fiber wait 合法注册 | 就绪派发到目标 manager，pending 正确增加/减少 | 复核 |
| REA-02 | 非法 mask、重复方向、错误 Fiber 上下文 | 分别检查 EINVAL/EEXIST 等契约及失败无残留 | 复核 |
| REA-03 | foreign owner、manager 关闭后注册 | 检查 EBUSY/ECANCELED，不能抢走已有 waiter | 复核 |
| REA-04 | drop 有/无事件、多次 drop | drop 不调用 callback；Fiber wait 需由测试显式收尾，不能假设 drop 唤醒 | 复核 |
| REA-05 | abort 单方向、abortAll、重复 abort | 仅有效 waiter 被调度一次，取消代次与 pending 匹配 | 复核 |
| REA-06 | IN/OUT 同时注册、HUP/ERR/RDHUP、半关闭 | 只派发已登记方向，read EOF 与 write 错误不串位 | 补充 |
| REA-07 | readiness 与 close/drop/abort 两两竞争 | 每个注册只产生一个终态，无空槽派发和 double resume | 补充 |
| REA-08 | epoll_ctl 失败、注册期间 close | 状态回滚，不留下 owner、slot 或 pending 计数 | 补充 |
| REA-09 | 多 manager、重复注册/取消周转后销毁 | 各 manager 独立；销毁前已排空，后续 fd 正常使用 | 复核 |

### HK：Hook 接口逐项与 POSIX 边界

入口：`test_hook_fortify`、`test_socket`、`test_fiber_errno`、`test_scheduler_basic`；补充 Hook 参数化 contract 用例。不能用 read 成功替代整个 Hook 表。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| HK-01 | hook 关闭、非 IoManager 线程、未登记 fd | 直通 libc 的返回/errno；不意外挂起 Fiber | 补充 |
| HK-02 | sleep/usleep/nanosleep 各接口，0/小值/非法参数 | 合法等待让出 worker；参数和 rem 行为与声明契约核对 | 补充 |
| HK-03 | socket/accept 成功与失败、accepted fd 属性 | 子 fd 正确登记，失败不泄漏 fd/ctx | 复核 |
| HK-04 | connect 立即成功、EINPROGRESS、拒绝、超时、取消 | SO_ERROR 与 Fiber errno 正确，计时器/OUT 事件回收 | 复核 |
| HK-05 | read/readv/recv/recvfrom/recvmsg 逐接口 | 每个接口分别测立即成功、EAGAIN 后就绪和短读，内容正确 | 补充 |
| HK-06 | write/writev/send/sendto/sendmsg 逐接口 | 每个接口分别测短写、发送缓冲满后恢复和失败 | 补充 |
| HK-07 | 读/写有限 timeout 与就绪同到 | 返回一个允许的终态，不重复恢复；timeout 发布先于观察 | 复核 |
| HK-08 | 用户 O_NONBLOCK 与 MSG_DONTWAIT | 按调用约定立即 EAGAIN；不擅自把非阻塞请求变成协程等待 | 补充 |
| HK-09 | fcntl F_SETFL/F_GETFL、ioctl FIONBIO 来回切换 | 用户视图与系统强制非阻塞区分，其他 flag 保留 | 复核 |
| HK-10 | fcntl 其他命令、ioctl 非 FIONBIO | 参数按正确类型透传；dup 系列未 hook 的行为边界单独记录 | 补充 |
| HK-11 | setsockopt 读/写 timeout，零/亚毫秒/非法 timeval | 和原始系统调用对照；失败不错误更新 ctx | 补充 |
| HK-12 | syscall EINTR、多次 EAGAIN、对端 EOF/EPIPE | 重试/退出符合契约，无自旋，错误读取发生于同一 worker | 补充 |
| HK-13 | close 从外部线程执行、重复 wrapper close | ctx 退役、取消和底层 close 次数正确，复用 fd 不被二次关闭 | 复核 |
| HK-14 | __read_chk/__recv_chk/__recvfrom_chk 及 SAN interceptor | 合法读走协程等待；越界命中指定 fortify/SAN 诊断 | 复核 |

### ERR：Fiber-local errno

入口：`test_fiber_errno`；对应 `GetFiberErrno/SetFiberErrno` 和 Hook `call_io/return_io`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| ERR-01 | 无 Fiber、主 Fiber、子 Fiber 设置/读取 | fallback 与各 Fiber 的状态独立 | 复核 |
| ERR-02 | 多 Fiber 写不同 errno、反复跨 worker | GetFiberErrno 返回各自值，不继承目的线程的错误 | 复核 |
| ERR-03 | read/connect/stream 的失败立即采样 | 返回值与对应失败 errno 成对，不被后续日志覆盖 | 复核 |
| ERR-04 | reset、新建、嵌套、成功 I/O 后取 errno | 符合当前约定；不要求成功调用清零 errno | 复核 |
| ERR-05 | timeout 发布和 cancel 恢复紧邻 | ETIMEDOUT/ECANCELED 原因不串；裸 errno 地址不纳入迁移保证 | 复核 |

### TIM：timer API 与时间边界

入口：`test_timer`；补充 `refresh/addConditionTimer/nextTimeout/collectExpired` 的直接测试。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| TIM-01 | 空管理器、一个 timer、到期瞬间 | nextTimeout 的无 timer 哨兵/正值/0，hasTimer 一致 | 补充 |
| TIM-02 | 乱序插入、同一到期时刻、多批到期 | 不漏回调；相同 deadline 不要求未承诺的插入顺序 | 复核 |
| TIM-03 | 一次性/循环、0/小周期、回调再加 timer | 一次性只执行一次，循环按定义重排，不持 timer 锁调用业务 | 复核 |
| TIM-04 | cancel 前到期、后到期、重复 cancel | 已被 collect 的回调允许按现有契约执行，不虚构撤回保证 | 补充 |
| TIM-05 | refresh 活 timer、已 cancel/已完成 timer | 活 timer 续期；无效句柄操作返回 false | 补充 |
| TIM-06 | reset from_now true/false、相同周期、前移/后移 | 起点和最早唤醒正确，返回 bool 与实际变化一致 | 复核 |
| TIM-07 | 条件对象存活、到期前析构、回调执行期间析构 | 弱引用失效不调用回调；执行中的保活正确 | 补充 |
| TIM-08 | cancel/reset/collect 并发、停止时一次性与循环并存 | 不重复提取、不无限阻止停止；循环 timer 不强求 stop 后容器为空 | 复核 |
| TIM-09 | 极大时长加法、时间来源回拨分支 | 在测试构建中注入时间验证边界，不修改宿主机时钟 | 补充 |

### MTX：FiberMutex

入口：`test_fiber_sync`、`test_fiber_sync_races`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| MTX-01 | 无竞争 lock/try_lock/unlock | 持有状态正确，try_lock 不阻塞 | 复核 |
| MTX-02 | 单 worker 多 Fiber 竞争 | 等待者让出 worker，计数和临界区互斥正确 | 复核 |
| MTX-03 | 持锁 yield、迁移后解锁 | owner 按 Fiber 身份识别而非 OS TID | 复核 |
| MTX-04 | 重入、非 owner 解锁、未持有解锁 | 在支持上下文检查 EDEADLK/EPERM，不扰动真正 owner | 补充 |
| MTX-05 | 普通线程无竞争获取、普通线程争用 | 支持的快路径成功；需挂起的路径明确拒绝，不隐藏阻塞 | 补充 |
| MTX-06 | 通知先赢/取消先赢的所有权交接 | 无幽灵 owner，取消节点被跳过，后续 waiter 可获取 | 复核 |
| MTX-07 | 多 waiter 取消与临界区异常/RAII 解锁 | 不漏节点/锁/资源，剩余 waiter 最终有进展 | 补充 |

### CON：FiberCondition

入口：`test_fiber_sync_races` 的 timing、condition-cancel、condition-race。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| CON-01 | predicate 初始 true/false | true 不挂起；false 等待后重新检查谓词 | 补充 |
| CON-02 | 注册后 unlock 前、unlock 后 park 前 notify | 不丢通知，业务锁与 waiter 登记顺序可靠 | 复核 |
| CON-03 | notify_one、notify_all、无人等待时 notify | 只通知有效节点；不承诺保存无人等待时的通知 | 复核 |
| CON-04 | 被唤醒但 predicate 仍 false | 再等待，不提前消费业务状态 | 补充 |
| CON-05 | 未持锁 wait、不可挂起的调用上下文 | 明确报错，恢复锁状态或记录契约差异 | 补充 |
| CON-06 | cancel 时重新获取业务锁发生竞争和迁移 | 返回/抛出前按契约重获锁，不跨迁移保留原线程异常上下文 | 复核 |
| CON-07 | std::mutex/FiberMutex 两种适配，多 waiter | 各自有独立断言；取消一个不损坏其他节点 | 补充 |

### FQ：BxFiberQueue

入口：`test_fiber_queue`；对 `fiber_queue.h` 所有结果接口和 bool 包装分别核对。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| FQ-01 | capacity 0/1/非二次幂 | 0 按当前规则归一为 1，容量约束始终成立 | 补充 |
| FQ-02 | 空/满的 try_push/try_pop | Success/Busy/Closed 与 bool 包装对应，无等待 | 复核 |
| FQ-03 | 满队列 push、空队列 pop 与唤醒 | 让出 worker，腾出空间/放入数据后恢复 | 复核 |
| FQ-04 | SPSC、MPSC、SPMC、MPMC，带 producer ID/seq | accepted payload 恰好一次；仅检查约定内的 FIFO 顺序 | 复核 |
| FQ-05 | 有积压 close、重复 close | 拒绝新入队，已有元素可取完，最后返回 Closed | 复核 |
| FQ-06 | close 对 blocked producers/consumers 广播 | 所有等待者退出，不遗留 eventfd | 复核 |
| FQ-07 | 管理线程访问、move-only payload、异常移动 | 支持路径保活；异常安全和唤醒状态单列断言 | 补充 |
| FQ-08 | 被取消的 push/pop、完成后销毁 | 不吞元素、不重复消费；对象销毁前 waiter 已退出 | 补充 |

### TQ：TaskQueue 与 QueueHandle

入口：`test_task_queue`、`test_fiber_sync`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| TQ-01 | submit/trySubmit、空回调、队满、关闭 | 接纳结果明确，拒绝任务不计 completed | 复核 |
| TQ-02 | 0/1/多 consumer 参数、多生产者 | 参数归一与每任务唯一执行；无重复 consumer 启动 | 补充 |
| TQ-03 | 任务挂起在 I/O/offload，队列已空 | join 仍等待任务结束及 consumer 退出 | 复核 |
| TQ-04 | 任务抛标准/非标准异常 | completed 是终结计数而非成功计数；后续任务继续运行 | 复核 |
| TQ-05 | 普通线程/Fiber join、多 joiner | 都在真正完成后返回，不要求不同线程有相同 Fiber ID | 复核 |
| TQ-06 | consumer 自 join、从 consumer join scope | 立即拒绝，不先等待 sibling 队列造成死锁 | 复核 |
| TQ-07 | join 被取消，之后再次 join | 撤销旧 wait node，新 join 正确等待最终完成 | 复核 |
| TQ-08 | submit 与 requestClose 竞争、重复 close | 接纳集合可核对，requestClose 不等待任务执行 | 复核 |
| TQ-09 | consumer 部分/全部提交失败 | 关闭并回滚 remaining，join 不等待从未启动的 consumer | 补充 |
| TQ-10 | handle 拷贝/释放、queue/manager 消亡后使用 | 弱句柄不延长资源生命周期，stale handle 返回关闭/拒绝 | 复核 |

### SCP：TaskScope 与框架资源归属

入口：`test_core_lifecycle/scope-shutdown`、`test_iomanager_drain`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| SCP-01 | createTaskScope 与 MakeTaskScope | 都进入 manager 的受管 scope 生命周期 | 复核 |
| SCP-02 | scope 关闭后 createQueue | 拒绝创建，不启动新 consumer | 复核 |
| SCP-03 | createQueue 与 scope close 同到 | 要么纳入 drain，要么拒绝，不存在关闭快照之外的活队列 | 复核 |
| SCP-04 | createScope 与 manager beforeStop 同到 | 注册边界清楚，停止后不能创建遗漏 scope | 复核 |
| SCP-05 | 多 scope、多队列、空 scope、重复 close/join | 逐个收敛，不因 weak_ptr 失效或 sibling 队列卡死 | 补充 |
| SCP-06 | 用户释放 owner/只保留 handle、manager 最后销毁 | consumer 与资源保活到正确终点，无生命周期环 | 补充 |

### CPU：CPU pool

入口：`test_cpu_pool`；对应 `cpu_pool.h/.cpp`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| CPU-01 | threads=0/1/多线程，普通/move-only 任务 | 默认归一，任务恰好执行；CPU worker 无 IoManager/hook 上下文 | 复核 |
| CPU-02 | maxQueue=0/1/N、满队列 trySubmit | 无界/有界语义、拒绝计数与已接纳 ID 一致 | 复核 |
| CPU-03 | 带 timeout submit，先腾空/先超时/先 drain | 三种出口均直接断言，不因 spaceCv 丢通知卡死 | 补充 |
| CPU-04 | 多生产者、空任务和任务抛异常 | 拒空、异常隔离，pool 后续可用 | 复核 |
| CPU-05 | 队列空但 active 非零时 drain | 等 active 真正完成，停止接纳后的任务被拒 | 复核 |
| CPU-06 | worker 内 drain、并发/重复 drain | 自等待拒绝，管理端行为符合约定 | 复核 |
| CPU-07 | 默认池替换/置空与 offload 同到 | 使用 shared_ptr 保活旧池，raw 指针不误作保活接口 | 复核 |
| CPU-08 | 析构、任务 capture 回收、统计快照 | 静止点 submitted=completed、pending=active=0；运行期不假设快照原子一致 | 补充 |

### OFF：offload 完成、异常和取消

入口：`test_cpu_pool`、`test_offload_migration`、`test_offload_fd_leak`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| OFF-01 | scalar、void、move-only 结果与 capture | 值正确、移动与析构符合所有权 | 复核 |
| OFF-02 | CPU 任务异常、结果移动异常 | 正确传播到等待者，不悬挂、不丢 completed 信号 | 补充 |
| OFF-03 | 无默认池、普通线程、显式 nullptr | inline fallback 的执行线程、返回和异常正确 | 复核 |
| OFF-04 | CPU 在 waiter 登记前完成、登记后完成 | 早完成与晚完成都唤醒一次，无丢通知 | 补充 |
| OFF-05 | 等待期间迁移后返回值/异常 | 强制发生真实迁移，非原子 payload 仍完整可见 | 复核 |
| OFF-06 | 完成/取消两种先后次序 | 按当前状态机检查允许结果，取消不等于 CPU 被杀 | 复核 |
| OFF-07 | 取消后 CPU 晚返回/晚抛异常 | capture 最终回收，旧通知不能影响复用 fd | 复核 |
| OFF-08 | CPU 队满/关闭导致提交拒绝 | 抛出预期错误，completion/eventfd/ctx 无泄漏 | 补充 |
| OFF-09 | eventfd 创建失败、通知/读取 EINTR/EAGAIN | 受控失败下有终态；不依赖 syscall 建立数据同步 | 补充 |

### NET：socket 和 listener

入口：`test_socket`、`test_socket_smoke`、`test_tcp_server_lifecycle`、`test_core_lifecycle`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| NET-01 | IPv4/IPv6 TCP、UDP、Unix stream/datagram | 对应 factory、地址、收发与关闭均正确；环境缺 IPv6 单列 | 复核 |
| NET-02 | bind/listen/accept/connect/reconnect 失败与成功 | 部分失败释放资源，缓存地址在新建 socket 后更新 | 复核 |
| NET-03 | scatter/gather、短读写、half-close、对端消失 | 内容与返回字节数相符，读 EOF/写错误分开判断 | 复核 |
| NET-04 | socket options/timeout/getError/重复 close | 配置有效，两个并发 closer 仅退役一次 fd | 复核 |
| NET-05 | 多监听端口、连接上限竞争、未 bind 的 start | admission 全局一致，不超出上限；未配置启动拒绝 | 复核 |
| NET-06 | open/handler/close hook 各自抛异常、close hook yield | 顺序正确，连接清理不被异常跳过，waitDrain 包括 hook | 复核 |
| NET-07 | stop/drain 并发、空闲 drain、自线程 waitDrain | 接纳关闭、accept loop 退出、自等待拒绝；不承诺完成任意请求 | 复核 |
| NET-08 | accept/dispatch 失败、weak connection snapshot | 无虚假 active；快照不保活；失败后新连接仍可服务 | 补充 |

### STR：Stream 与 SocketStream

入口：`test_socket_stream_semantics`、`test_core_lifecycle/fragmented-stream`；补充可控制短读写的测试 Stream。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| STR-01 | raw buffer/ByteArray 两套 readExact/writeExact | 每套分别强制多次短读写，最终内容和长度正确 | 补充 |
| STR-02 | 部分进展后 EOF/超时/错误 | 按当前返回契约记录终态，不能将部分成功冒充完整成功 | 补充 |
| STR-03 | 长度 0、INT_MAX 边界和超过范围 | 0 不做无意义 I/O；过大请求在访问 buffer 前 EOVERFLOW | 复核 |
| STR-04 | 未连接、空 ByteArray 指针、可读长度 0 | ENOTCONN/EINVAL/0 等结果独立验证 | 复核 |
| STR-05 | IOV_MAX-1/IOV_MAX/IOV_MAX+1 个碎片 | 单次调用不越限，Exact 跨调用覆盖完整数据 | 复核 |
| STR-06 | ByteArray cursor 与短写/短读 | 只推进实际字节数，失败时不伪造进展 | 补充 |
| STR-07 | owning/non-owning SocketStream 销毁、显式 close | 核对各自所有权契约，不错误关闭借用 socket | 补充 |

### BA：ByteArray、编码与缓冲边界

入口：`test_bytearray_strict`、`test_bytearray_smoke`；有限随机用例采用固定 seed 和标准编码参考值。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| BA-01 | 固定整数各位宽、符号边界、大小端 | 读回相等且原始字节等于独立期望值，不只自编码自解码 | 复核 |
| BA-02 | varint/ZigZag 的最小最大值与跨字节阈值 | 编码长度、内容、解码值正确 | 复核 |
| BA-03 | 截断/过长/溢出 varint、超长字符串前缀 | 有限时间拒绝，无越界/无界分配；游标错误语义记录 | 补充 |
| BA-04 | float/double 特殊值、空/含 NUL/长字符串 | 位模式或约定值保持，不依赖文本截断 | 复核 |
| BA-05 | base_size=1/小值/默认，跨节点边界读写 | 数据不损坏；非法 base_size 的处理明确 | 补充 |
| BA-06 | setPosition、指定位置 read、clear/reuse | cursor/size/capacity 符合约定，越界明确拒绝 | 复核 |
| BA-07 | peekRead/WriteIovec、部分消费、零长度 | 不意外推进 cursor，iovec 与连续参考 buffer 一致 | 复核 |
| BA-08 | 文件读写成功/失败，固定 seed 随机操作序列 | 临时文件内容正确、失败无污染；与 vector 参考模型逐步一致 | 补充 |

### ADR：地址和 endpoint

入口：`test_address`。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| ADR-01 | sockaddr 创建/分发、未知 family、非法长度 | 类型和长度处理正确，非法输入不越界 | 复核 |
| ADR-02 | IPv4/IPv6、端口边界、格式化与解析 | 有效地址往返一致，无效字符串明确拒绝 | 复核 |
| ADR-03 | prefix=0/最大/越界，network/broadcast/mask | 与独立位运算参考一致，不发生未定义移位 | 复核 |
| ADR-04 | Unix 路径/abstract、最大长度、嵌入 NUL | sockaddr 长度和路径语义正确，临时 socket 可清理 | 复核 |
| ADR-05 | 比较/排序、loopback lookup、接口枚举 | 不依赖公网 DNS，host/service/family 组合有有效断言 | 复核 |

### BASE：线程、原生锁、工具、单例

入口：`test_thread_caps`、`test_sync`、`test_util`、`test_singleton`；L5 必测。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| BASE-01 | BxThread 启动握手、名称/TID/Current | 线程体和管理线程观察到一致身份及初始化 | 补充 |
| BASE-02 | stop_token、join、析构停止 | 重复请求正确，已启动线程全部退出 | 复核 |
| BASE-03 | stack/affinity/nice 正常及无权限/非法参数 | 结果分类明确，不把权限失败计成功；只用可用 CPU 集 | 复核 |
| BASE-04 | Mutex/RWMutex/SpinLock/TicketLock 互斥与 try_lock | 计数正确、读者并存、写者互斥，解锁后可再次获得 | 复核 |
| BASE-05 | semaphore wait/post、多 waiter、EINTR | 每次 post 配对成功 wait，不因信号提前返回 | 复核 |
| BASE-06 | RAII lock/unlock、作用域抛异常 | 退出作用域后其他线程可获得锁 | 补充 |
| BASE-07 | 时间格式化并发、TID/Fiber ID、时间单位 | 格式/身份/单位符合 API；不把 wall clock 假定成 monotonic | 复核 |
| BASE-08 | 单例并发首次获取、ShutdownCallbacks 顺序 | 构造一次，退出回调顺序和资源释放可观测 | 复核 |

### CFG：Env、Config 与配置联动

入口：`test_app_env_config`、`test_scheduler_config`、`test_chain_integration`；L5 必测。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| CFG-01 | 命令行/环境变量/默认路径优先级、相对路径 | 仅加载隔离配置，错误路径返回明确失败 | 复核 |
| CFG-02 | scalar、容器、自定义类型的转换 | 有效值和往返正确，非法值不被当作成功写入 | 复核 |
| CFG-03 | 同名不同类型、非法 key、重复 Lookup | 类型/名字冲突可检测，不破坏原变量 | 补充 |
| CFG-04 | listener 添加/删除/重复值、回调读取其他配置 | 调用次数正确，回调不会因内部持锁重入死锁 | 补充 |
| CFG-05 | 并发 get/set、reload、枚举与 logger 变更 | 无竞争/UAF，单变量可见性正确；不凭空要求全 YAML 事务性 | 补充 |
| CFG-06 | scheduler.mode 有效/无效、显式模式覆盖 | 默认 SharedFifo；只影响新实例，现有 manager 不切换 | 复核 |
| CFG-07 | fiber.stack_size、connect timeout、日志配置重载 | 各设置按自己的生效时机工作，非法配置行为明确 | 复核 |

### LOG：MPSC、日志、异步落盘

入口：全部 `test_log_*`、`fatal_barrier_async_log`；`stress_async_log/extreme_async_log` 的有界场景复用，不能照默认参数另开长压。MPSC 需补直接用例。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| LOG-01 | MPSC 容量 0/1/2/非法非幂，空满/绕回 | 与构造契约一致，满时拒绝，不覆盖未消费项 | 补充 |
| LOG-02 | MPSC 多 producer 单 consumer、move-only、销毁 | 每 ID 一次且每 producer 有序，无资源泄漏；不要求多 consumer 支持 | 补充 |
| LOG-03 | logger level/default 继承、formatter、JSON 转义 | 字段与转义正确，过滤/采样计数可核对 | 复核 |
| LOG-04 | 并发 getLogger、添加/删除 appender、切换 formatter | 无数据竞争、悬空 appender、损坏输出 | 复核 |
| LOG-05 | TLS buffer 边界、线程退出、heartbeat/flushAll | 所有约定接纳的日志恰好落盘，无尾部丢失 | 复核 |
| LOG-06 | 中心队列满、producer 与 writer 竞争 | 背压解除后有进展，不出现锁循环 | 复核 |
| LOG-07 | clearAppenders/reload 时仍有待写 item | shared_ptr 保活到写完，旧目的地的记录不丢失 | 复核 |
| LOG-08 | FATAL 屏障、shutdown 与 push/flush/线程退出竞争 | shutdown 幂等，在途 producer/TLS/队列均排空，writer/heartbeat 退出 | 复核 |
| LOG-09 | 文件创建失败/受控写失败、shutdown 后写入 | 报错或 fallback 符合当前约定，不死锁；不在宿主磁盘制造 ENOSPC | 补充 |

### APP：应用与 crash 生命周期

入口：`test_app_lifecycle`、`test_app_shutdown`、`test_crash_handler`；框架子进程 harness 扩展。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| APP-01 | init/onInit 成功与失败、配置缺失 | 返回值和已建资源回收正确 | 复核 |
| APP-02 | onStart false/抛异常、启动前/启动中 stop | 生命周期 hook 不重叠且清理完整 | 复核 |
| APP-03 | 管理/worker/外部线程重复 stop | stop 只请求；停止 hook 在 run 的管理线程恰好调用一次 | 复核 |
| APP-04 | onStopBegin/onStopEnd 各自抛异常 | 后续必要阶段仍执行，进程退出码反映失败 | 复核 |
| APP-05 | 独立框架进程收到 SIGINT/SIGTERM | 信号线程/CPU/I/O/日志按顺序退出，父进程有 deadline | 补充 |
| APP-06 | SIGHUP reload 与终止接近 | 无 reload/stop 资源竞争；失败 reload 行为按实际契约记录 | 补充 |
| APP-07 | crash handler 正常/重复安装、worker 故障 | 独立子进程信号和诊断可核对，不影响后续测试进程 | 复核 |
| APP-08 | SAN 下 crash handler/altstack | 不覆盖 sanitizer handler 和备用信号栈 | 复核 |

### SAN：Sanitizer 适配自身及检测有效性

入口：`test_fiber_sanitizer`、`test_crash_handler`、`test_hook_fortify` 和扩大后的 runner。ASan/UBSan、TSan 都是本轮必测，不因使用手工栈切换统一跳过。

| ID | 场景与输入 | 必须观察的结果 | 资产 |
|---|---|---|---|
| SAN-01 | 首次进入/每次 resume/yield/终结 | start/finish 或 logical fiber switch 配对，无 runtime 内部错误 | 复核 |
| SAN-02 | 嵌套、异常、持 FiberMutex 迁移 | 正常路径没有误报，同时业务同步仍由真实锁建立 | 复核 |
| SAN-03 | reset、销毁、跨线程栈池复用 | fake stack/物理 redzone/TSan context 正确回收 | 复核 |
| SAN-04 | 真实 stack-buffer-overflow | 在独立进程报告指定类型和源码位置 | 复核 |
| SAN-05 | yield/resume 后 stack-use-after-return | 开启 UAR 的专用探针稳定检出，不被优化掉 | 复核 |
| SAN-06 | 经公共 read Hook 访问过短 buffer | interceptor 仍生效，不被 RTLD_NEXT 绕过 | 复核 |
| SAN-07 | 两原生 worker 独立运行 Fiber 的真实数据竞争 | TSan 报告预期 race，adapter 没有引入全局假同步 | 复核 |
| SAN-08 | 同步后的非原子 payload、正常进程退出泄漏检查 | 正确同步无报告；LSan 覆盖正常退出，_exit 子进程不能冒充泄漏验证 | 补充 |
| SAN-09 | UBSan 受控探针、普通无 SAN 二进制、互斥 SAN 配置 | 诊断有效；普通构建无 SAN runtime 依赖；混配配置被拒绝 | 补充 |

## 3. 必须控制的竞争窗口

这些是上述用例的时序变体，不能只通过增加随机运行次数替代。已有 observer 优先复用；确有必要的新观察点仅在测试构建启用。

| ID | 交错顺序 | 判据与关联 |
|---|---|---|
| R-01 | A yield 发布 SUSPENDED 前，B 尝试恢复；交换先后 | FIB-07、WAK-05：执行唯一、保存完才可恢复 |
| R-02 | worker 检查 empty 与进入 poll 两侧 post | WAK-02：不丢任务/通知 |
| R-03 | I/O 已摘除，但 callback 尚未入队时 stop | WAK-05：pending transfer 不被误判成空闲 |
| R-04 | readiness 与 timeout、abort 分别先到 | REA-07、HK-07：单终态和正确错误原因 |
| R-05 | armEvent 持有/等待 fd 锁时 close | FD-06、REA-08：不留下已关闭 fd 的 waiter |
| R-06 | 旧等待结束后复用数字 fd，旧 completion 晚到 | FD-07、OFF-07：新 fd 不收到旧通知 |
| R-07 | condition 入队后、解锁前/后、park 前 notify | CON-02：通知不丢失 |
| R-08 | mutex 移交所有权与 waiter cancel 两种赢家 | MTX-06：只有一个有效 owner |
| R-09 | condition cancel 后重取锁时被迫迁移 | CON-06：锁和异常生命周期正确 |
| R-10 | consumer 已取走最后任务，但未完成时 join | TQ-03：队空不是完成 |
| R-11 | createQueue/createScope 与 close/stop 同时 | SCP-03/04：创建与关闭边界可核对 |
| R-12 | offload completion、取消、默认 pool 替换交错 | OFF-04/06/07、CPU-07：值/异常/资源最终一致 |
| R-13 | logger producer 已 swap buffer、未入队时 shutdown | LOG-08：等待 inflight 后完整落盘 |
| R-14 | 最后连接 close hook yield 时 waitDrain/stop | NET-06/07：等待包含 hook 完成和 accept-loop 退出 |

## 4. 整个内核框架的集成场景

扩展 `test_chain_integration`、`test_chain_e2e`、`test_iomanager_drain`、`test_core_lifecycle`，必要时新增 `test_core_integration`。新增名仅为计划，目前不是已存在 target。

完整链路使用框架测试子类和简单带长度/序号的 TCP 数据帧，不引入 HTTP、WAF、hub 等业务。短场景 Debug/优化/SAN 均执行，涉及 manager 的场景覆盖双模式。

| ID | 联动场景 | 验收 |
|---|---|---|
| I-01 | Env/Config -> Logger -> BxApplication -> CPU pool -> IoManager -> TCP server | 初始化顺序、配置生效、实际可连接，错误配置有明确退出 |
| I-02 | TCP 分片读取 -> ByteArray -> bounded TaskQueue -> offload -> FiberCondition -> 响应写出 | 每帧序号/长度/内容一致；短读写不会丢帧、串请求 |
| I-03 | 单 worker、多连接、多队列，期间穿插 timer/锁竞争 | 阻塞 I/O、锁和队列等待都会让出，独立 heartbeat 有持续进展 |
| I-04 | 独立 accept manager 与 I/O manager，跨 worker 恢复 | owner 路由、连接 hook、TaskScope 生命周期相符 |
| I-05 | 慢 reader/writer、队列满、CPU pool 饱和 | 预期拒绝/超时均有原因，恢复后新请求成功，无内核线程被永久堵住 |
| I-06 | 正常收发期间客户端断开、cancel、到期、handler 异常 | 每个接纳操作有唯一终态，关闭 hook 执行，无 fd/context 残留 |
| I-07 | 正常流量期间 reload 框架日志与可热更配置 | 现存 scheduler 不改模式，日志 appender 保活，数据链路继续正确 |
| I-08 | server/scope 创建到一半失败、consumer 提交被拒绝 | 部分初始化回滚，能够再建一个新实例正常服务 |
| I-09 | 带积压队列、未完成 offload、I/O wait 和一次性 timer 请求停止 | 先停止新输入，保持依赖存活并排空，最终资源与计数收敛 |
| I-10 | 独立框架子进程 SIGTERM/SIGINT、启动中 stop、停止 hook 异常 | hook 顺序/线程正确，退出码正确，父进程回收全部子进程 |
| I-11 | 同一进程反复创建完整框架实例、通信、drain、销毁 | FD/线程/活跃 Fiber 回到静止点基线，其他独立实例仍工作 |
| I-12 | 正确锁保护的共享 payload 加上独立无锁负向探针 | ASan/TSan 正常集成无报告，同时探针证明检测器有效 |

## 5. 最终 10 分钟压力的覆盖点

总墙钟压力窗口 600 秒，FIFO 与 steal 顺序各 300 秒。只在 RelWithDebInfo 无 SAN 构建执行最终压力；SAN 的单位/竞争/完整链路验证单独运行，不另开 10 分钟 SAN 压力。详细阶段见主计划。

| ID | 混合压力成分 | 必须收集的证据 |
|---|---|---|
| P-01 | 外部/batch/fanout/skew 投递、yield/迁移 | accepted/executed 位图、各 worker 进展、队列积压 |
| P-02 | TCP 与 socketpair 并发收发、短连接 churn、主动关闭 | 请求序号/校验值、错误分类、FD、pending event |
| P-03 | timer 增删/reset/refresh、sleep 唤醒 | 预期回调集合、触发延迟、取消后残留 |
| P-04 | FiberMutex/Condition、队列容量 1/中等值混合 | 互斥断言、producer/consumer ID、等待时间和进展 |
| P-05 | CPU pool 队满、offload 成功/异常/取消 | 结果一致性、拒绝原因、晚到任务/capture 回收 |
| P-06 | 配置/日志热更、并发写日志、flush | 关键序号日志落盘、writer/heartbeat 活性，无无界输出 |
| P-07 | burst -> 恢复、组件实例周转 | RSS/PSS/FD/线程/Fiber 基线、吞吐/延迟恢复轨迹 |
| P-08 | 最后停止输入并关闭 scope/server、排空 CPU/I/O/日志 | 全部 accepted 操作有终态、最终资源平衡和退出状态 |

## 6. 矩阵维度与覆盖缺口登记

每项实施时选取与风险相关的维度，不机械做所有笛卡尔积：

- 运行上下文：管理线程、普通原生线程、CPU worker、IoManager Fiber；同 manager/跨 manager。
- 调度：shared/steal；worker=1、2、可用多核档。迁移测试至少 2 worker，输出起止 TID；单 worker 专测错误阻塞。
- 所有权：新建、活跃、挂起、关闭中、已关闭、合法复用；不对已销毁对象执行 C++ 未定义调用。
- 负载：0/1/边界前后/多项；队列 0/1/非二次幂、buffer 0/1/页边界、IOV_MAX 边界、可控短读短写。
- 错误：拒绝、超时、取消、EOF、异常、局部资源创建失败；资源耗尽只在隔离子进程降低自身限制或在测试构建注入，禁止压垮宿主机。
- 随机补充：固定 seed、保存操作轨迹；优先队列历史、ByteArray 参考模型、fd 状态序列。随机次数不替代 R-01 至 R-14。

逐项生成覆盖账本，字段至少为 `ID / source API / branch-or-window / case / profile / mode / worker / seed / result / log / skip_reason`。状态只能是待补充、未执行、通过、失败、阻塞、不适用；不能把“代码中存在 test 函数”计入运行通过率。

当前 `check_core.mjs` 普通构建默认 28 个 target，SAN 默认 26 个，未包含全部 L5 目标。`check_scheduler.mjs` 的重复集合也是子集。实施时必须扩展 runner 或增加显式清单，让本附录每个必测项有结果，不以现有脚本的 PASS 数代替完整覆盖。

覆盖报告可辅以普通构建的行/分支覆盖；不为达到百分比测试无定义用法，也不从覆盖率推断并发正确。所有公开接口、失败回滚和关键竞争窗口都要登记；无法实现的项目必须保留缺口原因，不能无声删掉。
