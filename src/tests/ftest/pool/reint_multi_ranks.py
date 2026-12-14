"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import os
import re
import time

from apricot import TestWithServers
from run_utils import run_local

# Fault injection locations (DAOS_FAIL_UNIT_TEST_GROUP_LOC | id) armed with DAOS_FAIL_ONCE or
# DAOS_FAIL_ALWAYS, see src/include/daos/common.h.
DAOS_FAIL_ONCE = 0x1000000
DAOS_FAIL_ALWAYS = 0x4000000
DAOS_POOL_RECOV_CONT_FAIL = 0x10000 | 0xac
DAOS_MGMT_TGT_CREATE_FAIL = 0x10000 | 0xad


class PoolReintMultiRanks(TestWithServers):
    """Test dmg pool reintegrate with multiple ranks (DAOS-20199).

    All the ranks of one dmg pool reintegrate command are sent to the pool service in a single
    request and are changed to UP in the same pool map update: either all of them or none.

    The pool has a single service replica and the ranks being reintegrated are other ranks, so
    that they are remote recipients of the requests the pool service leader sends to prepare
    them.

    :avocado: recursive
    """

    def set_fail_loc(self, ranks, fail_loc):
        """Set the fail_loc of the given engines.

        Args:
            ranks (list): ranks of the engines to set
            fail_loc (int): fault injection location to set (0 to disable fault injection)

        Returns:
            bool: whether the fail_loc was set on every engine
        """
        passed = True
        for rank in ranks:
            command = " ".join([
                os.path.join(self.bin, "daos_debug_set_params"), "-r", str(rank),
                "-v", str(fail_loc), "-V", "0"])
            passed &= run_local(self.log, command, timeout=60).passed
        return passed

    def disarm_faults(self):
        """Disable fault injection on every engine.

        Returns:
            list: a list of any errors detected when disabling fault injection
        """
        if not self.set_fail_loc(sorted(self.server_managers[0].ranks), 0):
            return ["Failed to disable fault injection on the engines"]
        return []

    def wait_for_target_state(self, pool, ranks, state, timeout=300):
        """Wait for all the pool targets of the ranks to reach a state.

        Unlike the rebuild status, which may still be the one of an earlier rebuild, the state
        of the targets tells that the rebuild of the last pool map change completed.

        Args:
            pool (TestPool): the pool whose target state to check
            ranks (list): the ranks to check
            state (str): the expected dmg pool query-targets target state, e.g. "up_in"
            timeout (int, optional): number of seconds to wait. Defaults to 300.
        """
        self.log.info("Waiting for the targets of ranks %s to be %s", ranks, state)
        states = None
        start = time.time()
        while time.time() - start < timeout:
            states = {
                rank: {info["target_state"]
                       for info in pool.query_targets(rank=rank)["response"]["Infos"]}
                for rank in ranks}
            if all(rank_states == {state} for rank_states in states.values()):
                return
            time.sleep(5)
        self.fail(f"Targets of ranks {ranks} not {state} after {timeout}s: {states}")

    def get_pool_state(self, pool):
        """Get the pool map version and the disabled ranks of the pool.

        Args:
            pool (TestPool): the pool to query

        Returns:
            tuple: the pool map version (int) and the sorted disabled ranks (list)
        """
        response = pool.query()["response"]
        return int(response["version"]), sorted(response["disabled_ranks"] or [])

    def exclude_two_ranks(self, pool):
        """Create a pool and exclude two ranks not hosting its service leader.

        Args:
            pool (TestPool): the pool to exclude ranks from

        Returns:
            list: the two excluded ranks
        """
        leader = int(pool.query()["response"]["svc_ldr"])
        ranks = [rank for rank in sorted(self.server_managers[0].ranks) if rank != leader][:2]
        if len(ranks) < 2:
            self.fail("At least 2 engines besides the pool service leader's one are needed")

        self.log_step(f"Excluding ranks {ranks} (pool service leader: rank {leader})")
        for rank in ranks:
            pool.exclude(str(rank))
            self.wait_for_target_state(pool, [rank], "down_out")
        _, disabled = self.get_pool_state(pool)
        if disabled != ranks:
            self.fail(f"Disabled ranks after exclude: {disabled}, expected {ranks}")
        return ranks

    def reintegrate_ranks(self, pool, ranks, expect_error=None, expect_ranks=None):
        """Reintegrate the ranks with a single dmg pool reintegrate command.

        Args:
            pool (TestPool): the pool to reintegrate ranks into
            ranks (list): the ranks to reintegrate
            expect_error (str, optional): the error the command shall fail with. Defaults to
                None, i.e. the command shall succeed.
            expect_ranks (list, optional): the ranks the error shall name as those that cannot
                be reintegrated, when the command shall fail. Defaults to None.
        """
        start = time.time()
        while True:
            with pool.temp_exit_status_exception(False):
                result = pool.reintegrate(",".join(map(str, ranks)))
            output = f"{result.stdout_text}\n{result.stderr_text}"
            # The reclaim that follows the rebuild of an exclude may still be running on the
            # ranks, which then cannot be reintegrated yet: try again, as an administrator
            # would. The injected failures are hit before this is checked.
            if (expect_error is None and result.exit_status != 0 and "DER_BUSY" in output
                    and time.time() - start < 180):
                self.log.info("The ranks are busy, reintegrating again in 5 seconds")
                time.sleep(5)
                continue
            break
        if expect_error is None:
            if result.exit_status != 0:
                self.fail(f"dmg pool reintegrate of ranks {ranks} failed: {output}")
            return
        if result.exit_status == 0:
            self.fail(f"dmg pool reintegrate of ranks {ranks} succeeded unexpectedly")
        if expect_error not in output:
            self.fail(
                f"dmg pool reintegrate of ranks {ranks} did not fail with {expect_error}: "
                f"{output}")
        # E.g. "rank 2 cannot be reintegrated" or "ranks [1-2,5] cannot be reintegrated"
        match = re.search(r"ranks? \[?([0-9,-]+)\]? cannot be reintegrated", output)
        named = set()
        if match:
            for item in match.group(1).split(","):
                first, _, last = item.partition("-")
                named.update(range(int(first), int(last or first) + 1))
        if named != set(expect_ranks):
            self.fail(
                f"dmg pool reintegrate of ranks {ranks} named ranks {sorted(named)} as those "
                f"that cannot be reintegrated, expected {expect_ranks}: {output}")

    def test_reint_multi_ranks(self):
        """Reintegrate two ranks with one command.

        Verify that both ranks are reintegrated, and that running the same command again when
        they are already reintegrated succeeds.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=pool,rebuild,reintegrate
        :avocado: tags=PoolReintMultiRanks,test_reint_multi_ranks
        """
        self.log_step("Creating a pool with a single service replica")
        pool = self.get_pool(connect=False)
        ranks = self.exclude_two_ranks(pool)

        self.log_step(f"Reintegrating ranks {ranks} with one command")
        self.reintegrate_ranks(pool, ranks)
        self.wait_for_target_state(pool, ranks, "up_in")
        _, disabled = self.get_pool_state(pool)
        if disabled:
            self.fail(f"Disabled ranks after reintegrate: {disabled}")

        self.log_step(f"Reintegrating ranks {ranks} again")
        self.reintegrate_ranks(pool, ranks)

    def test_reint_multi_ranks_fail(self):
        """Reintegrate two ranks with one command while they cannot be prepared.

        Verify that the command fails, names the ranks that could not be prepared, both of them
        then only one, and changes none of the two ranks. Then verify that the same command
        succeeds once the ranks can be prepared.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=pool,rebuild,reintegrate,fault_injection,faults
        :avocado: tags=PoolReintMultiRanks,test_reint_multi_ranks_fail
        """
        self.log_step("Creating a pool with a single service replica")
        pool = self.get_pool(connect=False)
        ranks = self.exclude_two_ranks(pool)
        version, _ = self.get_pool_state(pool)

        self.log_step(f"Arming a container recovery failure on ranks {ranks}")
        self.register_cleanup(self.disarm_faults)
        if not self.set_fail_loc(ranks, DAOS_POOL_RECOV_CONT_FAIL | DAOS_FAIL_ALWAYS):
            self.fail("Failed to arm the DAOS_POOL_RECOV_CONT_FAIL fault")

        self.log_step(f"Reintegrating ranks {ranks} with one command, which shall fail")
        # The error names both ranks
        self.reintegrate_ranks(pool, ranks, expect_error="DER_IO", expect_ranks=ranks)

        self.log_step(f"Disarming the fault on rank {ranks[0]}")
        if not self.set_fail_loc([ranks[0]], 0):
            self.fail("Failed to disarm the DAOS_POOL_RECOV_CONT_FAIL fault")

        self.log_step(f"Reintegrating ranks {ranks} with one command, which shall fail")
        # The error names the rank that could not be prepared, not the other one
        self.reintegrate_ranks(pool, ranks, expect_error="DER_IO", expect_ranks=[ranks[1]])

        self.log_step("Disarming the fault")
        if not self.set_fail_loc([ranks[1]], 0):
            self.fail("Failed to disarm the DAOS_POOL_RECOV_CONT_FAIL fault")

        self.log_step("Verifying that no rank was reintegrated")
        new_version, disabled = self.get_pool_state(pool)
        if (new_version, disabled) != (version, ranks):
            self.fail(
                f"Pool map version {new_version} and disabled ranks {disabled} after the failed "
                f"reintegrate, expected {version} and {ranks}")

        self.log_step(f"Reintegrating ranks {ranks} with one command")
        self.reintegrate_ranks(pool, ranks)
        self.wait_for_target_state(pool, ranks, "up_in")
        _, disabled = self.get_pool_state(pool)
        if disabled:
            self.fail(f"Disabled ranks after reintegrate: {disabled}")

    def test_reint_multi_ranks_create_fail(self):
        """Reintegrate two ranks with one command while the pool cannot be started on one.

        Verify that the command fails before the pool service is asked to change the ranks,
        names the rank on which the pool could not be created and started, and changes none of
        the two ranks, whether that rank fails once or always. Then verify that the same command
        succeeds once it can be.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm
        :avocado: tags=pool,rebuild,reintegrate,fault_injection,faults
        :avocado: tags=PoolReintMultiRanks,test_reint_multi_ranks_create_fail
        """
        self.log_step("Creating a pool with a single service replica")
        pool = self.get_pool(connect=False)
        ranks = self.exclude_two_ranks(pool)
        version, _ = self.get_pool_state(pool)

        self.register_cleanup(self.disarm_faults)
        for name, frequency in (("once", DAOS_FAIL_ONCE), ("always", DAOS_FAIL_ALWAYS)):
            # A rank that only fails once must be named as well: it is the one that failed
            # this command, even if it would succeed when asked again.
            self.log_step(f"Arming a pool target create failure ({name}) on rank {ranks[1]}")
            if not self.set_fail_loc([ranks[1]], DAOS_MGMT_TGT_CREATE_FAIL | frequency):
                self.fail("Failed to arm the DAOS_MGMT_TGT_CREATE_FAIL fault")

            self.log_step(f"Reintegrating ranks {ranks} with one command, which shall fail")
            self.reintegrate_ranks(pool, ranks, expect_error="DER_IO", expect_ranks=[ranks[1]])

            new_version, disabled = self.get_pool_state(pool)
            if (new_version, disabled) != (version, ranks):
                self.fail(
                    f"Pool map version {new_version} and disabled ranks {disabled} after the "
                    f"failed reintegrate, expected {version} and {ranks}")

        self.log_step("Disarming the fault")
        if not self.set_fail_loc([ranks[1]], 0):
            self.fail("Failed to disarm the DAOS_MGMT_TGT_CREATE_FAIL fault")

        self.log_step("Verifying that no rank was reintegrated")
        new_version, disabled = self.get_pool_state(pool)
        if (new_version, disabled) != (version, ranks):
            self.fail(
                f"Pool map version {new_version} and disabled ranks {disabled} after the failed "
                f"reintegrate, expected {version} and {ranks}")

        self.log_step(f"Reintegrating ranks {ranks} with one command")
        self.reintegrate_ranks(pool, ranks)
        self.wait_for_target_state(pool, ranks, "up_in")
        _, disabled = self.get_pool_state(pool)
        if disabled:
            self.fail(f"Disabled ranks after reintegrate: {disabled}")
