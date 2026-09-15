# fcontext 协程迁移专项测试计划

日期：2026-09-10

## 1. 目的与范围

本计划只验证 `ucontext` 替换为 Boost.Context 风格 `fcontext` 后的正确性和必要联动。
当前实现仍是“一协程一独立栈 + FIFO 调度”，没有共享栈、worker stealing 或新的队列路由，
因此本计划不提前验证尚未实现的功能。

测试结论必须绑定到实际的提交、编译器、构建目录和运行命令。测试通过表示对应场景在记录的
环境中通过，不表示所有架构、负载和时序都没有缺陷。

## 2. 已有证据，不重复执行

本轮已经完成以下检查，后续只在代码再次变化时重跑：

| 检查 | 结果 | 证明范围 |
|---|---:|---|
| AArch64 Debug 核心库和 `gw`/`hub`/`banctl` 构建 | 通过 | 汇编后端能编译、链接并进入产物 |
| `test_ctx` | 11/11 | 单个上下文连续 `make -> jump -> return`，`fctx` 回写 |
| `test_fiber` | 8/8 | 单 Fiber yield/resume、FINISHED、reset、AliveCount |
| `test_scheduler_basic` | 7/7 | FIFO 任务、hook sleep、timer、调度 stop 基线 |
| `test_stack_pool` | 54/54 | 栈池复用和独立 guard page |
| `test_iomanager_cancel` | 17/17 | IO cancel 唤醒和 hook 取消路径 |
| x86-64 汇编静态编译 | 通过 | 另一后端语法和 `.note.GNU-stack` 可汇编；不等于 x86 运行验证 |
| 源码旧 API 扫描 | 通过 | `src/` 和协程测试中无 `ucontext`、`swapcontext`、`getcontext`、`makecontext` |

## 3. 测试门槛与执行顺序

所有配置使用独立构建目录。当前工程把库和可执行文件输出到仓库根目录的 `lib/`、`bin/`，
不同配置不得并行构建；本专项构建统一使用 `--parallel 1`，避免产物互相覆盖。

### 阶段 A：普通 Debug 专项回归（必须）

先确认测试树可复现，再构建本次迁移直接影响的目标：

```bash
cmake -S . -B build-bx-fctx-tests \
  -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-fctx-tests --target \
  test_ctx test_fiber test_scheduler_basic test_timer \
  test_stack_pool test_iomanager_cancel \
  test_socket_stream_semantics test_tcp_server_lifecycle --parallel 1
```

运行顺序：

```bash
./build-bx-fctx-tests/test/bronx/test_ctx
./build-bx-fctx-tests/test/bronx/test_fiber
./build-bx-fctx-tests/test/bronx/test_scheduler_basic
./build-bx-fctx-tests/test/bronx/test_timer
./build-bx-fctx-tests/test/bronx/test_stack_pool
./build-bx-fctx-tests/test/bronx/test_iomanager_cancel
./build-bx-fctx-tests/test/bronx/test_socket_stream_semantics
./build-bx-fctx-tests/test/bronx/test_tcp_server_lifecycle
```

本阶段补齐本轮尚未运行的 timer、真实 socket hook、服务生命周期路径。任一目标失败，停止
后面的 sanitizer 和进程测试，不用更大测试量掩盖底层失败。

### 阶段 B：上下文和 Fiber 边界（必须先补测试）

把 `test_ctx`、`test_fiber` 扩展为窄测试，不新增通用压力测试：

1. **多上下文往返**：两个和四个上下文交替跳转，检查每次返回的 `transfer_t.fctx` 都被写回；
   用非空 `data` token 验证 ABI 参数没有丢失。
2. **嵌套上下文**：Fiber A 内创建并运行 Fiber B，B 多次 yield 后返回 A；检查两者局部变量、
   callback 顺序和 root Fiber 都正确。
3. **栈和 ABI 对齐**：入口、yield 后和恢复后检查 AArch64/x86-64 要求的 16 字节栈对齐；
   在栈上放置小型 RAII 对象和递归局部变量，验证恢复点没有跳偏。
4. **callee-saved 寄存器**：用目标架构专用的最小测试辅助汇编设置并检查 `x19-x28`、`x29`、
   `d8-d15`；x86-64 对应检查 `rbx/rbp/r12-r15` 及 ABI 约定的浮点状态。此项必须在
   AArch64 原机运行，在 x86-64 CI 原机运行，不能用交叉编译代替。
5. **深度但有限的栈**：在 64 KiB 和默认栈尺寸上执行固定递归深度，检查局部值和 RAII 清理；
   不用无限递归，也不把“能撞到 guard page”当成正常通过条件。
6. **生命周期和异常**：重复执行“构造 -> yield -> 完成 -> reset”至少 100 次，检查
   `AliveCount()` 回到 root 基线；callback 抛出 `std::exception` 和非 `std::exception` 时，
   检查错误被记录、栈能释放、对象不会被再次恢复到已失效入口。

异常测试的通过标准必须先固定为当前接口语义：异常由 `entryTrampoline` 捕获并记录，测试不
假设异常会向 scheduler 重新抛出。若要改变这个语义，应另开行为变更，而不是在测试中放宽断言。

### 阶段 C：栈池和 guard 边界（必须）

在现有 `test_stack_pool` 上补三个有因果关系的场景：

- 两种栈尺寸交替分配，确认不会按错误尺寸回收或复用；
- 超过每尺寸池容量，确认多余栈 `munmap`，统计量和实际分配数量一致；
- 两个线程各自分配和归还同尺寸栈，确认线程本地池不跨线程拿栈。

增加一个 Fiber 挂起保持测试：Fiber 在栈上保留标记对象并 yield，外部创建和销毁其他 Fiber，
再恢复原 Fiber；标记值、析构顺序和栈内容必须保持。它直接验证“挂起期间不能归还独立栈”。

guard page 的死亡测试继续在普通 Debug 构建运行；在 ASan 构建中只记录跳过，因为现有死亡
测试已经明确 ASan 会改变 SIGSEGV 的退出语义。

### 阶段 D：优化构建和 sanitizer（必须）

手工换栈是 sanitizer 的特殊边界。当前代码尚未接入
`__sanitizer_start_switch_fiber` / `__sanitizer_finish_switch_fiber`，因此在接入前，
ASan 结果只能作为探测，不能作为通过证据。先完成 sanitizer 栈切换标记，再建立以下构建：

```bash
cmake -S . -B build-bx-fctx-asan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DBRONX_SANITIZE=address,undefined
cmake --build build-bx-fctx-asan --target \
  test_ctx test_fiber test_scheduler_basic test_timer \
  test_iomanager_cancel --parallel 1
```

用 `ASAN_OPTIONS=abort_on_error=1:symbolize=1:detect_leaks=1` 和
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1` 运行同一组目标。通过标准是无 ASan、
UBSan、泄漏和运行时错误报告；出现第一条真实报告就停止，不用重复刷同一失败。

ThreadSanitizer 单独构建，不能与 ASan 混用：

```bash
cmake -S . -B build-bx-fctx-tsan \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DBRONX_SANITIZE=thread
cmake --build build-bx-fctx-tsan --target \
  test_scheduler_basic test_timer test_iomanager_cancel --parallel 1
```

TSan 只检查现有 FIFO 调度、timer 和 cancel 的跨线程访问。本轮没有 stealing，不能声称
“stealing 已通过 TSan”；stealing 的 TSan 门槛留到 runq 阶段。若工具对手工换栈报告无法
解析，保存完整报告并标记为工具兼容性问题，不能通过 suppressions 硬压过去。

### 阶段 E：最小真实进程联动（条件必须）

阶段 A-D 全部通过后，只运行一个能证明核心后端进入真实产品生命周期的进程测试：

```bash
cmake --build build-bx-fctx-tests --target test_api_gw_process gw hub banctl --parallel 1
./build-bx-fctx-tests/test/api_gw/test_api_gw_process
```

它的价值是覆盖真实 `gw`/`hub` 启停、线程创建、日志和 admin reload 的组合；它不是替代
底层 Fiber 测试。`test_api_gw_chain`、`test_api_gw_stress`、journey 和完整 k6 只有在
本轮修改扩展到 reactor、hook、gateway 或进程生命周期，或阶段 E 发现联动回归时才追加。

运行必须使用测试自身的 `/tmp/bronx_api_gw_*` 隔离目录，不改 `api_gw/bin/*.yml` 和
`api_gw/bin/db/hub.db`。

### 阶段 F：架构选择和发布构建检查（必须）

1. AArch64 原机完成 Debug 和 RelWithDebInfo 的 focused tests。
2. x86-64 原机运行同一组 `test_ctx`、`test_fiber`、`test_scheduler_basic`；当前 AArch64
   机器上的 x86 汇编编译只证明语法和目标文件生成。
3. 用临时 toolchain 将 `CMAKE_SYSTEM_PROCESSOR` 设为不支持的架构，确认 CMake 在配置阶段
   失败，并包含 `Bronx fcontext backend does not support`；不得偷偷回退 `ucontext`。
4. 检查所有后端目标包含 `.note.GNU-stack`，并用 `nm` 确认 `jump_fcontext`、`make_fcontext`
   只来自项目后端，不依赖完整 Boost.Context runtime。

## 4. 性能验证（有明确发布需求时才做）

上下文切换性能是迁移目标的一部分，但不以它替代正确性测试。需要性能结论时，新增一个
不接网络、不打日志的 ping-pong 微基准，固定 CPU 和编译器，至少记录：

- 1 个、4 个、16 个 Fiber 的每次 `resume/yield` 纳秒数；
- Debug 与 RelWithDebInfo 两组结果；
- AArch64 原机结果，以及 x86-64 原机结果（若有）；
- 相同机器上迁移前 `ucontext/FIFO` 的结果。

本轮没有 stealing 实现，因此不测、不填写 `fcontext/stealing` 数字。性能结果只用于判断
是否值得进入 runq 阶段，不作为生产吞吐或容量承诺。

## 5. 失败处理与证据留存

每次专项运行保存以下信息：提交 SHA、`uname -m`、编译器版本、CMake cache 摘要、完整命令、
stdout/stderr、sanitizer 环境变量和退出码。崩溃时额外保存 signal、日志、core（若生成）和
`gdb` 的 `bt full`、`thread apply all bt`。

以下任一情况直接判失败并停止后续阶段：

- `fctx` 不再更新、Fiber 从错误恢复点继续或出现重复执行；
- 栈对齐、callee-saved 寄存器、局部变量或 RAII 状态不一致；
- `AliveCount()`、栈池统计、FD 或临时资源无法回到基线；
- 任意 sanitizer 报告、未预期信号、死锁、超时或非零退出；
- 真实进程测试出现启动、reload、stop 或日志线程异常。

## 6. 明确不做

- 不为本轮新增共享栈、栈复制、`SHARED` owner 路由或 stealing 测试；这些属于后续实现阶段。
- 不运行全量网关 k6、长时间 soak、容量搜索、跨机网络和生产 SLA 测试；核心后端没有新增这些
  行为面，运行它们不能有效缩小本轮风险。
- 不把 x86-64 交叉汇编成功写成 x86-64 运行通过。
- 不把 sanitizer 工具无法理解手工换栈产生的报告隐藏掉；先解决标注或明确工具边界。

## 7. 完成标准

本轮专项测试完成的最低条件是：阶段 A-D 全部通过，阶段 E 的最小进程测试通过，阶段 F 的
AArch64 配置门通过；x86-64 原机验证在有对应 CI/机器时完成。所有未执行项必须在结果中写明
原因和风险边界，不能用“测试目标已编译”替代“测试已运行”。
