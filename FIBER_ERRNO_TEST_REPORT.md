# Minimal Fiber errno adaptation

Verified on 2026-09-11 in `/home/bronx/remote/bx_main` using the current source,
Linux AArch64, GCC 13.3.0, CMake 3.28, and RelWithDebInfo (`-O2 -g -DNDEBUG`).
All results below refer to the final implementation, including the TCP accept loop.

## Files changed by this task

| File | Change |
| --- | --- |
| `src/bronx/core/include/fiber.h` | Declare the two adapters; add private, non-atomic `io_errno_ = 0`. |
| `src/bronx/core/src/fiber.cpp` | Implement non-inlined adapters without creating a Fiber; clear the slot in `reset()`. |
| `src/bronx/core/src/io_hook.cpp` | Publish sampled terminal errors and framework errors; synchronize timeout result publication. |
| `src/bronx/core/src/reactor.cpp` | Preserve `armEvent()` failures across logging and publish them through the adapter. |
| `src/bronx/net/src/net_socket.cpp` | Read adapted accept/connect errors; retain connect failures through logging/close; handle the non-hooked poll fallback. |
| `src/bronx/net/src/sock_stream.cpp` | Publish existing disconnected-stream `ENOTCONN` errors to both stores. |
| `src/bronx/net/src/tcp_listener.cpp` | Snapshot the accept-loop error using the adapter before decisions, logging, and backoff. |
| `test/bronx/CMakeLists.txt` | Register `test_fiber_errno`. |
| `test/bronx/test_fiber_errno.cpp` | Add focused lifecycle, compatibility, migration, socket, connect, and timeout-publication tests. |
| `FIBER_ERRNO_TEST_REPORT.md` | This report. |

`endpoint.cpp` was reviewed and left unchanged. Existing fcontext, scheduler,
stack-pool, CMake, test, and documentation changes already present in the worktree
were preserved. The complete git diff therefore contains work predating this task.
Runtime YAML, databases, and third-party source were not changed.

## Contract and ownership

- Each new Fiber has error slot 0. `reset()` clears it before publishing the reused
  Fiber as SUSPENDED. The main Fiber also starts at 0 and has its own slot.
- `GetFiberErrno()` reads the current Fiber's slot, including a main Fiber. With
  no current Fiber it reads libc `errno`. It does not call `Current()` or allocate.
- `SetFiberErrno(error)` updates the current Fiber, if any, and always updates
  the current worker's libc `errno`.
- The existing exclusive Fiber execution and release/acquire state publication
  govern ownership across migration; the slot itself needs no atomic.
- Successful I/O does not clear the last recorded error. Plain libc calls outside
  the adapted paths do not automatically update a Fiber slot.
- Neither resume nor yield copies/restores libc errno. The errno macro and libc,
  OpenSSL, SQLite, and other third-party errno behavior remain unchanged.

The adapters and `call_io()` are out-of-line, non-inlined functions. TLS access
therefore occurs inside a call that does not migrate, rather than being inlined
into a suspended stack frame that could retain a TLS address from another worker.

## Actual error propagation

```text
BxSocketStream::read/write -> BxSocket::recv/send -> hooked recv/send/...
  -> do_io -> call_io(original libc function)
  -> IoResult { return value, immediately sampled errno }
  -> EAGAIN: armEvent -> yield on A -> resume on B
  -> timeout/cancel: SetFiberErrno(ETIMEDOUT/ECANCELED)
  -> readiness: call_io again on B -> return_io -> SetFiberErrno(sampled error)
  -> return -1, with both the Fiber slot and worker B's errno set

BxSocket::connect -> connect_with_timeout
  -> call_io(connect_f): immediate failure is published directly
  -> EINPROGRESS: arm WRITE -> yield/resume -> timeout/cancel check
  -> call_io(getsockopt, SO_ERROR)
  -> publish syscall failure or SO_ERROR's value
  -> BxSocket retains the error through logging and close, then republishes it

BxTcpServer::acceptLoop -> BxSocket::accept -> hooked accept -> do_io
  -> BxSocket snapshots the adapted error
  -> acceptLoop snapshots GetFiberErrno() before exit/backoff decisions
```

`armEvent()` samples its local `epoll_ctl()` failure before logging and publishes
it. Hook code retains that value through its own error log. Unmanaged and user
nonblocking read/write-family calls in a hook-enabled worker also publish their
immediate failures, keeping upper wrappers consistent. Hook-disabled calls retain
their original libc path.

The timeout callback previously called `abortEvent()` before writing ETIMEDOUT.
Another worker could resume and inspect the plain `cancelled` field during that
window, potentially returning ECANCELED instead. A per-wait existing `BxMutex`
(a `std::mutex`) now serializes timeout cancellation and result consumption.
No lock spans a Fiber yield. Consuming a result also retires timer callbacks that
were already extracted from the timer queue. Timers are installed after the event
is armed, so even a zero-duration timeout has an event to cancel. This is a local
I/O wait fix, not a Fiber Mutex, Channel, or new runtime.

## Retained raw errno reads

| Location | Why retained for this scope |
| --- | --- |
| `io_hook.cpp`, `call_io()` | The original syscall and errno sampling run together without a yield. The sampled integer crosses the wait boundary. |
| `fiber.cpp`, the two adapters | The explicit boundary to the current thread's libc errno, accessed without yielding. |
| `net_socket.cpp`, `GetSocketError()` and `WaitConnectReady()` | The hook-disabled branch and synchronous poll/getsockopt fallback cannot migrate inside these non-inlined helpers. |
| `net_socket.cpp`, option/bind/listen/address/socket-creation diagnostics and `getError()` | These use non-yielding operations; no previously sampled errno is carried across a Fiber yield. They were not converted into a general libc-error registry. |
| `endpoint.cpp`, getifaddrs/inet_pton diagnostics | No explicit Bronx coroutine wait separates these calls from their error handling. Third-party internals remain outside this adaptation. |
| `reactor.cpp`, epoll_ctl/epoll_wait and wakeup-pipe handling | These syscall results are consumed in the same worker activation. The wakeup pipe is nonblocking and is not a hook-managed socket. Idle Fibers are resumed by their owning worker loop. |
| `tcp_listener.cpp`, bind/listen diagnostics | These calls do not suspend; only the coroutine accept loop needed conversion. |

These are migration-safety observations, not a claim that arbitrary logging or
library calls universally preserve errno.

## Real test coverage

`test_fiber_errno` performs 1317 checks:

- Two distinct workers run two Fibers carrying EACCES and ENOSPC. Each Fiber is
  explicitly posted to the other worker for 256 yields: 512 forced migrations.
- Real socketpair recv and read timeouts return -1/ETIMEDOUT after migration.
- An external, non-I/O-manager thread calls abortEvent or close after read is
  suspended. Both return -1/ECANCELED without registering another wait.
- A real recv first waits for data and, after readiness on another worker, fails
  copying to a null buffer with EFAULT. This exercises syscall-error sampling
  after resumption, not only framework-generated errors.
- Invalid/unmanaged fd, user nonblocking EAGAIN, and real epoll registration
  failures cover immediate error publication.
- Real TCP connect covers immediate EINVAL, ECONNREFUSED from SO_ERROR, timeout,
  and external cancellation. A loopback listener with a full accept queue creates
  the timeout; no external address, firewall rule, or mocked syscall is used.
- BxSocket connect failure preserves the error through close, in both timeout
  overload branches. BxSocketStream timeout and disconnected errors, BxSocket
  accept cancellation, and BxTcpServer accept-loop cancellation are checked.
- Fresh ordinary-thread libc failure, no-Fiber fallback without allocation,
  main-Fiber behavior, child isolation, and reset of the same Fiber are verified.
- Four workers perform 1024 real zero-duration recv timeouts to exercise timeout
  publication and early wakeups.

For each of the 19 I/O cases the test checks return value, ordinary errno read
immediately after the call, Fiber errno, and Fiber errno after one additional
forced migration. For the 13 suspending cases the original worker is occupied by
a separate test callback only after the operation yields. The real epoll/timer
wakeup must resume on the other worker. The test never fabricates its wait event,
cancellation generation, or expected error. Five-second completion deadlines and
an outer process timeout make a lost wakeup fail rather than wait indefinitely.

Example from the final run:

```text
recv timeout: workers=1169641,1169642,1169641 result=-1 errno=110 fiber_errno=110 after_yield=110
foreign close: workers=1169641,1169642,1169641 result=-1 errno=125 fiber_errno=125 after_yield=125
connect SO_ERROR refusal: workers=1169641,1169642,1169641 result=-1 errno=111 fiber_errno=111 after_yield=111
BxTcpServer accept loop cancellation: workers=1169641,1169642,1169641 result=-1 errno=125 fiber_errno=125 after_yield=125
```

## Build and execution results

Commands were run from `/home/bronx/remote/bx_main`:

```bash
cmake -S . -B build-bx-errno -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON -DBRONX_SANITIZE=
cmake --build build-bx-errno --target test_fiber_errno test_ctx test_fiber test_fiber_migration test_hook_fortify test_scheduler_basic test_iomanager_cancel test_socket_stream_semantics test_tcp_server_lifecycle test_timer --parallel 4
```

Both completed with exit 0. The initial build reported two existing ignored-write
return-value warnings in `test_socket_stream_semantics.cpp:42`. No new source
warning was reported. Tests were run as direct binaries, without CTest or a debugger.

| Actual final execution command | Result |
| --- | --- |
| `timeout 45s ./build-bx-errno/test/bronx/test_fiber_errno` | Exit 0, 1317 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_ctx` | Exit 0, 84 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_fiber` | Exit 0, 335 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_fiber_migration` | Exit 0, 17 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_hook_fortify` | Exit 0, 21 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_scheduler_basic` | Exit 0, 7 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_iomanager_cancel` | Exit 0, 17 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_socket_stream_semantics` | Exit 0, 9 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_tcp_server_lifecycle` | Exit 0, 85 checks |
| `timeout 45s ./build-bx-errno/test/bronx/test_timer` | Exit 0, 13 checks |

Each final run's stdout/stderr is in `build-bx-errno/<test>.final.log`.
EPERM/ECONNREFUSED diagnostic logs and the Fortify test's intentional child aborts
are expected test cases; each parent test returned success.

The following repeat command also completed on the final binaries:

```bash
for spec in test_fiber_errno:30 test_fiber_migration:20 test_scheduler_basic:20
do
    test=${spec%:*}
    rounds=${spec#*:}
    for ((round=1; round<=rounds; ++round))
    do
        if timeout 45s "./build-bx-errno/test/bronx/$test" > "build-bx-errno/$test.final.repeat.$round.log" 2>&1
        then
            /usr/bin/grep -q 'ALL PASS:' "build-bx-errno/$test.final.repeat.$round.log" || exit 1
        else
            result=$?
            /usr/bin/tail -n 30 "build-bx-errno/$test.final.repeat.$round.log"
            printf '%s round=%s exit=%s\n' "$test" "$round" "$result"
            exit "$result"
        fi
    done
    printf '%s: %s/%s rounds passed\n' "$test" "$rounds" "$rounds"
done
```

Results: errno 30/30, migration 20/20, scheduler 20/20, all exit 0, no intermittent
failure observed. The 30 errno repeats contain 15,360 forced isolation migrations
and 30,720 real recv timeouts in the four-worker publication stress. Those timeouts
observed 20,359 worker migrations, ranging from 231 to 788 per run, in addition to
the forced I/O-case migrations. Earlier pre-final runs also passed but are not
included in these final totals. `git diff --check` passed.

## Compatibility and remaining limits

- The tested Bronx I/O paths write libc errno on the worker returning the error;
  immediate ordinary errno reads passed in every I/O case. A saved errno address
  or reference, or a raw errno read after another yield, is not repaired. A TLS
  address cached across a yield by optimized caller code has the same limitation.
  Code needing migration-safe access should use the adapter, or save an integer
  error value before yielding. No general transparent Fiber errno is claimed.
- Read/write/accept/connect callers and the stream/socket/server wrappers must not
  carry raw errno across later I/O, sleep, backoff, or explicit Fiber yields.
  A later failed I/O in the same Fiber may also replace its recorded error; save
  an integer when an earlier result must remain available.
- OpenSSL, SQLite, ordinary non-hooked libc calls, and functions not adapted here
  continue to use system errno. GetFiberErrno is not a universal snapshot of all
  library failures, especially with hooks disabled or a main Fiber already present.
- No remaining raw-errno migration dependency was identified in the reviewed
  Bronx core/net wait paths. This is not a whole-repository or third-party audit.
  Write/writev/send/sendto/sendmsg share do_io, but their individual failure modes
  were not each forced in a separate migration test. A failing SO_ERROR
  getsockopt syscall itself was source-reviewed but not fault-injected.
- Validation covers this AArch64 GCC RelWithDebInfo build. Other architectures,
  compilers, LTO, and all readiness/timeout/close interleavings are not proven by
  these runs. ASan/TSan Fiber switching was neither changed nor tested.
