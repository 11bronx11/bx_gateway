import { spawnSync } from 'node:child_process';
import { mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve, join } from 'node:path';

const build = resolve(process.argv[2] || 'build-bx-hardening');
const repeats = Number(process.argv[3] || 1);
if (!Number.isInteger(repeats) || repeats < 1) throw new Error('repeat count must be positive');
const cache = new Map(readFileSync(join(build, 'CMakeCache.txt'), 'utf8').split('\n')
  .filter(line => /^[^#/][^:]*:[^=]+=/.test(line))
  .map(line => [line.slice(0, line.indexOf(':')), line.slice(line.indexOf('=') + 1)]));
const sanitizer = cache.get('BRONX_SANITIZE') || '';
let tests = [
  'test_fiber_sanitizer', 'test_core_lifecycle', 'test_app_shutdown',
  'test_fiber', 'test_fiber_migration', 'test_scheduler_basic', 'test_scheduler_stealing',
  'test_fiber_errno', 'test_timer', 'test_iomanager_cancel', 'test_fiber_sync',
  'test_fiber_sync_races', 'test_fiber_queue', 'test_task_queue', 'test_offload_migration',
  'test_iomanager_drain', 'test_tcp_server_lifecycle', 'test_socket_stream_semantics',
  'test_app_lifecycle', 'test_cpu_pool', 'test_address', 'test_bytearray_strict', 'test_bytearray_smoke',
  'test_hook_fortify', 'test_offload_fd_leak', 'test_crash_handler',
];
if (!sanitizer) tests.push('test_ctx', 'test_stack_pool');
if (process.argv[4]) {
  const selected = process.argv[4].split(',');
  if (selected.some(test => !tests.includes(test))) throw new Error('unknown test selection');
  tests = tests.filter(test => selected.includes(test));
}

const compile = spawnSync('cmake', ['--build', build, '--target', ...tests, '--parallel', '1'],
  { stdio: 'inherit' });
if (compile.status !== 0) process.exit(compile.status || 1);
const output = join(build, 'core-validation', new Date().toISOString().replaceAll(':', '-'));
mkdirSync(output, { recursive: true });
const results = [];

function run(test, mode, iteration, args = [], expected = null) {
  const uar = test === 'test_fiber' || test === 'test_fiber_migration' ? '0' : '1';
  const env = {
    ...process.env,
    BRONX_TEST_SCHEDULER: mode,
    ASAN_OPTIONS: `detect_leaks=1:detect_stack_use_after_return=${uar}:halt_on_error=1`,
    UBSAN_OPTIONS: 'halt_on_error=1:print_stacktrace=1',
    TSAN_OPTIONS: 'halt_on_error=1:exitcode=66',
  };
  const start = Date.now();
  // GNU timeout terminates the process group, including isolated test children.
  const result = spawnSync('timeout', ['--kill-after=5', '45', join(build, 'test/bronx', test), ...args],
    { env, encoding: 'utf8', maxBuffer: 16 * 1024 * 1024 });
  const log = (result.stdout || '') + (result.stderr || '');
  const name = [test, mode, iteration, ...args].join('-');
  writeFileSync(join(output, `${name}.log`), log);
  const reported = /WARNING: ThreadSanitizer|ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:/.test(log);
  const ok = expected
    ? result.status !== 0 && result.status !== 124 && expected.test(log)
    : result.status === 0 && !reported;
  const entry = { name, ok, status: result.status, signal: result.signal,
    ms: Date.now() - start, expectedFailure: !!expected };
  results.push(entry);
  console.log(`${ok ? 'PASS' : 'FAIL'} ${name} (${entry.ms} ms, exit ${result.status})`);
  writeFileSync(join(output, 'results.json'), JSON.stringify({ sanitizer, results }, null, 2));
  if (!ok) {
    console.error(log.slice(-12000));
    console.error(`Logs: ${output}`);
    process.exit(1);
  }
}

for (let iteration = 1; iteration <= repeats; ++iteration) {
  for (const mode of ['shared', 'steal']) {
    for (const test of tests) run(test, mode, iteration);
  }
}
if (tests.includes('test_fiber_sanitizer') && sanitizer.includes('address')) {
  run('test_fiber_sanitizer', 'steal', 1, ['asan-overflow'], /ERROR: AddressSanitizer: stack-buffer-overflow/);
  run('test_fiber_sanitizer', 'steal', 1, ['asan-uar'], /ERROR: AddressSanitizer: stack-use-after-return/);
  run('test_fiber_sanitizer', 'steal', 1, ['asan-io-overflow'], /ERROR: AddressSanitizer: stack-buffer-overflow/);
}
if (tests.includes('test_fiber_sanitizer') && sanitizer.includes('thread')) {
  run('test_fiber_sanitizer', 'steal', 1, ['tsan-race'],
    /SUMMARY: ThreadSanitizer: data race .*test_fiber_sanitizer\.cpp/);
}
console.log(`${results.length} checks passed. Logs: ${output}`);
