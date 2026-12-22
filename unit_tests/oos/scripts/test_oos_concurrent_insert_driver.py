#!/usr/bin/env python3
# Copyright 2016 CUBRID Corporation
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import contextlib
import io
import json
import os
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

import test_oos_concurrent_insert as driver


class DriverChecks(unittest.TestCase):
    def test_exit_zero_error_and_timeout(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            result, _ = driver.command([sys.executable, '-c', "print('ERROR: insert failed')"],
                                       'error', path, time.monotonic() + 10)
            self.assertEqual(result['returncode'], 0)
            self.assertTrue(driver.failed(result))
            self.assertEqual(result['first_error'], 'ERROR: insert failed')
            result, _ = driver.command([sys.executable, '-c', 'import time; time.sleep(10)'],
                                       'timeout', path, time.monotonic() + 0.1)
            self.assertTrue(result['timed_out'])
            self.assertTrue(driver.failed(result))

    def test_fields_require_exactly_one(self):
        self.assertEqual(driver.field(' Oos_num_recs : 10\n', 'Oos_num_recs'), 10)
        for output in ('', ' Oos_num_recs : 10\n Oos_num_recs : 11\n'):
            with self.assertRaises(ValueError):
                driver.field(output, 'Oos_num_recs')

    def test_server_name_and_duplicate_status(self):
        output = ' Server other (rel 11, pid 3)\n Server db (rel 11, pid 4)\n'
        self.assertEqual(driver.server_pid(output, 'db'), 4)
        self.assertIsNone(driver.server_pid(output, 'missing'))
        with self.assertRaises(ValueError):
            driver.server_pid(output + ' Server db (rel 11, pid 5)\n', 'db')

    def test_changed_core_file(self):
        with tempfile.TemporaryDirectory() as temp:
            core = Path(temp) / 'core.1'
            before = driver.snapshot([str(Path(temp) / 'core*')])
            core.write_text('crash')
            after = driver.snapshot([str(Path(temp) / 'core*')])
            self.assertNotEqual(before, after)

    def test_collector_empty_records_and_error(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp)
            good = {'returncode': 0, 'timed_out': False}
            empty = {'returncode': 1, 'timed_out': False}
            with mock.patch.object(driver, 'command', return_value=(empty, 'No coredumps found.\n')):
                self.assertEqual(driver.collector_records(42, time.time(), temp, path, 1), [])
            records = [{'pid': 42, 'exe': str(path / 'bin/cub_server'), 'time': 1},
                       {'pid': 42, 'exe': '/other/cub_server', 'time': 2}]
            with mock.patch.object(driver, 'command', return_value=(good, json.dumps(records))):
                self.assertEqual(driver.collector_records(42, time.time(), temp, path, 1), records[:1])
            with mock.patch.object(driver, 'command', return_value=(empty, 'permission denied')):
                with self.assertRaises(RuntimeError):
                    driver.collector_records(42, time.time(), temp, path, 1)

    def test_verdict_and_cleanup(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'log/coredump').mkdir(parents=True)
            state = {'running': False, 'statuses': 0, 'stopped': False}

            def fake_command(argv, name, output_dir, deadline, source=None):
                result = {'name': name, 'returncode': 0, 'timed_out': False,
                          'stdout': '', 'stderr': '', 'first_error': None}
                if name.startswith('status'):
                    state['statuses'] += 1
                    if state['running']:
                        pid = os.getpid() if name != 'status-final' else os.getppid()
                        return result, f' Server db (rel 11, pid {pid})\n'
                elif name == 'start':
                    state['running'] = True
                elif name == 'stop':
                    state['running'] = False
                    state['stopped'] = True
                elif name.endswith('_verify'):
                    return result, 'total_rows : 2\nmatching_rows : 2\nOos_num_recs : 1\n'
                elif name.endswith('_s0'):
                    (root / 'core.1').write_text('crash')
                    return result, 'AUTOCOMMIT IS ON\n'
                return result, ''

            env = {'CUBRID': str(root), 'CUBRID_DATABASES': str(root)}
            with mock.patch.dict(os.environ, env), mock.patch.object(driver, 'command', fake_command), \
                 mock.patch.object(driver, 'crash_patterns', return_value=([str(root / 'core*')], False)), \
                 mock.patch.object(sys, 'argv', ['driver', 'db', str(root / 'output'),
                                                '--sessions', '1', '--rows', '2', '--rounds', '1']), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                self.assertEqual(driver.main(), 1)
            self.assertTrue(state['stopped'])
            report = json.loads(output.getvalue())
            self.assertEqual({item['assertion'] for item in report['failures']}, {4, 5, 6})
            self.assertTrue((Path(report['output_dir']) / 'summary.json').is_file())

    def test_master_status_and_server_list_parsing(self):
        self.assertTrue(driver.master_not_running('@ cubrid server status\n++ cubrid master is not running.\n'))
        self.assertTrue(driver.master_not_running('@ cubrid server status\n++ cubrid master (이)가 수행되고 있지 않습니다.\n'))
        self.assertTrue(
            driver.master_not_running('@ cubrid server status\n++ cubrid master (\ufffd\ufffd)\ufffd\ufffd \ufffd\ufffd...\n')
        )
        self.assertFalse(driver.master_not_running('@ cubrid server status\n Server other (rel 11, pid 7)\n'))
        self.assertFalse(driver.master_not_running('@ cubrid server status\n HA-Server other (rel 11, pid 7)\n'))
        self.assertEqual(
            driver.running_servers(' Server a (rel 11, pid 3)\n HA-Server b (rel 11, pid 9)\n'),
            [('a', 3), ('b', 9)],
        )
        all_output = (
            ' Server a (rel 11, pid 3)\n'
            ' HA-Server b (rel 11, pid 9)\n'
            ' HA-copylogdb c@host (rel 11, pid 12)\n'
            ' HA-applylogdb d@host (rel 11, pid 15)\n'
            ' Server -driver (rel 11, pid 18)\n'
        )
        self.assertEqual(
            driver.running_master_processes(all_output),
            [('a', 3), ('b', 9), ('c@host', 12), ('d@host', 15), ('-driver', 18)],
        )

    def test_command_pins_en_us_msg_lang(self):
        with tempfile.TemporaryDirectory() as temp, \
             mock.patch.dict(os.environ, {'CUBRID_MSG_LANG': 'ko_KR.euckr'}):
            result, output = driver.command(
                [sys.executable, '-c', "import os; print(os.environ.get('CUBRID_MSG_LANG', ''))"],
                'env',
                Path(temp),
                time.monotonic() + 10,
            )
            self.assertEqual(result['returncode'], 0)
            self.assertEqual(output, 'en_US.utf8\n')

    def _run_master_cleanup_case(
        self,
        master_initially_running,
        other_server_running=False,
        fail_start=False,
        other_server_prefix='Server',
        other_master_processes=None,
        fail_master_processes=False,
    ):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'log/coredump').mkdir(parents=True)
            state = {
                'master_running': master_initially_running,
                'server_running': False,
                'calls': [],
            }

            def fake_command(argv, name, output_dir, deadline, source=None):
                state['calls'].append((name, argv))
                result = {'name': name, 'returncode': 0, 'timed_out': False,
                          'stdout': '', 'stderr': '', 'first_error': None}
                if name == 'status-master-processes':
                    if not state['master_running']:
                        result['returncode'] = 1
                        return result, ''
                    if fail_master_processes:
                        result['returncode'] = 1
                        result['first_error'] = 'ERROR: commdb failed'
                        return result, ''
                    lines = []
                    if state['server_running']:
                        lines.append(f' Server db (rel 11, pid {os.getpid()})')
                    if other_server_running:
                        lines.append(f' {other_server_prefix} otherdb (rel 11, pid 99)')
                    if other_master_processes:
                        lines.extend(other_master_processes)
                    return result, ('\n'.join(lines) + '\n') if lines else ''
                if name.startswith('status'):
                    if not state['master_running']:
                        return result, '@ cubrid server status\n++ cubrid master is not running.\n'
                    lines = ['@ cubrid server status']
                    if state['server_running']:
                        lines.append(f' Server db (rel 11, pid {os.getpid()})')
                    if other_server_running:
                        lines.append(f' {other_server_prefix} otherdb (rel 11, pid 99)')
                    return result, '\n'.join(lines) + '\n'
                if name == 'start':
                    state['master_running'] = True
                    if fail_start:
                        result['returncode'] = 1
                        result['first_error'] = 'ERROR: start failed'
                    else:
                        state['server_running'] = True
                elif name == 'stop':
                    state['server_running'] = False
                elif name == 'stop-master':
                    state['master_running'] = False
                elif name.endswith('_s0'):
                    return result, 'AUTOCOMMIT IS ON\n'
                elif name.endswith('_verify'):
                    return result, 'total_rows : 2\nmatching_rows : 2\nOos_num_recs : 2\n'
                return result, ''

            env = {'CUBRID': str(root), 'CUBRID_DATABASES': str(root)}
            with mock.patch.dict(os.environ, env), mock.patch.object(driver, 'command', fake_command), \
                 mock.patch.object(driver, 'crash_patterns', return_value=([], False)), \
                 mock.patch.object(sys, 'argv', ['driver', 'db', str(root / 'output'),
                                                '--sessions', '1', '--rows', '2', '--rounds', '1']), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                rc = driver.main()
            report = json.loads(output.getvalue())
            summary = json.loads((Path(report['output_dir']) / 'summary.json').read_text())
            return rc, state['calls'], summary

    def test_stops_master_started_by_test(self):
        rc, calls, summary = self._run_master_cleanup_case(master_initially_running=False)
        self.assertEqual(rc, 0)
        self.assertTrue(summary['master_stopped'])
        self.assertIn(('stop-master', ['cub_commdb', '-A']), calls)

    def test_preserves_preexisting_master(self):
        rc, calls, summary = self._run_master_cleanup_case(master_initially_running=True)
        self.assertEqual(rc, 0)
        self.assertNotIn(('stop-master', ['cub_commdb', '-A']), calls)
        self.assertNotIn('master_stopped', summary)

    def test_preserves_master_when_other_server_running(self):
        rc, calls, summary = self._run_master_cleanup_case(
            master_initially_running=False, other_server_running=True)
        self.assertEqual(rc, 0)
        self.assertNotIn(('stop-master', ['cub_commdb', '-A']), calls)
        self.assertNotIn('master_stopped', summary)

    def test_preserves_master_when_other_ha_server_running(self):
        rc, calls, summary = self._run_master_cleanup_case(
            master_initially_running=False,
            other_server_running=True,
            other_server_prefix='HA-Server',
        )
        self.assertEqual(rc, 0)
        self.assertNotIn(('stop-master', ['cub_commdb', '-A']), calls)
        self.assertNotIn('master_stopped', summary)

    def test_stops_master_when_server_start_fails(self):
        rc, calls, summary = self._run_master_cleanup_case(
            master_initially_running=False, fail_start=True)
        self.assertEqual(rc, 1)
        self.assertTrue(summary['master_stopped'])
        self.assertIn(('stop-master', ['cub_commdb', '-A']), calls)

    def test_preserves_master_when_ha_log_utility_running(self):
        for process_line in (
            ' HA-copylogdb otherdb@host (rel 11, pid 101)',
            ' HA-applylogdb otherdb@host (rel 11, pid 102)',
            ' Server -driver (rel 11, pid 103)',
        ):
            with self.subTest(process_line=process_line):
                rc, calls, summary = self._run_master_cleanup_case(
                    master_initially_running=False,
                    other_master_processes=[process_line],
                )
                self.assertEqual(rc, 0)
                self.assertIn(('status-master-processes', ['cub_commdb', '-O']), calls)
                self.assertNotIn(('stop-master', ['cub_commdb', '-A']), calls)
                self.assertNotIn('master_stopped', summary)

    def test_preserves_master_when_commdb_all_status_fails(self):
        rc, calls, summary = self._run_master_cleanup_case(
            master_initially_running=False,
            fail_master_processes=True,
        )
        self.assertEqual(rc, 1)
        self.assertIn(('status-master-processes', ['cub_commdb', '-O']), calls)
        self.assertNotIn(('stop-master', ['cub_commdb', '-A']), calls)
        self.assertNotIn('master_stopped', summary)
        self.assertIn('cleanup', [item['assertion'] for item in summary['failures']])

    def test_master_cleanup_gets_fresh_deadline_after_stop_exhausts_cleanup_deadline(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / 'log/coredump').mkdir(parents=True)
            now = [1000.0]
            state = {'master_running': False, 'server_running': False, 'deadlines': {}}

            def fake_monotonic():
                return now[0]

            def fake_command(argv, name, output_dir, deadline, source=None):
                state['deadlines'][name] = deadline - now[0]
                result = {'name': name, 'returncode': 0, 'timed_out': False,
                          'stdout': '', 'stderr': '', 'first_error': None}
                if name == 'status-stopped' and deadline - now[0] < 1.0:
                    result['timed_out'] = True
                    return result, ''
                if name == 'status-master-processes':
                    return result, ''
                if name.startswith('status'):
                    if not state['master_running']:
                        return result, '@ cubrid server status\n++ cubrid master is not running.\n'
                    lines = ['@ cubrid server status']
                    if state['server_running']:
                        lines.append(f' Server db (rel 11, pid {os.getpid()})')
                    return result, '\n'.join(lines) + '\n'
                if name == 'start':
                    state['master_running'] = True
                    state['server_running'] = True
                elif name == 'stop':
                    now[0] += 40.0
                    state['server_running'] = False
                elif name == 'stop-master':
                    state['master_running'] = False
                elif name.endswith('_s0'):
                    return result, 'AUTOCOMMIT IS ON\n'
                elif name.endswith('_verify'):
                    return result, 'total_rows : 2\nmatching_rows : 2\nOos_num_recs : 2\n'
                return result, ''

            env = {'CUBRID': str(root), 'CUBRID_DATABASES': str(root)}
            with mock.patch.dict(os.environ, env), mock.patch.object(driver, 'command', fake_command), \
                 mock.patch.object(driver, 'crash_patterns', return_value=([], False)), \
                 mock.patch.object(driver.time, 'monotonic', fake_monotonic), \
                 mock.patch.object(sys, 'argv', ['driver', 'db', str(root / 'output'),
                                                '--sessions', '1', '--rows', '2', '--rounds', '1']), \
                 contextlib.redirect_stdout(io.StringIO()) as output:
                rc = driver.main()
            report = json.loads(output.getvalue())
            summary = json.loads((Path(report['output_dir']) / 'summary.json').read_text())
            self.assertEqual(rc, 1)
            self.assertTrue(summary['master_stopped'])
            for step in ('status-stopped-master', 'status-master-processes', 'stop-master', 'status-master-stopped'):
                self.assertIn(step, state['deadlines'])
                self.assertGreaterEqual(state['deadlines'][step], 5.0)


if __name__ == '__main__':
    unittest.main()
