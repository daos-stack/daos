"""
  Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import os

from apricot import TestWithServers
from command_utils_base import EnvironmentVariables
from dfuse_utils import get_dfuse, start_dfuse
from file_utils import distribute_files
from general_utils import get_log_file
from run_utils import run_remote

HARDLINK_SCRIPT = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'hardlink_test.py')


class DfuseHardlink(TestWithServers):
    """Run hardlink tests against DFuse.

    :avocado: recursive
    """

    def run_hardlink(self, il_lib=None):
        """Run the standalone hardlink tests on DFuse.

        Args:
            il_lib (str, optional): Interception library to preload.
        """
        self.log_step('Creating a pool')
        pool = self.get_pool(connect=False)
        for mode in ('relaxed', 'balanced'):
            self.log_step(f'Creating container in {mode} mode')
            container = self.get_container(pool, type='POSIX', mode=mode)

            dfuse = get_dfuse(self, self.hostlist_clients)
            self.log_step('Starting dfuse')
            start_dfuse(self, dfuse, pool, container)

            remote_script = os.path.join(self.test_dir, 'hardlink_test.py')
            self.log_step('Copying hardlink test to clients')
            result = distribute_files(
                self.log, self.hostlist_clients, HARDLINK_SCRIPT, remote_script)
            if not result.passed:
                self.fail(f'Failed to copy hardlink test to {result.failed_hosts}')

            env = EnvironmentVariables()
            env['D_LOG_FILE'] = get_log_file('hardlink_daos.log')
            env['D_LOG_MASK'] = 'WARN,IL=WARN'
            if il_lib is not None:
                env['LD_PRELOAD'] = os.path.join(self.prefix, 'lib64', il_lib)
                env['D_IL_REPORT'] = '2'
            command = env.to_export_str() + f'python3 {remote_script} --verbose'
            command += f' {dfuse.mount_dir.value}'
            self.log_step(f'Running hardlink tests in {mode} mode')
            result = run_remote(self.log, self.hostlist_clients, command)
            if not result.passed:
                variant = il_lib or 'native'
                self.fail(
                    f'{variant} hardlink tests in {mode} mode failed on {result.failed_hosts}')

            self.log_step('Stopping dfuse and destroying container')
            dfuse.stop()
            container.destroy()

    def test_dfuse_hardlink(self):
        """Run the hardlink tests with DFuse caching disabled.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=dfuse
        :avocado: tags=DfuseHardlink,test_dfuse_hardlink
        """
        self.run_hardlink()

    def test_dfuse_hardlink_pil4dfs(self):
        """Run the hardlink tests with PIL4DFS.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=dfuse,pil4dfs
        :avocado: tags=DfuseHardlink,test_dfuse_hardlink_pil4dfs
        """
        self.run_hardlink(il_lib='libpil4dfs.so')

    def test_dfuse_hardlink_ioil(self):
        """Run the hardlink tests with IOIL.

        :avocado: tags=all,full_regression
        :avocado: tags=vm
        :avocado: tags=dfuse,ioil
        :avocado: tags=DfuseHardlink,test_dfuse_hardlink_ioil
        """
        self.run_hardlink(il_lib='libioil.so')
