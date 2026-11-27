# Scheduler performance experiment

This standalone CMake project compares the current Bronx scheduler in shared
FIFO and work-stealing modes. It builds a private benchmark library and does
not replace production sources or write the checkout's bin/lib outputs.

See [the report](../../../WORKER_STEALING_PERFORMANCE_REPORT.md) for measured
results and the follow-up wakeup/fairness measurements. The old five-second
delay was localized to the worker rendezvous preceding actual cancellation.
The benchmark is not a production scheduler or a gateway capacity test.

```bash
cmake -S test/bronx/scheduler_perf -B build-bx-scheduler-fair \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBRONX_SANITIZE=
cmake --build build-bx-scheduler-fair --parallel 1
node test/bronx/scheduler_perf/check_fixed.mjs build-bx-scheduler-fair
node test/bronx/scheduler_perf/run.mjs build-bx-scheduler-fair 5 \
  build-bx-scheduler-fair/results-new 8 4
```

`check_fixed.mjs` accepts build directory, output JSON, and an optional
cancel/migration repeat count. The default remains 30; use `100` for the
extended stability pass:

```bash
node test/bronx/scheduler_perf/check_fixed.mjs build-bx-scheduler-fair \
  build-bx-scheduler-fair/fixed-checks-100.json 100
```

`run.mjs` arguments are build directory, repetitions, output directory, workload
scale, comma-separated worker counts, and optional comma-separated modes.
Defaults: 5 repetitions, scale 1, workers 1,2,4, `fifo,steal` modes.
Use a new output directory to preserve previous measurements.
Each case has one discarded warmup process; runs are serial and mode order is
shuffled deterministically. Each binary also warms 4096 tasks before timing.

The harness currently targets this host's CPUs 0..3; observations rely on the
runtime's worker affinity option. Retarget the CPU accounting before using it
on a different CPU set. Reconfigure CMake to refresh copied runtime sources.

`fifo` uses the shared injection FIFO. `steal` uses the current worker-local
queues with owner FIFO, bounded injection transfer, and the same private-eventfd
wakeup protocol. Each worker polls its private eventfd plus the shared epoll
descriptor, then drains I/O with nonblocking epoll_wait. Fiber, Hook and I/O
dispatch logic are otherwise unchanged.
Sanitizers are excluded. Results include correctness-probe overhead and are
microbenchmarks, not a gateway capacity test.

`check_fixed.mjs` verifies worker rendezvous, cancellation both with immediate
stop and before stop, migration, timers, I/O cancellation, Fiber errno and scope
synchronization. It enforces a one-second cancellation-stage ceiling, below the
five-second fallback. `check_fairness` pins queued observers and a repeatedly
self-posting Fiber to each worker; both current modes must satisfy the fairness
check.
