#!/usr/bin/env python3
"""Direct abstraction regressions and isolated real-signal framework processes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
NETWORK = ['test_socket', 'test_socket_smoke', 'test_socket_stream_semantics',
           'test_tcp_server_lifecycle', 'test_core_lifecycle', 'test_net_abstractions']
SUPPORT = ['test_address', 'test_bytearray_strict', 'test_bytearray_smoke', 'test_config_contracts',
           'test_app_env_config', 'test_app_lifecycle', 'test_app_shutdown',
           'test_scheduler_config', 'test_log_defaults', 'test_log_json',
           'test_log_sampling', 'test_log_async', 'test_log_layer',
           'test_chain_integration']


def check(value, message):
    if not value:
        raise AssertionError(message)


def await_predicate(predicate, message, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.01)
    raise AssertionError(message)


def read(path):
    return path.read_text() if path.exists() else ''


class Client:
    def __init__(self, port):
        self.socket = socket.create_connection(('127.0.0.1', port), timeout=3)
        self.file = self.socket.makefile('rb')

    def request(self, name):
        self.socket.sendall((name + '\n').encode())
        line = self.file.readline(4096)
        check(line.endswith(b'\n'), 'response EOF/truncated: ' + repr(line))
        value = json.loads(line)
        check(value['id'] == name, 'response sequence mismatch')
        return value

    def close(self):
        self.file.close()
        self.socket.close()


def app_case(binary, env, output, mode, case, stop_signal):
    with tempfile.TemporaryDirectory(prefix='bronx_abstraction_app_') as temp:
        directory = Path(temp)
        config, ready = directory / 'framework.yml', directory / 'ready'
        diagnostic, process_log = directory / 'diagnostic.log', directory / 'process.log'
        files = [directory / f'probe-{i}.log' for i in range(4)]
        original = int(mode == 'steal')
        current = {
            'scheduler': {'mode': 'work_stealing' if original else 'shared'},
            'cpu_pool': {'threads': 1, 'max_queue': 8},
            'tcp_server': {'recv_timeout': 10000},
            'probe': {'revision': 0, 'throw_reload': 0},
            'logs': [
                {'name': 'root', 'level': 'error', 'appenders': [
                    {'type': 'BxFileLogAppender', 'file': str(diagnostic), 'pattern': '%m%n'}]},
                {'name': 'probe', 'level': 'info', 'appenders': [
                    {'type': 'BxFileLogAppender', 'file': str(files[0]), 'async': True,
                     'pattern': '%m%n'}]},
            ],
        }

        def write_config(text=None):
            temporary = directory / 'next.yml'
            temporary.write_text(json.dumps(current) if text is None else text)
            temporary.replace(config)

        write_config()
        clients, traffic_threads, traffic_errors = [], [], []
        traffic_stop = threading.Event()
        traffic_count = [0, 0, 0]
        process = None
        transcript = []
        try:
            with process_log.open('w') as capture:
                process = subprocess.Popen([str(binary), '-c', str(config)], cwd=directory,
                    env={**env, 'BRONX_ABSTRACTION_READY': str(ready)},
                    stdout=capture, stderr=subprocess.STDOUT, start_new_session=True)

                def started():
                    check(process.poll() is None, 'framework exited during startup')
                    return read(ready).strip().isdigit()

                await_predicate(started, 'framework did not become ready')
                port = int(read(ready))
                client = Client(port)
                clients.append(client)
                sequence = 0

                def query(name=None):
                    nonlocal sequence
                    check(process.poll() is None, 'framework exited unexpectedly')
                    sequence += 1
                    result = client.request(name or f'poll-{sequence}')
                    check(result['existing'] == original, 'live scheduler unexpectedly changed')
                    check(result['pool_threads'] == 1, 'live CPU pool unexpectedly resized')
                    check(result['recv_timeout'] == 10000, 'existing server timeout changed')
                    return result

                first = query('initial')
                check(first['default'] == original and first['reloads'] == 0, 'startup config')
                transcript.append(first)

                def reload_ok(count, name, expected_mode):
                    write_config()
                    process.send_signal(signal.SIGHUP)
                    await_predicate(lambda: query()['reloads'] == count
                                    and query()['fresh_tasks'] == count, 'reload callback incomplete')
                    result = query(name)
                    check(result['fresh'] == expected_mode and result['default'] == expected_mode,
                          'new scheduler did not use reloaded mode')
                    check(result['revision'] == current['probe']['revision'], 'revision not updated')
                    transcript.append(result)

                def invalid():
                    before = query()['reloads']
                    errors = read(diagnostic).count('reload config failed')
                    current['scheduler']['mode'] = 'invalid-mode'
                    write_config()
                    process.send_signal(signal.SIGHUP)
                    await_predicate(lambda: read(diagnostic).count('reload config failed') > errors
                                    or query()['reloads'] > before, 'invalid reload not observed')
                    result = query('invalid')
                    check(result['reloads'] == before, 'invalid typed config invoked success hook')
                    check(read(diagnostic).count('reload config failed') > errors,
                          'invalid typed config did not report failure')
                    transcript.append(result)

                def throwing(kind):
                    before = query()['reloads']
                    current['probe']['throw_reload'] = kind
                    write_config()
                    process.send_signal(signal.SIGHUP)
                    await_predicate(lambda: query()['reloads'] == before + 1,
                                    'throwing reload callback not observed')
                    # A second request and diagnostic acknowledgment rule out a
                    # response racing ahead of an uncaught callback exception.
                    await_predicate(lambda: 'reload hook failed' in read(diagnostic),
                                    'reload exception not contained')
                    transcript.append(query(f'after-exception-{kind}'))

                if case == 'invalid':
                    invalid()
                elif case == 'throw':
                    throwing(1)
                else:
                    def traffic(index):
                        connection = None
                        try:
                            connection = Client(port)
                            while not traffic_stop.is_set():
                                value = connection.request(f'traffic-{index}-{traffic_count[index]}')
                                check(value['existing'] == original, 'traffic scheduler changed')
                                traffic_count[index] += 1
                                traffic_stop.wait(.002)
                        except Exception as error:
                            traffic_errors.append(repr(error))
                        finally:
                            if connection:
                                connection.close()

                    for i in range(3):
                        thread = threading.Thread(target=traffic, args=(i,))
                        traffic_threads.append(thread)
                        thread.start()
                    await_predicate(lambda: min(traffic_count) >= 3, 'traffic did not start')
                    current['scheduler']['mode'] = 'shared' if original else 'work_stealing'
                    current['cpu_pool']['threads'] = 2
                    current['tcp_server']['recv_timeout'] = 50
                    current['probe']['revision'] = 1
                    current['logs'][1]['level'] = 'debug'
                    current['logs'][1]['appenders'][0]['file'] = str(files[1])
                    reload_ok(1, 'debug', 1 - original)
                    # An identical YAML still calls onReload; appenders must not duplicate.
                    reload_ok(2, 'same', 1 - original)
                    current['scheduler']['mode'] = 'work_stealing' if original else 'shared'
                    current['probe']['revision'] = 2
                    current['logs'][1]['level'] = 'warn'
                    current['logs'][1]['appenders'][0].update(file=str(files[2]), **{'async': False})
                    reload_ok(3, 'warn', original)
                    current['probe']['revision'] = 3
                    current['logs'][1]['level'] = 'info'
                    current['logs'][1]['appenders'][0].update(file=str(files[3]), **{'async': True})
                    reload_ok(4, 'info', original)
                    traffic_stop.set()
                    for thread in traffic_threads:
                        thread.join(5)
                        check(not thread.is_alive(), 'traffic thread did not exit')
                    check(not traffic_errors, 'traffic failed: ' + repr(traffic_errors))

                    for bad in ('malformed', 'missing'):
                        errors = read(diagnostic).count('reload config failed')
                        if bad == 'malformed':
                            write_config('scheduler: [')
                        else:
                            config.rename(directory / 'hidden.yml')
                        process.send_signal(signal.SIGHUP)
                        await_predicate(lambda: read(diagnostic).count('reload config failed') > errors,
                                        bad + ' reload did not fail')
                        check(query()['reloads'] == 4, bad + ' YAML invoked success hook')
                    invalid()
                    current['scheduler']['mode'] = 'work_stealing' if original else 'shared'
                    reload_ok(5, 'recovered', original)
                    throwing(1)
                    throwing(2)
                    current['probe']['throw_reload'] = 0
                    write_config()
                    process.send_signal(signal.SIGHUP)
                    await_predicate(lambda: query()['reloads'] == 8 and query()['fresh_tasks'] == 6,
                                    'reload did not recover after exception')

                # Exercise a reload adjacent to termination on the SIGINT path.
                if case == 'full' and stop_signal == signal.SIGINT:
                    process.send_signal(signal.SIGHUP)
                # Keep a connection blocked in recv when the real termination arrives.
                process.send_signal(stop_signal)
                check(process.wait(timeout=12) == 0, 'signal shutdown was not clean')
                check(client.file.read(1) == b'', 'client not closed on shutdown')
                diagnostic_text = read(diagnostic)
                check(diagnostic_text.count('probe-stop-begin') == 1
                      and diagnostic_text.count('probe-stop-end') == 1, 'stop hooks not exactly once')
                check(diagnostic_text.index('probe-stop-begin') < diagnostic_text.index('probe-stop-end'),
                      'stop hook ordering')
                if case == 'full':
                    for file, name, allowed in [
                        (files[0], 'initial', ['INFO', 'WARN']),
                        (files[1], 'debug', ['DEBUG', 'INFO', 'WARN']),
                        (files[1], 'same', ['DEBUG', 'INFO', 'WARN']),
                        (files[2], 'warn', ['WARN']),
                        (files[3], 'info', ['INFO', 'WARN']),
                    ]:
                        lines = read(file).splitlines()
                        for level in ['DEBUG', 'INFO', 'WARN']:
                            check(lines.count(f'probe:{name}:{level}') == int(level in allowed),
                                  f'log level/duplicate failure: {name} {level}')
                    check(read(files[3]).splitlines().count('probe-final-flush') == 1,
                          'final asynchronous log missing')
                all_logs = read(process_log) + ''.join(read(p) for p in directory.glob('*.log'))
                check(not any(marker in all_logs for marker in
                              ['WARNING: ThreadSanitizer', 'ERROR: AddressSanitizer',
                               'ERROR: LeakSanitizer', 'runtime error:']), 'sanitizer diagnostic')
                transcript.append({'traffic_responses': traffic_count, 'stop_signal': int(stop_signal)})
        finally:
            traffic_stop.set()
            for thread in traffic_threads:
                thread.join(5)
            for client in clients:
                client.close()
            if process is not None and process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait(timeout=5)
            output.mkdir(parents=True, exist_ok=True)
            for path in directory.iterdir():
                if path.is_file():
                    shutil.copyfile(path, output / path.name)
            (output / 'observations.json').write_text(json.dumps(transcript, indent=2))
            (output / 'exit.json').write_text(json.dumps(
                {'returncode': process.returncode if process else None}))


def startup_case(binary, env, output, kind):
    with tempfile.TemporaryDirectory(prefix='bronx_abstraction_start_') as temp:
        directory = Path(temp)
        config = directory / 'framework.yml'
        ready = directory / 'ready'
        if kind == 'malformed':
            config.write_text('scheduler: [')
        elif kind == 'typed':
            config.write_text('scheduler: {mode: invalid-mode}')
        elif kind in ('directory-malformed', 'directory-typed'):
            config = directory / 'config'
            config.mkdir()
            (config / '00-base.yml').write_text('cpu_pool: {threads: 1}')
            (config / '10-bad.yml').write_text('scheduler: [' if kind.endswith('malformed')
                                              else 'scheduler: {mode: invalid-mode}')
        result = subprocess.run(['timeout', '--kill-after=3', '15', str(binary), '-c', str(config)],
            cwd=directory, env={**env, 'BRONX_ABSTRACTION_READY': str(ready)},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        output.write_text(result.stdout)
        check(result.returncode == 2, f'invalid startup exit={result.returncode}')
        check(not ready.exists(), 'invalid config started a server')
        check(not any(marker in result.stdout for marker in
                      ['WARNING: ThreadSanitizer', 'ERROR: AddressSanitizer',
                       'ERROR: LeakSanitizer', 'runtime error:']), 'sanitizer diagnostic')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('build', type=Path)
    parser.add_argument('--stage', choices=['full', 'repeat', 'signals', 'startup'], default='full')
    parser.add_argument('--rounds', type=int, default=1)
    parser.add_argument('--case', choices=['full', 'invalid', 'throw'], default='full')
    parser.add_argument('--no-build', action='store_true')
    args = parser.parse_args()
    check(args.rounds > 0, 'rounds must be positive')
    build = args.build.resolve()
    output = Path(tempfile.mkdtemp(prefix='abstraction-validation-', dir=build))
    cache = (build / 'CMakeCache.txt').read_text()
    sanitizer = next(line.split('=', 1)[1] for line in cache.splitlines()
                     if line.startswith('BRONX_SANITIZE:STRING='))
    env = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:detect_stack_use_after_return=1:halt_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1',
           'TSAN_OPTIONS': 'halt_on_error=1:exitcode=66'}
    targets = NETWORK + SUPPORT if args.stage == 'full' else (
        ['test_net_abstractions', 'test_core_lifecycle'] if args.stage == 'repeat' else [])
    if not args.no_build:
        with (output / 'build.log').open('w') as log:
            subprocess.run(['cmake', '-S', str(ROOT), '-B', str(build)], stdout=log,
                           stderr=subprocess.STDOUT, check=True)
            # Archives live at checkout level: make this profile recreate them
            # from its own objects without deleting another profile's outputs.
            for path in [build / 'CMakeFiles/bronx_core.dir/src/bronx/core/src/fiber.cpp.o',
                         build / 'CMakeFiles/sqlite3.dir/third_party/sqlite/sqlite3.c.o']:
                if path.exists():
                    path.touch()
            subprocess.run(['cmake', '--build', str(build), '--target', *targets,
                            'test_framework_app', '--parallel', '1'],
                           stdout=log, stderr=subprocess.STDOUT, check=True)
    source_hash = hashlib.sha256()
    tracked = subprocess.check_output(['git', 'ls-files', '--cached', '--others', '--exclude-standard',
                                      'src', 'test', 'CMakeLists.txt'], cwd=ROOT, text=True)
    for file in sorted(tracked.splitlines()):
        source_hash.update(file.encode())
        source_hash.update((ROOT / file).read_bytes())
    results = []
    metadata = dict(build=str(build), sanitizer=sanitizer, sourceSha256=source_hash.hexdigest(),
                    stage=args.stage, rounds=args.rounds, results=results)
    print('Evidence:', output, flush=True)

    def record(name, action):
        start = time.monotonic()
        error = None
        try:
            action()
        except Exception as exception:
            error = repr(exception)
        results.append(dict(name=name, ok=error is None, error=error,
                            seconds=time.monotonic() - start))
        (output / 'results.json').write_text(json.dumps(metadata, indent=2))
        print('PASS' if error is None else 'FAIL', name, error or '', flush=True)

    def direct(target, mode, name):
        with tempfile.TemporaryDirectory(prefix='bronx_abstraction_run_') as directory:
            result = subprocess.run(['timeout', '--kill-after=5', '90',
                                     str(build / 'test/bronx' / target)], cwd=directory,
                                    env={**env, 'BRONX_TEST_SCHEDULER': mode},
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        (output / (name + '.log')).write_text(result.stdout)
        check(result.returncode == 0, f'exit={result.returncode}; see {name}.log')
        check(not any(marker in result.stdout for marker in
                      ['WARNING: ThreadSanitizer', 'ERROR: AddressSanitizer',
                       'ERROR: LeakSanitizer', 'runtime error:']), 'sanitizer diagnostic')

    for iteration in range(args.rounds):
        for target in targets:
            for mode in (['shared', 'steal'] if target in NETWORK else ['none']):
                name = f'{target}-{mode}-{iteration + 1}'
                record(name, lambda: direct(target, mode, name))
        if args.stage in ('full', 'startup'):
            for kind in ['missing', 'malformed', 'typed', 'directory-malformed', 'directory-typed']:
                name = f'startup-{kind}-{iteration + 1}'
                record(name, lambda: startup_case(build / 'test/bronx/test_framework_app', env,
                                                  output / (name + '.log'), kind))
        for mode in ([] if args.stage == 'startup' else ['shared', 'steal']):
            for stop in [signal.SIGTERM, signal.SIGINT]:
                name = f'app-{args.case}-{mode}-{stop.name}-{iteration + 1}'
                record(name, lambda: app_case(build / 'test/bronx/test_framework_app', env,
                                              output / name, mode, args.case, stop))
    print(f'Passed {sum(r["ok"] for r in results)}/{len(results)}; {output}', flush=True)
    return int(any(not r['ok'] for r in results))


if __name__ == '__main__':
    raise SystemExit(main())
