"""
  (C) Copyright 2020-2022 Intel Corporation.
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import time

from apricot import TestWithServers
from ClusterShell.NodeSet import NodeSet
from exception_utils import CommandFailure
from server_utils_base import ServerFailed


class ControlTestBase(TestWithServers):
    """Defines common methods for control tests.
    :avocado: recursive
    """

    def __init__(self, *args, **kwargs):
        """Initialize a ControlTestBase object."""
        super().__init__(*args, **kwargs)
        self.dmg = None

    def setUp(self):
        """Set up each test case."""
        super().setUp()
        self.dmg = self.get_dmg_command()

    def verify_dmg_storage_scan(self, verify_method):
        """Call dmg storage scan and run the given method with the output.

        Args:
            verify_method (method): Method that uses the generated output. Must
                return list of errors.
        """
        errors = []

        for manager in self.server_managers:
            data = manager.dmg.storage_scan(verbose=True)

            if manager.dmg.result.exit_status == 0:
                for struct_hash in data["response"]["HostStorage"]:
                    hash_dict = data["response"]["HostStorage"][struct_hash]
                    hosts = NodeSet(hash_dict["hosts"].split(":")[0])
                    if hosts in manager.hosts:
                        errors.extend(verify_method(hash_dict["storage"]))
            else:
                errors.append("dmg storage scan failed!")

        if errors:
            self.fail("\n--- Errors found! ---\n{}".format("\n".join(errors)))

    def get_all_ranks(self):
        """Get list of all ranks in the system.

        Returns:
            list: List of all rank numbers, or empty list if none available
        """
        ranks_dict = self.server_managers[0].ranks
        if not ranks_dict:  # Handles None or empty dict
            self.log.warning("No ranks available (servers not initialized or no ranks present)")
            return []
        return list(ranks_dict.keys())

    def get_rank_state(self, rank):
        """Get the state of a rank.

        Args:
            rank (int): Rank number

        Returns:
            str: Current state of the rank
        """
        data = self.dmg.system_query(ranks=f"{rank}")
        if data["status"] != 0:
            raise CommandFailure("dmg system query failed")
        if "response" in data and "members" in data["response"]:
            if data["response"]["members"] is None:
                raise CommandFailure("No members returned from dmg system query")
            for member in data["response"]["members"]:
                return member["state"].lower()
        raise CommandFailure("No member state returned from dmg system query")

    def get_freezable_ranks(self):
        """Get the ranks whose engine can be frozen without blocking the management service.

        The management service sends dRPC requests in engine index order, so skipping the
        first engine avoids a test hang.

        Raises:
            AssertionError: if no host has a second engine

        Returns:
            list: the ranks served by an engine other than the first on its host
        """
        engines = self.server_managers[0].get_rank_engines()
        ranks = [rank for rank, (_, index) in engines.items() if index != 0]
        if not ranks:
            raise AssertionError("Test requires at least 2 engines per host")
        return ranks

    def freeze_ranks_until_excluded(self, ranks):
        """Freeze ranks until SWIM declares them dead, then thaw them.

        A frozen engine is excluded by its peers. Once thawed it learns of the exclusion from
        them and terminates itself.

        Args:
            ranks (list): Ranks to freeze
        """
        manager = self.server_managers[0]
        engines = manager.get_rank_engines()
        self.log_step(f"Freezing ranks {ranks} until they are excluded")
        start_time = time.time()
        try:
            manager.signal_ranks(ranks, "STOP", engines)
            failed_ranks = manager.check_rank_state(
                ranks=ranks, valid_states=["excluded"], max_checks=60)
        finally:
            self.log.info("Ranks %s frozen for %.1fs", ranks, time.time() - start_time)
            self.log_step(f"Thawing ranks {ranks}")
            manager.signal_ranks(ranks, "CONT", engines)
        if failed_ranks:
            self.fail(f"Ranks {failed_ranks} were not excluded while frozen")

    def freeze_rank_and_wait_restart(self, rank, timeout=30):
        """Freeze a rank until it is excluded and wait for it to potentially restart.

        Args:
            rank (int): Rank to freeze
            timeout (int): Maximum seconds to wait for restart

        Returns:
            tuple: (restarted, final_state) - whether rank restarted and its final state
        """
        self.freeze_ranks_until_excluded([rank])

        # Wait for automatic restart (rank should go to Joined state)
        self.log_step(f"Waiting for rank {rank} to automatically restart")
        start_time = time.time()
        restarted = False

        while time.time() - start_time < timeout:
            time.sleep(2)
            # Check if rank has rejoined
            failed_ranks = self.server_managers[0].check_rank_state(
                ranks=[rank], valid_states=["joined"], max_checks=1)
            if not failed_ranks:
                restarted = True
                break

        if restarted:
            self.log.info("Rank %s automatically restarted and rejoined within %ss", rank, timeout)
            return (True, "joined")

        state = self.get_rank_state(rank)
        self.log.info("Rank %s (%s) did not restart within %ss", rank, state, timeout)
        return (False, state)

    def get_rank_incarnation(self, rank):  # pylint: disable=too-many-return-statements
        """Get the incarnation number of a rank.

        The incarnation number increments each time a rank restarts, allowing
        verification that a rank has actually restarted rather than just
        remaining in the same state.

        Args:
            rank (int): Rank number

        Returns:
            int: Current incarnation number of the rank

        Raises:
            Logs error and raises exception on failure
        """
        data = self.dmg.system_query(ranks=f"{rank}")
        if data.get("status") != 0:
            self.log.error("dmg system query failed for rank %s", rank)
            raise CommandFailure("dmg system query failed")

        if "response" not in data or "members" not in data["response"]:
            self.log.error("Invalid response from dmg system query for rank %s", rank)
            raise CommandFailure("dmg system query invalid response")

        members = data["response"]["members"]
        if not members:
            self.log.error("No members returned from dmg system query for rank %s", rank)
            raise CommandFailure("dmg system query no members")

        for member in members:
            if member.get("rank") == rank:
                incarnation = member.get("incarnation")
                if incarnation is not None:
                    self.log.debug("Rank %s incarnation: %s", rank, incarnation)
                    return incarnation
                self.log.error("No incarnation field for rank %s", rank)
                raise CommandFailure("dmg system query no incarnation for member")

        self.log.error("Rank %s not found in system query response", rank)
        raise CommandFailure("dmg system query no matching member")

    def reset_engine_restart_state(self):
        """Reset engine auto-restart state between tests.

        The engine restart manager tracks last restart times for rate-limiting
        automatic restarts. This state persists across test methods when servers
        continue running, which can cause unexpected rate-limiting behavior in
        sequential tests.

        This method resets the state by restarting all servers via:
        1. dmg system stop (automatically clears restart history for stopped ranks)
        2. dmg system start (automatically clears restart history for started ranks)
        3. Wait for all ranks to rejoin

        The automatic clearing is handled by SystemStop/SystemStart in mgmt_system.go,
        which calls clearRankRestartHistory() for affected ranks.

        Usage:
            Should be called in tearDown() of test classes that use engine restart
            functionality. If this method fails, tearDown() should fail the test
            to prevent subsequent tests from running with contaminated state.

        Note:
            This operation adds ~5-10 seconds per test due to server restart overhead,
            but is necessary to ensure test isolation and reliable results.

        Returns:
            list: a list of error strings to report at the end of tearDown().
        """
        self.log.info("Restarting servers to reset engine restart manager state")

        # Check if servers have ranks to reset
        all_ranks = self.get_all_ranks()
        if not all_ranks:
            self.log.warning("No ranks to reset - skipping engine restart state reset")
            return []

        try:
            self.server_managers[0].system_stop()
            self.server_managers[0].system_start()
        except ServerFailed as error:
            return [f"Failed to restart servers for engine restart state reset: {error}"]

        # Wait for all ranks to join
        failed_ranks = self.server_managers[0].check_rank_state(
            ranks=all_ranks, valid_states=["joined"], max_checks=30)
        if failed_ranks:
            return [f"Ranks failed to rejoin after restart: {failed_ranks}"]

        return []
