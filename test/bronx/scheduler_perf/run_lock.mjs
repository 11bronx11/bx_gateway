import { spawnSync } from 'node:child_process';
import { appendFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve, join } from 'node:path';
import os from 'node:os';

const build = resolve(process.argv[2] ?? 'build-bx-scheduler-analysis');
const repeats = Number(process.argv[3] ?? 5);
const suite = process.argv[5] ?? 'basic';
const output = resolve(process.argv[4] ?? join(build, suite === 'basic' ? 'lock-results' : `lock-${suite}-results`));
if (!Number.isInteger(repeats) || repeats < 1) throw new Error('repeat count must be positive');
if (!['basic', 'long', 'longer', 'mixed'].includes(suite)) throw new Error('unknown benchmark suite');
mkdirSync(output, { recursive: true });
const executable = join(build, 'bench_lock');
const command = (name, args) => spawnSync(name, args, { encoding: 'utf8' }).stdout?.trim();
writeFileSync(join(output, 'environment.json'), JSON.stringify({
  date: new Date().toISOString(), head: command('git', ['rev-parse', 'HEAD']),
  compiler: command('c++', ['--version']), platform: os.platform(), arch: os.arch(),
  release: os.release(), cpus: os.cpus(), load: os.loadavg(),
  process_status: readFileSync('/proc/self/status', 'utf8').split('\n')
    .filter(line => /^(Cpus_allowed_list|Mems_allowed_list):/.test(line)),
  build, repeats, suite, warmups: 1, bind_workers: false,
  flags: readFileSync(join(build, 'CMakeFiles/core.dir/flags.make'), 'utf8'),
}, null, 2));

const cases = suite === 'mixed' ? [
  { workload: 'mixed', workers: 4, rounds: 1, hold_ms: 100, clients: 16 },
  { workload: 'mixed', workers: 4, rounds: 1, hold_ms: 500, clients: 8 },
] : suite === 'longer' ? [
  { workload: 'long_sleep', workers: 4, rounds: 1, hold_ms: 100, clients: 16 },
  { workload: 'long_sleep', workers: 4, rounds: 1, hold_ms: 500, clients: 16 },
  { workload: 'held', workers: 4, rounds: 0, hold_ms: 100, clients: 4 },
  { workload: 'held', workers: 4, rounds: 0, hold_ms: 500, clients: 4 },
] : suite === 'long' ? [
  { workload: 'long_busy', workers: 4, rounds: 1, hold_ms: 10, clients: 64 },
  { workload: 'long_sleep', workers: 4, rounds: 1, hold_ms: 10, clients: 64 },
  { workload: 'long_wait', workers: 4, rounds: 16, hold_ms: 10, clients: 4 },
  { workload: 'long_wait', workers: 4, rounds: 8, hold_ms: 50, clients: 4 },
] : [
  { workload: 'short', workers: 1, rounds: 200000 },
  { workload: 'short', workers: 4, rounds: 10000 },
  { workload: 'held', workers: 4, rounds: 0 },
  { workload: 'wait', workers: 2, rounds: 0 },
];
const records = [];
const raw = join(output, 'raw.jsonl');
writeFileSync(raw, '');
for (let round = 0; round <= repeats; ++round) {
  for (const mode of round % 2 ? ['steal', 'shared'] : ['shared', 'steal']) {
    for (const test of cases) {
      for (const lock of round % 2 ? ['fiber', 'thread'] : ['thread', 'fiber']) {
        const args = [lock, test.workload, mode, String(test.workers)];
        if (test.rounds || test.hold_ms) args.push(String(test.rounds || 1));
        if (test.hold_ms) args.push(String(test.hold_ms), String(test.clients));
        const multiplier = test.workload === 'mixed' ? 2 : 1;
        const serialMs = test.workload.startsWith('long_') || test.workload === 'mixed'
          ? multiplier * test.clients * test.rounds * test.hold_ms : 0;
        const result = spawnSync(executable, args, {
          encoding: 'utf8', timeout: Math.max(15000, serialMs * 1.5 + 5000), maxBuffer: 2e6,
        });
        const line = result.stdout?.split('\n').find(s => s.startsWith('RESULT '));
        if (result.status !== 0 || !line) {
          const failure = { round, mode, lock, ...test, status: result.status,
            signal: result.signal, error: result.error?.message, stdout: result.stdout, stderr: result.stderr };
          appendFileSync(raw, JSON.stringify({ failure }) + '\n');
          console.error(failure);
          process.exit(1);
        }
        const record = { round, warmup: round === 0, ...JSON.parse(line.slice(7)) };
        records.push(record);
        appendFileSync(raw, JSON.stringify(record) + '\n');
        if (test.workload.startsWith('long_') && (record.verified !== test.clients * test.rounds
            || record.operations !== record.verified || record.max_inside !== 1)) {
          throw new Error(`resource integrity check failed: ${JSON.stringify(record)}`);
        }
        if (test.workload === 'mixed' && (record.verified !== 2 * test.clients * test.rounds
            || record.operations !== record.verified || record.max_inside !== 1
            || record.parallel_resources < 1 || record.parallel_resources > 2
            || lock === 'fiber' && record.parallel_resources !== 2)) {
          throw new Error(`mixed resource integrity check failed: ${JSON.stringify(record)}`);
        }
        if (['held', 'wait'].includes(test.workload)
            && record.probe_before_unlock !== (lock === 'fiber')) {
          throw new Error(`unexpected unrelated-task progress: ${JSON.stringify(record)}`);
        }
      }
      if (['longer', 'mixed'].includes(suite)) console.log(`${mode} ${test.workload} hold=${test.hold_ms}ms round=${round}/${repeats} complete`);
    }
  }
  console.log(`lock comparison round ${round}/${repeats} complete`);
}

const median = xs => [...xs].sort((a, b) => a - b)[Math.floor(xs.length / 2)];
const summary = [];
const lines = suite === 'mixed'
  ? ['| Scheduler | Requests per group | Hold ms | Thread A done ms | Fiber A done ms | Thread B start ms | Fiber B start ms | Thread B done ms | Fiber B done ms | Thread total ms | Fiber total ms |',
    '|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|']
  : suite === 'longer'
  ? ['| Scheduler | Workload | Clients | Hold ms | Thread total ms | Fiber total ms | Thread probe us | Fiber probe us |',
    '|---|---|---:|---:|---:|---:|---:|---:|']
  : suite === 'long'
  ? ['| Scheduler | Workload | Clients | Requests | Hold ms | Serial ms | Thread total ms | Fiber total ms |',
    '|---|---|---:|---:|---:|---:|---:|---:|']
  : ['| Scheduler | Workload | Workers | Thread wall ms | Fiber wall ms | Thread probe us | Fiber probe us |',
    '|---|---|---:|---:|---:|---:|---:|'];
for (const mode of ['shared', 'steal']) for (const test of cases) {
  const row = { mode, ...test };
  for (const lock of ['thread', 'fiber']) {
    const selected = records.filter(r => !r.warmup && r.mode === mode && r.lock === lock
      && r.workload === test.workload && r.workers === test.workers && r.rounds === test.rounds
      && (!test.hold_ms || r.hold_ms === test.hold_ms && r.clients === test.clients));
    if (selected.length !== repeats) throw new Error('incomplete benchmark samples');
    row[lock] = Object.fromEntries(['wall_ms', 'ops_per_sec', 'cpu_ms', 'wait_p50_us',
      'wait_p99_us', 'probe_us', 'nvcsw', 'nivcsw', 'first_group_ms', 'second_group_ms',
      'second_start_ms', 'parallel_resources'].map(key => [key, median(selected.map(r => r[key]))]));
    row[lock].min_wall_ms = Math.min(...selected.map(r => r.wall_ms));
    row[lock].max_wall_ms = Math.max(...selected.map(r => r.wall_ms));
    row[lock].probe_before_unlock = selected.every(r => r.probe_before_unlock);
    if (test.workload.startsWith('long_') || test.workload === 'mixed')
      row[lock].verified_requests = selected.map(r => r.verified);
  }
  summary.push(row);
  const probe = value => value < 0 ? '-' : value.toFixed(1);
  if (suite === 'mixed') {
    const a = row.thread, b = row.fiber;
    lines.push(`| ${mode} | ${test.clients * test.rounds} | ${test.hold_ms} | ${a.first_group_ms.toFixed(3)} | ${b.first_group_ms.toFixed(3)} | ${a.second_start_ms.toFixed(3)} | ${b.second_start_ms.toFixed(3)} | ${a.second_group_ms.toFixed(3)} | ${b.second_group_ms.toFixed(3)} | ${a.wall_ms.toFixed(3)} | ${b.wall_ms.toFixed(3)} |`);
  } else if (suite === 'longer') {
    lines.push(`| ${mode} | ${test.workload} | ${test.clients} | ${test.hold_ms} | ${row.thread.wall_ms.toFixed(3)} | ${row.fiber.wall_ms.toFixed(3)} | ${probe(row.thread.probe_us)} | ${probe(row.fiber.probe_us)} |`);
  } else if (suite === 'long') {
    const requests = test.clients * test.rounds;
    lines.push(`| ${mode} | ${test.workload} | ${test.clients} | ${requests} | ${test.hold_ms} | ${requests * test.hold_ms} | ${row.thread.wall_ms.toFixed(3)} | ${row.fiber.wall_ms.toFixed(3)} |`);
  } else {
    lines.push(`| ${mode} | ${test.workload} | ${test.workers} | ${row.thread.wall_ms.toFixed(3)} | ${row.fiber.wall_ms.toFixed(3)} | ${probe(row.thread.probe_us)} | ${probe(row.fiber.probe_us)} |`);
  }
}
writeFileSync(join(output, 'summary.json'), JSON.stringify(summary, null, 2));
writeFileSync(join(output, 'summary.md'), lines.join('\n') + '\n');
console.log(lines.join('\n'));
