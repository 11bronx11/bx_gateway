#include "fiber_sanitizer.h"

#if BRONX_ASAN
#include <sanitizer/common_interface_defs.h>
#include <sanitizer/asan_interface.h>
#endif
#if BRONX_TSAN
#include <sanitizer/tsan_interface.h>
#endif

namespace bronx::detail {

#if BRONX_ASAN || BRONX_TSAN

FiberSanitizer::~FiberSanitizer() {
#if BRONX_TSAN
    if (owned_) __tsan_destroy_fiber(fiber_);
#endif
}

void FiberSanitizer::init(void* bottom, size_t size) {
#if BRONX_ASAN
    bottom_ = bottom;
    size_ = size;
#endif
#if BRONX_TSAN
    owned_ = bottom != nullptr;
    fiber_ = owned_ ? __tsan_create_fiber(0) : __tsan_get_current_fiber();
#endif
}

void FiberSanitizer::reset(void* bottom, size_t size) {
    unpoisonStack(bottom, size);
#if BRONX_TSAN
    if (owned_) __tsan_destroy_fiber(fiber_);
#endif
#if BRONX_ASAN
    fakeStack_ = nullptr;
    from_ = nullptr;
#endif
    init(bottom, size);
}

void FiberSanitizer::unpoisonStack(void* bottom, size_t size) {
#if BRONX_ASAN
    // Terminal yield never returns through its stack frames to clear redzones.
    __asan_unpoison_memory_region(bottom, size);
#endif
}

void FiberSanitizer::finish() {
#if BRONX_ASAN
    __sanitizer_finish_switch_fiber(fakeStack_, &from_->bottom_, &from_->size_);
#endif
}

// No instrumented function entry/exit may straddle the TSan context change.
#if defined(__clang__) && BRONX_TSAN
__attribute__((disable_sanitizer_instrumentation))
#else
__attribute__((no_sanitize("thread")))
#endif
transfer_t FiberSanitizer::jump(FiberSanitizer& to, fcontext_t target, bool final) {
#if BRONX_ASAN
    to.from_ = this;
    __sanitizer_start_switch_fiber(final ? nullptr : &fakeStack_, to.bottom_, to.size_);
#endif
#if BRONX_TSAN
    // resume/yield transfer execution and runtime bookkeeping to the target.
    // Only this handoff synchronizes; Fibers on other workers remain concurrent.
    __tsan_switch_to_fiber(to.fiber_, 0);
#endif
    auto transfer = jump_fcontext(target, nullptr);
    finish();
    return transfer;
}

#endif

} // namespace bronx::detail
