"""
  (C) Copyright 2020-2023 Intel Corporation.
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from nvme_utils import ServerFillUp
from osa_utils import OSAUtils
from write_host_file import write_host_file


class OSAOfflineReintegration(OSAUtils, ServerFillUp):
    # pylint: disable=too-many-ancestors
    """OSA offline Reintegration test cases.

    Test Class Description:
        This test runs daos_server offline reintegration test cases.

    :avocado: recursive
    """

    def setUp(self):
        """Set up for test case."""
        super().setUp()
        self.dmg_command = self.get_dmg_command()
        self.ior_test_sequence = self.params.get("ior_test_sequence", '/run/ior/iorflags/*')
        self.test_oclass = self.params.get("oclass", '/run/test_obj_class/*')
        self.ior_test_repetitions = self.params.get("pool_test_repetitions", '/run/pool_capacity/*')
        self.loop_test_cnt = 1
        # Recreate the client hostfile without slots defined
        self.hostfile_clients = write_host_file(self.hostlist_clients, self.workdir)
        self.dmg_command.exit_status_exception = True

    def run_offline_reintegration_test(self, num_pool, ranks, data=False, server_boot=False,
                                       oclass=None, pool_fillup=0):
        # pylint: disable=too-many-branches
        """Run the offline reintegration without data.

        Args:
            num_pool (int) : total pools to create for testing purposes.
            ranks (list) : Ranks to exclude and reintegrate during the testing.
            data (bool) : whether pool has no data or to create some data in pool. Defaults to
                False.
            server_boot (bool) : Perform system stop/start on a rank. Defaults to False.
            oclass (str) : daos object class string (eg: "RP_2G8")
            pool_fillup (int) : Percentage of pool filled up with data before performing OSA
                                operations.
            num_ranks (int): Number of ranks to drain. Defaults to 1.
        """
        # Figure out an additional unique rank to stop during rebuild.
        # Used when self.test_during_rebuild is True
        all_ranks = list(map(str, self.server_managers[0].ranks.keys()))
        all_exclude_ranks = ','.join(ranks).split(',')
        rank_during_rebuild = self.random.choice(list(set(all_ranks) - set(all_exclude_ranks)))

        # Create 'num_pool' number of pools
        pools = []
        if oclass is None:
            oclass = self.ior_cmd.dfs_oclass.value
        self.log.info("==> Creating %s pools with oclass: %s", num_pool, oclass)
        for index in range(0, num_pool):
            pools.append(self.get_pool(connect=False))
            self.pool = pools[-1]
            self.pool.set_property("reclaim", "disabled")
            test_seq = self.ior_test_sequence[0]
            if data:
                # if pool_fillup is greater than 0, then
                # use start_ior_load method from nvme_utils.py.
                # Otherwise, use the osa_utils.py run_ior_thread
                # method.
                if pool_fillup > 0:
                    self.ior_cmd.dfs_oclass.update(oclass)
                    self.ior_default_flags = self.ior_w_flags
                    self.ior_cmd.repetitions.update(self.ior_test_repetitions)
                    self.log.info(self.pool.pool_percentage_used())
                    self.start_ior_load(storage='NVMe', operation="Auto_Write", percent=pool_fillup)
                    self.log.info(self.pool.pool_percentage_used())
                else:
                    self.run_ior_thread("Write", oclass, test_seq)
                    self.run_mdtest_thread(oclass)
                if self.test_with_snapshot is True:
                    # Create a snapshot of the container
                    # after IOR job completes.
                    self.container.create_snap()
                    self.log.info("Created container snapshot: %s", self.container.epoch)
                if self.test_during_aggregation is True:
                    self.run_ior_thread("Write", oclass, test_seq)

        self.pool = self.random.choice(pools)
        for loop in range(0, self.loop_test_cnt):
            if self.test_during_rebuild is True:
                disposable_container = self.get_container(self.pool)
                disposable_container.write_objects()
            self.log.info(
                "==> (Loop %s/%s) Excluding ranks %s from %s",
                loop + 1, self.loop_test_cnt, ranks, str(self.pool))
            for index, rank in enumerate(ranks):
                self.pool.display_pool_daos_space("Pool space: Beginning")
                pver_begin = self.pool.get_version(True)
                self.log.info("Pool Version at the beginning %s", pver_begin)
                # Get initial total free space (scm+nvme)
                initial_free_space = self.pool.get_total_free_space(refresh=True)
                if server_boot is False:
                    if (self.test_during_rebuild is True and index == 0):
                        # Exclude an additional rank
                        output = self.pool.exclude(rank_during_rebuild)
                        self.print_and_assert_on_rebuild_failure(output)
                    if self.test_during_aggregation is True:
                        self.delete_extra_container(self.pool)
                        self.simple_osa_reintegrate_loop(rank)
                    # For redundancy factor testing, just exclude only
                    # one target on a rank. Don't exclude a rank(s).
                    if (self.test_with_rf is True and index == 0):
                        output = self.pool.exclude(rank)
                    elif (self.test_with_rf is True and index > 0):
                        continue
                    else:
                        if pool_fillup > 0 and index > 0:
                            continue
                        output = self.pool.exclude(rank)
                else:
                    output = self.dmg_command.system_stop(ranks=rank, force=True)
                    self.print_and_assert_on_rebuild_failure(output)
                    output = self.dmg_command.system_start(ranks=rank)
                # Just try to reintegrate the additional rank
                if (self.test_during_rebuild is True and index == 2):
                    output = self.pool.reintegrate(rank_during_rebuild)
                self.print_and_assert_on_rebuild_failure(output)

                pver_exclude = self.pool.get_version(True)
                self.log.info("Pool Version after exclude %s", pver_exclude)
                free_space_after_exclude = self.pool.get_total_free_space(refresh=True)
                # Check pool version incremented after pool exclude
                # pver_exclude should be greater than
                # pver_begin + 1 (1 target + exclude)
                if not pver_exclude > (pver_begin + 1):
                    self.fail(f"Pool version after exclude: {pver_exclude} !> {pver_begin + 1}")
                if not initial_free_space > free_space_after_exclude:
                    self.fail(
                        "Expected free space after exclude: "
                        f"{initial_free_space} !> {free_space_after_exclude}")

            # Reintegrate the ranks which was excluded
            self.log.info(
                "==> (Loop %s/%s) Reintegrating ranks %s into %s",
                loop + 1, self.loop_test_cnt, ranks, str(self.pool))
            for index, rank in enumerate(ranks):
                if self.test_with_blank_node is True:
                    ip_addr, p_num = self.get_ipaddr_for_rank(int(rank[0]))
                    self.remove_pool_dir(ip_addr, p_num)
                if (index == 2 and "RP_2G" in oclass):
                    output = self.pool.reintegrate(rank, "0,2")
                elif (self.test_with_rf is True and index == 0):
                    output = self.pool.reintegrate(rank)
                elif (self.test_with_rf is True and index > 0):
                    continue
                else:
                    if pool_fillup > 0 and index > 0:
                        continue
                output = self.pool.reintegrate(rank)
                if self.test_during_rebuild is True and index == 0:
                    self.pool.wait_for_rebuild_to_start()
                    self.assertEqual(
                        self.pool.get_rebuild_state(), "busy",
                        "Reintegration rebuild completed before container destruction")
                    self.assertTrue(
                        disposable_container.destroy(),
                        "Failed to destroy container during reintegration rebuild")
                self.print_and_assert_on_rebuild_failure(output, timeout=15)
                free_space_after_reintegration = self.pool.get_total_free_space(refresh=True)
                pver_reint = self.pool.get_version(True)
                self.log.info("Pool Version after reintegrate %d", pver_reint)
                self.assertGreater(
                    pver_reint, pver_exclude,
                    f"Pool version after reintegrate: {pver_reint} !> {pver_exclude}")
                self.assertGreater(
                    free_space_after_reintegration, free_space_after_exclude,
                    f"Expected free space after reintegrate: {free_space_after_reintegration} "
                    f"!> {free_space_after_exclude}")

            display_string = f"{str(self.pool)} space at the End"
            self.pool.display_pool_daos_space(display_string)

        # Finally check whether the written data can be accessed.
        # Also, run the daos cont check (for object integrity)
        for pool in pools:
            self.pool = pool
            if data:
                if pool_fillup > 0:
                    self.start_ior_load(storage='NVMe', operation='Auto_Read', percent=pool_fillup)
                else:
                    self.run_ior_thread("Read", oclass, test_seq)
                    self.run_mdtest_thread(oclass)
                    self.container = self.pool_cont_dict[self.pool][0]
                    self.container.check()

    def test_osa_offline_reintegration_without_checksum(self):
        """Test ID: DAOS-6923.

        Test Description: Validate Offline Reintegration without enabling checksum in container
            properties.

        :avocado: tags=all,pr,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegration_without_checksum
        """
        self.test_with_checksum = self.params.get("test_with_checksum", '/run/checksum/*')
        self.log.info("Offline Reintegration : Without Checksum")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegration_multiple_pools(self):
        """Test ID: DAOS-6923.

        Test Description: Validate Offline Reintegration with multiple pools

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,checksum,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegration_multiple_pools
        """
        self.log.info("Offline Reintegration : Multiple Pools")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=5, data=True, ranks=ranks)

    def test_osa_offline_reintegration_server_stop(self):
        """Test ID: DAOS-6748.

        Test Description: Validate Offline Reintegration with server stop

        :avocado: tags=all,pr,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,checksum,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegration_server_stop
        """
        self.log.info("Offline Reintegration : System Start/Stop")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, server_boot=True, ranks=ranks)

    def test_osa_offline_reintegrate_during_rebuild(self):
        """Test ID: DAOS-6923.

        Test Description: Reintegrate ranks and destroy a container during rebuild.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_during_rebuild
        """
        self.loop_test_cnt = self.params.get("iterations", '/run/loop_test/*')
        self.test_during_rebuild = self.params.get("test_with_rebuild", '/run/rebuild/*')
        self.log.info("Offline Reintegration : Rebuild")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegration_oclass(self):
        """Test ID: DAOS-6923.

        Test Description: Validate Offline Reintegration with different object class

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegration_oclass
        """
        self.log.info("Offline Reintegration : Object Class")
        ranks = self.get_random_test_ranks()
        for oclass in self.test_oclass:
            self.run_offline_reintegration_test(num_pool=1, data=True, server_boot=False,
                                                oclass=oclass, ranks=ranks)

    def test_osa_offline_reintegrate_during_aggregation(self):
        """Test ID: DAOS-6923.

        Test Description: Reintegrate rank while aggregation is happening in parallel

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration,ior
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_during_aggregation
        """
        self.test_during_aggregation = self.params.get("test_with_aggregation",
                                                       '/run/aggregation/*')
        self.log.info("Offline Reintegration : Aggregation")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegration_with_rf(self):
        """Test ID: DAOS-6923.

        Test Description: Validate Offline Reintegration with just redundancy factor setting.
        Don't set the oclass during ior run.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,checksum,offline_reintegration,mpich
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegration_with_rf
        """
        self.log.info("Offline Reintegration : RF")
        self.test_with_rf = self.params.get("test_with_rf", '/run/test_rf/*')
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegrate_with_blank_node(self):
        """Test ID: DAOS-6923.

        Test Description: Reintegrate rank with no data.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_with_blank_node
        """
        self.test_with_blank_node = self.params.get("test_with_blank_node", '/run/blank_node/*')
        self.log.info("Offline Reintegration : Test with blank node")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegrate_after_snapshot(self):
        """Test ID: DAOS-8057.

        Test Description: Reintegrate rank after taking snapshot.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_after_snapshot
        """
        self.test_with_snapshot = self.params.get("test_with_snapshot", '/run/snapshot/*')
        self.log.info("Offline Reintegration : Test with snapshot")
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)

    def test_osa_offline_reintegrate_with_less_pool_space(self):
        """Test ID: DAOS-7160.

        Test Description: Reintegrate rank will less pool space.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_with_less_pool_space
        """
        self.log.info("Offline Reintegration : Test with less pool space")
        oclass = self.params.get("pool_test_oclass", '/run/pool_capacity/*')
        pool_fillup = self.params.get("pool_fillup", '/run/pool_capacity/*')
        ranks = self.get_random_test_ranks()
        self.run_offline_reintegration_test(num_pool=1, data=True, oclass=oclass,
                                            pool_fillup=pool_fillup, ranks=ranks)

    def test_osa_offline_reintegrate_with_multiple_ranks(self):
        """Test ID: DAOS-4753.

        Test Description: Exclude and Reintegrate multiple ranks.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=osa,offline_reintegration
        :avocado: tags=OSAOfflineReintegration,test_osa_offline_reintegrate_with_multiple_ranks
        """
        self.log.info("Offline Reintegration : Test with multiple ranks")
        ranks = self.get_random_test_ranks(join_ranks=False)
        self.run_offline_reintegration_test(num_pool=1, data=True, ranks=ranks)
