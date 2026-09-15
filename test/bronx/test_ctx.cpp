#include "ctx.h"
#include "stack_pool.h"
#include "test_util.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace {

struct ContextState {
    bronx::fcontext_t caller = nullptr;
    void* token = nullptr;
    std::array<int, 3> steps{};
    std::array<void*, 3> returned_tokens{};
};

void context_entry(bronx::transfer_t transfer) {
    auto* state = static_cast<ContextState*>(transfer.data);
    state->caller = transfer.fctx;
    for (size_t i = 0; i < state->steps.size(); ++i) {
        state->steps[i] = static_cast<int>(i + 1);
        transfer = bronx::BxCtx::jump(state->caller, state->token);
        state->caller = transfer.fctx;
        state->returned_tokens[i] = transfer.data;
    }
}

void test_context_roundtrip() {
    bronx::BxStackAllocator::Configure(2, true);
    constexpr size_t stack_size = 64 * 1024;
    constexpr size_t context_count = 4;
    std::array<ContextState, context_count> states{};
    std::array<bronx::BxCtx, context_count> contexts{};
    std::array<void*, context_count> stacks{};

    for (size_t i = 0; i < context_count; ++i) {
        states[i].token = &states[i];
        stacks[i] = bronx::BxStackAllocator::Alloc(stack_size);
        TEST_CHECK(stacks[i] != nullptr);
        if (!stacks[i]) {
            continue;
        }
        contexts[i].make(stacks[i], stack_size, &context_entry);
        TEST_CHECK(contexts[i].get() != nullptr);
    }

    for (size_t round = 0; round < 3; ++round) {
        for (size_t i = 0; i < context_count; ++i) {
            if (!stacks[i]) {
                continue;
            }
            bronx::transfer_t transfer =
                bronx::BxCtx::jump(contexts[i].get(), states[i].token);
            contexts[i].set(transfer.fctx);
            TEST_CHECK(transfer.fctx != nullptr);
            TEST_CHECK(transfer.data == states[i].token);
            TEST_CHECK_EQ(states[i].steps[round], static_cast<int>(round + 1));
            TEST_CHECK(states[i].caller != nullptr);
        }
    }

    for (size_t i = 0; i < context_count; ++i) {
        if (stacks[i]) {
            for (size_t round = 0; round + 1 < states[i].returned_tokens.size(); ++round) {
                TEST_CHECK(states[i].returned_tokens[round] == states[i].token);
            }
            bronx::BxStackAllocator::Dealloc(stacks[i], stack_size);
        }
    }
}

struct RegSnapshot {
    uint64_t x19 = 0;
    uint64_t x20 = 0;
    uint64_t x21 = 0;
    uint64_t x22 = 0;
    uint64_t x23 = 0;
    uint64_t x24 = 0;
    uint64_t x25 = 0;
    uint64_t x26 = 0;
    uint64_t x27 = 0;
    uint64_t x28 = 0;
    uint64_t x29 = 0;
    uint64_t d8 = 0;
    uint64_t d9 = 0;
    uint64_t d10 = 0;
    uint64_t d11 = 0;
    uint64_t d12 = 0;
    uint64_t d13 = 0;
    uint64_t d14 = 0;
    uint64_t d15 = 0;
};

static_assert(offsetof(RegSnapshot, x19) == 0);
static_assert(offsetof(RegSnapshot, x29) == 80);
static_assert(offsetof(RegSnapshot, d8) == 88);
static_assert(sizeof(RegSnapshot) == 152);

extern "C" void test_fcontext_callee_saved(void* target, RegSnapshot* out);

void return_to_caller(bronx::transfer_t transfer) {
    bronx::BxCtx::jump(transfer.fctx, nullptr);
}

void test_callee_saved_registers() {
    constexpr size_t stack_size = 64 * 1024;
    void* stack = bronx::BxStackAllocator::Alloc(stack_size);
    TEST_CHECK(stack != nullptr);
    if (!stack) {
        return;
    }

    bronx::BxCtx ctx;
    ctx.make(stack, stack_size, &return_to_caller);
    RegSnapshot snapshot;
    test_fcontext_callee_saved(ctx.get(), &snapshot);

#if defined(__aarch64__)
    const uint64_t x[] = {
        0x1919, 0x2020, 0x2121, 0x2222, 0x2323, 0x2424,
        0x2525, 0x2626, 0x2727, 0x2828, 0x2929,
    };
    const uint64_t d[] = {
        0xd808, 0xd909, 0xda0a, 0xdb0b,
        0xdc0c, 0xdd0d, 0xde0e, 0xdf0f,
    };
#else
    const uint64_t x[] = {
        0x1919, 0x2020, 0x2121, 0x2222, 0x2323, 0x2424,
        0, 0, 0, 0, 0,
    };
    const uint64_t d[] = {
        0x5f80, 0x0f7f, 0, 0, 0, 0, 0, 0,
    };
#endif
    const uint64_t got_x[] = {
        snapshot.x19, snapshot.x20, snapshot.x21, snapshot.x22,
        snapshot.x23, snapshot.x24, snapshot.x25, snapshot.x26,
        snapshot.x27, snapshot.x28, snapshot.x29,
    };
    const uint64_t got_d[] = {
        snapshot.d8, snapshot.d9, snapshot.d10, snapshot.d11,
        snapshot.d12, snapshot.d13, snapshot.d14, snapshot.d15,
    };
    for (size_t i = 0; i < std::size(x); ++i) {
        TEST_CHECK_EQ(got_x[i], x[i]);
    }
    for (size_t i = 0; i < std::size(d); ++i) {
        TEST_CHECK_EQ(got_d[i], d[i]);
    }

    bronx::BxStackAllocator::Dealloc(stack, stack_size);
}

} // namespace

int main() {
    test_context_roundtrip();
    test_callee_saved_registers();
    return TEST_SUMMARY();
}
