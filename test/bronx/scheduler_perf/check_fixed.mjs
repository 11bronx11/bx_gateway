import { spawnSync } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';
import { resolve, join, dirname } from 'node:path';

const build = resolve(process.argv[2] ?? 'build-bx-scheduler-fair');
const output = resolve(process.argv[3] ?? join(build, 'fixed-checks.json'));
const repeats = Number(process.argv[4] ?? 30);
if (!Number.isInteger(repeats) || repeats < 1) throw new Error('repeat count must be positive');
const records = [];
mkdirSync(dirname(output), { recursive: true });
function run(test, mode, repeat, args = []) {
  const begin = performance.now();
  const result = spawnSync(join(build, `${test}_${mode}`), args, {
    encoding: 'utf8', timeout: 20000, maxBuffer: 4e6,
  });
  const record = { test, mode, repeat, args, elapsed_ms: performance.now() - begin,
    status: result.status, signal: result.signal, error: result.error?.message,
    stdout: result.stdout, stderr: result.stderr };
  const metrics = result.stdout?.match(/^CANCEL (.*)$/m);
  if (metrics) record.metrics = Object.fromEntries(metrics[1].split(' ').map(pair => {
    const [key, value] = pair.split('=');
    return [key, Number(value)];
  }));
  const stage = result.stdout?.match(/STAGE cancel_after_migration ([\d.]+) ms/);
  if (stage) record.cancel_stage_ms = Number(stage[1]);
  records.push(record);
  writeFileSync(output, JSON.stringify(records, null, 2));
  const latencyOk = (!record.metrics || record.metrics.total_us < 1000000)
    && (!stage || record.cancel_stage_ms < 1000);
  const contentOk = test.startsWith('test_') || test === 'check_migration_stages'
    ? result.stdout?.includes('ALL PASS:')
    : test === 'check_cancel' ? !!metrics
      : test === 'check_fairness' ? result.stdout?.includes('max_start_step=0 ')
        : result.stdout?.includes('WAKEUP PASS');
  if (result.status !== 0 || !latencyOk || !contentOk) {
    console.error(record);
    process.exit(1);
  }
}

for (const mode of ['fifo', 'steal']) {
  run('check_wakeup', mode, 0);
  run('check_fairness', mode, 0);
  for (const test of ['test_scheduler_basic', 'test_iomanager_cancel', 'test_timer', 'test_fiber_sync', 'test_fiber_errno']) {
    run(test, mode, 0);
    console.log(mode, test, 'PASS');
  }
  for (let repeat = 0; repeat < repeats; ++repeat) {
    run('check_cancel', mode, repeat, repeat % 2 ? ['wait'] : []);
    run('check_migration_stages', mode, repeat);
    if (repeat % 10 === 9 || repeat + 1 === repeats)
      console.log(mode, `cancel/migration ${repeat + 1}/${repeats} PASS`);
  }
}
console.log(`PASS ${records.length} processes; timings and complete output: ${output}`);
