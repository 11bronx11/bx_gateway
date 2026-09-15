#pragma once

#include <cstddef>

namespace bronx {

using fcontext_t = void*;

struct transfer_t {
    fcontext_t fctx;
    void* data;
};

extern "C" transfer_t jump_fcontext(fcontext_t to, void* data);
extern "C" fcontext_t make_fcontext(void* sp, std::size_t size,
                                     void (*fn)(transfer_t));

class BxCtx {
public:
    using Entry = void (*)(transfer_t);

    void make(void* stack, std::size_t stack_size, Entry entry);
    static transfer_t jump(fcontext_t to, void* data);

    fcontext_t get() const noexcept { return fctx_; }
    void set(fcontext_t fctx) noexcept { fctx_ = fctx; }

private:
    fcontext_t fctx_ = nullptr;
};

} // namespace bronx
