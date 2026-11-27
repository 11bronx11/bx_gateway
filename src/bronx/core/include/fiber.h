#pragma once

// 基于 fcontext 的栈式协程。每个协程有自己的栈和上下文,
// 可以在任意点让出(yield)、之后再切回来(resume)继续跑。

#include "ctx.h"
#include "fiber_sanitizer.h"
#include <atomic>
#include <memory>
#include <functional>


namespace bronx{

// Explicit Fiber error storage, including the main Fiber; no Fiber means libc errno.
// This does not preserve raw errno (or its address) across a yield.
int GetFiberErrno() noexcept;
void SetFiberErrno(int error) noexcept;

class BxFiber: public std::enable_shared_from_this<BxFiber>{
public:
    using ptr = std::shared_ptr<BxFiber>;

    enum State {
        ACTIVE,    // 正在跑
        FINISHED,       // 跑完了,栈可以回收或复用
        SUSPENDED,      // 新建或让出后,等着被 resume
    };


private:
    // 主协程:代表线程当前的执行流本身,没有独立栈,id 为 0。
    // 只在 Current() 里线程第一次取协程时构造。
    BxFiber();

public:
    // 最大可用栈向上页对齐;0 使用 fiber.stack_size(默认 1 MiB)。地址终生固定。
    BxFiber(std::function<void()> cb, size_t stacksize = 0);
    ~BxFiber();

    // 复用已结束(FINISHED)的协程对象跑新函数,省掉重新分配栈。
    // Also accepts a never-started Fiber. Suspended live frames cannot be reset.
    // 调用方须排除并发 resume/reset;运行态禁止重建或释放栈。
    void reset(std::function<void()> cb);

    // 切进来跑。从主协程切到本协程,SUSPENDED -> ACTIVE。
    void resume();
    // 让出 CPU 切回调用方,上下文保存完成后才发布 SUSPENDED/FINISHED。
    // Hook 里 IO 没就绪时就是调这个。
    void yield();

    uint64_t getId() const { return id_; }
    State getState() const { return state_.load(std::memory_order_acquire); }
    // Immutable usable range; the thread's main Fiber has no private stack.
    const void* getStackBase() const noexcept { return stack_; }
    size_t getStackSize() const noexcept { return stacksize_; }

    // 取当前线程正在跑的协程;线程还没有协程时,顺手建出主协程。
    static BxFiber::ptr Current();
    static void SetCurrent(BxFiber* f);
    static uint64_t CurrentId();
    static uint64_t AliveCount();

    // 所有子协程的入口蹦床:调 cb_,cb 返回后 yield 回调用方发布 FINISHED。
    static void entryTrampoline(transfer_t transfer);
    static void yieldToSched();

private:
    friend class BxScheduler;
    friend int GetFiberErrno() noexcept;
    friend void SetFiberErrno(int error) noexcept;
    bool tryActivate();
    void resumeActive();

    uint64_t id_ = 0;
    size_t stacksize_ = 0;
    std::atomic<State> state_{SUSPENDED};
    bool finished_ = false;
    int io_errno_ = 0;
    BxCtx ctx_;
    void* stack_ = nullptr;
    std::function<void()> cb_;
    fcontext_t caller_fctx_ = nullptr;
    BxFiber* caller_ = nullptr;
    [[no_unique_address]] detail::FiberSanitizer sanitizer_;
};

}
