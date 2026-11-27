# Core framework hardening

Scope: `src/bronx`, focused framework tests, and sanitizer build configuration.
Gateway/IP-ban business code, runtime YAML, databases and Demo state were not changed.
This work builds on the existing uncommitted work-stealing and synchronization implementation.

## Lifecycle contracts

### TCP connections

- Admission, connection registration and active-count changes use one lock.
  Multiple listeners cannot independently pass the same connection limit.
  `stop()`/`drain()` close the admission gate under that lock before collecting sockets.
- `getConnections()` returns `{id, weak socket}` snapshots. Querying does not keep
  connections alive. These IDs belong to one server instance and are not fd numbers.
- `onConnectionOpen(id, socket)` runs before the handler, and
  `onConnectionClose(id, socket, exception_ptr)` after socket close, before removal.
  Both run on the serving Fiber, outside the connection-table lock, in that order
  for each dispatched connection. Different connections can invoke hooks concurrently.
- Hooks can inspect the table or yield. Open/handler exceptions reach the close hook.
  A hook exception cannot bypass connection removal. The original exception is
  rethrown after cleanup for the Fiber's existing exception logger.
- `waitDrain()` includes accept-loop exit, handlers and close hooks. Calling it
  from either server scheduler throws `logic_error` to prevent a worker self-wait.
  Failed scheduler submissions retire their connection/accept-loop accounting.
- `start()` requires bound listeners and valid managers. Bind/name/receive-timeout
  configuration belongs before start; live options use value snapshots.

`drain()` retains the previous **immediate socket cancellation** behavior.
It is not an HTTP request-completion guarantee. Its timeout can close sockets
again but cannot interrupt arbitrary CPU work. `waitDrain()` retains its existing
additional 500 ms cancellation grace after the requested wait expires.

### Application and task scopes

`BxApplication::stop()` now only requests stop and wakes the management thread.
`run()` owns this sequence, including a stop requested during startup:

```
onStart returns -> stop requested -> signal thread joined
  -> onStopBegin -> CPU pool drain -> onStopEnd -> async logger shutdown
```

This intentionally changes the thread and timing of `onStopBegin()`/legacy `onStop()`:
they no longer execute inline on a caller or signal thread. Startup and shutdown
hooks cannot concurrently tear down the same resources. Hook failures produce exit
status 1 while allowing subsequent cleanup phases to run.

`BxIoManager::beforeStop()` closes scope creation before taking its scope snapshot,
then closes all scopes and joins their consumers. `MakeTaskScope(iom)` now uses that
registered factory. Creating queues cannot race their startup past scope closure;
rejected consumer submissions no longer leave `join()` waiting for nonexistent consumers.

Applications should close/join producers and scopes in `onStopBegin()` while both
CPU and I/O facilities remain available. Stop the I/O managers only after work
depending on them has drained. Managers must outlive their servers and operations.
This is cooperative shutdown, without a process-wide hard deadline.

These public header changes require rebuilding downstream code. Besides the stop
hook timing change, `getOptions()` now returns a value, empty/unconfigured server
startup is rejected, and resetting a suspended live Fiber is rejected. Existing
handlers can keep overriding `onConnection()`; the new connection hooks default
to no-ops.

### Reactor and descriptors

- Callback registrations are scheduled on the target manager, including registrations
  from a management thread. A callback-free wait requires an active Fiber of that manager.
- Invalid event masks, duplicate directions, foreign fd ownership, and registrations
  after scheduler quiescence return errors (`EINVAL`, `EEXIST`, `EBUSY`, `ECANCELED`).
- Registration participates in scheduler pending-work accounting, and is serialized
  with tracked descriptor close. Close marks the fd context closed before cancelling waits.
- epoll delivery is intersected with the registered mask before dispatching slots.
- `BxSocket::close()` serializes concurrent closers and retires the descriptor once.
  Mutable fd flags/timeouts are atomics. Closing leaves cached addresses intact;
  creating a replacement socket invalidates the local-address cache.

The raw POSIX fd contract still applies: callers must not independently close/reuse
an fd while starting an unrelated operation using the old integer. A connection-table
snapshot does not make concurrent `connect/reconnect/bind` on one socket supported.

## Sanitizer adapter

`fiber_sanitizer.h/.cpp` contains the runtime-specific state and calls. Ordinary
builds compile its hooks to no-ops. The fcontext assembly is unchanged.

- ASan: announce destination stack bounds; finish on first entry and every resume;
  preserve fake stacks across yields/migration; discard the terminal fake stack;
  clear old physical-stack redzones only when retiring/rebuilding the stack.
- TSan: create one logical Fiber context per invocation, switch it at resume/yield,
  and destroy it on reset/destruction. The switch describes the source-to-target
  execution handoff. It does not globally synchronize independently running workers.
  Only the immediate switch helper omits TSan compiler instrumentation.
- Live suspended frames cannot be discarded with `reset()`; it throws `logic_error`.
  Finished or never-started Fibers remain reusable.
- Existing sanitizer alternate signal stacks are preserved. Sanitizer builds decline
  `installCrashHandler()` so runtime fault reports remain authoritative.
- Hook initialization chains through available sanitizer libc interceptors before
  libc. This matters for Clang's static runtime, which `RTLD_NEXT` otherwise bypasses.
  Functions without runtime interceptors keep their normal libc fallback.
- ASan/TSan incompatible combinations are rejected at CMake configuration time.
  ASan/UBSan and TSan retain separate library/binary output directories.

The adapter covers `BxFiber`. Raw `BxCtx::jump`/assembly callers do not automatically
gain a managed Fiber lifetime or sanitizer annotations. Their ABI/register tests
remain part of the ordinary build.

## Stream boundary

Address types and ByteArray storage were retained. Exact stream operations reject
lengths exceeding their `int` return range before I/O. Null ByteArray arguments
return `EINVAL`; an empty readable ByteArray returns zero. SocketStream limits a
single scatter/gather call to `IOV_MAX`, allowing `readExact/writeExact` to continue
across more fragments without changing the abstraction.

## Verification

The host is Linux AArch64. Ordinary validation uses GCC 13; sanitizer validation
uses Clang 18 with `-O1 -g1 -DNDEBUG`. Both shared FIFO and work-stealing modes run.

Build configurations used (each configuration was built serially):

```bash
cmake -S . -B build-bx-hardening -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DBRONX_SANITIZE= -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O2 -g1 -DNDEBUG'
cmake -S . -B build-bx-hardening-asan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=address,undefined
cmake -S . -B build-bx-hardening-tsan -G Ninja \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DCMAKE_CXX_FLAGS_RELWITHDEBINFO='-O1 -g1 -DNDEBUG' \
  -DBRONX_SANITIZE=thread
```

`test/bronx/check_core.mjs` serially builds its selected direct test targets, runs
them with deadlines, saves per-test logs and JSON under `<build>/core-validation/`,
and fails on unexpected exit status or sanitizer diagnostics. It checks expected
failure probes by diagnostic type and source location, not merely a nonzero exit.

```bash
node test/bronx/check_core.mjs build-bx-hardening
node test/bronx/check_core.mjs build-bx-hardening-asan
node test/bronx/check_core.mjs build-bx-hardening-tsan

# Repeated migration, scope shutdown, connection hooks and stack reuse:
node test/bronx/check_core.mjs build-bx-hardening-asan 10 \
  test_fiber_sanitizer,test_core_lifecycle,test_fiber_migration,test_iomanager_drain
```

The two physical-stack-layout tests (`test_fiber`, `test_fiber_migration`) run ASan
with fake-stack use-after-return detection disabled because they assert actual
addresses within the mmap stack. The separate adapter test enables it, including
a positive UAR error probe across yield/resume. Only the two `RLIMIT_AS` allocation
failure cases are omitted under sanitizers because their address caps prevent the
runtime's own shadow/fake-stack allocations. Normal builds retain them.

Isolated legacy tests use `_exit()` in their child harness, so they are not full
process-exit leak checks. `test_fiber_sanitizer` exits normally with LSan enabled.
No gateway process, production load, x86-64 native run, or GCC sanitizer runtime
certification is claimed by these framework results.

Real sanitizer runs exposed three integration defects that were fixed: the
framework replaced ASan's owned alternate signal stack (`Failed to munmap` at
thread destruction, traced in GDB); direct `RTLD_NEXT` skipped Clang's static
read/write/close interceptors; and pooled terminal stacks retained ASan redzones.
No race suppression file or blanket disabled instrumentation was added. The
initial constant-index overflow probe was optimized away; its index now comes
from a volatile runtime read, and the runner requires an actual ASan diagnosis.

The existing crash-handler regression also checks that sanitizer mode leaves the
runtime's signal handler and alternate-stack configuration untouched. Fortified
Hook reads and fd-registry retirement run under all three build profiles.

### Final results: 2026-09-15

All rows below passed. Counts are direct executable invocations across both modes,
not the number of assertions. A detected probe is an intentional failure with the
required sanitizer diagnosis: ASan exit 1, TSan exit 66.

| Run | Clean executions | Detected probes | Results |
| --- | ---: | ---: | --- |
| Ordinary selected suite | 56 | 0 | [JSON](build-bx-hardening/core-validation/2026-09-15T11-12-55.587Z/results.json) |
| ASan/UBSan selected suite | 46 | 3 | [JSON](build-bx-hardening-asan/core-validation/2026-09-15T11-06-55.015Z/results.json) |
| ASan/UBSan Hook, fd retirement, crash handler supplement | 6 | 0 | [JSON](build-bx-hardening-asan/core-validation/2026-09-15T11-09-05.018Z/results.json) |
| TSan selected suite | 52 | 1 | [JSON](build-bx-hardening-tsan/core-validation/2026-09-15T11-15-43.979Z/results.json) |
| Ordinary: four focused targets, 10 repeats | 80 | 0 | [JSON](build-bx-hardening/core-validation/2026-09-15T11-16-27.396Z/results.json) |
| ASan/UBSan: four focused targets, 10 repeats | 80 | 3 | [JSON](build-bx-hardening-asan/core-validation/2026-09-15T11-09-45.112Z/results.json) |
| TSan: four focused targets, 10 repeats | 80 | 1 | [JSON](build-bx-hardening-tsan/core-validation/2026-09-15T11-17-12.941Z/results.json) |
| ASan/UBSan final probe rebuild | 2 | 3 | [JSON](build-bx-hardening-asan/core-validation/2026-09-15T11-17-32.111Z/results.json) |

The final probe rebuild routes the intentional I/O overflow through a volatile
pointer to the public `read` symbol, avoiding compile-time fortified dispatch.
The expanded default runner now includes the three supplemental targets, giving
56 ordinary, 52 ASan/UBSan and 52 TSan clean executions per full run. Sanitizer
probes run additionally. Every focused repetition used the four-target selection
shown above, with the respective build directory.

The ASan probes report stack-buffer-overflow, stack-use-after-return across
yield/resume, and stack-buffer-overflow through the Hook/interceptor read path.
The TSan probe reports a source-located race between two simultaneously running
Fibers on independent native threads. Positive adapter tests include real
cross-worker migration while holding a FiberMutex, nested Fibers, exceptions,
reset rejection, completed-Fiber reset and repeated stack-pool reuse.

Additional checks passed:

- `node --check test/bronx/check_core.mjs`.
- `git -c core.whitespace=cr-at-eol diff --check`; `thread.cpp` retains its existing CRLF format.
- `nm`/`readelf` on the ordinary Fiber test show no sanitizer runtime symbols or dependencies.
- `cmake -S . -B build-bx-hardening-invalid -G Ninja -DBRONX_SANITIZE=address,thread`
  rejected the incompatible combination with the intended diagnostic.

Earlier failing-run logs are retained alongside the successful runs. Tests build
the shared `bronx_core` archive, which still includes gateway/IP-ban translation
units by the current CMake layout; no business source was edited for this work.
Product binaries were not deployed or restarted, and runtime inputs were preserved.
