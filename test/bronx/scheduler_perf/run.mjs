import { spawnSync } from 'node:child_process';
import { appendFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve, join } from 'node:path';
import os from 'node:os';

const build = resolve(process.argv[2] ?? 'build-bx-scheduler-perf');
const repeats = Number(process.argv[3] ?? 5);
const output = resolve(process.argv[4] ?? join(build, 'results'));
const scale = Number(process.argv[5] ?? 1);
const workerCounts = (process.argv[6] ?? '1,2,4').split(',').map(Number);
const modes = (process.argv[7] ?? 'fifo,deque,steal_lifo,steal').split(',');
mkdirSync(output, { recursive: true });
const run = (command, args) => spawnSync(command, args, { encoding: 'utf8', timeout: 45000, maxBuffer: 4e6 });
const command = (name, args) => run(name, args).stdout?.trim();
writeFileSync(join(output, 'environment.json'), JSON.stringify({
  date: new Date().toISOString(), head: command('git', ['rev-parse', 'HEAD']),
  platform: os.platform(), arch: os.arch(), release: os.release(),
  cpus: os.cpus(), compiler: command('c++', ['--version']),
  load: os.loadavg(), repeats, warmups: 1, build, scale, workerCounts, modes,
  cgroup: readFileSync('/proc/self/cgroup', 'utf8'),
}, null, 2));
const raw = join(output, 'raw.jsonl');
writeFileSync(raw, '');
const workloads = ['external', 'batch', 'fanout', 'skew', 'cpu', 'mixed', 'yield', 'timer', 'socket'];
let seed = 20260915;
function shuffle(values) {
  const result = [...values];
  for (let i = result.length - 1; i > 0; --i) {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    const j = seed % (i + 1);
    [result[i], result[j]] = [result[j], result[i]];
  }
  return result;
}
const records = [];
for (let round = 0; round <= repeats; ++round) {
  for (const [workload, workers] of shuffle(workloads.flatMap(w => workerCounts.map(n => [w, n])))) {
    for (const mode of shuffle(modes)) {
      const executable = join(build, `bench_${mode}`);
      const result = run(executable, [workload, String(workers), String(scale)]);
      const line = result.stdout?.split('\n').find(s => s.startsWith('RESULT '));
      if (result.status !== 0 || !line) {
        const failure = { round, workload, workers, mode, status: result.status,
          signal: result.signal, error: result.error?.message, stdout: result.stdout, stderr: result.stderr };
        appendFileSync(raw, JSON.stringify({ failure }) + '\n');
        console.error(failure);
        process.exit(1);
      }
      const record = { round, warmup: round === 0, ...JSON.parse(line.slice(7)) };
      appendFileSync(raw, JSON.stringify(record) + '\n');
      records.push(record);
    }
    console.log(`round=${round}/${repeats} workload=${workload} workers=${workers} complete`);
  }
}
const median = xs => [...xs].sort((a, b) => a - b)[Math.floor(xs.length / 2)];
const summary = [];
for (const workload of workloads) for (const workers of workerCounts) {
  const row = { workload, workers };
  for (const mode of modes) {
    const values = records.filter(r => !r.warmup && r.workload === workload && r.workers === workers && r.mode === mode);
    row[mode] = Object.fromEntries(['ops_per_sec', 'wall_ms', 'cpu_us_per_op', 'p50_us', 'p99_us', 'start_p99_us', 'nvcsw', 'nivcsw', 'stop_ms'].map(
      key => [key, median(values.map(v => v[key]))]));
    row[mode].min_ops = Math.min(...values.map(v => v.ops_per_sec));
    row[mode].max_ops = Math.max(...values.map(v => v.ops_per_sec));
  }
  row.steal_speedup = row.steal.ops_per_sec / row.fifo.ops_per_sec;
  row.deque_speedup = row.deque.ops_per_sec / row.fifo.ops_per_sec;
  if (row.steal_lifo) row.lifo_speedup = row.steal_lifo.ops_per_sec / row.fifo.ops_per_sec;
  summary.push(row);
}
writeFileSync(join(output, 'summary.json'), JSON.stringify(summary, null, 2));
const lines = ['| Workload | Workers | FIFO ops/s | Deque ops/s | Fixed LIFO ops/s | Fair steal ops/s | Fair/FIFO |',
  '|---|---:|---:|---:|---:|---:|---:|'];
for (const row of summary) lines.push(`| ${row.workload} | ${row.workers} | ${Math.round(row.fifo.ops_per_sec)} | ${Math.round(row.deque.ops_per_sec)} | ${row.steal_lifo ? Math.round(row.steal_lifo.ops_per_sec) : '-'} | ${Math.round(row.steal.ops_per_sec)} | ${row.steal_speedup.toFixed(3)} |`);
writeFileSync(join(output, 'summary.md'), lines.join('\n') + '\n');
console.log(lines.join('\n'));
