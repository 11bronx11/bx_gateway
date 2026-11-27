# Worker Stealing 内核实现与验证

日期：2026-09-15。普通 Linux AArch64 / GCC 13.3 构建。

## 当前状态

Worker stealing 已进入正式 `src/bronx` 实现，支持框架 YAML 选择，默认仍是共享 FIFO。
业务层、Gateway 上层、业务 YAML、数据库和 Demo 未修改，未运行 sanitizer。
旧性能报告记录的是隔离原型，不能代替本文件的实现和验证结果。

`api_gw/bin/bronx.yml` 与 `api_gw/bin/hub_bronx.yml` 是各进程的框架配置文件，
现在均显式列出默认值：

```yaml
scheduler:
  mode: shared          # shared / work_stealing
```

不传构造模式时，BxScheduler / BxIoManager 读取 `scheduler.mode`。
改为 `work_stealing` 开启，设回 `shared` 关闭。已有实例不热切换，修改后重启进程；
配置重载只影响此后新建的调度器。非法值沿用 BxConfig 契约：记录错误并保留上次有效值，
不是整个 YAML 加载失败。缺省启动值为 shared；重载时省略该项会保留当前配置值。
此项注册、解析和读取均在内核 exec.cpp 内完成，没有加入业务配置结构或业务解析器。

显式构造参数仍可覆盖 YAML，便于局部实例和测试使用：

```cpp
using Mode = bronx::BxScheduler::Mode;
bronx::BxIoManager iom(4, "worker-pool", false, Mode::WorkStealing);
bronx::BxScheduler scheduler(4, "compute", Mode::WorkStealing);
scheduler.start();
```

## 队列与所有权

- 每 worker 一个带锁 FIFO deque；owner 和 thief 均取最旧的可运行任务。
- worker 内部的普通投递进入本地队列，外部普通投递进入共享 injection FIFO。
  每次最多领取 16 个任务，每连续执行 32 个本地任务检查一次外部队列。
  本地与注入均无可运行任务时，轮询其他 worker，窃取非定向任务。
- 单 worker 将所有来源合并到共享 FIFO，保留外部旧任务先于后续内部投递的顺序。
  多 worker 不保证全局执行顺序。
- 定向参数仍是 OS thread id。目标 worker 的 id 在启动时原子发布，定向任务不能被偷。
- Fiber 仍通过 `tryActivate()` 取得执行权，再调用 `resumeActive()`。
  已结束的重复节点被清理；提前唤醒的 ACTIVE 节点登记等待发布状态，
  待执行线程保存续点后重新通知。Fiber/fcontext ABI、汇编、errno 实现未改。
- 队列节点持有任务所有权，出队后释放队列锁再执行；callback Fiber 只在执行 worker
  中创建。没有新增无锁队列或共享 Fiber 栈。
- `getQueueStats()` 提供本地执行、注入领取、偷取尝试和成功次数。
  `getTaskCount()` 是快照，停机另行持有全部队列锁检查一致状态。

## 唤醒与停机

两种模式共用每 worker 独立的非阻塞、CLOEXEC eventfd，原共享 wakeup pipe 已移除。
worker 发布 waiting，再复查全部可运行来源，最后等待自己的 eventfd 与共享 epoll fd。
只有对应 worker 消费该 eventfd；I/O 通过非阻塞 epoll_wait 提取。
没有任务、没有定时器时可以无限等待，无 5000 ms 调度兜底。

普通任务按数量唤醒可执行 worker，定向任务只通知目标。停机和尚待发布的 Fiber 续点
可能唤醒全部等待者。Reactor 批量处理 timer/I/O 时先登记在途工作，避免
“最后一个 timer 已出容器、回调尚未入队”时提前判空。
取消最后一个 timer 或删除最后一个 I/O 等待后也主动通知，确保 stop 重新检查。

关闭顺序：

1. 管理线程调用 stop，串行化 join；worker 内调用 stop 会抛 logic_error。
2. 在 worker Fiber 中关闭已注册 TaskScope，管理线程等待消费者 drain。
   这是因为队列 close 可能竞争 FiberMutex，不能在普通管理线程阻塞获取它。
3. 设置 stopping，唤醒 worker。已接受工作、内部派生任务、timer 和 I/O 恢复继续执行。
4. 全部队列为空、执行和事件转移计数为零、无 pending I/O 和一次性 timer 时，
   在同一锁定快照下置 closed；worker 退出并 join，重复 stop 幂等。

与原计划中的“进入 stopping 就拒绝所有 post”存在有意区别：
当前 timer/I/O 恢复也使用同一个 post API，外部线程取消 I/O 仍必须能恢复已接受 Fiber。
因此保持 drain 期间允许投递，在整体收敛的 closed 时刻统一拒绝；
调用者应先停止外部生产者再 join，持续产生任务仍可能延长停机。
框架不会强杀不让出的计算任务，也没有全局停机时限。

## 接口兼容边界

旧构造调用继续编译，未配置时默认模式不变；不传模式时现在读取框架配置，
显式的模式参数位于参数列表末尾。
post 两种重载现在返回 bool，普通忽略返回值的调用不需要修改。
空任务、无效 thread id、closed 后投递返回 false；拒绝时不消耗指针/批量输入。
旧版无效 thread id 会永久滞留队列，本版明确拒绝。

内部布局、构造符号和 post 返回类型有变化，依赖方需要重新编译，不承诺二进制 ABI
兼容。外部自定义调度派生类的等待协议没有纳入本轮验证。

## 正确性验证

stealing 实现阶段、接入 YAML 前，重建并实跑基线：scheduler_basic 7、
fiber_migration 25、fiber_errno 1317，全通过。
该阶段 Debug 与 RelWithDebInfo 各 208 个独立测试进程，全退出 0：

- 每个构建的 FIFO / stealing 各运行 10 个相关测试；
  scheduler_stealing、fiber_migration、fiber_errno 各再重复 30 次。
- 每个构建额外运行 ctx、fiber、stack_pool、sync、thread_caps、
  offload_fd_leak、cpu_pool、app_lifecycle。
- 独立优化版再运行 134 个定向取消、唤醒、公平性和迁移探针，全通过。

最终共 550 个正确性测试进程，无丢任务、重复执行、错误迁移、死锁或超时。
san、业务与网关上层测试未进入这些数字。

| 测试 | 每次检查数 |
|---|---:|
| scheduler_stealing | 106 |
| scheduler_basic / fiber_migration / fiber_errno | 7 / 25 / 1317 |
| timer / iomanager_cancel / fiber_sync | 13 / 17 / 37 |
| socket_stream_semantics / tcp_server_lifecycle / hook_fortify | 9 / 85 / 21 |
| ctx / fiber / stack_pool | 84 / 383 / 132 |
| sync / thread_caps / offload_fd_leak / cpu_pool | 9 / 7 / 5 / 48 |

app_lifecycle 通过退出码和它自身的生命周期检查判定，正常成功无标准输出。

新增专项覆盖真实偷取及强制偷取续点、owner 被占用时 pinned 任务不被偷、
128 个旧任务与 8192 轮热 Fiber 的公平性、持续本地任务下外部注入、
四生产者逐条与批量投递、并发读取计数、每次 200 轮 idle 定向唤醒、
pending I/O/timer/TaskScope drain、删除最后一个等待、post 与 stop 竞争和重复 stop。
公平性所有运行均为 `max_start_step=0`。

| 时延探针 | FIFO | Stealing |
|---|---:|---:|
| Debug 定向唤醒最慢，31 x 200 轮 | 3.264 ms | 4.944 ms |
| 优化版定向唤醒最慢，31 x 200 轮 | 2.205 ms | 1.344 ms |
| 独立 rendezvous 最慢，40 轮 | 0.223 ms | 0.326 ms |
| 取消到恢复，中位数 / 最慢，30 次 | 23 / 422 us | 21 / 111 us |
| 完整取消探针最慢 | 3.536 ms | 5.561 ms |
| migration 的取消阶段最慢 | 3.580 ms | 2.404 ms |

这些是本机普通运行观测值，测试硬上限为 1 秒，不是生产 SLA。

## 当前实现的性能对照

4 核 AArch64、4 worker 绑核、RelWithDebInfo。每项预热一次，再交错运行五次，
负载放大 8 倍；共 108 个性能进程全通过恰好一次检查，stop 最慢 2.069 ms。
测量期间没有同时构建或运行上述回归。
两种模式链接同一个正式框架库，共用新的 eventfd/停机协议。
这里的 FIFO 是当前共享 deque 实现，并非旧报告中的原始 list/pipe 快照。

| 负载 | 当前 FIFO /s | Stealing /s | Stealing/FIFO |
|---|---:|---:|---:|
| 外部逐条投递 | 2,796,751 | 3,959,297 | 1.416 |
| 外部每批 64 个 | 3,415,406 | 4,483,315 | 1.313 |
| 多 worker 派生小任务 | 2,419,256 | 4,466,239 | 1.846 |
| 单父任务派生全部任务 | 2,418,201 | 2,215,276 | 0.916 |
| 计算 | 152,750 | 153,293 | 1.004 |
| 长短混合计算 | 149,213 | 157,855 | 1.058 |
| Fiber 自投递并 yield | 3,064,877 | 13,673,778 | 4.461 |
| hooked usleep | 96,325 | 95,697 | 0.993 |
| socketpair 请求/回显 | 421,890 | 390,703 | 0.926 |

外部逐条的五次范围为 FIFO 2.481-3.165 M/s、stealing 3.657-4.230 M/s；
每任务 CPU 中位数从 1.031 us 降至 0.755 us。本轮共享注入路径没有出现原型的逐条退化，
相对同协议 FIFO 的吞吐与 CPU 成本均通过 5% 退化门槛。

单父任务的五次范围不重叠，确实存在约 8.4% 的中位数退化；
socket 中位数下降约 7.4%，但范围重叠，不能声称已证明稳定退化。
计算、混合、timer 也未测出稳定收益。默认继续保留 FIFO，本轮不根据合成负载切换
整个框架的默认策略，更不把这些数字外推为 Gateway QPS。

原始样本、环境信息、完整汇总在 `build-bx-stealing-perf/results/`。
本机结果不覆盖其他平台或工作负载，旧报告的原型倍数没有混入这张表。

## 复现

构建目录的源目录、构建类型和空 sanitizer 参数均已核对。两个构建串行链接，
直接运行 build tree 下的二进制，不使用 CTest。

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug \
  -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=
cmake -S . -B build-bx-errno -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=
# 对每个目录分别执行，勿并发构建共享 lib/：
cmake --build build-bx-tests --parallel 1 --target \
  test_scheduler_stealing test_scheduler_basic test_fiber_migration test_fiber_errno \
  test_timer test_iomanager_cancel test_fiber_sync test_socket_stream_semantics \
  test_tcp_server_lifecycle test_hook_fortify test_ctx test_fiber test_stack_pool \
  test_sync test_thread_caps test_offload_fd_leak test_cpu_pool test_app_lifecycle \
  test_scheduler_config test_app_env_config
# 上一命令的 build-bx-tests 换成 build-bx-errno，再执行一次。
node test/bronx/check_scheduler.mjs build-bx-tests 30 build-bx-tests/scheduler-checks-final.json
node test/bronx/check_scheduler.mjs build-bx-errno 30 build-bx-errno/scheduler-checks-final.json

cmake -S test/bronx/scheduler_perf -B build-bx-stealing-perf \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-stealing-perf --parallel 1
node test/bronx/scheduler_perf/check_fixed.mjs build-bx-stealing-perf \
  build-bx-stealing-perf/targeted-checks.json
node test/bronx/scheduler_perf/run.mjs build-bx-stealing-perf 5 \
  build-bx-stealing-perf/results 8 4
git diff --check
```

单独选择测试模式：
```bash
BRONX_TEST_SCHEDULER=steal ./build-bx-errno/test/bronx/test_scheduler_stealing
```

环境变量只在测试辅助头中读取，正式框架没有隐式环境开关。

接入 YAML 后，`check_scheduler.mjs` 额外包含 scheduler_config 与 app_env_config，
完整运行从每构建 208 个进程变为 210 个；前述 550 个结果仍指接入 YAML 前的验证。

## YAML 接入验证

接入后针对构造默认值与框架加载边界重新串行构建、实跑 Debug 和 RelWithDebInfo：
两种构建均通过 scheduler_config（21 checks）、app_env_config、
scheduler_basic（7）、scheduler_stealing（106）、fiber_migration（25）、
fiber_errno（1317）。另外各重复 10 次 scheduler_config、scheduler_stealing 和
fiber_migration，重复运行使用 `BRONX_TEST_SCHEDULER=steal`。
本轮共 72 个测试进程全部退出 0，`git diff --check` 通过，未追加性能或 san 测试。
随后 `cmake --build build-bx-errno --target gw hub banctl --parallel 1` 通过，
常规 bin/ 产物已更新；未启动或重启服务。

配置专项验证缺省 shared、启用后实际发生偷取、切回 shared、已有实例保持原模式、
显式构造模式覆盖 YAML、非法标量和错误类型保留有效值。
app_env_config 使用临时 YAML 文件经 BxApplication 加载，验证模式在 onInit 创建
调度器时已生效；配置优先级与业务键隔离检查也通过。

```bash
# 分别对 build-bx-tests 和 build-bx-errno 执行：
cmake --build build-bx-tests --parallel 1 --target \
  test_scheduler_config test_app_env_config test_scheduler_basic \
  test_scheduler_stealing test_fiber_migration test_fiber_errno
./build-bx-tests/test/bronx/test_scheduler_config
./build-bx-tests/test/bronx/test_app_env_config
./build-bx-tests/test/bronx/test_scheduler_basic
./build-bx-tests/test/bronx/test_scheduler_stealing
./build-bx-tests/test/bronx/test_fiber_migration
./build-bx-tests/test/bronx/test_fiber_errno
for round in {1..10}; do
  for test in test_scheduler_config test_scheduler_stealing test_fiber_migration; do
    BRONX_TEST_SCHEDULER=steal ./build-bx-tests/test/bronx/"$test" || exit 1
  done
done
```

## 过程中发现并处理的问题

- 首版等待续点登记用了可被其他任务清除的全局布尔值，审查后改为按排队节点登记，
  配合发布后的通知与登记后的状态复查。
- errno 复测曾出现 isolation 超时；GDB 确认一个 worker 仍在退出已离开作用域的
  rendezvous barrier。测试改为参与者共同持有 barrier，保留原任务量和强制迁移断言。
- 新 TaskScope 场景曾从普通线程提交并竞争 FiberMutex，触发异常。测试中的生产者改在
  worker Fiber 中执行；同时关闭路径的同类竞争通过 beforeStop 的调度关闭处理。
  未扩展 FiberMutex 对普通线程阻塞获取的契约。
- 初版汇总脚本要求所有测试打印 ALL PASS，误判了退出 0 的静默 app_lifecycle；
  已按该测试原有契约修正，并完成最终全轮重跑。
- 优化构建仍有 socket_stream_semantics 旧测试忽略两次 write 返回值的已有警告，
  本轮没有新增调度器编译警告。

中间失败保留在会话记录以及 `build-bx-tests/scheduler-checks.json`；
中间 208 个进程全部退出 0、但脚本误判静默成功的记录在
`build-bx-tests/scheduler-checks-v2.json`。最终结果以带 final 的两份 JSON 为准。

## 验证边界

本机 AArch64、1/2/4 worker，真实 socketpair、TCP listener、hook timeout/cancel、
TaskScope 与 Fiber 迁移。没有运行 x86_64、高核数、长时间 soak、sanitizer 或网关业务压测。
这里完成的是内核 stealing 可选实现与普通回归，不是默认策略切换或生产容量认证。
