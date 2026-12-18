"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import os
from shlex import quote

from apricot import TestWithServers
from file_utils import distribute_files
from run_utils import run_remote


class Daos20223(TestWithServers):
    """Test that refused updates cannot corrupt acknowledged writes.

    :avocado: recursive
    """

    # pylint: disable=too-few-public-methods

    def test_refused_update(self):
        """Jira ID: DAOS-20223.

        Compile and run the reproducer on a client against an MD-on-SSD pool.
        It checks every acknowledged write after concurrent conditional updates.

        :avocado: tags=all,hw,medium
        :avocado: tags=rebuild,daos_20223
        :avocado: tags=Daos20223,test_refused_update
        """
        if not self.server_managers[0].manager.job.using_control_metadata:
            self.skipTest("Requires MD-on-SSD storage (--nvme auto_md_on_ssd)")

        self.log_step("Create the pool")
        pool = self.get_pool(connect=False)

        self.log_step("Copy and compile the reproducer on the client")
        source = os.path.join(os.path.dirname(__file__), "daos_20223.c")
        remote_source = os.path.join(self.test_dir, "daos_20223.c")
        executable = os.path.join(self.test_dir, "daos_20223")
        result = distribute_files(self.log, self.hostlist_clients, source, remote_source)
        if not result.passed:
            self.fail(f"Failed to distribute reproducer to {result.failed_hosts}")

        include_dir = os.path.join(self.prefix, "include")
        lib_dir = os.path.join(self.prefix, "lib64")
        command = (
            f"gcc -O2 -I{quote(include_dir)} -L{quote(lib_dir)} -o {quote(executable)} "
            f"{quote(remote_source)} -ldaos -ldaos_common -lgurt -luuid -lpthread"
        )
        result = run_remote(self.log, self.hostlist_clients, command, timeout=120)
        if not result.passed:
            self.fail(f"Failed to compile reproducer on {result.failed_hosts}")

        self.log_step("Run the reproducer and verify acknowledged writes")
        command = f"{quote(executable)} {quote(pool.identifier)}"
        result = run_remote(self.log, self.hostlist_clients, command, timeout=600)
        if not result.passed:
            self.fail(f"Reproducer failed on {result.failed_hosts}")
