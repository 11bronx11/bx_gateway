# `test_scheduler_basic` RelWithDebInfo 崩溃诊断报告

> 2026-09-11 更新：本报告中的原始诊断与停止点保留为修复前记录。
> 跨 worker 崩溃已定位并修复，原双 worker 测试在最终优化版上连续 100 次通过。
> 根因、关联 Hook 修复和完整验证边界见文末“2026-09-11 修复与验证”。

日期：2026-09-10  
仓库：`/home/bronx/remote/bx_main`  
平台：AArch64 / Ubuntu / GCC 13.3 / CMake 3.28

## 结论

`test_scheduler_basic` 当前不能判通过，但现有测试代码没有发现足以解释真实 `SIGSEGV` 的生命周期或断言错误。测试中的 `2 worker + hook sleep` 是项目已经声明支持的 N:M 协程场景，间歇性崩溃发生在该场景的跨 worker Fiber 恢复路径。

因此，现阶段应把问题归类为协程/调度实现的真实稳定性问题，不能通过把测试改成单 worker、减少任务数或放宽断言来关闭失败。单 worker 稳定通过只能说明没有触发跨 worker 恢复路径。

本报告只记录测试审查和运行证据，不对生产代码作修复。写入本报告后停止后续测试和实现工作。

## 本次审查范围

用户请求是先确认 `test_scheduler_basic` 是否写错。附带的 `COROUTINE_FCONTEXT_TEST_PLAN.md` 作为测试计划背景使用；它不是当前源码的事实来源，源码、CMake 和实际运行结果优先。

本报告审查了：

- `test/bronx/test_scheduler_basic.cpp` 的四个子场景和所有捕获对象的生命周期；
- `BxScheduler::run()` 的任务取出、Fiber resume 和 stop/join 逻辑；
- `BxFiber::resume()`、`yield()`、`entryTrampoline()` 的上下文和状态处理；
- `sleep()` hook 如何创建 timer、挂起 Fiber、再把 Fiber 投回调度器；
- Debug、RelWithDebInfo 和最小化临时复现的结果；
- ASan/TSan 对当前手工 fcontext 换栈实现的工具边界。

## 测试代码审查

### 1. 任务计数场景

位置：`test/bronx/test_scheduler_basic.cpp:22-34`

```cpp
std::atomic<int> counter{0};
{
    bronx::BxIoManager iom(2);
    for (...) {
        iom.post([&counter](){ counter.fetch_add(1); });
    }
}
TEST_CHECK_EQ(counter.load(), N);
```

`counter` 是原子变量，并且在 `BxIoManager` 作用域结束、worker 已经由析构函数中的 `stop()` join 之后才读取。这个场景没有发现引用悬空或数据竞争导致测试误报的问题。

### 2. hook `sleep()` 场景

位置：`test/bronx/test_scheduler_basic.cpp:36-53`

测试创建两个 worker，投递四个 callback。每个 callback 调用 `sleep(1)`，然后把 `done` 加一。`done` 是原子变量，且在 `iom` 析构完成后才检查。

`BxIoManager::stopped()` 还会检查是否存在未完成的一次性 timer；因此 `sleep(1)` 对应的 timer 尚未完成时，`stop()` 不应提前 join 返回。`sleep` hook 本身在 `src/bronx/core/src/io_hook.cpp:209-220` 中把当前 Fiber 放进 timer 回调，timer 到期后执行 `iom->post(fiber, -1)`，Fiber 的 shared pointer 会覆盖等待期间的对象生命周期。

这个测试的时间断言是 `elapsed < 3000`，而不是精确的 1 秒，容差很大。它没有依赖某个固定 worker，也没有读取非原子共享状态。测试确实覆盖了“timer 唤醒后 Fiber 可能由另一个 worker 恢复”的行为，但这正是当前调度器的 N:M 语义，而不是测试越界。

### 3. timer 场景

位置：`test/bronx/test_scheduler_basic.cpp:55-69`

该场景使用一个 worker；tick 是原子变量，循环 timer 的 shared pointer 按值捕获，取消和兜底 timer 的生命周期也明确。它不涉及多 worker Fiber 迁移。

### 4. Fiber 往返场景

位置：`test/bronx/test_scheduler_basic.cpp:71-88`

该场景使用一个 worker。`seq` 是原子变量，`order_ok` 只由这个 worker 中的同一 Fiber 写入，主线程在 `iom` 析构后读取。因此 `order_ok` 不是这里的跨线程数据竞争。

## 实际运行证据

### Debug 专项

独立 Debug 构建目录为 `build-bx-fctx-tests`。迁移直接影响的八个目标均通过：

- `test_ctx`：84 checks
- `test_fiber`：335 checks
- `test_scheduler_basic`：7 checks
- `test_timer`：13 checks
- `test_stack_pool`：68 checks
- `test_iomanager_cancel`：17 checks
- `test_socket_stream_semantics`：9 checks
- `test_tcp_server_lifecycle`：85 checks

这说明基础上下文往返、单 worker Fiber、timer、栈池以及相关 socket 生命周期在 Debug 下没有立即失败。它不能证明 RelWithDebInfo 下的跨 worker 恢复是正确的。

### RelWithDebInfo

独立 RelWithDebInfo 构建目录为 `build-bx-fctx-rel`。用户报告的原始结果是：

- `test_ctx`：通过
- `test_fiber`：通过
- `test_scheduler_basic`：12 次中 7 次通过、5 次真实 `SIGSEGV`

后续把 `test_scheduler_basic` 拆成最小场景运行，结果保持了同一边界：

| 场景 | worker | 运行结果 |
|---|---:|---:|
| 大量普通 callback 计数 | 2 | 20/20 通过 |
| timer 混合场景 | 1 | 20/20 通过 |
| Fiber yield/resume 往返 | 1 | 20/20 通过 |
| 四个 hook `sleep(1)` | 2 | 9/20 通过，11 次 `SIGSEGV` |
| 四个 hook `sleep(1)` | 1 | 20/20 通过 |

这组结果把失败范围收窄到多 worker 的 hook sleep 唤醒和恢复路径。它排除了四个测试共用的 `done` 检查、普通任务计数、单 worker timer 以及普通单线程 Fiber 往返作为主要触发条件。

一个临时的两任务最小程序也复现了同一现象。代表性输出为：

```text
task0 before tid=... f=... id=3
task1 before tid=... f=... id=4
task1 after  tid=... f=... id=4
task0 after  tid=... f=... id=3
SIGSEGV ... pc=... BxFiber::Current ...
```

两个 callback 从不同 worker 开始，timer 唤醒后都可能在同一个 worker 上继续执行；完成 callback 后进程仍可能崩溃。这说明失败不是测试的最终断言触发，而是协程恢复或清理阶段的进程级崩溃。

### 崩溃位置

临时信号捕获器记录到的代表性崩溃位置是：

- PC 位于 `BxFiber::Current()`，对应 `src/bronx/core/src/fiber.cpp:122-130` 的 `t_fiber->shared_from_this()` 路径；
- 读取 `enable_shared_from_this` 内部控制块时，控制块指针已经是非堆的随机值，随后在递增 shared count 时发生 `SEGV_MAPERR`；
- 崩溃前 callback 已经打印出 wake 后的 `Current()`，所以不是测试进程启动阶段或断言宏本身失败。

这证明了一个 Fiber 对象、其上下文状态或对应的 shared ownership 在跨 worker 恢复/退出时出现了损坏或不一致。当前证据还不足以把根因精确定位到某一条写入。

## 为什么判定测试合法

项目源码和文档明确把 Fiber 跨 worker 调度作为当前模型的一部分：

- `src/bronx/core/include/exec.h:16` 声明调度器是 N:M 模型，多个 Fiber 由多个 worker 调度；
- `src/bronx/core/src/exec.cpp:134-167` 从共享任务队列取 Fiber，未按创建 worker 固定；
- `README.md:270` 描述“有栈协程 + N:M 调度 + libc hook”；
- `README.md:296-298` 明确写着多个 worker 调度 Fiber，hook 在 worker 上让出；
- `GW_LOGGING_GUIDE.md:50` 和 `:226` 明确说明同一条 trace 可能发生 fiber 换 worker。

因此，`test_fiber_sleep_resume()` 触发跨 worker 恢复并不违反测试前提。它也没有通过修改生产配置、使用固定外部端口、依赖不确定的线程顺序或读取析构后的数据来制造结果。

## 当前最可能的实现问题边界

下面是应继续定位的实现边界，不是已经证明的单一根因：

1. `BxFiber::resume()` 在 `src/bronx/core/src/fiber.cpp:93-102` 记录 caller 和 fcontext，Fiber 从 worker A 唤醒后在 worker B 恢复时，旧 caller context 和新 worker root context 的交接仍需验证。
2. `BxFiber::yield()` 在 `src/bronx/core/src/fiber.cpp:104-115` 先切换 `t_fiber`、再跳转 caller fcontext，跨线程恢复时 `caller_fctx_` 的更新时序需要检查。
3. `BxScheduler::run()` 在 `src/bronx/core/src/exec.cpp:145-151` 只通过 `getState() == ACTIVE` 跳过活动 Fiber；Fiber 状态、任务队列和 timer 投递之间是否有完整的并发交接，需要检查。
4. `sleep` timer 在 `src/bronx/core/src/io_hook.cpp:214-219` 把 Fiber 投回任意 worker。该路径正好是最小复现的触发路径。
5. 栈池是每线程缓存，Fiber 可能在与创建线程不同的 worker 上结束并执行析构；这需要审查其所有权约束，当前尚未证明它就是本次 `shared_from_this` 损坏的根因。

这些位置属于生产调度和协程运行时，不应通过改变测试线程数掩盖。

## ASan / TSan 边界

用户指出 ASan、TSan 与当前手工 fcontext 换栈体系不兼容，这个判断与本轮实际现象一致。

- ASan 构建可以完成，`test_ctx` 和 `test_fiber` 可以运行；
- scheduler 场景出现 `Failed to munmap` 等 sanitizer/runtime 对手工换栈的异常；
- 当前代码没有接入 sanitizer fiber switch 标记，因此这类结果不能当作协程正确性或产品 bug 的直接证据；
- TSan 没有继续执行，避免把不支持手工换栈的工具报告当成调度器结论。

本报告的 RelWithDebInfo `SIGSEGV` 来自未启用 sanitizer 的普通二进制，并且在最小化 hook sleep 程序中复现，所以不能用 sanitizer 不兼容来解释或关闭它。

## 最终判定

`test_scheduler_basic` 的测试写法目前没有发现误报来源。真实失败集中在项目公开的 N:M 跨 worker Fiber 恢复行为，属于实现稳定性问题。

本轮专项不能判通过，阶段 E 的真实进程测试也不应在这个底层失败尚未处理前继续执行。不能把 `2 worker` 改成 `1 worker` 作为修复；那只会绕过触发条件。下一轮应在保留该测试的前提下，捕获并修复跨 worker resume/yield、Fiber ownership 或调度状态交接中的具体错误。

## 本次停止点

本次只新增本报告文件，没有修改 `test_scheduler_basic` 来规避失败，也没有修改生产调度、hook、Fiber 或栈池代码。工作树中此前已有的迁移相关修改和文档保持原样；本报告不清理、不回滚任何用户文件。

## 2026-09-11 修复与验证

本次根据新的修复请求继续定位并修改实现。平台实测为 AArch64、Ubuntu GCC 13.3.0；测试使用普通 Debug / RelWithDebInfo 二进制。

### 已确认的根因

1. **迁移后的 `yield()` 写入旧 worker 的 TLS。** 修复前重新构建 `test_scheduler_basic` 后，12 次运行中 8 次通过、4 次 `SIGSEGV`。反汇编显示 `yield()` 在 `BxCtx::jump()` 前通过 `mrs x20, tpidr_el0` 获取 TLS 地址，换栈恢复后仍通过 `str x19, [x20]` 写 `t_fiber`。协程在 worker B 恢复时，`x20` 保存的仍是 worker A 的地址。因此 A 的 `Current()` 会取得错误协程，协程结束后还可能访问失效对象。新增的双线程定向交接测试在旧实现的第 2 次切换即检测到 A 的根协程身份错误。
2. **可恢复状态发布过早，且缺少原子占用。** 原来 `yield()` 在真正跳回调用方之前就写 `SUSPENDED`，而 `ctx_.set(transfer.fctx)` 要等调用方恢复后才执行。另一个 worker 可能在上下文尚未保存时进入同一个 Fiber；原来的普通枚举字段也不能承担跨线程同步。现在只在离开子协程栈、保存续点后 release 发布状态，并通过 CAS 占用执行权。
3. **Hook 的 `errno` 地址也会跨迁移被缓存。** 定向取消测试让 `recv` 在 A 挂起、在 B 收到取消；仅修复 Fiber 后，该测试实际读到 `EAGAIN(11)`，而不是 `ECANCELED(125)`。优化反汇编显示取消分支向挂起前保存的 errno 地址写入。现在用不内联的 `call_io` 在同一 worker 内完成原生调用与错误码采样，用 `set_io_error` 在当前 worker 写回错误码。
4. **优化构建中的 Fortify 入口绕过 Hook。** 扩展回归中，分段读取测试在补齐入口前连续 12 次失败。GDB 确认调用路径为 `bits/socket2.h` 的 `__recv_chk -> __libc_recv`，第一次读取就返回 `EAGAIN`，尚未进入协程等待。已补齐 glibc 的 `__read_chk`、`__recv_chk`、`__recvfrom_chk`，先保留长度检查，再进入现有 Hook；没有关闭 Fortify。

### 修改位置

- `src/bronx/core/src/fiber.cpp:93`：原子占用；TLS 切换由调用方的 `resumeActive()` 完成；`yield()` 只负责上下文交换；保存续点后再发布 `SUSPENDED/FINISHED`。
- `src/bronx/core/include/fiber.h`：原子状态与执行权交接的私有接口；结束标志由当前执行方维护。
- `src/bronx/core/src/exec.cpp:145`：取任务时就占用 Fiber，跳过尚未交接的活动协程，清除已结束协程的迟到投递。
- `src/bronx/core/src/io_hook.cpp:92`：隔离原生调用与 errno 访问；`:406` 补齐 glibc 检查入口。
- `test/bronx/test_fiber_migration.cpp`：强制 2,000 次交接、32 个任务各 1,000 轮提前投递与零延时 timer、重复投递、固定跨 worker 取消和存活数检查，共 17 checks。
- `test/bronx/test_hook_fortify.cpp`：三个检查入口的分段读取，以及三个子进程中的越界 `SIGABRT` 检查，共 21 checks。
- `test/bronx/CMakeLists.txt`：注册两个新目标。原 `test_scheduler_basic.cpp` 保持原样。

### 最终版本结果

| 目标 | Debug | RelWithDebInfo |
|---|---|---|
| `test_ctx` | 84 checks 通过 | 84 checks 通过 |
| `test_fiber` | 335 checks 通过 | 335 checks 通过 |
| `test_scheduler_basic` | 7 checks 通过 | 100/100 次通过，每次 7 checks |
| `test_fiber_migration` | 17 checks 通过 | 100/100 次通过，每次 17 checks |
| `test_hook_fortify` | 21 checks 通过 | 20/20 次通过，每次 21 checks |
| `test_timer` | 13 checks 通过 | 13 checks 通过 |
| `test_stack_pool` | 68 checks 通过 | 68 checks 通过 |
| `test_iomanager_cancel` | 17 checks 通过 | 17 checks 通过 |
| `test_socket_stream_semantics` | 9 checks 通过 | 20/20 次通过，每次 9 checks |
| `test_tcp_server_lifecycle` | 85 checks 通过 | 85 checks 通过 |

最终优化版还通过了 `test_gw_proxy`（218 checks）、`test_ipban_resync`（118 checks）、`test_api_gw_process`（退出码 0）、`test_api_gw_chain`（58 checks）和 `test_api_gw_stress`（27 checks）。真实进程使用隔离的临时目录、端口、配置和 SQLite 状态。

中间版本的扩展测试曾出现一次 WebSocket `writeFail` 计数不符合预期，以及一次 process 测试 TERM 退出检查失败；当时分别再跑 3 次均通过，GDB 跟踪到的 gw 子进程正常退出。最终版本两项也都通过。其测试与业务代码没有修改，这些偶发现象的根因未独立证实，不能把它们宣称为本次修复已消除的问题。

使用的构建目录分别为 `build-bx-fctx-tests` 和 `build-bx-fctx-rel`，均已核实 `CMAKE_HOME_DIRECTORY` 指向本仓库且 `BRONX_BUILD_TESTS=ON`。关键运行命令：

```bash
cmake --build build-bx-fctx-rel --target test_scheduler_basic test_fiber_migration test_hook_fortify --parallel 4
./build-bx-fctx-rel/test/bronx/test_scheduler_basic
./build-bx-fctx-rel/test/bronx/test_fiber_migration
./build-bx-fctx-rel/test/bronx/test_hook_fortify
```

普通 Debug / RelWithDebInfo 构建共享仓库根的 `lib/`，交替构建时须确保核心库重新按对应构建目录归档，再链接测试。本次构建按配置顺序执行，最终各测试二进制均静态链接了相应配置的核心对象。

最终重复运行日志保留在 `/tmp/bronx-scheduler-final-*.log`、`/tmp/bronx-migration-final-*.log`、`/tmp/bronx-final-test_hook_fortify-*.log`、`/tmp/bronx-final-test_socket_stream_semantics-*.log`；单次回归日志为 `/tmp/bronx-final-rel-*.log` 和 `/tmp/bronx-final-debug-*.log`。

### 验证边界

- 此次结论是上述目标在本机 AArch64 的实际结果，未验证 x86-64 或所有编译器/优化选项。
- 未新增 ASan/TSan 换栈适配，也未把未适配的 sanitizer 结果用于判定；没有据此宣称整个 fcontext 迁移或全仓测试已全面验收。
- API-gateway 四份运行时 YAML 与 `api_gw/bin/db/hub.db` 的前后 SHA-256 一致；测试临时进程与 `/tmp/bronx_api_gw_*` 目录已退出并清除。
- 原有迁移工作与其他文档保留；本次没有修改汇编、栈池、网关业务或 IP-ban 协议实现，也没有减少原调度测试的 worker 数或放宽断言。
