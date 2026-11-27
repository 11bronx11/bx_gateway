# Fiber stack capacity validation

## Implementation

`fiber.stack_size` remains the public setting and now means the maximum usable
stack range. Its default is 1 MiB (the old default was 128 KiB). Explicit
constructor sizes keep the same API. `BxStackAllocator::NormalizeSize` rejects
zero, values below 64 KiB, and values that cannot be page rounded without
overflow; valid values are rounded up to the Linux page size. `BxFiber::stacksize_`
is now `size_t` and stores that rounded maximum.

Each allocation is one anonymous `mmap` of `[guard page | maximum usable range]`.
The guard is `PROT_NONE`; the usable range is `PROT_READ|PROT_WRITE`. There is
no `MAP_POPULATE`, pre-touch, runtime `mprotect`, SIGSEGV handler, or stack
copying. Linux therefore allocates anonymous physical pages on first access,
while the virtual address and all fcontext pointers remain fixed. Pool keys,
munmap lengths, reset, and destructor paths all use the same rounded size.
`Configure` uses `call_once`, so the pool capacity and guard setting are
published as one immutable layout choice. ACTIVE stacks cannot be reset or
released; invalid construction and allocation failures terminate before a
Fiber becomes visible as initialized.

No fcontext assembly, scheduler, hook, TLS, errno, gateway, ipban, api_gw, or
demo source was changed for this feature.

## Tests

All commands used direct binaries. Builds used an empty `BRONX_SANITIZE` value;
no ASan, UBSan, or TSan build was run.

Debug configuration and build:

```text
cmake -S . -B build-bx-stack-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=""
cmake --build build-bx-stack-tests --target test_stack_pool test_ctx test_fiber test_fiber_migration test_scheduler_basic test_timer test_iomanager_cancel test_socket_stream_semantics test_tcp_server_lifecycle --parallel 4
```

Debug direct results: `test_stack_pool` 132 checks, `test_ctx` 84,
`test_fiber` 383, `test_fiber_migration` 25, `test_scheduler_basic` 7,
`test_timer` 13, `test_iomanager_cancel` 17, `test_socket_stream_semantics` 9,
and `test_tcp_server_lifecycle` 85; all exited 0. The migration binary was
also run 10 consecutive times; all 10 exited 0.

RelWithDebInfo configuration and build:

```text
cmake -S . -B build-bx-stack-rel -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=""
cmake --build build-bx-stack-rel --target test_stack_pool test_ctx test_fiber test_fiber_migration test_scheduler_basic test_timer test_iomanager_cancel test_socket_stream_semantics test_tcp_server_lifecycle --parallel 4
```

RelWithDebInfo produced the same counts and exit-0 result for every listed
binary; migration was additionally repeated 10 times with all runs passing.
The stack tests touch every page and both usable endpoints, check fresh-page
residency with `mincore`, exercise non-page-aligned sizes and pool keys, and
verify that invalid sizes fail without mmap statistics changes. Guard-page and
natural maximum overflow tests run in child processes and observed SIGSEGV;
invalid configuration, mmap failure, ACTIVE reset, and ACTIVE destruction
observed SIGABRT. Deep Fiber execution touched 384 KiB, reset touched 448 KiB,
and the child overflow traversed a 1 MiB maximum.

## Boundaries

The scheme prevents crossing the mapped maximum and keeps a low-address guard;
it does not diagnose compiler stack-clash probing, an individual `alloca` that
exceeds the remaining range, or arbitrary application stack exhaustion beyond
the tested guard fault. Linux overcommit and page eviction are normal: “on
demand” describes first access, not a promise that touched pages remain
resident. `fiber.stack_size` is still registered as `uint32_t`, so configuration
values above 4 GiB are outside its configuration representation even though
the constructor and allocator use `size_t`.
