# Scheduler performance experiment

This standalone CMake project compares the current Bronx scheduler with a
benchmark-only locked work-stealing prototype. It does not replace production
sources or write the checkout's bin/lib outputs.

See [the report](../../../WORKER_STEALING_PERFORMANCE_REPORT.md) for measured
results and the follow-up wakeup/fairness measurements. The old five-second
delay was localized to the worker rendezvous preceding actual cancellation.
The prototype is not suitable for production use.

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-fair \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-scheduler-fair --parallel 1
node test/bronx/scheduler_perf/check_fixed.mjs build-bx-scheduler-fair
node test/bronx/scheduler_perf/run.mjs build-bx-scheduler-fair 5 \
  build-bx-scheduler-fair/results-new 8 4
```

`run.mjs` arguments are build directory, repetitions, output directory, workload
scale, comma-separated worker counts, and optional comma-separated modes.
Defaults: 5 repetitions, scale 1, workers 1,2,4, all four modes.
Use a new output directory to preserve previous measurements.
Each case has one discarded warmup process; runs are serial and mode order is
shuffled deterministically. Each binary also warms 4096 tasks before timing.

The harness currently targets this host's CPUs 0..3; observations rely on the
runtime's worker affinity option. Retarget the CPU accounting before using it
on a different CPU set. Reconfigure CMake to refresh copied runtime sources.

`fifo` copies the current runtime, `deque` changes the shared queue container
and fixes its erase iterator. `steal` overlays `steal_exec` and uses owner FIFO;
`steal_lifo` uses the same fix with owner LIFO as a fairness control.
Both stealing modes adapt only the snapshot reactor's wakeup and wait calls:
each worker polls its private eventfd plus the shared epoll descriptor, then
drains I/O with nonblocking epoll_wait. The original pipe remains allocated but
is unused for scheduler wakeups. Fiber/Hook and I/O dispatch logic are unchanged.
Sanitizers are excluded. Results include correctness-probe overhead and are
microbenchmarks, not a gateway capacity test.

`check_fixed.mjs` verifies worker rendezvous, cancellation both with immediate
stop and before stop, migration, timers, I/O cancellation, Fiber errno and scope
synchronization. It enforces a one-second cancellation-stage ceiling, below the
five-second fallback. `check_fairness` pins queued observers and a repeatedly
self-posting Fiber to each worker: FIFO must run the observers before the hot
Fiber repeats. The LIFO control intentionally fails this fairness requirement;
it is not included as a passing fairness regression.
