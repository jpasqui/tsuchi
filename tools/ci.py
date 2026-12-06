"""Run the complete repository checks and reject unplanned gaps in coverage.

    python tools/check.py --ci --report build/ci/checks.json

Windows is the full host check platform. Other platforms may omit only the
Windows TLS harness, which remains an explicit entry in the result report.
Documentation is built separately with npm ci and npm run build in site/.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import importlib
import importlib.metadata
import io
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

from host_tools import find_openssl

ROOT = Path(__file__).resolve().parents[1]
TLS_TEST = 'test_network_tls.NetworkTLS.test_certificates_limits_and_cancel'
TLS_SKIP_REASON = 'needs clang and openssl'


def expected_skips(host_platform):
    """Only this exact test/reason pair may be skipped outside Windows."""
    return {} if host_platform == 'win32' else {TLS_TEST: TLS_SKIP_REASON}


def preflight():
    """Find required tools before a missing dependency can become a test skip."""
    problems, tools, dependencies = [], {}, {}
    for name in ('clang', 'clang++', 'ld.lld'):
        executable = shutil.which(name)
        if not executable:
            problems.append(name + ' is required')
            continue
        try:
            completed = subprocess.run([executable, '--version'], capture_output=True,
                                       text=True, timeout=15)
            if completed.returncode:
                raise ValueError('version command exited ' + str(completed.returncode))
            lines = (completed.stdout + completed.stderr).splitlines()
            tools[name] = lines[0] if lines else 'version not reported'
        except (OSError, ValueError, subprocess.TimeoutExpired) as error:
            problems.append(name + ': ' + str(error))
    for module_name, distribution in (('yaml', 'PyYAML'), ('unicorn', 'unicorn')):
        try:
            importlib.import_module(module_name)
            dependencies[distribution] = importlib.metadata.version(distribution)
        except (ImportError, OSError, importlib.metadata.PackageNotFoundError) as error:
            problems.append(distribution + ' is required: ' + str(error))
    if sys.platform == 'win32':
        openssl = find_openssl()
        if openssl is None:
            problems.append('the TLS harness requires OpenSSL; set TSUCHI_OPENSSL to its executable file')
        else:
            try:
                completed = subprocess.run([str(openssl), 'version'], capture_output=True,
                                           text=True, timeout=15)
                if completed.returncode:
                    raise ValueError('version command exited ' + str(completed.returncode))
                tools['openssl'] = completed.stdout.strip().splitlines()[0]
            except (OSError, ValueError, IndexError, subprocess.TimeoutExpired) as error:
                problems.append('openssl: ' + str(error))
    value = os.environ.get('TSUCHI_BUILD_JOBS')
    if value is not None and (not value.isascii() or not value.isdecimal() or int(value) < 1):
        problems.append('TSUCHI_BUILD_JOBS must be a positive integer')
    wrapper = os.environ.get('TSUCHI_CC_WRAPPER', '').strip()
    if wrapper and not shutil.which(wrapper):
        problems.append('TSUCHI_CC_WRAPPER could not be found: ' + wrapper)
    return {'problems': problems, 'tools': tools, 'dependencies': dependencies}


def report_from_records(records, host_platform):
    """Build the format-1 CI report from raw test outcome lists."""
    allowed = expected_skips(host_platform)
    skipped = [{'test': entry['test'], 'reason': entry['reason'],
                'expected': allowed.get(entry['test']) == entry['reason']} for entry in records['skipped']]
    unexpected = [entry for entry in skipped if not entry['expected']]
    failures = list(records['failures'])
    errors = list(records['errors'])
    unexpected_successes = list(records['unexpected_successes'])
    tests_run = int(records['tests_run'])
    passed = not failures and not errors and not unexpected_successes and not unexpected and tests_run > 0
    return {
        'status': 'passed' if passed else 'failed',
        'tests_run': tests_run,
        'failures': failures,
        'errors': errors,
        'skipped': skipped,
        'unexpected_skips': unexpected,
        'expected_failures': list(records['expected_failures']),
        'unexpected_successes': unexpected_successes,
        'allowed_skips': allowed,
    }


def records_from_result(result):
    return {
        'tests_run': result.testsRun,
        'failures': [{'test': test.id(), 'traceback': detail[-12000:]} for test, detail in result.failures],
        'errors': [{'test': test.id(), 'traceback': detail[-12000:]} for test, detail in result.errors],
        'skipped': [{'test': test.id(), 'reason': reason} for test, reason in result.skipped],
        'expected_failures': [{'test': test.id(), 'traceback': detail[-12000:]}
                              for test, detail in result.expectedFailures],
        'unexpected_successes': [test.id() for test in result.unexpectedSuccesses],
    }


def result_report(result, host_platform):
    return report_from_records(records_from_result(result), host_platform)


def _worker_environment(jobs):
    import check
    env = check.environment()
    if jobs > 1:
        # Keep parallel test workers from over-subscribing the machine while prepare() and packaging use full jobs.
        current = env.get('TSUCHI_BUILD_JOBS')
        if current is None or (current.isascii() and current.isdecimal() and int(current) > 2):
            env['TSUCHI_BUILD_JOBS'] = '2'
    return env


def run_worker_unit(unit, out_path, jobs):
    name, tests, count = unit
    started = time.perf_counter()
    command = [sys.executable, str(Path(__file__).resolve()), '--worker', str(out_path), *tests]
    completed = subprocess.run(command, cwd=ROOT, env=_worker_environment(jobs),
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    seconds = time.perf_counter() - started
    raw_output = completed.stdout.decode('utf-8', errors='replace')
    if completed.returncode != 0 or not out_path.is_file():
        return name, seconds, count, None, raw_output
    try:
        data = json.loads(out_path.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return name, seconds, count, None, raw_output
    return name, seconds, count, data, data.get('output', raw_output)


def run_parallel_suite(jobs, stream, names=None, do_prepare=True):
    """Run discovered checks in parallel using check.py's isolation rules, collecting strict results."""
    import check
    out = stream or sys.stdout
    ids, errors = check.load(names or [])
    if errors:
        return {
            'tests_run': 0, 'failures': [],
            'errors': [{'test': 'discovery', 'traceback': '\n'.join(errors)[-12000:]}],
            'skipped': [], 'expected_failures': [], 'unexpected_successes': [],
        }
    if not ids:
        return {
            'tests_run': 0, 'failures': [], 'errors': [],
            'skipped': [], 'expected_failures': [], 'unexpected_successes': [],
        }
    if do_prepare:
        try:
            print(f'prepared the shared builds in {check.prepare():.0f}s', file=out, flush=True)
        except Exception as error:
            print(f'preparing the shared builds failed: {error}', file=out, flush=True)
    try:
        last = json.loads(check.TIMES.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        last = {}
    todo = check.units(ids)
    # Without prior timings (as on a fresh CI runner), launch the heavy TOGETHER groups first so they never land in the tail.
    together_count = sum(1 for group in check.TOGETHER
                         if any(any(t == n or t.startswith(n + '.') for n in group) for t in ids))
    todo = [unit for _, unit in sorted(
        enumerate(todo),
        key=lambda pair: (
            0 if (not last and pair[0] < together_count) else 1,
            -last.get(pair[1][0], float('inf')),
            -pair[1][2],
            pair[1][0],
        ),
    )]
    merged = {
        'tests_run': 0, 'failures': [], 'errors': [],
        'skipped': [], 'expected_failures': [], 'unexpected_successes': [],
    }
    failed_logs = []
    with tempfile.TemporaryDirectory(prefix='tsuchi-ci-') as folder:
        base = Path(folder)
        with ThreadPoolExecutor(max(1, jobs)) as pool:
            running = [pool.submit(run_worker_unit, unit, base / f'worker-{index}.json', jobs)
                       for index, unit in enumerate(todo)]
            for done, future in enumerate(as_completed(running), 1):
                name, seconds, count, data, text = future.result()
                if data is None:
                    merged['errors'].append({'test': f'worker:{name}', 'traceback': text[-12000:]})
                    failed_logs.append((name, text))
                    status = 'FAIL'
                else:
                    merged['tests_run'] += int(data.get('tests_run', 0))
                    for key in ('failures', 'errors', 'skipped', 'expected_failures', 'unexpected_successes'):
                        merged[key].extend(data.get(key, []))
                    unit_bad = bool(data.get('failures') or data.get('errors') or data.get('unexpected_successes'))
                    if unit_bad:
                        failed_logs.append((name, text))
                    status = 'FAIL' if unit_bad else 'ok  '
                print(f'{status} {seconds:6.1f}s  [{done}/{len(todo)}]  {name} ({count})', file=out, flush=True)
    if merged['tests_run'] != len(ids) and not merged['errors']:
        merged['errors'].append({
            'test': 'ci.completeness',
            'traceback': f'Expected {len(ids)} discovered checks to run, but workers reported {merged["tests_run"]}.',
        })
    for name, text in failed_logs:
        print(f'\n{"=" * 70}\n{name}\n{"=" * 70}\n{text}', file=out, flush=True)
    return merged


def run_worker(out_path, tests):
    sys.path.insert(0, str(ROOT / 'tests'))
    buffer = io.StringIO()
    loader = unittest.TestLoader()
    suite = loader.loadTestsFromNames(tests)
    result = unittest.TextTestRunner(stream=buffer, verbosity=2).run(suite)
    payload = records_from_result(result)
    payload['output'] = buffer.getvalue()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(payload), encoding='utf-8')
    return 0


def run_checks(report_path, suite=None, stream=None, jobs=None, names=None, do_prepare=True):
    """Run checks once and write preflight or test results as JSON."""
    started = time.monotonic()
    report = {'format': 1, 'python': platform.python_version(), 'platform': sys.platform,
              'build_jobs': os.environ.get('TSUCHI_BUILD_JOBS'),
              **result_report(unittest.TestResult(), sys.platform)}
    check = preflight()
    report['preflight'] = check
    if check['problems']:
        report['status'] = 'preflight_failed'
        code = 2
        for problem in check['problems']:
            print(problem, file=stream or sys.stderr)
    else:
        try:
            if suite is not None:
                result = unittest.TextTestRunner(stream=stream, verbosity=2).run(suite)
                report.update(result_report(result, sys.platform))
            else:
                workers = max(1, jobs if jobs is not None else (os.cpu_count() or 4))
                records = run_parallel_suite(workers, stream, names=names, do_prepare=do_prepare)
                report.update(report_from_records(records, sys.platform))
            code = 0 if report['status'] == 'passed' else 1
            if report['unexpected_skips']:
                names_text = ', '.join(entry['test'] for entry in report['unexpected_skips'])
                print('CI failed because required checks were skipped: ' + names_text,
                      file=stream or sys.stderr)
            if not report['tests_run']:
                print('CI failed because no checks ran', file=stream or sys.stderr)
        except Exception as error:
            report.update(status='runner_failed', runner_error=type(error).__name__ + ': ' + str(error))
            code = 1
    report['duration_seconds'] = round(time.monotonic() - started, 3)
    report_path = Path(report_path)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2, sort_keys=True) + '\n', encoding='utf-8')
    return code


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--report', type=Path, default=ROOT / 'build/ci/checks.json')
    parser.add_argument('-j', '--jobs', type=int, default=os.cpu_count() or 4,
                        help='worker processes at once (default: one per core)')
    parser.add_argument('--only', nargs='+', help='only run these unittest modules, classes, or tests')
    parser.add_argument('--no-prepare', action='store_true', help='skip preparing shared host builds')
    parser.add_argument('--worker', type=Path, help=argparse.SUPPRESS)
    parser.add_argument('tests', nargs='*', help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if args.worker is not None:
        return run_worker(args.worker, args.tests)
    return run_checks(args.report, jobs=args.jobs, names=args.only, do_prepare=not args.no_prepare)


if __name__ == '__main__':
    sys.exit(main())
