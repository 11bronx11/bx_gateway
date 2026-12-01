import { spawnSync } from 'node:child_process';
import { appendFileSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { resolve, join } from 'node:path';
import os from 'node:os';

const build = resolve(process.argv[2] ?? 'build-bx-scheduler-perf');
const repeats = Number(process.argv[3] ?? 5);
const output = resolve(process.argv[4] ?? join(build, 'results'));
const scale = Number(process.argv[5] ?? 1);
const workerCounts = (process.argv[6] ?? '1,2,4').split(',').map(Number);
mkdirSync(output, { recursive: true });
const run = (command, args) => spawnSync(command, args, { encoding: 'utf8', timeout: 45000, maxBuffer: 4e6 });
const command = (name, args) => run(name, args).stdout?.trim();
writeFileSync(join(output, 'environment.json'), JSON.stringify({
  date: new Date().toISOString(), head: command('git', ['rev-parse', 'HEAD']),
  platform: os.platform(), arch: os.arch(), release: os.release(),
  cpus: os.cpus(), compiler: command('c++', ['--version']),
  load: os.loadavg(), repeats, warmups: 1, build, scale, workerCounts, scheduler: 'steal',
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
    const executable = join(build, 'bench_steal');
    const result = run(executable, [workload, String(workers), String(scale)]);
    const line = result.stdout?.split('\n').find(s => s.startsWith('RESULT '));
    if (result.status !== 0 || !line) {
      const failure = { round, workload, workers, status: result.status,
        signal: result.signal, error: result.error?.message, stdout: result.stdout, stderr: result.stderr };
      appendFileSync(raw, JSON.stringify({ failure }) + '\n');
      console.error(failure);
      process.exit(1);
    }
    const record = { round, warmup: round === 0, ...JSON.parse(line.slice(7)) };
    appendFileSync(raw, JSON.stringify(record) + '\n');
    records.push(record);
    console.log(`round=${round}/${repeats} workload=${workload} workers=${workers} complete`);
  }
}
const median = xs => [...xs].sort((a, b) => a - b)[Math.floor(xs.length / 2)];
const summary = [];
for (const workload of workloads) for (const workers of workerCounts) {
  const row = { workload, workers };
  const values = records.filter(r => !r.warmup && r.workload === workload && r.workers === workers);
  row.steal = Object.fromEntries(['ops_per_sec', 'wall_ms', 'cpu_us_per_op', 'p50_us', 'p99_us', 'start_p99_us', 'nvcsw', 'nivcsw', 'stop_ms'].map(
    key => [key, median(values.map(v => v[key]))]));
  row.steal.min_ops = Math.min(...values.map(v => v.ops_per_sec));
  row.steal.max_ops = Math.max(...values.map(v => v.ops_per_sec));
  summary.push(row);
}
writeFileSync(join(output, 'summary.json'), JSON.stringify(summary, null, 2));
const lines = ['| Workload | Workers | Steal ops/s |',
  '|---|---:|---:|'];
for (const row of summary) lines.push(`| ${row.workload} | ${row.workers} | ${Math.round(row.steal.ops_per_sec)} |`);
writeFileSync(join(output, 'summary.md'), lines.join('\n') + '\n');
console.log(lines.join('\n'));
