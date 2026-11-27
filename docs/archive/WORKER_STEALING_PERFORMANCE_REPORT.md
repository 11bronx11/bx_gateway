# 共享 FIFO 与 Worker Stealing 实测

> 本文为隔离原型的历史实测。正式内核已加入可选 WorkStealing，
> 当前实现与验证见[实现报告](WORKER_STEALING_IMPLEMENTATION_REPORT.md)。
> scheduler_perf 现编译正式代码的 FIFO / stealing 两种模式；原型源码与原始结果保留。

日期：2026-09-15。源码基线：`cd77c2e029d24259ddbdc2028fe6c3fadbb5efaf`。

## 修复复测后的当前结论

两个问题都已在隔离原型中处理并完成普通构建实测，生产 `src/bronx` 仍保持共享 FIFO：

1. **公平性已修复。** owner 改为 FIFO，thief 也从队首取。128 个 Fiber 的首次执行
   P99 从修复后 LIFO 对照的 **103.936 ms** 降到 **0.966 ms**，当前共享 FIFO 为
   **1.391 ms**。专门的持续自投递测试中，公平版让 128 个旧任务都先于热 Fiber 的
   第二轮执行；LIFO 对照直到热 Fiber 连跑 8192 轮后才执行旧任务。
2. **约 5 秒延迟已修复，而且原问题的位置已进一步查清。** 延迟实际发生在取消测试
   前用于收集两个 worker id 的 rendezvous，不是发出取消后的恢复。共享 ET pipe 的
   唤醒可能被错误 worker 消费，另一个已有本地任务的 worker 只能等 5000 ms 的
   `epoll_wait` 兜底超时。

修复版为每个 worker 建立独立、持久的 eventfd 通知。worker 先发布 waiting 状态，再
复查本地和可窃取队列，最后才进入 `poll(private eventfd + shared epoll fd)`；普通任务
优先唤醒所属 worker，否则只唤醒一个 thief，定向任务只唤醒目标 worker，stop 才唤醒
全部 worker。这样既堵住“通知被别人消费”和“发布 waiting 前漏通知”两个窗口，也避免
逐任务广播造成惊群。

30 次公平 stealing 定向取消复测中，发出取消到 Fiber 恢复的中位数为 **21 us**、最慢
**61 us**；完整 `cancel_after_migration` 阶段中位数为 **1.451 ms**、最慢
**2.408 ms**。多 worker rendezvous 共 40 轮，最慢 **0.249 ms**。没有一次接近
5000 ms 兜底超时。

## 修复后的 4-Worker 性能

同一台 4 核 AArch64 机器、RelWithDebInfo、worker 绑核；每项先预跑一次，再交错正式
运行 5 次，表中采用中位数。`Fixed LIFO` 和 `Fair steal` 使用完全相同的独立唤醒协议，
只改变 owner 的取队列顺序，因此能够单独判断公平性代价。

| 负载 | 当前 FIFO /s | 共享 deque /s | Fixed LIFO /s | Fair steal /s | Fair/FIFO |
|---|---:|---:|---:|---:|---:|
| 外部单线程逐条投递 | 1,123,835 | 1,439,011 | 948,371 | 914,300 | 0.814 |
| 外部每批 64 个任务 | 1,396,280 | 1,815,551 | 3,081,578 | 3,446,767 | 2.469 |
| 32 个父任务派生小任务 | 1,180,096 | 1,321,353 | 3,781,446 | 3,905,118 | 3.309 |
| 单个父任务派生全部小任务 | 1,310,486 | 1,164,403 | 1,468,640 | 1,467,385 | 1.120 |
| 约 24 us 的计算任务 | 136,880 | 143,045 | 137,396 | 137,633 | 1.006 |
| 长短混合计算任务 | 136,858 | 142,883 | 140,333 | 138,544 | 1.012 |
| 128 个 Fiber 反复自投递、yield | 1,645,149 | 1,709,748 | 9,504,033 | 10,165,028 | 6.179 |
| 128 个 Fiber 反复 hooked usleep(1000) | 90,355 | 89,665 | 98,541 | 93,532 | 1.035 |
| 128 组真实 socketpair 请求/回显 | 307,207 | 316,967 | 293,081 | 281,969 | 0.918 |

批量投递、多 worker 派生和 yield 的五次吞吐范围与 FIFO 不重叠，属于本轮可以确认的
收益。计算、混合、单父任务、timer 和 socket 的范围重叠，只能判为未测出稳定收益；
socket 的 0.918 也不能据此声称确定退化。外部逐条投递的中位数下降 18.6%，范围有
重叠，但结合每任务 CPU 时间从 2.210 us 增至 2.637 us，足以把外部注入路径列为生产
替换前必须继续解决的问题。

公平性没有吃掉本地调度收益：公平版 yield 吞吐比同唤醒机制的 LIFO 对照还高 7.0%。
这说明此前的 3 倍收益不应归因于 LIFO；真正的主要来源是本地队列避开共享锁竞争。
该负载中公平版进程自愿上下文切换中位数为 67，当前 FIFO 为 91,053，但这是合成的
持续 runnable Fiber 负载，不能外推为 Gateway QPS。

## 修复后普通验证

`check_fixed.mjs` 串行运行 200 个独立进程：FIFO、修复后 LIFO 对照、公平 stealing
各自覆盖 scheduler、I/O cancel、timer、Fiber sync、Fiber errno，并各重复 30 次单独
取消探针和四阶段 migration。全部退出 0，检查数分别为 7、17、13、37、1317，
migration 每次 25 checks。取消探针一半在 `stop()` 前限时等待恢复，避免 stop 的广播
唤醒掩盖取消路径问题。

公平性负对照单独运行且按预期退出 1：`max_start_step=8192`。公平 stealing 和当前
FIFO 都为 `max_start_step=0`。构建缓存为 `RelWithDebInfo`、`BRONX_SANITIZE=`；FIFO
快照与当前 `src/bronx` 经 `diff -qr` 确认一致。

当前复现入口和原始结果：

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-fair \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-scheduler-fair --parallel 1
node test/bronx/scheduler_perf/check_fixed.mjs build-bx-scheduler-fair \
  test/bronx/scheduler_perf/results/fixed-targeted-checks.json
node test/bronx/scheduler_perf/run.mjs build-bx-scheduler-fair 5 \
  test/bronx/scheduler_perf/results/fixed-targeted-extended 8 4
```

完整输出在 `test/bronx/scheduler_perf/results/fixed-targeted-checks.json`，性能原始样本与
汇总在 `results/fixed-targeted-extended/`，LIFO 公平性负对照在
`results/lifo-fairness-targeted-control.json`。

本轮没有运行 ASan、UBSan、TSan，也没有覆盖真实 Gateway、TCP/TLS、开放到达率、高核
机器或长时间 soak。修复版仍是带锁 deque 的隔离原型，不能直接替换生产调度器。

## 首次原型结论（历史，已由上面的修复复测更新）

**当前共享 FIFO 本来就能让空闲 worker 动态领取任务。改为 stealing 的主要价值是降低
多 worker 同时提交、取出小任务时的共享同步成本，收益高度依赖任务来源和粒度。**

本机 4-worker 实测，多个 worker 派生小任务可达到原 FIFO 的 **2.70 倍吞吐**，批量
投递可达到 **1.72 倍**；真实 socketpair 往返只有 **1.009 倍**，计算任务基本持平，
单个外部线程逐条投递反而下降 **31.8%**。不能据此承诺 Gateway QPS 成倍提升。

建议目前保留共享 FIFO 作为默认实现。stealing 可以作为有针对性的后续优化，但需要
补齐公平性、定向唤醒和退出协议后重新评估。这里实现的是隔离的性能原型，生产调度器
没有替换；原型发现了明确的公平性代价和取消路径延迟，**不满足原计划的交付验收**。

## 主结果：延长后的 4-Worker 测试

同一机器、同一负载，三版本交错执行；每项预跑 1 次，正式测量 5 次。下表是吞吐中位数，
不是最快一次。`deque` 列仍是单锁、共享 FIFO，仅替换容器，帮助判断收益来自哪里。

| 负载 | 当前 FIFO /s | 共享 deque /s | Stealing /s | Stealing/FIFO |
|---|---:|---:|---:|---:|
| 外部单线程逐条投递 | 1,604,194 | 1,721,156 | 1,094,641 | 0.682 |
| 外部每批 64 个任务 | 1,449,873 | 1,917,052 | 2,498,475 | 1.723 |
| 32 个父任务派生小任务 | 1,170,577 | 1,265,237 | 3,164,860 | 2.704 |
| 单个父任务派生全部小任务 | 1,245,225 | 1,371,457 | 1,345,091 | 1.080 |
| 约 24 us 的计算任务 | 140,666 | 143,542 | 138,880 | 0.987 |
| 长短混合计算任务 | 144,447 | 138,468 | 138,430 | 0.958 |
| 128 个 Fiber 反复自投递、yield | 1,557,379 | 1,696,880 | 4,781,208 | 3.070 |
| 128 个 Fiber 反复 hooked usleep(1000) | 85,155 | 82,738 | 96,238 | 1.130 |
| 128 组真实 socketpair 请求/回显 | 272,461 | 266,971 | 274,839 | 1.009 |

前七项的 /s 分别表示任务数或 yield 恢复次数；timer 是 sleep 完成次数；socket 是完整
请求/回显往返数。不同负载之间不能直接用 /s 数字比较效率。

五次测量中的范围如下，能够区分明显变化和接近噪声的变化：

| 负载 | FIFO 吞吐范围 /s | Stealing 吞吐范围 /s |
|---|---:|---:|
| 外部逐条 | 1,543,134–1,740,062 | 1,014,885–1,174,653 |
| 外部批量 | 1,292,148–1,779,532 | 2,284,501–2,638,410 |
| 多父任务派生 | 1,006,210–1,259,882 | 2,908,688–3,280,793 |
| 计算 | 133,513–145,619 | 133,329–150,023 |
| yield | 1,499,875–1,595,481 | 4,059,147–5,021,874 |
| timer | 83,277–88,006 | 95,313–99,883 |
| socket | 265,219–283,922 | 253,474–292,153 |

socket 的范围明显重叠，因此结论是没有测出有说服力的吞吐提升，不能宣称“网络性能提升
0.9%”。单父任务场景约 8% 的收益也不明显优于仅换共享 deque。

## 为什么有的场景快，有的慢

### 多 Worker 产生小任务

FIFO 中，所有 worker 的 `post()` 和取任务都经过同一个 `mutex_`。原型把 worker 内
产生的任务留在本地队列，大部分提交、取出可以在不同队列上并行进行，空闲时才扫描并
窃取其他队列。任务足够小时，减少这部分共享同步的收益占比很大。

实测多父任务场景每个任务的进程 CPU 时间由 **1.948 us 降到 1.234 us**，约减少
36.7%；自愿上下文切换中位数由 **60,586 降到 168**。这与同步等待减少相符，但由于
没有 perf 采样，不能精确声称其中多少来自队列锁、pipe、容器分配或缓存。

只把共享 list 换成 deque，该场景为 1.081 倍；因此 stealing 原型的 2.704 倍不能全部
归因于容器。批量提交场景中，共享 deque 已有 1.322 倍，容器贡献就更明显。

### 单个生产者与负载均衡

外部单线程逐条投递时，原型需要 round-robin 路由，在多把队列锁之间切换。空队列
重新入队、worker 扫描和共享 pipe 唤醒也会相互影响。实测 CPU 时间由 **1.645 us/任务
增加到 2.097 us/任务**，吞吐下降，表明这个简单路由策略存在明确代价。

一个 worker 派生所有任务时，其他 worker 都来偷同一个队列，竞争又集中到一个位置。
该场景 FIFO 已经能让其他空闲 worker 接走任务，所以 stealing 不会因为“能均衡”就
自动产生很大收益。

延长测试第一轮，单父任务场景中，FIFO 四个绑核 worker 分别执行了
`173836 / 294099 / 294312 / 286329` 个任务，stealing 为
`285854 / 204172 / 278165 / 280385`。父任务自身会占用一个 worker 的时间，因此计数
不需要完全相等；两者都没有让其他 worker 一直闲着。原型的任务初始都进入父任务所在
worker 的队列，却被多个 worker 执行，也证明这里实际发生了窃取。

### 计算、Timer 与 Socket

当每个任务的业务计算约为 24 us 时，调度成本占比下降，CPU 吞吐结果基本持平。长短
混合任务的差异也没有支持 stealing 明显改善负载均衡的结论。

本机 timer 密集循环测到约 13% 提升，但这个结果属于大量定时唤醒的合成负载。
真实 socketpair 回显中，epoll、Hook、fd 状态管理、系统调用和上下文切换仍然存在，
拆队列后整体 CPU 成本为 **12.004 us/往返**，FIFO 为 **11.879 us/往返**，没有下降。

## 首次原型暴露的两个问题（历史）

### LIFO 公平性

原型在多个 worker 时从 owner 端后进先出；Fiber 把自己重新投递到本地队尾后 yield，
下一轮很可能立即再运行自己。这样减少迁移、竞争和轮转，yield 吞吐达到 3.070 倍。

但是，同一测试中 **128 个 Fiber 首次开始执行的 P99，从约 1.43 ms 增加到
207.16 ms**。已经开始运行的 Fiber 的采样恢复 P99 从 175.675 us 降至 2.459 us，
并不代表其他排队 Fiber 也更快获得了执行机会。

正式版本应加入连续本地执行预算、周期性公平轮转或 owner FIFO 对照，并重新测量。
本报告不能给出“加完公平性仍然有 3 倍”的保证。纯 LIFO 在持续入队时还可能导致旧任务
饥饿；本次有限任务测试没有证明持续负载下的等待上界。

同理，外部逐条投递的已入队任务 P99 看起来下降，但生产者吞吐也下降了，输入队列压力
并不相同。不能把这个数字当作相同到达率下的端到端延迟改善。

### 跨 Worker 取消路径约 5 秒延迟

三种版本的 `test_scheduler_basic` 都是 7 checks，`test_fiber_migration` 都是
25 checks；各自连续 5 次断言通过，未出现非零退出。

但 FIFO 的 migration 全测试约 **110–145 ms**，stealing 为 **5108–5133 ms**。
进一步给原测试的四个阶段单独计时，三次结果均定位到 `test_cancel_after_migration`：

| 版本 | 第 1 次 | 第 2 次 | 第 3 次 |
|---|---:|---:|---:|
| FIFO 取消阶段 | 1.796 ms | 1.870 ms | 1.569 ms |
| Stealing 取消阶段 | 5002.148 ms | 5003.939 ms | 5006.711 ms |

该阶段包含定向派发、真实 socket 等待、跨 worker 取消恢复及 IoManager 退出。
这个延迟与 `BxIoManager::idle()` 的 5000 ms epoll 兜底超时一致，是需要修复的
唤醒/退出协议问题信号；本次没有继续细分究竟阻塞在阶段内的哪个窗口。

这也说明原计划里“保留共享 ET pipe，验证即可”的工作量不能低估。**断言通过不等于
延迟合格，原型不满足不依赖兜底超时的验收要求。** 这里保留失败特征作为设计证据，
没有把原型并入生产调度器。

## 首次原型测试方法与边界

- 机器：Linux AArch64，4 个在线 CPU（0–3），单 NUMA 节点。当前用户/session cgroup
  的 `cpu.max` 为 `max 100000`；不意味着宿主机没有其他竞争负载。
- GCC 13.3，C++20，RelWithDebInfo，`-O2 -g -DNDEBUG`；三个框架版本都添加
  `-fno-omit-frame-pointer`。worker 使用已有 `bindWorkers=true`，分别绑定 CPU 0 起。
- FIFO 直接复制当前 `src/bronx`，已用 `diff -rq` 确认内容相同。stealing 只覆盖副本中的
  `exec.h/exec.cpp`；Fiber、fcontext、Hook、epoll、stack pool 都相同。
- 共享 deque 对照仍从队首扫描；同时使用 `erase()` 返回的迭代器，避免 list 换 deque
  后继续使用失效迭代器。它也经过相同回归。
- 原型是每 worker 一个带锁 deque；内部任务本地投递，外部逐条 round-robin，批量投到
  一个目标队列；owner 多线程时 LIFO、单线程时 FIFO，thief 从队首取，不偷 pinned 任务。
- 原型保留 `tryActivate()` 和 continuation 发布协议，并保留当前 callback 的分配/释放
  行为、active/idle 全局原子计数以及共享 pipe；没有顺便优化这些部分。
- 线程启动、4096 次预热任务、socket 创建和 stop/join 都在计时之外。完整任务提交、
  执行及等待完成包含在吞吐计时里。stop 耗时单独记录。
- 每个任务/循环步骤都有原子恰好一次检查，计时结束后检查全部完成；每 31 个操作采样
  一次延迟。检查、CPU 归属计数和完成通知本身也有开销，三版本相同。
- CPU 时间来自 `getrusage(RUSAGE_SELF)` 的 user+system 时间，计入本进程生产者和
  worker。它不是锁等待时间，也不是整台主机的 CPU 占用率。
- 首轮：9 类负载 × 1/2/4 workers × 3 版本 ×（1 预跑+5 实测），共 486 次。
  每组任务较短，作为趋势观察。随后只对 4 workers 放大工作量 8 倍，再跑 162 次；
  主表采用这一轮，单次计时约 209–1042 ms。
- 延长轮的小任务每次 1,048,576 个；计算/混合任务 131,072 个；yield 为 128 个 Fiber
  各 8192 次；timer 各 512 次；socket 为 128 个 socketpair 各 2048 次一字节回显。
- 计算负载为固定 12000 次 xorshift 循环；混合为 99% 的 2000 次与约 1% 的 1000000 次。
  “约 24 us”是本机普通负载下的任务尺度，不是硬件无关参数。
- 648 次性能运行没有超时/非零退出，约 1.4436 亿任务或循环步骤完成了恰好一次检查。
  性能样本的 stop 最大 16.342 ms，但它们没有覆盖上面的定向取消场景。
- `perf stat` 被主机 `perf_event_paranoid=4` 拒绝；没有修改主机安全配置，也没有得到
  PMU/CPU 热点采样。性能归因以控制变量和观测指标为依据，不冒充 profiler 结论。
- 不覆盖真实 TCP Gateway、TLS、HTTP 解析、WAF、上游网络、持续开放到达率和高核数
  机器。不能从这个 4 核微基准外推生产容量。
- **没有配置、编译或运行 ASan、UBSan、TSan。**

## 首次原型文件与复现

独立测试工程位于 `test/bronx/scheduler_perf/`，不修改根 CMake 的默认构建。
它把三个框架快照、静态库和程序都写入指定 build 目录，不写生产 `bin/`、`lib/`。
重新运行 CMake 配置会刷新源码快照。

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-perf \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-scheduler-perf --parallel 1
node test/bronx/scheduler_perf/check.mjs build-bx-scheduler-perf
node test/bronx/scheduler_perf/run.mjs build-bx-scheduler-perf 5 \
  build-bx-scheduler-perf/results-new 8 4
./build-bx-scheduler-perf/check_migration_stages_fifo
./build-bx-scheduler-perf/check_migration_stages_steal
```

原始记录保存在 `test/bronx/scheduler_perf/results/`：`exploratory/` 是首轮，
`extended/` 是主表数据，包含 `raw.jsonl`、`summary.json`、`summary.md` 和环境信息。
`checks.json`、`migration-stages.json` 保存回归输出及阶段诊断。原始失败特征没有
从统计中删除；预跑数据也保留并标记 `warmup=true`。

阶段诊断首次启动时有一次在目标链接完成前调用程序的脚本错误，已单独保存在
`migration-stages-launch-error.json`；它不是 scheduler 崩溃，也没有纳入阶段数据。

## 首次测量后的计划调整（历史）

1. 保留共享 FIFO 默认模式；先根据业务任务来源确定优化目标，不以“更均衡”为唯一理由。
2. 将外部投递路径单列设计和验收，评估共享注入队列/批量转移，避免 round-robin 逐条
   投递的已测退化。
3. 公平性预算和定向唤醒/取消时延成为第一版必做项，不能推到性能验证之后。
4. 先完成这两项并重跑相同负载，再评估实际 Gateway。新策略可能改变本报告的速度，
   不把当前原型倍数写成最终承诺。
5. 共享 deque 和批量提交已有可测收益，可作为更小范围的候选改动另行评估；无锁
   Chase-Lev 暂无必要进入本轮。
