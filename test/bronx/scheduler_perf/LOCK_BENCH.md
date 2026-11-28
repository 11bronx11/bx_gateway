# 协程锁与线程锁对比

业务代码在两种锁下执行相同操作，只替换 `Mutex` 类型：

```cpp
std::unique_lock<Mutex> lock(mutex);
++counter;
```

`Mutex` 分别为 `bronx::FiberMutex` 和 `std::mutex`。计数器是普通整数，完成后检查更新数量。

## 运行

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-analysis -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-bx-scheduler-analysis --target bench_lock --parallel 2
node test/bronx/scheduler_perf/run_lock.mjs build-bx-scheduler-analysis 5
```

脚本依次运行 shared、steal 两种模式；每组一次热身、五次正式运行，交替两种锁的测试顺序，采用独立进程和 15 秒超时。总共 96 个进程，其中 80 个用于统计。worker 不绑核。结果写入构建目录中的 `lock-results/`，包括环境、逐次结果和中位数汇总。

单独运行一个例子：

```bash
./build-bx-scheduler-analysis/bench_lock thread short shared 4 10000
./build-bx-scheduler-analysis/bench_lock fiber short shared 4 10000
./build-bx-scheduler-analysis/bench_lock thread held shared 4
./build-bx-scheduler-analysis/bench_lock fiber held shared 4
./build-bx-scheduler-analysis/bench_lock thread wait shared 2
./build-bx-scheduler-analysis/bench_lock fiber wait shared 2
```

## 场景

| 参数 | 工作负载 | 观察指标 |
|---|---|---|
| `short ... 1 200000` | 一个业务协程，20 万次加锁、自增、解锁 | 无竞争时的调用成本 |
| `short ... 4 10000` | 四个 worker 各启动一个协程，共享一把锁，每个自增 1 万次；同步起跑 | 短临界区竞争的吞吐、采样拿锁延迟 |
| `held ... 4` | 管理线程持锁，四个 worker 的协程分别等锁；再向其中一个 worker 提交一个无关业务任务，100ms 后管理线程解锁 | 等锁会不会耗尽 worker，无关任务能否在解锁前运行 |
| `wait ... 2` | 协程 A 持锁、注册 100ms 定时恢复并 yield；B 在另一个 worker 上等同一把锁；再向 B 所在线程提交一个无关任务 | 持锁协程暂停期间，等待者占据的 worker 能否处理其他任务 |

`wait` 明确把 A 的首次执行和恢复都指定到同一个 OS 线程，使 `std::mutex` 保持由同一线程加锁和解锁。A 所在 worker 不再执行争抢这把锁的其他任务，能够进入 idle 处理定时器；因此这里没有人为制造死锁，也没有跨线程解锁。

无关任务被指定到被观察的 worker，以测量该 worker 的可用性。`held` 中四个 worker 都有等待者；`wait` 中则只观察 B 所在 worker，不能据此说整个调度器停止工作。

## 指标含义

- `wall_ms`：整个 workload 完成的时间。短场景从起跑屏障放行前计时，包含完成通知；worker 创建和发现不计入。
- `ops_per_sec`：完成的临界区操作数除以耗时；held/wait 的操作数量很少且故意等待 100ms，不用于比较锁吞吐。
- `wait_p50_us`、`wait_p99_us`：从尝试加锁到成功拿锁的时间。短场景每 64 次采样一次；held/wait 样本很少，仅作观察值，不是统计意义上的业务 p99。
- `probe_us`：无关任务从提交到开始执行的时间，**不是争锁协程的等待时间**。
- `probe_before_unlock`：无关任务是否在持有者准备解锁前执行。脚本检查协程锁为 true、线程锁为 false。
- `cpu_ms`、`nvcsw`、`nivcsw`：workload 期间进程 CPU 时间及线程上下文切换。CPU 统计包含少量测试结构初始化和投递开销；停机不计入。

当前 FiberMutex 在竞争时使用等待节点、eventfd 和 epoll 完成挂起/恢复，并按队列交接所有权。std::mutex 在极短临界区中可以快速再次获得锁，没有同等的 FIFO 交接保证。因此，短场景比较的是当前两套实现的整体成本，不能用它推导其他协程运行时的锁性能。

长等待场景中，两种锁的争抢者都必须等持有者释放；协程锁的价值是等待时让出 worker。结果不代表它能缩短资源本身的等待时间，也不代表可以长期持锁而没有业务代价。


## 所有请求都长时间持锁的对比

```bash
cmake --build build-bx-scheduler-analysis --target bench_lock --parallel 2
node test/bronx/scheduler_perf/run_lock.mjs build-bx-scheduler-analysis 3 build-bx-scheduler-analysis/lock-long-results long
```

这一套只测所有任务完成的总耗时，不提交无关业务探针。shared、steal 都使用 4 个 worker，不绑核；每组 1 次热身、3 次正式测量，共 64 个独立进程，采用 15 秒进程超时。

| workload | 并发客户端协程 | 每客户端访问次数 | 总资源访问次数 | 每次持锁时间 | 串行持锁时间合计 |
|---|---:|---:|---:|---:|---:|
| `long_busy` | 64 | 1 | 64 | 忙算 10ms，不 yield | 640ms |
| `long_sleep` | 64 | 1 | 64 | 原生 nanosleep 10ms，阻塞持有者线程 | 640ms |
| `long_wait` | 4 | 16 | 64 | 定时器等待 10ms，yield 持有者协程 | 640ms |
| `long_wait` | 4 | 8 | 32 | 定时器等待 50ms，yield 持有者协程 | 1600ms |

所有请求争用同一个独占资源，每次都在锁内完成整段模拟业务。64 个客户端在计时前全部入队，最先运行的 4 个客户端在起跑门上就绪后统一放行；其余任务由 worker 继续调度。`long_busy` 按单调时钟保证至少持锁指定时长；`long_sleep` 显式调用 `nanosleep_f` 绕过 hook。`long_wait` 通过 timer + 指定线程 post 恢复，模拟异步等待，不能把它理解为已验证的真实网络请求性能。

定时器等待的版本每 worker 只投一个客户端协程，并让持有者回原 OS 线程，确保 std::mutex 同线程解锁，且不会在持有者暂停期间向同一线程再投一个争用该锁的业务协程。其他 worker 可等待 mutex，持有者所在 worker 仍能处理定时器。因此这个版本对两种锁都是可以完成的合法用法；不验证多个等待协程挤满 worker 时的死锁场景。持锁容量是串行的，两种锁都不能把 64 × 10ms 的独占使用变成并行。

每次运行检查：全部客户端完成、每个请求编号恰好执行一次、受保护计数与编号校验和正确、临界区同时进入人数始终为 1、最终资源释放。JSON 中 `verified` 等于总请求数、`max_inside` 等于 1。计时结束后才运行完整性扫描，worker 创建、发现与最终 stop 不计入 wall_ms；计时包含起跑通知和完成通知。配置参数顺序如下：

```text
bench_lock 锁类型 workload 调度模式 worker数 每客户端访问次数 每次持锁毫秒数 客户端数
```

例如：

```bash
./build-bx-scheduler-analysis/bench_lock thread long_sleep shared 4 1 10 64
./build-bx-scheduler-analysis/bench_lock fiber long_sleep shared 4 1 10 64
./build-bx-scheduler-analysis/bench_lock thread long_wait shared 4 16 10 4
./build-bx-scheduler-analysis/bench_lock fiber long_wait shared 4 16 10 4
```

实际耗时还包含计时精度、唤醒、上下文切换和锁交接。框架定时器精度为毫秒，不能把配置的等待时长当作精确的真实持锁时长，也不根据几毫秒的差额就认定某种锁稳定更快。


## 加长到 100ms 和 500ms

```bash
node test/bronx/scheduler_perf/run_lock.mjs build-bx-scheduler-analysis 3 build-bx-scheduler-analysis/lock-longer-results longer
```

这一套每组 1 次热身、3 次正式运行，shared、steal 均使用 4 个 worker，不绑核，共 64 个独立进程。包含两类独立对照：

| 场景 | 工作负载 | 指标 |
|---|---|---|
| `long_sleep` 100ms | 16 个客户端各访问资源一次，每次持锁阻塞等待 100ms | 全部请求完成时间，串行持锁时间合计约 1.6 秒 |
| `long_sleep` 500ms | 16 个客户端各访问资源一次，每次持锁阻塞等待 500ms | 全部请求完成时间，串行持锁时间合计约 8 秒 |
| `held` 100ms | 管理线程持锁 100ms，4 个 worker 上的协程等锁，再提交一个无关任务 | 整体完成时间和无关任务启动延迟 |
| `held` 500ms | 管理线程持锁 500ms，其余同上 | 整体完成时间和无关任务启动延迟 |

前两项仍然是全部业务竞争同一个独占资源，不提交无关任务；后两项复用原来的 worker 可用性探针，不能把无关任务的延迟当作等锁业务完成时间。这里使用 16 个客户端，与前一次的 64 个客户端不是同一请求总量，不直接比较两轮总耗时。

long_sleep 调用原生 nanosleep_f，持有者不 yield，两种锁均在同一线程完成加锁和解锁。held 的管理线程也始终自己加锁、自己解锁。计时前统一提交业务并放行；最终逐个验证请求恰好执行一次、计数和校验和正确、最大临界区进入人数为 1，资源最终释放。

长场景的完成等待和进程超时根据理论串行时长增加，避免把正常完成 8 秒任务误判成超时。basic/long 的默认行为不变；held 可通过 hold_ms 参数调整持锁时长：

```bash
./build-bx-scheduler-analysis/bench_lock thread long_sleep shared 4 1 500 16
./build-bx-scheduler-analysis/bench_lock fiber long_sleep shared 4 1 500 16
./build-bx-scheduler-analysis/bench_lock thread held shared 4 1 500 4
./build-bx-scheduler-analysis/bench_lock fiber held shared 4 1 500 4
```

## 两组业务并行处理独立资源

```bash
node test/bronx/scheduler_perf/run_lock.mjs build-bx-scheduler-analysis 3 build-bx-scheduler-analysis/lock-mixed-results mixed
```

`mixed` 用两组完整业务验证等锁让出的 worker 能否完成其他资源的请求。A、B 分别使用自己的互斥锁和受保护数据；每个请求在对应锁内占用资源指定时长，然后更新计数及编号校验和。两组操作相同，只更换锁类型，不添加锁外探针。

| worker 数 | A 组请求数 | B 组请求数 | 每次持锁 | 每组独占使用时长合计 |
|---:|---:|---:|---:|---:|
| 4 | 16 | 16 | 100ms | 1.6 秒 |
| 4 | 8 | 8 | 500ms | 4 秒 |

先提交全部 A 请求，等四个 worker 都进入 A 请求的起跑门，再提交全部 B 请求，最后统一开始计时并放行。两种锁使用相同到达顺序。这个顺序模拟某个资源的请求突发：线程锁等待者会占据 worker，使后面的 B 请求排队；协程锁等待者挂起后，worker 能继续执行 B 请求。A、B 使用不同资源，可以同时推进，但每组内部始终互斥。

这里沿用 `long_sleep` 的原生 `nanosleep_f` 模拟持锁耗时，绕过协程 hook；持有者占据一个 worker，等待者是否占据其他 worker 由锁类型决定。std::mutex 加锁和解锁均在同一 OS 线程完成。该场景验证锁竞争造成的 worker 占用与跨资源并发，没有验证真实 socket I/O，也不代表所有请求顺序下的性能差距。

输出中 `clients` 表示**每组**客户端数，`operations` 和 `verified` 为两组合计。`first_group_ms`、`second_group_ms` 分别是 A、B 全部完成相对于统一起点的耗时；`second_start_ms` 是 B 第一次成功拿锁、开始处理资源的时间，包含它在调度队列中的等待；`wall_ms` 是所有任务完成的总耗时。`parallel_resources` 记录同时处理的独立资源数量峰值，协程锁测试要求它等于 2；线程锁也可能在后期出现两组重叠，因此不能只比较峰值。

每次运行验证两组所有请求恰好完成一次、计数与校验和正确、任一资源同时最多由一个请求访问、最终两把锁保护的操作都已退出。脚本依次运行两种模式、两种锁和两种持锁时长，每组一次热身、三次正式运行，共 32 个独立进程，其中 24 个参与统计；worker 不绑核。超时根据两组合计的串行持锁时长调整。原始样本、环境和中位数表写到 `lock-mixed-results/`。

单独运行：

```bash
./build-bx-scheduler-analysis/bench_lock thread mixed shared 4 1 500 8
./build-bx-scheduler-analysis/bench_lock fiber mixed shared 4 1 500 8
```

### 本轮 mixed 实测

2026-11-28，Linux aarch64、4 CPU、GCC 13.3.0、RelWithDebInfo；每组 3 次正式运行的中位数：

| 模式 | 每组请求数 | 每次持锁 ms | 线程锁全部完成 ms | 协程锁全部完成 ms | 线程锁 B 开始 ms | 协程锁 B 开始 ms |
|---|---:|---:|---:|---:|---:|---:|
| shared | 16 | 100 | 2933.598 | 1619.743 | 1321.095 | 0.480 |
| shared | 8 | 500 | 6516.033 | 4008.058 | 2505.205 | 0.317 |
| steal | 16 | 100 | 2046.075 | 1611.641 | 411.845 | 0.119 |
| steal | 8 | 500 | 4510.768 | 4006.521 | 501.446 | 0.148 |

24 次正式运行共验证 576 次资源访问，含热身 32 次进程全部通过。steal、100ms 的线程锁总耗时范围为 1715.065–2940.419ms，存在明显波动，不能把本轮中位数当作固定收益。完整分组完成时间、范围、环境及原始记录保存在 build-bx-scheduler-analysis/lock-mixed-results/。
