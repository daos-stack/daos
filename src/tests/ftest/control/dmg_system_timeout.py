"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import re

from apricot import TestWithServers
from ClusterShell.NodeSet import NodeSet
from general_utils import get_numeric_list
from server_utils import ServerFailed


class DmgSystemTimeoutTest(TestWithServers):
    """Verify dmg system stop and start when a server does not answer.

    :avocado: recursive
    """

    def resume_server(self, host):
        """Resume daos_server on a host.

        Args:
            host (NodeSet): host on which daos_server was frozen

        Returns:
            list: a list of errors, for use as a cleanup method
        """
        try:
            self.server_managers[0].signal_servers(host, "CONT")
        except ServerFailed as error:
            return [str(error)]
        return []

    def run_failing(self, dmg, operation, **kwargs):
        """Run dmg system stop or start, which must fail, and get the result of each rank.

        Args:
            dmg (DmgCommand): the command to run
            operation (str): stop or start
            kwargs (dict): arguments for the dmg command method

        Returns:
            dict: the result text that dmg printed for each rank
        """
        with dmg.no_exception():
            getattr(dmg, f"system_{operation}")(**kwargs)
        if dmg.result.exit_status == 0:
            self.fail(f"System {operation} succeeded with a server that does not answer")

        results = {}
        for ranks, result in re.findall(
                fr"^\[?([0-9,-]+)\]?\s+{operation}\s+(.*?)\s*$", dmg.result.stdout_text, re.M):
            for rank in get_numeric_list(ranks):
                results[rank] = result
        return results

    def test_unresponsive_server(self):
        """Stop and start report every rank when a server does not answer.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=control,dmg,system_stop,system_start
        :avocado: tags=DmgSystemTimeoutTest,test_unresponsive_server
        """
        timeout = self.params.get("dmg_timeout", "/run/unresponsive_server/*")
        manager = self.server_managers[0]
        dmg = self.get_dmg_command()
        silent_host = NodeSet(self.random.choice(manager.hosts.difference(self.mgmt_svc_replicas)))
        silent_ranks = manager.get_host_ranks(silent_host)
        timed_out = {
            rank: "no answer from server" if rank in silent_ranks else "OK"
            for rank in manager.ranks}

        self.log_step(f"Freeze daos_server on {silent_host}")
        self.register_cleanup(self.resume_server, host=silent_host)
        manager.signal_servers(silent_host, "STOP")

        self.log_step(f"Start the running system with a timeout of {timeout}")
        self.assertEqual(
            timed_out, self.run_failing(dmg, "start", timeout=timeout),
            "Unexpected system start results")

        self.log_step(f"The ranks on {silent_host} are still joined")
        if manager.check_rank_state(silent_ranks, ["joined"]):
            self.fail(f"A rank on {silent_host} did not stay joined")

        self.log_step(f"Stop the system with a timeout of {timeout}")
        self.assertEqual(
            timed_out, self.run_failing(dmg, "stop", timeout=timeout),
            "Unexpected system stop results")

        self.log_step("Start the system without a timeout")
        results = self.run_failing(dmg, "start")
        failed = [rank for rank in manager.ranks if results.get(rank) != "OK"]
        self.assertEqual(silent_ranks, failed, "Unexpected ranks failed to start")

        self.log_step(f"Resume daos_server on {silent_host} and start the system")
        manager.signal_servers(silent_host, "CONT")
        dmg.system_start()
        if manager.check_rank_state(list(manager.ranks), ["joined"]):
            self.fail("A rank had not joined when system start returned")
