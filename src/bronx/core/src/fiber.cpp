#include "fiber.h"
#include "log.h"
#include "macro.h"
#include "config.h"
#include "exec.h"
#include "stack_pool.h"
#include <atomic>
#include <cerrno>
#include <cstdlib>

namespace bronx{

static BxLogger::ptr g_logger = BRONX_LOG_NAME("system");

static std::atomic<uint64_t> s_fiber_id {0};      // 全局协程 id 分配
static std::atomic<uint64_t> s_fiber_count {0};   // 存活协程数

static thread_local BxFiber* t_fiber = nullptr;         // 本线程当前协程
static thread_local BxFiber::ptr t_thread_fiber = nullptr;  // 本线程主协程

// Keep TLS access out of stack frames that can migrate between workers.
[[gnu::noinline]] int GetFiberErrno() noexcept{
    return t_fiber ? t_fiber->io_errno_ : errno;
}

[[gnu::noinline]] void SetFiberErrno(int error) noexcept{
    if(t_fiber){
        t_fiber->io_errno_ = error;
    }
    errno = error;
}

static BxConfigVar<uint32_t>::ptr g_fiber_stack_size =
    BxConfig::Lookup<uint32_t>("fiber.stack_size", 1024 * 1024,
        "maximum usable fiber stack bytes, rounded up to pages (minimum 64 KiB)");

// 每线程每尺寸缓存的空闲栈数上限(池化复用,免反复 mmap)
static BxConfigVar<uint32_t>::ptr g_fiber_stack_pool =
    BxConfig::Lookup<uint32_t>("fiber.stack_pool_size", 8, "per-thread cached free stacks per size");

// 是否给每块栈加 guard page(栈溢出即 SIGSEGV,而非静默踩内存)
static BxConfigVar<bool>::ptr g_fiber_guard_page =
    BxConfig::Lookup<bool>("fiber.guard_page", true, "protect each fiber stack with a guard page");


// 栈分配器:mmap 栈池 + guard page(见 stack_pool.h)。Alloc/Dealloc 接口同旧 Malloc 版,
// BxFiber 无感切换。首次分配前用配置项定池容量/保护页开关。
using StackAllocator = BxStackAllocator;

static bool initStackPool(){
    BxStackAllocator::Configure(g_fiber_stack_pool->getValue(),
                                g_fiber_guard_page->getValue());
    return true;
}


// 主协程:不分配栈,直接接管当前执行流,id=0。
BxFiber::BxFiber(){
    sanitizer_.init(nullptr, 0);
    state_ = ACTIVE;
    SetCurrent(this);
    id_ = 0;
    ++s_fiber_count;
}

BxFiber::BxFiber(std::function<void()> cb, size_t stacksize)
    : id_(++s_fiber_id)
    , cb_(cb){
    // 首次建子协程时按配置锁定栈池(池容量/保护页),只跑一次
    static bool once = initStackPool();
    (void)once;
    stacksize_ = StackAllocator::NormalizeSize(
        stacksize ? stacksize : g_fiber_stack_size->getValue());
    if(!stacksize_){
        BRONX_ASSERT2(false, "invalid maximum fiber stack size");
        std::abort();  // BRONX_ASSERT uses assert(), which is disabled by NDEBUG.
    }
    stack_ = StackAllocator::Alloc(stacksize_);
    if(!stack_){
        BRONX_ASSERT2(false, "fiber stack alloc failed");
        std::abort();
    }
    ctx_.make(stack_, stacksize_, &entryTrampoline);
    sanitizer_.init(stack_, stacksize_);
    ++s_fiber_count;
}

BxFiber::~BxFiber(){
    --s_fiber_count;
    if(stack_){
        // 子协程:只有结束或就绪态才允许析构
        if(state_ != FINISHED && state_ != SUSPENDED){
            BRONX_ASSERT2(false, "cannot release an active fiber stack");
            std::abort();
        }
        StackAllocator::Dealloc(stack_, stacksize_);
    } else {
        // 主协程:没有 cb,应处于运行态
        BRONX_ASSERT(!cb_);
        BRONX_ASSERT(state_ == ACTIVE);
        if(this == t_fiber){
            SetCurrent(nullptr);
        }
    }
}

// 复用协程栈:只有非运行态才能重置
void BxFiber::reset(std::function<void()> cb){
    if(!stack_ || state_ == ACTIVE){
        BRONX_ASSERT2(false, "cannot reset a main or active fiber stack");
        std::abort();
    }
    if (state_ != FINISHED && caller_fctx_) {
        throw std::logic_error("cannot reset a suspended fiber with live stack frames");
    }

    cb_ = cb;
    sanitizer_.reset(stack_, stacksize_);
    ctx_.make(stack_, stacksize_, &entryTrampoline);
    caller_fctx_ = nullptr;
    finished_ = false;
    io_errno_ = 0;
    state_.store(SUSPENDED, std::memory_order_release);
}

bool BxFiber::tryActivate(){
    State expected = SUSPENDED;
    return state_.compare_exchange_strong(expected, ACTIVE,
                                         std::memory_order_acq_rel);
}

void BxFiber::resume(){
    const bool activated = tryActivate();
    BRONX_ASSERT(activated);
    if(activated){
        resumeActive();
    }
}

void BxFiber::resumeActive(){
    BxFiber* caller = Current().get();
    // 调用方这次往返始终在同一 worker;迁移的 yield 栈帧不得缓存 TLS 地址。
    SetCurrent(this);
    caller_ = caller;
    transfer_t transfer = caller->sanitizer_.jump(sanitizer_, ctx_.get());
    ctx_.set(transfer.fctx);
    SetCurrent(caller);
    // 必须先离开子协程栈并保存续点,其他 worker 才能获得执行权。
    state_.store(finished_ ? FINISHED : SUSPENDED, std::memory_order_release);
}

void BxFiber::yield(){
    BRONX_ASSERT(state_ == ACTIVE);
    BRONX_ASSERT(caller_fctx_);
    transfer_t transfer = sanitizer_.jump(
        caller_->sanitizer_, caller_fctx_, finished_);
    caller_fctx_ = transfer.fctx;
}

void BxFiber::yieldToSched(){
    Current()->yield();
}


BxFiber::ptr BxFiber::Current(){
    if(t_fiber){
        return t_fiber->shared_from_this();
    }
    // 线程还没进过协程世界,先建主协程
    BxFiber::ptr main_fiber(new BxFiber);
    BRONX_ASSERT(t_fiber == main_fiber.get());
    t_thread_fiber = main_fiber;
    return t_fiber->shared_from_this();
}

void BxFiber::SetCurrent(BxFiber* f){
    t_fiber = f;
}

uint64_t BxFiber::CurrentId(){
    if(t_fiber){
        return t_fiber->getId();
    }
    return 0;
}

uint64_t BxFiber::AliveCount(){
    return s_fiber_count;
}

void BxFiber::entryTrampoline(transfer_t transfer){
    BxFiber::ptr cur = Current();
    cur->sanitizer_.finish();
    BRONX_ASSERT(cur);
    cur->caller_fctx_ = transfer.fctx;
    try{
        cur->cb_();
        cur->cb_ = nullptr;
        cur->finished_ = true;
    } catch(std::exception& e) {
        BRONX_LOG_ERROR(g_logger) << "BxFiber Except: " << e.what()
            << " fiber_id=" << cur->getId() << std::endl
            << BacktraceToString();
        cur->cb_ = nullptr;
        cur->finished_ = true;
    } catch(...){
        BRONX_LOG_ERROR(g_logger) << "BxFiber Except"
            << " fiber_id=" << cur->getId() << std::endl
            << BacktraceToString();
        cur->cb_ = nullptr;
        cur->finished_ = true;
    }

    // 结束后让出。先取裸指针再 reset,否则智能指针在 yield 后无法析构。
    auto raw_ptr = cur.get();
    cur.reset();
    raw_ptr->yield();

    BRONX_ASSERT2(false, "Never reach fiber_id=" + std::to_string(raw_ptr->getId()));
}


}
