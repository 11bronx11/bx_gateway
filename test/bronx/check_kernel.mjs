import { spawnSync } from 'node:child_process';
import { mkdirSync, readFileSync, writeFileSync, mkdtempSync, rmSync } from 'node:fs';
import { resolve, join } from 'node:path';
import { createHash } from 'node:crypto';

const root = resolve(import.meta.dirname, '../..');
const build = resolve(process.argv[2]);
const stage = process.argv[3] || 'full';
const cache = readFileSync(join(build, 'CMakeCache.txt'), 'utf8');
const san = cache.match(/^BRONX_SANITIZE:STRING=(.*)$/m)?.[1] || '';
const output = join(build, 'kernel-validation', `${stage}-${new Date().toISOString().replaceAll(':', '-')}`);
mkdirSync(output, { recursive: true });
const core = [
  'test_fiber_sanitizer', 'test_core_lifecycle', 'test_app_shutdown', 'test_fiber',
  'test_fiber_migration', 'test_scheduler_basic', 'test_scheduler_stealing',
  'test_fiber_errno', 'test_timer', 'test_iomanager_cancel', 'test_fiber_sync',
  'test_fiber_sync_races', 'test_fiber_queue', 'test_task_queue', 'test_offload_migration',
  'test_iomanager_drain', 'test_tcp_server_lifecycle', 'test_socket_stream_semantics',
  'test_app_lifecycle', 'test_cpu_pool', 'test_hook_fortify', 'test_offload_fd_leak',
  'test_crash_handler', 'test_core_integration', 'test_chain_e2e', 'test_socket', 'test_socket_smoke',
  'test_kernel_contracts',
];
const support = ['test_address', 'test_bytearray_strict', 'test_bytearray_smoke',
  'test_sync', 'test_thread_caps', 'test_singleton',
  'test_util', 'test_log_defaults', 'test_log_json', 'test_log_sampling', 'test_log_async',
  'test_log_layer', 'fatal_barrier_async_log', 'test_chain_integration',
  'test_app_env_config', 'test_scheduler_config', 'test_stack_pool', ...(!san ? ['test_ctx'] : [])];
const repeated = ['test_scheduler_stealing', 'test_fiber_migration', 'test_fiber_errno',
  'test_fiber_sync_races', 'test_fiber_queue', 'test_task_queue', 'test_offload_migration',
  'test_iomanager_drain', 'test_core_lifecycle'];
const selected = process.env.BRONX_KERNEL_SELECT?.split(',');
const targets = selected || (stage === 'stress' ? ['test_core_integration'] : stage === 'repeat' ?
  [...repeated, 'test_core_integration'] : [...core, ...support]);
// Configurations share archive paths. Recreate archives from this build's objects.
const library = join(root, `lib${san ? '-' + san.replaceAll(',', '-') : ''}`);
for (const archive of ['libbronx_core.a', 'libsqlite3.a']) rmSync(join(library, archive), { force: true });
const compiled = spawnSync('cmake', ['--build', build, '--target', ...targets, '--parallel', '1'],
  { cwd: root, encoding: 'utf8', maxBuffer: 32e6 });
writeFileSync(join(output, 'build.log'), (compiled.stdout || '') + (compiled.stderr || ''));
if (compiled.status !== 0) { console.error(compiled.stdout, compiled.stderr); process.exit(1); }
const sourceList = spawnSync('git', ['ls-files', '--cached', '--others', '--exclude-standard',
  'src', 'test', 'CMakeLists.txt'], { cwd: root, encoding: 'utf8' }).stdout.trim().split('\n');
const hash = createHash('sha256');
for (const file of sourceList.sort()) { hash.update(file); hash.update(readFileSync(join(root, file))); }
const results = [];
const metadata = { stage, sanitizer: san, sourceSha256: hash.digest('hex'), build, results };
function run(test, mode, round, args = [], expected = null) {
  const name = [test, mode, round, ...args].join('-');
  const dir = mkdtempSync('/tmp/bronx_kernel_run_');
  const env = { ...process.env, BRONX_TEST_SCHEDULER: mode,
    ASAN_OPTIONS: `detect_leaks=1:detect_stack_use_after_return=${['test_fiber', 'test_fiber_migration'].includes(test) ? 0 : 1}:halt_on_error=1`,
    UBSAN_OPTIONS: 'halt_on_error=1:print_stacktrace=1', TSAN_OPTIONS: 'halt_on_error=1:exitcode=66' };
  const start = Date.now();
  const result = spawnSync('timeout', ['--kill-after=5', stage === 'stress' ? '310' : '90',
    join(build, 'test/bronx', test), ...args], { cwd: dir, env, encoding: 'utf8', maxBuffer: 32e6 });
  const log = (result.stdout || '') + (result.stderr || '');
  writeFileSync(join(output, `${name}.log`), log);
  const diagnostic = /WARNING: ThreadSanitizer|ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:/.test(log);
  const ok = expected ? result.status === expected.exit && !result.signal &&
    expected.pattern.test(log) && /test_fiber_sanitizer.cpp/.test(log) :
    result.status === 0 && !result.signal && !diagnostic;
  results.push({ test, mode, round, args, ok, exit: result.status, signal: result.signal,
    ms: Date.now() - start, log: `${name}.log`, expectedFailure: !!expected });
  writeFileSync(join(output, 'results.json'), JSON.stringify(metadata, null, 2));
  rmSync(dir, { recursive: true, force: true });
  console.log(`${ok ? 'PASS' : 'FAIL'} ${name} exit=${result.status} ms=${Date.now() - start}`);
  if (!ok) console.error(log.slice(-6000));
  if (!ok && stage !== 'full') {
    console.error(`Stopped after first failure. Results: ${output}`);
    process.exit(1);
  }
}
if (stage === 'stress') {
  for (const mode of ['shared', 'steal']) run('test_core_integration', mode, 1, ['300']);
} else if (stage === 'repeat') {
  const rounds = san ? 10 : 30;
  for (let round = 1; round <= rounds; ++round)
    for (const mode of ['shared', 'steal']) {
      for (const test of selected || repeated) run(test, mode, round);
      if (round <= (san ? 1 : 10)) run('test_core_integration', mode, round);
    }
} else {
  for (const test of targets) {
    const modes = core.includes(test) ? ['shared', 'steal'] : ['none'];
    for (const mode of modes) run(test, mode, 1, test === 'test_stack_pool' && san ? ['safe'] : []);
  }
  if (targets.includes('test_fiber_sanitizer')) {
    if (san.includes('address')) {
      for (const [arg, type] of [['asan-overflow', 'stack-buffer-overflow'],
        ['asan-uar', 'stack-use-after-return'], ['asan-io-overflow', 'stack-buffer-overflow']])
        run('test_fiber_sanitizer', 'steal', 1, [arg], { exit: 1, pattern: new RegExp(`ERROR: AddressSanitizer: ${type}`) });
    }
    if (san.includes('undefined')) run('test_fiber_sanitizer', 'steal', 1, ['ubsan-overflow'],
      { exit: 1, pattern: /runtime error: signed integer overflow/ });
    if (san.includes('thread')) run('test_fiber_sanitizer', 'steal', 1, ['tsan-race'],
      { exit: 66, pattern: /SUMMARY: ThreadSanitizer: data race/ });
  }
}
console.log(`Results: ${output}; ${results.filter(r => r.ok).length}/${results.length} passed`);
process.exitCode = results.every(r => r.ok) ? 0 : 1;
