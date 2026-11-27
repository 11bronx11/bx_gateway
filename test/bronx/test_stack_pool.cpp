// test_stack_pool.cpp — C1 协程栈池 + guard page 验证
//  ① 池复用:同尺寸反复 Alloc/Dealloc,mmap 只发生一次,其余全走池复用
//  ② guard page:写保护页(可用区下方一页)立即 SIGSEGV —— fork 子进程验证
#include "stack_pool.h"
#include "test_util.h"
#include "stack_test_util.h"
#include <unistd.h>
#include <sys/wait.h>
#include <csignal>
#include <cstring>
#include <thread>
#include <limits>
#include <vector>
#include <sys/mman.h>

using namespace bronx;

// ① 池复用计数:cap 内反复 Alloc→Dealloc,应只 mmap 一次,复用 N-1 次
static void test_pool_reuse() {
    BxStackAllocator::Configure(2, true);  // 首次配置生效
    const size_t sz = 1024 * 1024;
    const int N = 50;

    // 预热一次:确保该尺寸首块已产生(避免把别处的 mmap 算进来)
    void* warm = BxStackAllocator::Alloc(sz);
    BxStackAllocator::Dealloc(warm, sz);

    auto before = BxStackAllocator::Stats();
    for (int i = 0; i < N; ++i) {
        void* p = BxStackAllocator::Alloc(sz);
        TEST_CHECK_MSG(p != nullptr, "alloc should succeed");
        BxStackAllocator::Dealloc(p, sz);
    }
    auto after = BxStackAllocator::Stats();

    uint64_t mmapDelta  = after.mmaps  - before.mmaps;
    uint64_t reuseDelta = after.reuses - before.reuses;
    // 预热后池里已有 1 块,N 次循环应全部命中池,零新 mmap
    TEST_CHECK_MSG(mmapDelta == 0, "pooled reuse must not mmap again");
    TEST_CHECK_EQ(reuseDelta, (uint64_t)N);
    TEST_CHECK_EQ(after.pooled - before.pooled, uint64_t(N));
    TEST_CHECK_EQ(after.munmaps - before.munmaps, uint64_t(0));
}

// Different sizes must have independent free lists; a full list must unmap extras.
static void test_size_and_capacity() {
    const size_t size_a = 2 * 1024 * 1024;
    const size_t size_b = 3 * 1024 * 1024;

    void* warm_a = BxStackAllocator::Alloc(size_a);
    void* warm_b = BxStackAllocator::Alloc(size_b);
    TEST_CHECK(warm_a != nullptr);
    TEST_CHECK(warm_b != nullptr);
    BxStackAllocator::Dealloc(warm_a, size_a);
    BxStackAllocator::Dealloc(warm_b, size_b);

    auto before = BxStackAllocator::Stats();
    void* reused_a = BxStackAllocator::Alloc(size_a);
    void* reused_b = BxStackAllocator::Alloc(size_b);
    auto after = BxStackAllocator::Stats();
    TEST_CHECK(reused_a != nullptr);
    TEST_CHECK(reused_b != nullptr);
    TEST_CHECK_EQ(after.reuses - before.reuses, uint64_t(2));
    BxStackAllocator::Dealloc(reused_a, size_a);
    BxStackAllocator::Dealloc(reused_b, size_b);

    const size_t over_capacity_size = 4 * 1024 * 1024;
    auto before_full = BxStackAllocator::Stats();
    void* p1 = BxStackAllocator::Alloc(over_capacity_size);
    void* p2 = BxStackAllocator::Alloc(over_capacity_size);
    void* p3 = BxStackAllocator::Alloc(over_capacity_size);
    TEST_CHECK(p1 != nullptr);
    TEST_CHECK(p2 != nullptr);
    TEST_CHECK(p3 != nullptr);
    BxStackAllocator::Dealloc(p1, over_capacity_size);
    BxStackAllocator::Dealloc(p2, over_capacity_size);
    BxStackAllocator::Dealloc(p3, over_capacity_size);
    auto after_full = BxStackAllocator::Stats();
    TEST_CHECK_EQ(after_full.pooled - before_full.pooled, uint64_t(2));
    TEST_CHECK_EQ(after_full.munmaps - before_full.munmaps, uint64_t(1));
    TEST_CHECK_EQ(after_full.mmaps - before_full.mmaps, uint64_t(3));
}

static void test_thread_local_pool() {
    const size_t size = 5 * 1024 * 1024;
    void* main_stack = BxStackAllocator::Alloc(size);
    TEST_CHECK(main_stack != nullptr);
    BxStackAllocator::Dealloc(main_stack, size);

    auto before = BxStackAllocator::Stats();
    std::thread worker([&]() {
        void* worker_stack = BxStackAllocator::Alloc(size);
        TEST_CHECK(worker_stack != nullptr);
        BxStackAllocator::Dealloc(worker_stack, size);
    });
    worker.join();
    auto after = BxStackAllocator::Stats();

    TEST_CHECK_EQ(after.reuses - before.reuses, uint64_t(0));
    TEST_CHECK_EQ(after.mmaps - before.mmaps, uint64_t(1));
    TEST_CHECK_EQ(after.pooled - before.pooled, uint64_t(1));
    TEST_CHECK_EQ(after.munmaps - before.munmaps, uint64_t(1));
}

// ② guard page death test:子进程写可用区下方的保护页,应被 SIGSEGV 杀
static void test_guard_page() {
#if defined(__SANITIZE_ADDRESS__)
    // ASan 会抢先拦截 SEGV(DEADLYSIGNAL→abort),子进程非纯 SIGSEGV 退出,
    // death test 语义在 ASan 下不成立;越界访问本身已由 ASan 覆盖,这里跳过。
    BRONX_LOG_INFO(bronx_test::logger()) << "guard page death test skipped under ASan";
    return;
#endif
    const size_t sz = 1024 * 1024;
    long ps = sysconf(_SC_PAGESIZE);
    for(size_t offset : {size_t(1), size_t(ps / 2), size_t(ps)}) {
        const int status = stack_test::runChild([=] {
            void* usable = BxStackAllocator::Alloc(sz);
            if(!usable) return 42;
            BxStackAllocator::Dealloc(usable, sz);
            stack_test::Stack reused(sz);
            if(reused.base != usable) return 43;
            auto* guard = static_cast<volatile char*>(reused.base) - offset;
            *guard = 'x';
            return 0;
        });
        TEST_CHECK_MSG(stack_test::signaled(status, SIGSEGV),
                       "reused maximum stack must retain its entire guard page");
    }
}

static void test_maximum_range() {
    const size_t page = size_t(::sysconf(_SC_PAGESIZE));
    const size_t sizes[] = {BxStackAllocator::MinStackSize, 128 * 1024,
                           512 * 1024 + 1, 1024 * 1024, 2 * 1024 * 1024 + 17};
    // A fresh thread has no pooled mappings: residency observes a new mmap.
    std::thread worker([&] {
        for(size_t requested : sizes) {
            stack_test::Stack stack(requested);
            TEST_CHECK(stack.base != nullptr);
            if(!stack.base) continue;
            const size_t size = BxStackAllocator::NormalizeSize(requested);
            TEST_CHECK(size >= requested && size - requested < page);
            TEST_CHECK_EQ(reinterpret_cast<uintptr_t>(stack.base) % page, size_t(0));
            std::vector<unsigned char> residency(size / page);
            const int rc = ::mincore(stack.base, size, residency.data());
            TEST_CHECK_EQ(rc, 0);
            if(rc == 0) {
                bool untouched = true;
                for(auto entry : residency) untouched &= !(entry & 1);
                TEST_CHECK_MSG(untouched, "fresh anonymous maximum range must not be precommitted");
            }
            auto* bytes = static_cast<volatile unsigned char*>(stack.base);
            for(size_t offset = 0; offset < size; offset += page) {
                bytes[offset] = static_cast<unsigned char>(offset / page);
                bytes[offset + page - 1] = 0x5a;
            }
            bool intact = true;
            for(size_t offset = 0; offset < size; offset += page) {
                intact &= bytes[offset] == static_cast<unsigned char>(offset / page);
                intact &= bytes[offset + page - 1] == 0x5a;
            }
            TEST_CHECK_MSG(intact, "every page, including both usable endpoints, is writable");
        }
    });
    worker.join();
}

static void test_normalized_pool_keys() {
    const size_t requested = 6 * 1024 * 1024 + 1;
    const size_t rounded = BxStackAllocator::NormalizeSize(requested);
    void* first = BxStackAllocator::Alloc(requested);
    TEST_CHECK(first != nullptr);
    if(!first) return;
    BxStackAllocator::Dealloc(first, requested);
    const auto before = BxStackAllocator::Stats();
    {
        stack_test::Stack second(rounded);
        TEST_CHECK(second.base == first);
    }
    const auto after = BxStackAllocator::Stats();
    TEST_CHECK_EQ(after.reuses - before.reuses, uint64_t(1));
    TEST_CHECK_EQ(after.mmaps - before.mmaps, uint64_t(0));
}

static void test_invalid_sizes() {
    const size_t page = size_t(::sysconf(_SC_PAGESIZE));
    const size_t limit = size_t(std::numeric_limits<ptrdiff_t>::max());
    const size_t invalid[] = {0, 1, BxStackAllocator::MinStackSize - 1,
        std::numeric_limits<size_t>::max(), std::numeric_limits<size_t>::max() - page,
        limit, limit - page + 1, limit - page};
    const auto before = BxStackAllocator::Stats();
    for(size_t size : invalid) {
        TEST_CHECK_EQ(BxStackAllocator::NormalizeSize(size), size_t(0));
        TEST_CHECK(BxStackAllocator::Alloc(size) == nullptr);
        BxStackAllocator::Dealloc(nullptr, size);
    }
    const auto after = BxStackAllocator::Stats();
    TEST_CHECK_EQ(after.mmaps, before.mmaps);
    TEST_CHECK_EQ(after.munmaps, before.munmaps);
    TEST_CHECK_EQ(after.reuses, before.reuses);
    TEST_CHECK_EQ(after.pooled, before.pooled);
}

// Must run before the parent calls Alloc/Configure, so each child gets fresh state.
static void test_isolated_configuration() {
    TEST_CHECK(stack_test::exited(stack_test::runChild([] {
        BxStackAllocator::Configure(0, true);
        BxStackAllocator::Configure(4, false);
        const auto before = BxStackAllocator::Stats();
        { stack_test::Stack stack(1024 * 1024 + 1); if(!stack.base) return 1; }
        const auto after = BxStackAllocator::Stats();
        return after.mmaps - before.mmaps == 1 && after.munmaps - before.munmaps == 1
            && after.pooled == before.pooled ? 0 : 2;
    })));
    TEST_CHECK(stack_test::signaled(stack_test::runChild([] {
        BxStackAllocator::Configure(0, true);
        BxStackAllocator::Configure(4, false);
        stack_test::Stack stack(1024 * 1024);
        if(!stack.base) return 1;
        *(static_cast<volatile char*>(stack.base) - 1) = 1;
        return 0;
    }), SIGSEGV));
    TEST_CHECK(stack_test::exited(stack_test::runChild([] {
        void* first = BxStackAllocator::Alloc(1024 * 1024);
        if(!first) return 1;
        BxStackAllocator::Configure(0, false);
        BxStackAllocator::Dealloc(first, 1024 * 1024);
        stack_test::Stack second(1024 * 1024);
        return second.base == first && BxStackAllocator::Stats().reuses == 1 ? 0 : 2;
    })));
    TEST_CHECK(stack_test::exited(stack_test::runChild([] {
        BxStackAllocator::Configure(0, true);
        const rlimit no_address_space{0, 0};
        if(::setrlimit(RLIMIT_AS, &no_address_space) != 0) return 1;
        return BxStackAllocator::Alloc(1024 * 1024) == nullptr
            && BxStackAllocator::Stats().mmaps == 0 ? 0 : 2;
    })));
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "safe") {
        test_pool_reuse();
        test_size_and_capacity();
        test_thread_local_pool();
        test_maximum_range();
        test_normalized_pool_keys();
        test_invalid_sizes();
        return TEST_SUMMARY();
    }
    const int status = stack_test::runChild([] {
        test_isolated_configuration();
        test_pool_reuse();
        test_size_and_capacity();
        test_thread_local_pool();
        test_guard_page();
        test_maximum_range();
        test_normalized_pool_keys();
        test_invalid_sizes();
        return TEST_SUMMARY();
    });
    return stack_test::exited(status) ? 0 : 1;
}
