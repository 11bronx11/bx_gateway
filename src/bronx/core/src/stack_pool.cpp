#include "stack_pool.h"
#include "fiber_sanitizer.h"
#include <sys/mman.h>
#include <unistd.h>
#include <limits>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace bronx {

// 全局统计(跨线程累计)
static std::atomic<uint64_t> g_mmaps{0};
static std::atomic<uint64_t> g_munmaps{0};
static std::atomic<uint64_t> g_reuses{0};
static std::atomic<uint64_t> g_pooled{0};

// 配置(首次 Alloc 前 Configure 定,之后只读)
static size_t g_poolCapPerSize = 8;      // 每线程每尺寸缓存上限
static bool   g_guardPage      = true;   // 是否加 PROT_NONE 保护页
static std::once_flag g_configured;

static size_t PageSize(){
    static const size_t ps = [] {
        const long value = ::sysconf(_SC_PAGESIZE);
        return value > 0 ? static_cast<size_t>(value) : size_t(0);
    }();
    return ps;
}

size_t BxStackAllocator::NormalizeSize(size_t size){
    const size_t page = PageSize();
    // Bound pointer differences and reserve room for a guard even if disabled.
    const size_t limit = static_cast<size_t>(std::numeric_limits<ptrdiff_t>::max());
    if(!page || size < MinStackSize || size > limit - page){
        return 0;
    }
    const size_t padding = (page - size % page) % page;
    if(padding > limit - page - size){
        return 0;
    }
    return size + padding;
}

// guard page 占的字节数(0 表示关)
static size_t GuardBytes(){
    return g_guardPage ? PageSize() : 0;
}

// size is already validated and page-rounded, including pool keys.
static size_t TotalLen(size_t usableSize){
    return usableSize + GuardBytes();
}

static void Unmap(void* base, size_t total){
    if(::munmap(base, total) == 0){
        g_munmaps.fetch_add(1, std::memory_order_relaxed);
    }
}

// 每线程栈池:key=可用大小,value=一组 mmap 基址
// 线程退出时析构里把残留栈全 munmap,防泄漏。
namespace {
struct ThreadStackPool {
    std::unordered_map<size_t, std::vector<void*>> freeBySize;

    ~ThreadStackPool(){
        for(auto& kv : freeBySize){
            size_t total = TotalLen(kv.first);
            for(void* base : kv.second){
                Unmap(base, total);
            }
        }
    }
};
} // namespace

static thread_local ThreadStackPool t_pool;

void BxStackAllocator::Configure(size_t poolCapPerSize, bool guardPage){
    // Publish both layout fields together before any allocation can use them.
    std::call_once(g_configured, [=] {
        g_poolCapPerSize = poolCapPerSize;
        g_guardPage      = guardPage;
    });
}

void* BxStackAllocator::Alloc(size_t size){
    Configure(8, true);  // Lock defaults if no explicit configuration won first.
    size = NormalizeSize(size);
    if(size == 0){
        return nullptr;
    }

    // 先查本线程池:命中直接复用,免 mmap
    auto it = t_pool.freeBySize.find(size);
    if(it != t_pool.freeBySize.end() && !it->second.empty()){
        void* base = it->second.back();
        it->second.pop_back();
        g_reuses.fetch_add(1, std::memory_order_relaxed);
        return (char*)base + GuardBytes();   // 可用区在 guard page 之上
    }

    // No MAP_POPULATE or pre-touch: Linux faults in anonymous pages on access.
    size_t total = TotalLen(size);
    void* base = ::mmap(nullptr, total, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if(base == MAP_FAILED){
        return nullptr;
    }
    g_mmaps.fetch_add(1, std::memory_order_relaxed);

    // Both x86-64 and AArch64 stacks grow toward this low-address guard.
    if(g_guardPage){
        if(::mprotect(base, PageSize(), PROT_NONE) != 0){
            Unmap(base, total);
            return nullptr;
        }
    }
    return (char*)base + GuardBytes();
}

void BxStackAllocator::Dealloc(void* usable, size_t size){
    size = NormalizeSize(size);
    if(!usable || size == 0){
        return;
    }
    detail::FiberSanitizer::unpoisonStack(usable, size);
    void* base = (char*)usable - GuardBytes();   // 回推 mmap 基址

    // 池未满就入池复用,否则真 munmap
    try {
        if(g_poolCapPerSize){
            auto& bases = t_pool.freeBySize[size];
            if(bases.size() < g_poolCapPerSize){
                bases.push_back(base);
                g_pooled.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    } catch(const std::bad_alloc&) {
        // Returning a stack must still release it when pool bookkeeping fails.
    }
    Unmap(base, TotalLen(size));
}

BxStackPoolStats BxStackAllocator::Stats(){
    BxStackPoolStats s;
    s.mmaps   = g_mmaps.load(std::memory_order_relaxed);
    s.munmaps = g_munmaps.load(std::memory_order_relaxed);
    s.reuses  = g_reuses.load(std::memory_order_relaxed);
    s.pooled  = g_pooled.load(std::memory_order_relaxed);
    return s;
}

} // namespace bronx
