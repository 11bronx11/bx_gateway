import { readFileSync, readdirSync, writeFileSync, existsSync } from 'node:fs';
import { resolve, join } from 'node:path';

const root = resolve(import.meta.dirname, '../..');
const targets = {
  CTX: ['test_ctx'], FIB: ['test_fiber', 'test_fiber_migration', 'test_fiber_sanitizer'],
  STK: ['test_stack_pool', 'test_fiber', 'test_kernel_contracts'],
  SCH: ['test_scheduler_basic', 'test_scheduler_stealing', 'test_scheduler_config'],
  WAK: ['test_scheduler_stealing', 'test_fiber_migration'],
  FD: ['test_kernel_contracts', 'test_core_lifecycle', 'test_offload_fd_leak'],
  REA: ['test_core_lifecycle', 'test_iomanager_cancel', 'test_iomanager_drain'],
  HK: ['test_kernel_contracts', 'test_hook_fortify', 'test_socket', 'test_fiber_errno'],
  ERR: ['test_fiber_errno'], TIM: ['test_timer', 'test_kernel_contracts'],
  MTX: ['test_fiber_sync', 'test_fiber_sync_races'],
  CON: ['test_fiber_sync', 'test_fiber_sync_races'], FQ: ['test_fiber_queue'],
  TQ: ['test_task_queue', 'test_core_lifecycle'], SCP: ['test_core_lifecycle', 'test_iomanager_drain'],
  CPU: ['test_cpu_pool'], OFF: ['test_offload_migration', 'test_cpu_pool', 'test_offload_fd_leak'],
  NET: ['test_socket', 'test_socket_smoke', 'test_tcp_server_lifecycle', 'test_core_lifecycle'],
  STR: ['test_socket_stream_semantics', 'test_core_lifecycle', 'test_core_integration'],
  BA: ['test_bytearray_strict', 'test_bytearray_smoke'], ADR: ['test_address'],
  BASE: ['test_sync', 'test_thread_caps', 'test_singleton', 'test_util'],
  CFG: ['test_app_env_config', 'test_scheduler_config', 'test_chain_integration', 'test_kernel_contracts'],
  LOG: ['test_log_defaults', 'test_log_json', 'test_log_sampling', 'test_log_async', 'test_log_layer', 'fatal_barrier_async_log'],
  APP: ['test_app_lifecycle', 'test_app_shutdown', 'test_crash_handler'], SAN: ['test_fiber_sanitizer'],
  I: ['test_core_integration', 'test_core_lifecycle', 'test_iomanager_drain', 'test_chain_integration', 'test_chain_e2e', 'test_app_shutdown'],
  P: ['test_core_integration'],
};
const races = {
  'R-01': ['test_fiber_migration'], 'R-02': ['test_scheduler_stealing'],
  'R-03': ['test_scheduler_stealing'], 'R-04': ['test_iomanager_cancel', 'test_fiber_errno'],
  'R-05': ['test_core_lifecycle'], 'R-06': ['test_offload_migration'],
  'R-07': ['test_fiber_sync_races'], 'R-08': ['test_fiber_sync_races'],
  'R-09': ['test_fiber_sync_races'], 'R-10': ['test_task_queue'],
  'R-11': ['test_core_lifecycle'], 'R-12': ['test_offload_migration', 'test_cpu_pool'],
  'R-13': ['fatal_barrier_async_log'], 'R-14': ['test_core_lifecycle'],
};
const evidence = [];
for (const profile of ['debug', 'rel', 'asan', 'tsan']) {
  const base = join(root, `build-kernel-${profile}`, 'kernel-validation');
  if (!existsSync(base)) continue;
  for (const directory of readdirSync(base).sort()) {
    const file = join(base, directory, 'results.json');
    if (!existsSync(file)) continue;
    const data = JSON.parse(readFileSync(file));
    for (const result of data.results) evidence.push({ profile, stage: data.stage,
      sourceSha256: data.sourceSha256, ...result, log: join(base, directory, result.log) });
  }
}
const audited = {
  'CTX-03': { test: 'test_ctx', profiles: ['debug', 'rel'] },
  'CTX-04': { test: 'test_ctx', profiles: ['debug', 'rel'] },
  'STK-06': { test: 'test_kernel_contracts', profiles: ['debug', 'rel', 'asan', 'tsan'] },
  'NET-06': { test: 'test_core_lifecycle', profiles: ['debug', 'rel', 'asan', 'tsan'] },
  'SAN-04': { test: 'test_fiber_sanitizer', profiles: ['asan'], arg: 'asan-overflow' },
  'SAN-05': { test: 'test_fiber_sanitizer', profiles: ['asan'], arg: 'asan-uar' },
  'SAN-06': { test: 'test_fiber_sanitizer', profiles: ['asan'], arg: 'asan-io-overflow' },
  'SAN-07': { test: 'test_fiber_sanitizer', profiles: ['tsan'], arg: 'tsan-race' },
};
const entries = readFileSync(join(root, 'docs/archive/KERNEL_FRAMEWORK_COVERAGE_2026-09-20.md'), 'utf8')
  .split('\n').filter(line => /^\| [A-Z]+-\d+ \|/.test(line)).map(line => {
    const cells = line.split('|').slice(1, -1).map(cell => cell.trim());
    const [id, input, expected, asset] = cells;
    const candidateTargets = races[id] || targets[id.split('-')[0]] || [];
    const audit = audited[id];
    const verified = audit && audit.profiles.every(profile => {
      const records = evidence.filter(entry => entry.profile === profile && entry.test === audit.test &&
        (audit.arg ? entry.args.includes(audit.arg) : entry.args.length === 0));
      const latest = records.at(-1);
      return latest?.ok;
    });
    return { id, input, expected, originalAsset: asset, candidateTargets,
      status: verified ? '通过' : '待补充',
      reason: verified ? '已核对具体断言及适用 profile 运行证据；仅验收本编号，不扩展为相邻义务通过。' :
        '关联进程运行证据已索引；尚未证明该编号全部参数、分支、时序和最低次数均满足，不能据模块通过直接验收。',
      evidenceIndices: evidence.flatMap((entry, index) => candidateTargets.includes(entry.test) ? [index] : []) };
  });
const output = join(root, 'KERNEL_FRAMEWORK_COVERAGE_RESULTS_2026-09-20.json');
writeFileSync(output, JSON.stringify({ generatedAt: new Date().toISOString(),
  note: 'Conservative coverage ledger: candidate evidence is not full obligation acceptance.',
  obligations: entries.length, evidence, entries }, null, 2));
console.log(`Indexed ${entries.length} obligations and ${evidence.length} process results: ${output}`);
