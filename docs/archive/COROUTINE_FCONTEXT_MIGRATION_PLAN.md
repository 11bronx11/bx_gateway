# Bronx 协程底层施工计划

## 目标和边界

本轮做：

1. `ucontext` 换成 Boost.Context 风格的 `fcontext` 汇编。
2. 保持现有独立栈，先让 FIFO 调度稳定。
3. 独立栈稳定后，再加 worker stealing。

本轮不做共享栈。共享栈以后作为另一种栈/调度模式接入。

上层接口保持不变：

```cpp
fiber->resume();
fiber->yield();
fiber->reset(cb);
BxFiber::Current();
iom.post(fiber);
```

网关、ipban、socket、hook 的调用方式不改。

## 当前代码

```text
BxScheduler::run()
  -> BxFiber::resume()
  -> swapcontext(root, fiber.ctx_)
  -> callback / io_hook
  -> BxFiber::yield()
  -> swapcontext(fiber.ctx_, root)
```

主要文件：

```text
src/bronx/core/include/fiber.h
src/bronx/core/src/fiber.cpp       协程状态、ucontext、栈
src/bronx/core/include/stack_pool.h
src/bronx/core/src/stack_pool.cpp  独立栈和 guard page
src/bronx/core/include/exec.h
src/bronx/core/src/exec.cpp        worker 和任务队列
src/bronx/core/src/reactor.cpp     epoll 事件后 post(fiber)
src/bronx/core/src/io_hook.cpp     EAGAIN 后 yield
```

现有 `BxStackAllocator` 只是独立栈缓存：fiber 活着时仍独占一块栈，`stack_pool_size` 是空闲栈缓存数，不是共享栈数。

## 命名和代码风格

新增名字尽量短，沿用当前项目的 `Bx` 前缀、成员下划线和函数小驼峰：

```text
ctx.h / ctx.cpp       BxCtx
ctx_a64.S             AArch64 汇编
ctx_x64.S             x86-64 汇编
runq.h / runq.cpp     BxRunq（需要时再加）

ctx_   stk_   stk_sz_   cb_   sp_   owner_   wid_
make() jump() push() pop() steal()
```

不要使用 `CoroutineContextManager`、`SharedStackAllocationPolicy` 这类长名字，也不要把实现细节塞进公开头文件。

新增注释只写中文，只点本质：

```cpp
// jump 返回的新 fctx 要写回，否则第二次恢复会跳丢。
// 共享栈以后固定回 owner，不能被别的 worker 偷走。
```

只在 ABI/寄存器布局、上下文返回值、队列所有权和共享栈风险处写注释。普通赋值、加锁、清理不写解释性注释。

## 目标结构

```text
BxFiber
  -> BxCtx
      -> fcontext_t / transfer_t
          -> ctx_a64.S 或 ctx_x64.S
```

本轮 fiber 仍是一协程一独立栈：

```text
fiber A -> stk A + ctx A
fiber B -> stk B + ctx B
```

调度策略按栈模式绑定：

| 模式 | 本轮 | 共享栈阶段 |
|---|---|---|
| `PRIVATE` | 可迁移，可 steal | 保持可迁移 |
| `SHARED` | 不启用 | 固定 `owner_`，不可 steal |

本轮所有新 fiber 都是 `PRIVATE`。

## 文件改动

### 1. 上下文后端

新增：

```text
src/bronx/core/include/ctx.h
src/bronx/core/src/ctx.cpp
src/bronx/core/asm/ctx_a64.S
src/bronx/core/asm/ctx_x64.S
```

`BxCtx` 只包住 `make` 和 `jump`。使用 Boost.Context 官方 `fcontext` ABI：

```cpp
using fcontext_t = void*;

struct transfer_t {
    fcontext_t fctx;
    void* data;
};

transfer_t jump_fcontext(fcontext_t to, void* data);
fcontext_t make_fcontext(void* sp, size_t sz,
                         void (*fn)(transfer_t));
```

要求：

- 以官方 Boost.Context 汇编为准，不照搬 Claude 文档里的 `data[21]` 假结构。
- `jump_fcontext()` 返回的 `fctx` 必须保存回当前 fiber/root。
- AArch64 和 x86-64 提供同一个 C++ 接口。
- 当前架构是 AArch64；libco 的 `coctx_swap` 不作为本项目后端。
- 未支持的架构在 CMake 配置时失败，不偷偷回退到 `ucontext`。
- 保留 Boost license，避免引入完整 Boost runtime 依赖。

### 2. `BxFiber`

修改：

```text
src/bronx/core/include/fiber.h
src/bronx/core/src/fiber.cpp
```

必须做：

- 去掉 `<ucontext.h>` 和 `ucontext_t`。
- 保留构造函数、`resume/yield/reset/Current` 等公开签名。
- `ctx_` 换成 `BxCtx` 或其内部句柄。
- 构造函数用 `make_fcontext()` 建入口。
- `resume()`、`yield()` 用 `jump_fcontext()`。
- 每次 jump 返回都更新对应的 `fctx`。
- root fiber 仍代表当前 pthread 栈，不分配独立栈。
- 保留 `ACTIVE`、`SUSPENDED`、`FINISHED`、异常捕获、`AliveCount()` 和 reset 复用语义。

保留当前 TLS 角色：

```text
t_fiber          当前 fiber
t_thread_fiber   当前 worker 的 root
t_scheduler      当前 scheduler
t_scheduler_fiber 当前 worker 的 root 指针
```

`entryTrampoline` 可以改成 fcontext 所需签名，但不要改变外部使用方式。

### 3. 独立栈

修改范围只做校验：

```text
src/bronx/core/include/stack_pool.h
src/bronx/core/src/stack_pool.cpp
```

保留 mmap、guard page、线程本地缓存和统计。确认独立栈顶满足 ABI 对齐；fiber 结束或挂起后才允许归还栈。

本轮不加入 save buffer、共享运行栈或栈拷贝。

### 4. 调度器

先改：

```text
src/bronx/core/include/exec.h
src/bronx/core/src/exec.cpp
```

任务内部元数据需要有：

```text
fiber/callback 类型
目标 worker
迁移模式（PRIVATE/SHARED）
queued/running 状态
```

`BxFiber::State` 继续表示生命周期；不能拿普通非原子 `ACTIVE` 代替跨队列抢占保护。

#### 4.1 先保持 FIFO

`fcontext + 独立栈` 先沿用当前全局 FIFO。先证明上下文替换没有改变调度、timer、IO hook 和 stop 行为。

#### 4.2 再加 stealing

需要时新增：

```text
src/bronx/core/include/runq.h
src/bronx/core/src/runq.cpp
```

第一版使用每 worker 一个带 mutex 的 deque：

- worker 优先取自己的队列。
- 外部线程和其他 worker 进入 injection queue。
- 本地队列为空时轮询或伪随机 steal。
- 显式 `thread` 任务不能被偷。
- `PRIVATE` fiber 可迁移。
- `SHARED` fiber 以后只能回 `owner_`。
- `post(fiber)` 统一由 scheduler 选目标，不让 hook 处理模式。

先做正确性版本。只有基准证明队列锁是瓶颈，才换 Chase-Lev；不要在同一提交里同时手写无锁队列和 fcontext 汇编。

worker 增加内部 `wid_` TLS，`RootFiber()` 继续返回当前 worker 的 root。

### 5. Reactor 和 hook

首选不改调用语义：

- `reactor.cpp` 仍然 `scheduler->post(fiber)`。
- `io_hook.cpp` 仍然 EAGAIN、挂事件、yield、唤醒后重试。
- `timer.cpp` 不改。
- `fd_context.*` 的 IO manager owner 不改。

如果队列路由确实需要，再给事件槽加内部 `wid_`；不要让 hook 直接判断 fiber 模式。

### 6. CMake

修改：

```text
CMakeLists.txt
src/bronx/CMakeLists.txt
```

要求：

- 按 `CMAKE_SYSTEM_PROCESSOR` 选择 `ctx_a64.S` 或 `ctx_x64.S`。
- 汇编加入 `bronx_core`，普通、测试、ASan/UBSan/TSan 构建都走同一后端。
- 架构不匹配时配置失败。
- 不修改 `api_gw/bin/*.yml` 和 `api_gw/bin/db/hub.db`。

## 施工顺序

### Commit 1：`ctx`

新增 `BxCtx`、AArch64 汇编和最小往返测试。只验证 `make -> jump -> return`，不碰 scheduler。

验收：ARM64 编译通过；连续切换后 `fctx` 正确；源码不再依赖 `ucontext`。

### Commit 2：`fiber`

把 `BxFiber` 改成 fcontext，独立栈、状态机和异常处理保持原样。

验收：

- yield/resume 顺序正确。
- 局部变量和 RAII 状态正确。
- callback fiber 可 reset 复用。
- `AliveCount()` 无泄漏。

### Commit 3：上下文回归

新增短测试：

```text
test_ctx
test_fiber_life
test_fiber_yield
```

覆盖多 fiber 往返、嵌套调用、较深栈、浮点 callee-saved 寄存器、异常、guard page 和 reset。

ASan 接入 `__sanitizer_start_switch_fiber` / `__sanitizer_finish_switch_fiber`；UBSan/TSan 使用独立 build 目录。

### Commit 4：调度亲和性

加入内部模式、worker token 和 queued/running 保护。实际队列仍保持 FIFO。

验收：跨线程 `post(fiber)` 不会并发 resume；timer、cancel、close、stop 无悬挂任务。

### Commit 5：`runq`

加入带锁 per-worker queue、injection queue 和 stealing。增加最少的 steal 统计。

验收：任务恰好执行一次；worker 空闲时能偷到 PRIVATE 任务；定向任务不被偷；stop 能排空所有队列。

### Commit 6：网关回归

```bash
cmake --build build-bx-tests --target \
  test_scheduler_basic test_stack_pool test_timer test_iomanager_cancel \
  test_api_gw_process test_api_gw_chain test_api_gw_stress \
  test_api_gw_lifecycle test_api_gw_journey --parallel 4
```

继续使用现有 `/tmp` 隔离黑盒测试，不改 checked-in 配置和数据库。

## 共享栈预留

未来增加 `SHARED` 时，需要：

- 每 worker 固定地址的运行栈。
- fiber 私有 `save_` 和 `save_sz_`。
- yield 保存、resume 恢复。
- `owner_` 路由，禁止 stealing。
- 明确 Boost `fcontext_t` 栈帧如何随保存区保存。

不能简单把局部变量区域 memcpy；`fcontext_t` 可能指向栈上的上下文帧，这需要单独 PoC。

本轮不要把 fiber 可迁移逻辑写死在 `BxFiber::resume()`，也不要让 scheduler 假设所有 fiber 都能 steal。

## 验收门槛

1. 有效源码中不再出现 `ucontext.h`、`getcontext`、`makecontext`、`swapcontext`。
2. ARM64 Debug、测试、ASan/UBSan 构建通过；TSan 至少覆盖跨线程 post 和 stealing。
3. scheduler、stack pool、timer、IO cancel 和 API gateway 回归通过。
4. 崩溃日志仍能看到 fiber id、thread id 和 scheduler 状态。
5. 实测并记录三组结果：`ucontext/FIFO`、`fcontext/FIFO`、`fcontext/stealing`。不把文档数字当成结论。

不做共享栈、io_uring、Timer Wheel、用户态 futex 和业务接口迁移。
