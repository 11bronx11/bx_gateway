#pragma once

#include "ctx.h"

#if defined(__has_feature)
# if __has_feature(address_sanitizer)
#  define BRONX_ASAN 1
# endif
# if __has_feature(thread_sanitizer)
#  define BRONX_TSAN 1
# endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(BRONX_ASAN)
# define BRONX_ASAN 1
#endif
#if defined(__SANITIZE_THREAD__) && !defined(BRONX_TSAN)
# define BRONX_TSAN 1
#endif

namespace bronx::detail {

// Only stack switching knows about sanitizer runtimes. Ordinary builds are no-ops.
class FiberSanitizer {
public:
    FiberSanitizer() = default;
    FiberSanitizer(const FiberSanitizer&) = delete;
    FiberSanitizer& operator=(const FiberSanitizer&) = delete;
#if BRONX_ASAN || BRONX_TSAN
    ~FiberSanitizer();
    void init(void* bottom, size_t size);
    void reset(void* bottom, size_t size);
    void finish();
    static void unpoisonStack(void* bottom, size_t size);
    transfer_t jump(FiberSanitizer& to, fcontext_t target, bool final = false);
#else
    ~FiberSanitizer() = default;
    void init(void*, size_t) {}
    void reset(void*, size_t) {}
    void finish() {}
    static void unpoisonStack(void*, size_t) {}
    transfer_t jump(FiberSanitizer&, fcontext_t target, bool = false) {
        return BxCtx::jump(target, nullptr);
    }
#endif

private:
#if BRONX_ASAN
    void* fakeStack_ = nullptr;
    const void* bottom_ = nullptr;
    size_t size_ = 0;
    FiberSanitizer* from_ = nullptr;
#endif
#if BRONX_TSAN
    void* fiber_ = nullptr;
    bool owned_ = false;
#endif
};

} // namespace bronx::detail
