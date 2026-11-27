# Framework lifecycle regression, 2026-09-15

Scope: TaskQueue/TaskScope, FiberMutex/FiberCondition, BxFiberQueue,
offload/CPU pool, and IoManager drain. Existing work-stealing changes and
runtime YAML were preserved. No product process was started or deployed.

## Reproduced failures and fixes

- TaskQueue: the original `ordinary`, `wakeup`, `self`, and `many` cases failed
  in both `fifo` and `steal`. An unrelated fiber inherited the consumer's TLS
  identity; a join on another worker suspended without a completion wakeup;
  scope self-join could wait forever on a sibling queue.
  Consumer identity now uses Fiber pointers protected by the join mutex.
  Coroutine joins register individual wait nodes; thread joins use a condition
  variable whose completion predicate is updated under the same mutex.
  Scope join checks every queue for self-join before waiting and returns false
  on rejection. Cancellation removes the join node, and a later join works.
- FiberMutex: `handoff` reproduced a cancellation exception after ownership
  had already been transferred, leaving the mutex unavailable. Notification
  and cancellation now arbitrate through the wait-node state; committed
  notification wins. Ownership publication and waiter selection are protected
  by the mutex, and cancelled candidates are skipped.
- FiberCondition: `condition-cancel` reproduced a deadlock while reacquiring
  the caller's mutex with the condition's internal mutex held. Removing that
  inversion exposed `terminate called without an active exception` when
  reacquisition migrated inside a catch block. The final implementation saves
  `exception_ptr`, leaves the catch block, reacquires, then rethrows.
  `notify_one` also retries cancelled candidates without losing notification.
- Queue thread access: the first repeated Debug run failed in `wakeup` with
  `FiberMutex::lock requires an IoManager fiber when contended`. Management
  thread submission collided with a queue consumer's internal lock. Queue
  bookkeeping now uses a short `std::mutex`; full/empty waits still suspend
  through FiberCondition after releasing it. This also supports concurrent
  thread `trySubmit`, queue queries, and close.
- offload and IoManager drain required no behavioral changes in their
  implementations. The obsolete FiberMutex comment in `beforeStop` was
  updated to match the queue fix.

Public queue results and handle ownership are unchanged. FiberCondition now
accepts `std::unique_lock<Mutex>`, including the existing `FiberMutex::Lock`.
Blocking full/empty waits still require an active IoManager fiber. Rebuild
users of these headers because private queue layouts changed. Queue payload
move/destruction must not suspend while the internal native mutex is held.

## Coverage

| Executable | Cases |
| --- | --- |
| `test_task_queue` | Ordinary same-worker join; completion wakeup on another worker; queue/scope self-join before and after migration; migrated external joiner; eight fiber joiners and a thread joiner; 4,000 thread submissions checked individually; cancellation and rejoin |
| `test_fiber_sync_races` | Held-lock migration; eight ordered contended handoffs with migration; notification before read and after event registration; notify-one/all with eight waiters; cancellation winning and notification winning; forced migration while reacquiring after condition cancellation |
| `test_fiber_queue` | Four producers/four consumers, 2,000 individually counted move-only items each at capacity 1 and 7; eight full-queue producers closed with payload release; eight empty-queue consumers closed; 4,000 thread-produced items checked individually |
| `test_offload_migration` | Forced other-worker resume for move-only result, typed exception, and void; migrated cancellation followed by late CPU result/exception after Reactor destruction; capture/result destruction, FD ownership, live-FD reuse protection, sentinel writes, final FD and Fiber counts |
| `test_iomanager_drain` | Six simultaneous registered waits: normal offload, late offload, socket read, blocked TaskQueue producer, empty TaskQueue consumer, and coroutine join; stop closes queues, cancellation resumes I/O/offload, accepted work must finish, then pending events/tasks/active workers reach zero; late CPU task completes safely after Reactor destruction |

The new executables isolate each case in a child with a 10-second deadline.
State coordination uses worker IDs, event registration, Fiber states, gates,
and bounded waits. Forced offload migration detaches an actual registered
read wait before posting that same continuation to the other worker; it is
not a statistical claim about how often the scheduler migrates naturally.

`check_scheduler.mjs` includes all five executables in its repeated dual-mode
set. CPU-pool and offload-FD regressions now run in both modes too. The optional
last argument `lifecycle` selects only this scope and four directly related
existing regressions: `test_fiber_sync`, `test_cpu_pool`,
`test_offload_fd_leak`, and `test_iomanager_cancel`.

## Verification

Final results: Debug 318/318 and RelWithDebInfo 318/318 top-level test processes
passed, with no nonzero exit or timeout. Each of the five new executables ran
31 times per scheduler mode per configuration. Each existing regression ran
once per mode per configuration. `git diff --check` passed.

Serial builds were used because configurations share the checkout's static
library output. Tests were run directly; this project does not register CTest
tests. The complete commands are:

```bash
cmake -S . -B build-bx-tests -DCMAKE_BUILD_TYPE=Debug -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-tests --target \
  test_task_queue test_fiber_sync_races test_fiber_queue \
  test_offload_migration test_iomanager_drain test_fiber_sync \
  test_cpu_pool test_offload_fd_leak test_iomanager_cancel --parallel 1
node test/bronx/check_scheduler.mjs build-bx-tests 30 \
  build-bx-tests/lifecycle-checks-final.json lifecycle

cmake -S . -B build-bx-sync-rel -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_BUILD_TESTS=ON
cmake --build build-bx-sync-rel --target \
  test_task_queue test_fiber_sync_races test_fiber_queue \
  test_offload_migration test_iomanager_drain test_fiber_sync \
  test_cpu_pool test_offload_fd_leak test_iomanager_cancel --parallel 1
node test/bronx/check_scheduler.mjs build-bx-sync-rel 30 \
  build-bx-sync-rel/lifecycle-checks.json lifecycle
git diff --check
```

JSON records contain each test, mode, round, exit status, elapsed time, stdout,
and stderr. `build-bx-tests/lifecycle-checks.json` retains the earlier failed
Debug repeat rather than being overwritten by the final successful run.

No sanitizer, gateway/hub process, performance, or capacity certification was
performed. Stop remains a drain operation: the tests explicitly cancel the
socket and late-offload waits and eventually release the accepted CPU task.
They do not assert that stop cancels arbitrary I/O or forcibly terminates CPU
functions. The CPU pool remains alive until its late task finishes and is
then drained separately.
