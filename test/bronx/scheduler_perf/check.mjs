import { spawnSync } from 'node:child_process';
import { mkdirSync, writeFileSync } from 'node:fs';
import { resolve, join } from 'node:path';
const build = resolve(process.argv[2] ?? 'build-bx-scheduler-perf');
const output = resolve(process.argv[3] ?? join(build, 'checks.json'));
const records = [];
for (let repeat = 0; repeat < 5; ++repeat) {
  for (const mode of ['fifo', 'deque', 'steal_lifo', 'steal']) {
    for (const test of ['test_scheduler_basic', 'test_fiber_migration']) {
      const begin = performance.now();
      const result = spawnSync(join(build, `${test}_${mode}`), [], {
        encoding: 'utf8', timeout: 30000, maxBuffer: 4e6,
      });
      const record = { repeat, mode, test, elapsed_ms: performance.now() - begin,
        status: result.status, signal: result.signal, error: result.error?.message,
        stdout: result.stdout, stderr: result.stderr };
      records.push(record);
      mkdirSync(resolve(output, '..'), { recursive: true });
      writeFileSync(output, JSON.stringify(records, null, 2));
      console.log(repeat, mode, test, result.status, Math.round(record.elapsed_ms));
      if (result.status !== 0 || !result.stdout.includes('ALL PASS:')) process.exit(1);
    }
  }
}
