#include "ctx.h"

#include <cstdint>

namespace bronx {

void BxCtx::make(void* stack, std::size_t stack_size, Entry entry) {
    const auto base = reinterpret_cast<std::uintptr_t>(stack);
    const auto top = base + stack_size;
    fctx_ = make_fcontext(reinterpret_cast<void*>(top), stack_size, entry);
}

transfer_t BxCtx::jump(fcontext_t to, void* data) {
    return jump_fcontext(to, data);
}

} // namespace bronx
