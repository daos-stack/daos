"""
(C) Copyright 2021-2023 Intel Corporation.
(C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from apricot import TestWithServers
from test_utils_pool import check_pool_creation, get_size_params


class PoolCreateTests(TestWithServers):
    """Pool create tests.

    All of the tests verify pool create performance with 7 servers and 1 client.
    Each server should be configured with full compliment of NVDIMMs and SSDs.

    :avocado: recursive
    """

    def setUp(self):
        """Set up each test case."""
        # Create test-case-specific DAOS log files
        self.update_log_file_names()
        super().setUp()

    def test_create_max_pool_scm_only(self):
        """JIRA ID: DAOS-5114 / SRS-1.

        Test Description:
            Create a single pool that utilizes all the persistent memory on all
            of the servers. Verify that the pool creation takes no longer than
            1 minute.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool
        :avocado: tags=PoolCreateTests,test_create_max_pool_scm_only
        """
        # Create 1 pool using 90% of the available SCM capacity (no NVMe)
        data = self.server_managers[0].get_available_storage()
        params = {"scm_size": int(float(data["scm"]) * 0.9)}
        pool = self.get_pool(namespace="/run/pool_1/*", create=False, **params)
        check_pool_creation(self, [pool], 60)

    def test_create_max_pool(self):
        """JIRA ID: DAOS-5114 / SRS-3.

        Test Description:
            Create a single pool that utilizes all the persistent memory and all
            the SSD capacity on all of the servers.  Verify that pool creation
            takes less than 2 minutes.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool
        :avocado: tags=PoolCreateTests,test_create_max_pool
        """
        # Create 1 pool using almost all of the available capacity
        pool = self.get_pool(namespace="/run/pool_2/*", create=False)
        check_pool_creation(self, [pool], 120)

    def test_create_no_space_loop(self):
        """JIRA ID: DAOS-3728.

        Test Description:
            Create a pool using most of the capacity of one server on only one
            server.  Verify that attempting to create  a pool of the same size
            across all of the servers fails due to no space.  Now verify that
            creating a pool of the same size on across all but the first server
            succeeds.  Repeat the last two steps 20 times with the addition of
            deleting the successfully created pool to verify that there is not
            any subtle/low capacity space being lost with each failed create.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool
        :avocado: tags=PoolCreateTests,test_create_no_space_loop
        """
        # Define four pools to create:
        #  - one pool using almost all of the available capacity of all ranks (for scm/nvme sizes)
        #  - one pool using almost all of the available capacity of one rank
        #  - one pool using almost all of the available capacity of all rank
        #  - one pool using almost all of the available capacity of the other ranks
        ranks = sorted(self.server_managers[0].ranks.keys())
        sizing_pool = self.get_pool(namespace="/run/pool_2/*", create=False, target_list=ranks)

        # Disable failing the test if a pool create fails
        self.get_dmg_command().exit_status_exception = False

        # Create a pool on all ranks to get the scm/nvme sizes for future pools
        self.log_step("Creating sizing pool to determine SCM/NVMe sizes")
        sizing_pool.create()
        self.assertEqual(
            sizing_pool.dmg.result.exit_status, 0,
            "Creating a large capacity pool on all servers should succeed."
        )
        size_params = get_size_params(sizing_pool)
        sizing_pool.destroy()

        # Define the pools to be used in the test with the appropriate scm and nvme sizes.
        one_rank_pool = self.get_pool(
            namespace="/run/pool_2/*", create=False, target_list=ranks[:1],
            scm_size=size_params["scm_size"], nvme_size=size_params["nvme_size"])
        all_ranks_pool = self.get_pool(
            namespace="/run/pool_2/*", create=False, target_list=ranks,
            scm_size=size_params["scm_size"], nvme_size=size_params["nvme_size"])
        other_ranks_pool = self.get_pool(
            namespace="/run/pool_2/*", create=False, target_list=ranks[1:],
            scm_size=size_params["scm_size"], nvme_size=size_params["nvme_size"])

        # Create a pool on the first rank to reserve space on that server
        self.log_step("Creating a pool to reserve space on the first rank")
        one_rank_pool.create()
        self.assertEqual(
            one_rank_pool.dmg.result.exit_status, 0,
            "Creating a large capacity pool on a single server should succeed."
        )

        for index in range(20):
            # Create the second of three pools which should fail due to not enough space.
            self.log_step(f"Loop {index}: Verifying a pool cannot be created across all ranks")
            all_ranks_pool.create()
            self.assertEqual(
                all_ranks_pool.dmg.result.exit_status, 0,
                "Creating a large capacity pool across all servers should fail due to an "
                "existing pool on one server consuming the required space."
            )
            self.assertIn(
                "-1007", all_ranks_pool.dmg.result.stdout_text,
                "Creating a large capacity pool across all servers should fail due to an "
                "existing pool on one server consuming the required space.")

            # Create the third of three pools which should succeed.
            attempts = 1
            self.log_step(
                f"Loop {index}: Verifying a pool can be created across all but the first rank")
            while attempts <= 3:
                other_ranks_pool.create()
                if other_ranks_pool.dmg.result.exit_status == 0:
                    break
                self.log.info(
                    "Loop %s: Pool create on ranks %s failed in %s/3 attempts",
                    index, other_ranks_pool.target_list.value, attempts)
                attempts += 1
            self.assertEqual(
                other_ranks_pool.dmg.result.exit_status, 0,
                "Creating a large capacity pool that spans across all but the first server "
                f"should succeed - failed after {attempts} loops."
            )

            # Destroy the third of three pools so it can be created again in the next loop
            self.log_step(
                f"Loop {index}: Destroying the pool that spans across all but the first rank")
            other_ranks_pool.destroy()
            self.assertEqual(
                other_ranks_pool.dmg.result.exit_status, 0,
                "Destroying a large capacity pool that spans across all but the first server "
                "should succeed."
            )

    def test_create_after_stop_rank(self):
        """JIRA ID: DAOS-18621.

        Test Description:
            Create a single pool with 100% usage that utilizes all the persistent memory and all
            the SSD capacity on all of the servers after stopping rank 0.
            Verify that pool creation succeeds.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool
        :avocado: tags=PoolCreateTests,test_create_after_stop_rank
        """
        # Stop rank 0 on server
        self.server_managers[0].stop_ranks([0])

        # Create 1 pool using 100% of the available capacity
        pool = self.get_pool(size='100%', create=False)
        check_pool_creation(self, [pool], 120)
