import { spawnSync } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';

const build = resolve(process.argv[2] ?? 'build-bx-tests');
const repeats = Number(process.argv[3] ?? 30);
const output = resolve(process.argv[4] ?? join(build, 'scheduler-checks.json'));
const lifecycle = ['test_task_queue', 'test_fiber_sync_races', 'test_fiber_queue',
  'test_offload_migration', 'test_iomanager_drain'];
const focused = process.argv[5] === 'lifecycle';
const repeated = focused ? lifecycle :
  ['test_scheduler_stealing', 'test_fiber_migration', 'test_fiber_errno', ...lifecycle];
const shared = ['test_scheduler_basic', 'test_timer', 'test_iomanager_cancel',
  'test_fiber_sync', 'test_socket_stream_semantics', 'test_tcp_server_lifecycle', 'test_hook_fortify',
  'test_cpu_pool', 'test_offload_fd_leak'];
const core = ['test_ctx', 'test_fiber', 'test_stack_pool', 'test_sync', 'test_thread_caps',
  'test_app_lifecycle',
  'test_scheduler_config', 'test_app_env_config'];
const records = [];
mkdirSync(dirname(output), { recursive: true });

function run(test, mode, round) {
  const begin = performance.now();
  const result = spawnSync(join(build, 'test/bronx', test), [], {
    env: { ...process.env, BRONX_TEST_SCHEDULER: mode },
    encoding: 'utf8', timeout: 45000, maxBuffer: 8e6,
  });
  const record = { test, mode, round, elapsed_ms: performance.now() - begin,
    status: result.status, signal: result.signal, error: result.error?.message,
    stdout: result.stdout, stderr: result.stderr };
  records.push(record);
  writeFileSync(output, JSON.stringify(records, null, 2));
  const silent = test === 'test_app_lifecycle' || test === 'test_app_env_config';
  if (result.status !== 0 || (!silent && !result.stdout.includes('ALL PASS:'))) {
    console.error(record);
    process.exit(1);
  }
}
for (const mode of ['fifo', 'steal']) {
  for (const test of [...(focused ? ['test_fiber_sync', 'test_cpu_pool', 'test_offload_fd_leak',
    'test_iomanager_cancel'] : shared), ...repeated]) {
    run(test, mode, 0);
    console.log(mode, test, 'PASS');
  }
  for (let round = 1; round <= repeats; ++round) {
    for (const test of repeated) run(test, mode, round);
    if (round % 10 === 0) console.log(mode, 'repeat', round, 'PASS');
  }
}
for (const test of focused ? [] : core) {
  run(test, 'fifo', 0);
  console.log(test, 'PASS');
}
console.log('PASS', records.length, 'processes;', output);
