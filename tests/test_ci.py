"""Coverage gaps must fail the CI gate, even when unittest accepts a skip."""
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_module  # noqa: E402
import check  # noqa: E402
import ci  # noqa: E402


def named_test(name):
    test = unittest.FunctionTestCase(lambda: None)
    test.id = lambda: name
    return test


class CIRunner(unittest.TestCase):
    def test_canonical_entrypoint_routes_ci_arguments_and_exit_status(self):
        with patch.object(ci, 'main', return_value=2) as strict, \
                patch.object(check.subprocess, 'run') as discovery:
            code = check.main(['--ci', '--report', 'build/ci/custom.json'])
        self.assertEqual(code, 2)
        strict.assert_called_once_with(['--report', 'build/ci/custom.json'])
        discovery.assert_not_called()

    def test_serial_keeps_original_full_discovery_command(self):
        with patch.object(check.subprocess, 'run') as discovery, patch.object(ci, 'main') as strict:
            discovery.return_value.returncode = 7
            code = check.main(['--serial'])
        self.assertEqual(code, 7)
        discovery.assert_called_once_with([sys.executable, '-m', 'unittest', 'discover',
                                          '-s', 'tests', '-p', 'test_*.py', '-v'], cwd=check.ROOT)
        strict.assert_not_called()

    def test_canonical_default_runs_every_check_side_by_side(self):
        with patch.object(check, 'side_by_side', return_value=3) as parallel, patch.object(ci, 'main') as strict:
            self.assertEqual(check.main([]), 3)
            self.assertEqual(check.main(['-j', '2', 'test_ci']), 3)
        self.assertEqual(parallel.call_args_list[0].args, ([], os.cpu_count() or 4))
        self.assertEqual(parallel.call_args_list[1].args, (['test_ci'], 2))
        strict.assert_not_called()

    def test_tests_that_write_the_same_files_share_one_process(self):
        group = ['mod_b', 'mod_a.Class.test_two', 'mod_c.Class']
        ids = ['mod_a.Class.test_one', 'mod_a.Class.test_two', 'mod_b.Kind.test_x', 'mod_c.Class.test_y',
               'mod_c.Other.test_z', 'mod_c.Third.test_u', 'mod_d.Alone.test_w', 'mod_d.Second.test_v']
        with patch.object(check, 'TOGETHER', [group]), patch.object(check, 'BY_CLASS', ('mod_d',)):
            units = check.units(ids)
        self.assertEqual(units[0], ('mod_b and 2 more', ['mod_b.Kind.test_x', 'mod_a.Class.test_two', 'mod_c.Class.test_y'], 3))
        # The rest of a module stays in one process, as its classes may share a folder; BY_CLASS splits a module by class.
        self.assertEqual(units[1:], [('mod_a', ['mod_a.Class.test_one'], 1), ('mod_c', ['mod_c.Other.test_z', 'mod_c.Third.test_u'], 2),
                                     ('mod_d.Alone', ['mod_d.Alone.test_w'], 1), ('mod_d.Second', ['mod_d.Second.test_v'], 1)])

    def test_every_name_kept_together_is_a_test_there_is(self):
        """A test renamed away from TOGETHER would quietly run beside what it shares files with."""
        ids, errors = check.load([])
        self.assertEqual(errors, [])
        for names in check.TOGETHER:
            for name in names:
                with self.subTest(name=name):
                    self.assertTrue(any(test == name or test.startswith(name + '.') for test in ids), name)

    def test_unexpected_skip_fails_despite_unittest_success(self):
        result = unittest.TestResult()
        result.testsRun = 1
        result.addSkip(named_test('required.arm64'), 'no emulator')
        self.assertTrue(result.wasSuccessful())
        report = ci.result_report(result, 'win32')
        self.assertEqual(report['status'], 'failed')
        self.assertEqual(report['unexpected_skips'][0]['test'], 'required.arm64')

    def test_platform_skip_requires_exact_test_and_reason(self):
        for host, name, reason, wanted in (
                ('linux', ci.TLS_TEST, ci.TLS_SKIP_REASON, 'passed'),
                ('win32', ci.TLS_TEST, ci.TLS_SKIP_REASON, 'failed'),
                ('linux', ci.TLS_TEST, 'new unexplained failure', 'failed'),
                ('linux', 'other.test', ci.TLS_SKIP_REASON, 'failed')):
            with self.subTest(host=host, name=name, reason=reason):
                result = unittest.TestResult()
                result.testsRun = 1
                result.addSkip(named_test(name), reason)
                self.assertEqual(ci.result_report(result, host)['status'], wanted)

    def test_empty_suite_is_not_a_passing_check(self):
        self.assertEqual(ci.result_report(unittest.TestResult(), 'win32')['status'], 'failed')

    def test_test_errors_are_reported_as_failures(self):
        result = unittest.TestResult()
        result.testsRun = 1
        result.errors.append((named_test('required.test'), 'trace'))
        report = ci.result_report(result, 'win32')
        self.assertEqual(report['status'], 'failed')
        self.assertEqual(report['errors'], [{'test': 'required.test', 'traceback': 'trace'}])

    def test_preflight_failure_writes_report_without_running_suite(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'ci/checks.json'
            suite = unittest.TestSuite([named_test('unused')])
            with patch.object(ci, 'preflight', return_value={'problems': ['missing tool']}), \
                    patch.object(unittest.TextTestRunner, 'run') as runner:
                code = ci.run_checks(path, suite, io.StringIO())
            runner.assert_not_called()
            self.assertEqual(code, 2)
            self.assertEqual(json.loads(path.read_text(encoding='utf-8'))['status'], 'preflight_failed')

    def test_success_writes_result_and_returns_zero(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'checks.json'
            with patch.object(ci, 'preflight', return_value={'problems': []}):
                code = ci.run_checks(path, unittest.TestSuite([named_test('required.test')]), io.StringIO())
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual((code, report['status'], report['tests_run']), (0, 'passed', 1))

    def test_skipped_check_returns_failure_and_records_why(self):
        def skip():
            raise unittest.SkipTest('missing required emulator')

        check = unittest.FunctionTestCase(skip)
        with tempfile.TemporaryDirectory() as folder:
            path, stream = Path(folder) / 'checks.json', io.StringIO()
            with patch.object(ci, 'preflight', return_value={'problems': []}):
                code = ci.run_checks(path, unittest.TestSuite([check]), stream)
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual(code, 1)
            self.assertEqual(report['unexpected_skips'][0]['reason'], 'missing required emulator')
            self.assertIn('CI failed because required checks were skipped', stream.getvalue())

    def test_preflight_rejects_missing_compilers_and_python_dependencies(self):
        with patch.object(ci.shutil, 'which', return_value=None), \
                patch.object(ci.importlib, 'import_module', side_effect=ImportError('missing')), \
                patch.object(ci, 'find_openssl', return_value=None), \
                patch.dict(os.environ, {'TSUCHI_BUILD_JOBS': '0'}):
            report = ci.preflight()
        problems = '\n'.join(report['problems'])
        for required in ('clang is required', 'clang++ is required', 'ld.lld is required',
                         'PyYAML is required', 'unicorn is required', 'TSUCHI_BUILD_JOBS'):
            self.assertIn(required, problems)

    def test_windows_preflight_accepts_the_shared_openssl_resolver(self):
        completed = ci.subprocess.CompletedProcess([], 0, stdout='tool version\n', stderr='')
        with patch.object(ci.sys, 'platform', 'win32'), \
                patch.object(ci.shutil, 'which', side_effect=lambda name: name if name != 'git' else None), \
                patch.object(ci.importlib, 'import_module'), \
                patch.object(ci.importlib.metadata, 'version', return_value='pinned'), \
                patch.object(ci.subprocess, 'run', return_value=completed), \
                patch.object(ci, 'find_openssl', return_value=Path('chosen-openssl.exe')) as resolver, \
                patch.dict(os.environ, {'TSUCHI_BUILD_JOBS': '2'}):
            report = ci.preflight()
        resolver.assert_called_once_with()
        self.assertEqual(report['problems'], [])
        self.assertEqual(report['tools']['openssl'], 'tool version')

    def test_build_jobs_override_is_positive_and_default_stays_available(self):
        with patch.dict(os.environ, {'TSUCHI_BUILD_JOBS': '2'}):
            self.assertEqual(build_module.build_jobs(), 2)
        with patch.dict(os.environ, {}, clear=True), patch.object(build_module.os, 'cpu_count', return_value=6):
            self.assertEqual(build_module.build_jobs(), 6)
        for value in ('', '0', '-1', 'two', '2.5'):
            with self.subTest(value=value), patch.dict(os.environ, {'TSUCHI_BUILD_JOBS': value}):
                with self.assertRaisesRegex(ValueError, 'positive integer'):
                    build_module.build_jobs()

    def test_parallel_ci_merges_worker_results_and_fails_on_crash_or_skip(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'checks.json'
            stream = io.StringIO()
            fake_ids = ['mod_a.C.test_one', 'mod_b.C.test_two']
            fake_units = [('mod_a', ['mod_a.C.test_one'], 1), ('mod_b', ['mod_b.C.test_two'], 1)]

            def ok_worker(unit, out_path, jobs):
                name, tests, count = unit
                return name, 0.1, count, {
                    'tests_run': count, 'failures': [], 'errors': [], 'skipped': [],
                    'expected_failures': [], 'unexpected_successes': [], 'output': '',
                }, ''

            with patch.object(ci, 'preflight', return_value={'problems': []}), \
                    patch.object(check, 'load', return_value=(fake_ids, [])), \
                    patch.object(check, 'prepare', return_value=0.0), \
                    patch.object(check, 'units', return_value=fake_units), \
                    patch.object(ci, 'run_worker_unit', side_effect=ok_worker):
                code = ci.run_checks(path, stream=stream, jobs=2)
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual((code, report['status'], report['tests_run']), (0, 'passed', 2))

            def crashed_worker(unit, out_path, jobs):
                name, tests, count = unit
                if name == 'mod_b':
                    return name, 0.1, count, None, 'segmentation fault'
                return ok_worker(unit, out_path, jobs)

            with patch.object(ci, 'preflight', return_value={'problems': []}), \
                    patch.object(check, 'load', return_value=(fake_ids, [])), \
                    patch.object(check, 'prepare', return_value=0.0), \
                    patch.object(check, 'units', return_value=fake_units), \
                    patch.object(ci, 'run_worker_unit', side_effect=crashed_worker):
                code = ci.run_checks(path, stream=io.StringIO(), jobs=2)
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual(code, 1)
            self.assertEqual(report['status'], 'failed')
            self.assertEqual(report['errors'][0]['test'], 'worker:mod_b')

            def skipping_worker(unit, out_path, jobs):
                name, tests, count = unit
                if name == 'mod_a':
                    return name, 0.1, count, {
                        'tests_run': 1, 'failures': [], 'errors': [],
                        'skipped': [{'test': 'mod_a.C.test_one', 'reason': 'missing tool'}],
                        'expected_failures': [], 'unexpected_successes': [], 'output': '',
                    }, ''
                return ok_worker(unit, out_path, jobs)

            with patch.object(ci, 'preflight', return_value={'problems': []}), \
                    patch.object(check, 'load', return_value=(fake_ids, [])), \
                    patch.object(check, 'prepare', return_value=0.0), \
                    patch.object(check, 'units', return_value=fake_units), \
                    patch.object(ci, 'run_worker_unit', side_effect=skipping_worker):
                code = ci.run_checks(path, stream=io.StringIO(), jobs=2)
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual(code, 1)
            self.assertEqual(report['status'], 'failed')
            self.assertEqual(report['unexpected_skips'][0]['test'], 'mod_a.C.test_one')

    def test_parallel_ci_fails_when_worker_runs_fewer_tests_than_discovered(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'checks.json'
            fake_ids = ['mod_a.C.test_one', 'mod_a.C.test_two']
            fake_units = [('mod_a', fake_ids, 2)]

            def short_worker(unit, out_path, jobs):
                return 'mod_a', 0.1, 2, {
                    'tests_run': 1, 'failures': [], 'errors': [], 'skipped': [],
                    'expected_failures': [], 'unexpected_successes': [], 'output': '',
                }, ''

            with patch.object(ci, 'preflight', return_value={'problems': []}), \
                    patch.object(check, 'load', return_value=(fake_ids, [])), \
                    patch.object(check, 'prepare', return_value=0.0), \
                    patch.object(check, 'units', return_value=fake_units), \
                    patch.object(ci, 'run_worker_unit', side_effect=short_worker):
                code = ci.run_checks(path, stream=io.StringIO(), jobs=2)
            report = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual(code, 1)
            self.assertEqual(report['status'], 'failed')
            self.assertEqual(report['errors'][0]['test'], 'ci.completeness')

    def test_only_and_no_prepare_filter_parallel_ci(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'checks.json'
            fake_ids = ['test_host_tools.HostTools.test_one']
            fake_units = [('test_host_tools', fake_ids, 1)]

            def ok_worker(unit, out_path, jobs):
                return unit[0], 0.1, unit[2], {
                    'tests_run': 1, 'failures': [], 'errors': [], 'skipped': [],
                    'expected_failures': [], 'unexpected_successes': [], 'output': '',
                }, ''

            with patch.object(ci, 'preflight', return_value={'problems': []}), \
                    patch.object(check, 'load', return_value=(fake_ids, [])) as load_mock, \
                    patch.object(check, 'prepare') as prep_mock, \
                    patch.object(check, 'units', return_value=fake_units), \
                    patch.object(ci, 'run_worker_unit', side_effect=ok_worker):
                code = ci.main(['--report', str(path), '--only', 'test_host_tools', '--no-prepare'])
            self.assertEqual(code, 0)
            load_mock.assert_called_once_with(['test_host_tools'])
            prep_mock.assert_not_called()

    def test_compiler_wrapper_wraps_only_single_object_clang_compiles(self):
        import object_cache
        with patch.dict(os.environ, {'TSUCHI_CC_WRAPPER': 'sccache'}), \
                patch.object(object_cache.shutil, 'which', return_value='/usr/bin/sccache'):
            self.assertEqual(object_cache.wrap_compile(['clang++', '-c', 'a.cpp', '-o', 'a.o']),
                             ['/usr/bin/sccache', 'clang++', '-c', 'a.cpp', '-o', 'a.o'])
            self.assertEqual(object_cache.wrap_compile(['clang++', 'a.o', '-o', 'a.exe']),
                             ['clang++', 'a.o', '-o', 'a.exe'])
            self.assertEqual(object_cache.wrap_compile(['python', '-c', 'print(1)']),
                             ['python', '-c', 'print(1)'])
