"""
  (C) Copyright 2023-2024 Intel Corporation.
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from types import SimpleNamespace
from unittest.mock import Mock, patch

from apricot import TestWithoutServers
from ClusterShell.NodeSet import NodeSet
from data_utils import dict_extract_values, dict_subtract, list_flatten, list_stats, list_unique
from host_utils import get_local_host
from run_utils import ResultData, run_local, run_remote
from util import storage_utils


class HarnessNvmeUnitTest(TestWithoutServers):
    """Harness unit tests for NVMe utilities.

    :avocado: recursive
    """

    def test_harness_unit_nvme_selection(self):
        """Verify direct NVMe and VMD selection excludes unrelated devices.

        :avocado: tags=all,vm,harness,nvme_utils
        :avocado: tags=HarnessNvmeUnitTest,test_harness_unit_nvme_selection
        """
        hosts = NodeSet('server[1-2]')
        paths = [
            '/sys/devices/pci0000:00/0000:01:00.0',
            '/sys/devices/pci0000:85/0000:85:05.5/pci10004:00/10004:05:00.0',
            '/sys/devices/pci0000:ae/0000:ae:05.5/pci10002:00/10002:01:00.0']
        result = SimpleNamespace(
            passed=True, output=[SimpleNamespace(hosts=hosts, stdout=paths)])
        with patch.object(storage_utils, 'run_remote', return_value=result):
            recorded = storage_utils.record_nvme_devices(
                self.log, hosts, ['0000:01:00.0', '0000:85:05.5'])
        self.assertEqual(recorded, {
            'server1': {'0000:01:00.0', '10004:05:00.0'},
            'server2': {'0000:01:00.0', '10004:05:00.0'}})

    def test_harness_unit_nvme_no_selection(self):
        """Verify tests without PCI storage or server hosts do not record NVMe devices.

        :avocado: tags=all,vm,harness,nvme_utils
        :avocado: tags=HarnessNvmeUnitTest,test_harness_unit_nvme_no_selection
        """
        with patch.object(storage_utils, 'run_remote') as remote:
            self.assertEqual(
                storage_utils.record_nvme_devices(self.log, NodeSet('server1'), []), {})
            self.assertEqual(
                storage_utils.record_nvme_devices(self.log, NodeSet(), ['0000:01:00.0']), {})
        remote.assert_not_called()

    def test_harness_unit_nvme_missing_selected(self):
        """Verify only disappearance of selected NVMe devices triggers diagnostics.

        :avocado: tags=all,vm,harness,nvme_utils
        :avocado: tags=HarnessNvmeUnitTest,test_harness_unit_nvme_missing_selected
        """
        hosts = NodeSet('server1')
        paths = [
            '/sys/devices/pci0000:85/0000:85:05.5/pci10004:00/10004:05:00.0',
            '/sys/devices/pci0000:ae/0000:ae:05.5/pci10002:00/10002:01:00.0']
        before = SimpleNamespace(
            passed=True, output=[SimpleNamespace(hosts=hosts, stdout=paths)])
        with patch.object(storage_utils, 'run_remote', return_value=before):
            recorded = storage_utils.record_nvme_devices(self.log, hosts, ['0000:85:05.5'])

        for current, expected in (
                (['10004:05:00.0', '10002:01:00.0'], {}),
                (['10004:05:00.0'], {}),
                (['10002:01:00.0'], {'server1': {'10004:05:00.0'}})):
            logger = Mock()
            after = SimpleNamespace(
                passed=True, output=[SimpleNamespace(hosts=hosts, stdout=current)])
            with patch.object(storage_utils, 'FORCE_NVME_FAILURE', False), \
                    patch.object(storage_utils, 'run_remote', return_value=after) as remote:
                self.assertEqual(
                    storage_utils.report_missing_nvme_devices(logger, hosts, recorded), expected)
            self.assertEqual(logger.error.call_count, bool(expected))
            self.assertEqual(remote.call_count, 2 if expected else 1)
            if expected:
                self.assertEqual(remote.call_args.args[1], hosts)
                self.assertEqual(
                    remote.call_args.args[2],
                    storage_utils.get_nvme_diagnostics_command('missing NVMe devices'))

    def test_harness_unit_nvme_detection_failure(self):
        """Verify detection failures are not recorded as missing devices.

        :avocado: tags=all,vm,harness,nvme_utils
        :avocado: tags=HarnessNvmeUnitTest,test_harness_unit_nvme_detection_failure
        """
        logger = Mock()
        result = Mock(passed=False)
        with patch.object(storage_utils, 'run_remote', return_value=result), \
                self.assertRaises(storage_utils.StorageException):
            storage_utils.record_nvme_devices(logger, NodeSet('server1'), ['0000:01:00.0'])
        logger.error.assert_called_once()
        result.log_output.assert_called_once_with(logger)


class HarnessUnitTest(TestWithoutServers):
    """Harness unit tests for utilities.

    :avocado: recursive
    """

    def _verify_command_result(self, result, passed, expected, timeout, homogeneous, passed_hosts,
                               failed_hosts, all_stdout, all_stderr, join_stdout, join_stderr):
        # pylint: disable=too-many-arguments
        """Verify a CommandResult object.

        Args:
            result (CommandResult): object to verify
            passed (bool): expected passed command state
            expected (list): expected list of ResultData objects
            timeout (bool): expected command timeout state
            homogeneous (bool): expected homogeneous command output state
            passed_hosts (NodeSet): expected set of hosts on which the command passed
            failed_hosts (NodeSet): expected set of hosts on which the command failed
            all_stdout (dict): expected stdout str per host key
            all_stderr (dict): expected stderr str per host key
            join_stdout (str): expected all stdout joined into one string
            join_stderr (str): expected all stderr joined into one string
        """
        self.assertEqual(passed, result.passed, 'Incorrect CommandResult.passed')
        self.assertEqual(len(expected), len(result.output), 'Incorrect CommandResult.output count')
        sorted_output = sorted(result.output)
        for index, expect in enumerate(sorted(expected)):
            actual = sorted_output[index]
            for key in ('command', 'returncode', 'hosts', 'stdout', 'stderr', 'timeout'):
                self.assertEqual(
                    getattr(expect, key), getattr(actual, key), f'Incorrect ResultData.{key}')
        self.assertEqual(timeout, result.timeout, 'Incorrect CommandResult.timeout')
        self.assertEqual(homogeneous, result.homogeneous, 'Incorrect CommandResult.homogeneous')
        self.assertEqual(passed_hosts, result.passed_hosts, 'Incorrect CommandResult.passed_hosts')
        self.assertEqual(failed_hosts, result.failed_hosts, 'Incorrect CommandResult.failed_hosts')
        self.assertEqual(all_stdout, result.all_stdout, 'Incorrect CommandResult.all_stdout')
        self.assertEqual(all_stderr, result.all_stderr, 'Incorrect CommandResult.all_stderr')
        self.assertEqual(join_stdout, result.joined_stdout, 'Incorrect CommandResult.joined_stdout')
        self.assertEqual(join_stderr, result.joined_stderr, 'Incorrect CommandResult.joined_stderr')

    def test_harness_unit_list_unique(self):
        """Verify list_unique().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,dict_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_list_unique
        """
        self.log_step('Verify list_unique()')
        self.assertEqual(
            list_unique([1, 2, 3]),
            [1, 2, 3])
        self.assertEqual(
            list_unique([1, 2, 3, 3]),
            [1, 2, 3])
        self.assertEqual(
            list_unique([1, 2, {}]),
            [1, 2, {}])
        self.assertEqual(
            list_unique([{}, {}]),
            [{}])
        self.assertEqual(
            list_unique([{0: 1}, {2: 3}, {2: 3}]),
            [{0: 1}, {2: 3}])
        self.log_step('Unit Test Passed')

    def test_harness_unit_list_flatten(self):
        """Verify list_flatten().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,dict_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_list_flatten
        """
        self.log_step('Verify list_flatten()')
        self.assertEqual(
            list_flatten([1, 2, 3]),
            [1, 2, 3])
        self.assertEqual(
            list_flatten([[1, 2], 3]),
            [1, 2, 3])
        self.assertEqual(
            list_flatten([[1, 2], [3]]),
            [1, 2, 3])
        self.assertEqual(
            list_flatten((1, 2, 3)),
            [1, 2, 3])
        self.assertEqual(
            list_flatten(((1, 2), 3)),
            [1, 2, 3])
        self.assertEqual(
            list_flatten(((1, 2), (3,))),
            [1, 2, 3])
        self.assertEqual(
            list_flatten([1, 2, 3, {'foo': 'bar'}]),
            [1, 2, 3, {'foo': 'bar'}])
        self.log_step('Unit Test Passed')

    def test_harness_unit_list_stats(self):
        """Verify list_stats().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,dict_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_list_stats
        """
        self.log_step('Verify list_stats()')
        self.assertEqual(
            list_stats([100, 200]),
            {
                'mean': 150,
                'min': 100,
                'max': 200
            })
        self.assertEqual(
            list_stats([-100, 200]),
            {
                'mean': 50,
                'min': -100,
                'max': 200
            })
        self.log_step('Unit Test Passed')

    def test_harness_unit_dict_extract_values(self):
        """Verify dict_extract_values().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,dict_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_dict_extract_values
        """
        self.log_step('Verify dict_extract_values()')
        dict1 = {
            'key1': {
                'key1.1': {
                    'val1': 100,
                    'foo': 1000
                }
            },
            'key2': {
                'key2.1': {
                    'val1': 200
                },
                'foo': 2000
            }
        }
        self.assertEqual(
            dict_extract_values(dict1, ['val1']),
            [100, 200])
        self.assertEqual(
            dict_extract_values(dict1, ['*', 'val1']),
            [100, 200])
        self.assertEqual(
            dict_extract_values(dict1, ['*', '*', 'val1']),
            [100, 200])
        self.assertEqual(
            dict_extract_values(dict1, ['key1', '*', 'val1']),
            [100])
        self.assertEqual(
            dict_extract_values(dict1, ['*', 'key1.1', 'val1']),
            [100])
        self.assertEqual(
            dict_extract_values(dict1, ['key1', 'key1.1', 'val1']),
            [100])
        self.assertEqual(
            dict_extract_values(dict1, ['key1.1', 'val1']),
            [100])
        self.assertEqual(
            dict_extract_values(dict1, ['key1', 'val1']),
            [])
        self.assertEqual(
            dict_extract_values(dict1, ['foo']),
            [1000, 2000])

        dict2 = {
            'a': {
                'b': {
                    'a': 0
                }
            }
        }
        self.assertEqual(
            dict_extract_values(dict2, ['a']),
            [{'b': {'a': 0}}, 0])
        self.log_step('Unit Test Passed')

    def test_harness_unit_dict_subtract(self):
        """Verify dict_subtract().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,dict_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_dict_subtract
        """
        self.log_step('Verify dict_subtract()')
        dict1 = {
            'key1': {
                'key2': {
                    'val1': 1000,
                    'val2': 2000
                }
            }
        }
        dict2 = {
            'key1': {
                'key2': {
                    'val1': 100,
                    'val2': 200
                }
            }
        }
        self.assertEqual(
            dict_subtract(dict1, dict2),
            {
                'key1': {
                    'key2': {
                        'val1': 900,
                        'val2': 1800
                    }
                }
            })
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_local(self):
        """Verify run_local().

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_local
        """
        host = get_local_host()
        command = 'uname -o'
        self.log_step('Verify run_local()')
        self._verify_command_result(
            result=run_local(self.log, command),
            passed=True,
            expected=[ResultData(command, 0, host, ['GNU/Linux'], [], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=host,
            failed_hosts=NodeSet(),
            all_stdout={str(host): 'GNU/Linux'},
            all_stderr={str(host): ''},
            join_stdout='GNU/Linux',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_local_separated(self):
        """Verify run_local() with separate stdout and stderr.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_local_separated
        """
        host = get_local_host()
        command = 'echo stdout; echo stderr 1>&2'
        self.log_step('Verify run_local() w/ no stdout')
        self._verify_command_result(
            result=run_local(self.log, command, stderr=True),
            passed=True,
            expected=[ResultData(command, 0, host, ['stdout'], ['stderr'], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=host,
            failed_hosts=NodeSet(),
            all_stdout={str(host): 'stdout'},
            all_stderr={str(host): 'stderr'},
            join_stdout='stdout',
            join_stderr='stderr',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_local_no_stdout(self):
        """Verify run_local() with no stdout.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_local_no_stdout
        """
        host = get_local_host()
        command = 'echo stderr 1>&2'
        self.log_step('Verify run_local() w/ no stdout')
        self._verify_command_result(
            result=run_local(self.log, command, stderr=True),
            passed=True,
            expected=[ResultData(command, 0, host, [], ['stderr'], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=host,
            failed_hosts=NodeSet(),
            all_stdout={str(host): ''},
            all_stderr={str(host): 'stderr'},
            join_stdout='',
            join_stderr='stderr',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_local_failure(self):
        """Verify run_local() with a failure.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_local_failure
        """
        host = get_local_host()
        command = 'echo fail; exit 1'
        self.log_step('Verify run_local() w/ a failure')
        self._verify_command_result(
            result=run_local(self.log, command),
            passed=False,
            expected=[ResultData(command, 1, host, ['fail'], [], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=NodeSet(),
            failed_hosts=host,
            all_stdout={str(host): 'fail'},
            all_stderr={str(host): ''},
            join_stdout='fail',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_local_timeout(self):
        """Verify run_local() with a timeout.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_local_timeout
        """
        host = get_local_host()
        command = 'echo wait; sleep 5'
        self.log_step('Verify run_local() w/ a timeout')
        self._verify_command_result(
            result=run_local(self.log, command, True, 2),
            passed=False,
            expected=[ResultData(command, 124, host, ['wait'], [], True)],
            timeout=True,
            homogeneous=True,
            passed_hosts=NodeSet(),
            failed_hosts=host,
            all_stdout={str(host): 'wait'},
            all_stderr={str(host): ''},
            join_stdout='wait',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_single(self):
        """Verify run_remote() with a single host.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_single
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = 'uname -o'
        self.log_step('Verify run_remote() w/ single host')
        self._verify_command_result(
            result=run_remote(self.log, NodeSet(hosts[0]), command),
            passed=True,
            expected=[ResultData(command, 0, NodeSet(hosts[0]), ['GNU/Linux'], [], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=NodeSet(hosts[0]),
            failed_hosts=NodeSet(),
            all_stdout={hosts[0]: 'GNU/Linux'},
            all_stderr={hosts[0]: ''},
            join_stdout='GNU/Linux',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_homogeneous(self):
        """Verify run_remote() with homogeneous output.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_homogeneous
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = 'uname -o'
        self.log_step('Verify run_remote() w/ homogeneous output')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command),
            passed=True,
            expected=[ResultData(command, 0, hosts, ['GNU/Linux'], [], False)],
            timeout=False,
            homogeneous=True,
            passed_hosts=hosts,
            failed_hosts=NodeSet(),
            all_stdout={str(hosts): 'GNU/Linux'},
            all_stderr={str(hosts): ''},
            join_stdout='GNU/Linux',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_heterogeneous(self):
        """Verify run_remote() with heterogeneous output.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_heterogeneous
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = 'hostname -s'
        self.log_step('Verify run_remote() w/ heterogeneous output')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command),
            passed=True,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), [hosts[0]], [], False),
                ResultData(command, 0, NodeSet(hosts[1]), [hosts[1]], [], False),
            ],
            timeout=False,
            homogeneous=False,
            passed_hosts=hosts,
            failed_hosts=NodeSet(),
            all_stdout={
                hosts[0]: hosts[0],
                hosts[1]: hosts[1]
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: ''
            },
            join_stdout='\n'.join(hosts),
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_combined(self):
        """Verify run_remote() with combined stdout and stderr.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_combined
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = f'echo stdout; if [ $(hostname -s) == \'{hosts[1]}\' ]; then echo stderr 1>&2; fi'
        self.log_step('Verify run_remote() w/ separated stdout and stderr')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command, stderr=False),
            passed=True,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), ['stdout'], [], False),
                ResultData(command, 0, NodeSet(hosts[1]), ['stdout', 'stderr'], [], False),
            ],
            timeout=False,
            homogeneous=False,
            passed_hosts=hosts,
            failed_hosts=NodeSet(),
            all_stdout={
                hosts[0]: 'stdout',
                hosts[1]: 'stdout\nstderr'
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: ''
            },
            join_stdout='stdout\nstdout\nstderr',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_separated(self):
        """Verify run_remote() with separated stdout and stderr.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_separated
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = f'echo stdout; if [ $(hostname -s) == \'{hosts[1]}\' ]; then echo stderr 1>&2; fi'
        self.log_step('Verify run_remote() w/ separated stdout and stderr')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command, stderr=True),
            passed=True,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), ['stdout'], [], False),
                ResultData(command, 0, NodeSet(hosts[1]), ['stdout'], ['stderr'], False),
            ],
            timeout=False,
            homogeneous=False,
            passed_hosts=hosts,
            failed_hosts=NodeSet(),
            all_stdout={
                hosts[0]: 'stdout',
                hosts[1]: 'stdout'
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: 'stderr'
            },
            join_stdout='stdout\nstdout',
            join_stderr='stderr',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_no_stdout(self):
        """Verify run_remote() with no stdout.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_no_stdout
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = f'if [ $(hostname -s) == \'{hosts[1]}\' ]; then echo stderr 1>&2; fi'
        self.log_step('Verify run_remote() w/ no stdout')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command, stderr=True),
            passed=True,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), [], [], False),
                ResultData(command, 0, NodeSet(hosts[1]), [], ['stderr'], False),
            ],
            timeout=False,
            homogeneous=False,
            passed_hosts=hosts,
            failed_hosts=NodeSet(),
            all_stdout={
                hosts[0]: '',
                hosts[1]: ''
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: 'stderr'
            },
            join_stdout='',
            join_stderr='stderr',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_failure(self):
        """Verify run_remote() with a failure.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_failure
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = f'if [ $(hostname -s) == \'{hosts[1]}\' ]; then echo fail; exit 1; fi; echo pass'
        self.log_step('Verify run_remote() w/ a failure')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command, stderr=True),
            passed=False,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), ['pass'], [], False),
                ResultData(command, 1, NodeSet(hosts[1]), ['fail'], [], False),
            ],
            timeout=False,
            homogeneous=False,
            passed_hosts=NodeSet(hosts[0]),
            failed_hosts=NodeSet(hosts[1]),
            all_stdout={
                hosts[0]: 'pass',
                hosts[1]: 'fail'
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: ''
            },
            join_stdout='pass\nfail',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')

    def test_harness_unit_run_remote_timeout(self):
        """Verify run_remote() with a timeout.

        :avocado: tags=all
        :avocado: tags=vm
        :avocado: tags=harness,run_utils
        :avocado: tags=HarnessUnitTest,test_harness_unit_run_remote_timeout
        """
        hosts = self.get_hosts_from_yaml('test_clients', 'partition', 'reservation', '/run/hosts/*')
        command = f'if [ $(hostname -s) == \'{hosts[1]}\' ]; then echo wait; sleep 5; fi; echo pass'
        self.log_step('Verify run_remote() w/ a timeout')
        self._verify_command_result(
            result=run_remote(self.log, hosts, command, stderr=True, timeout=2),
            passed=False,
            expected=[
                ResultData(command, 0, NodeSet(hosts[0]), ['pass'], [], False),
                ResultData(command, 124, NodeSet(hosts[1]), ['wait'], [], True),
            ],
            timeout=True,
            homogeneous=False,
            passed_hosts=NodeSet(hosts[0]),
            failed_hosts=NodeSet(hosts[1]),
            all_stdout={
                hosts[0]: 'pass',
                hosts[1]: 'wait'
            },
            all_stderr={
                hosts[0]: '',
                hosts[1]: ''
            },
            join_stdout='pass\nwait',
            join_stderr='',
        )
        self.log_step('Unit Test Passed')
