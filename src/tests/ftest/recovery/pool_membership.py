"""
  (C) Copyright 2024 Intel Corporation.
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import os

from ClusterShell.NodeSet import NodeSet
from ddb_utils import DdbCommand
from general_utils import check_file_exists, report_errors
from ior_test_base import IorTestBase
from recovery_utils import clean_mounts, wait_for_check_complete
from run_utils import command_as_user, run_remote


class PoolMembershipTest(IorTestBase):
    """Test Pass 2: Pool Membership

    :avocado: recursive
    """
    def get_rank_to_free(self):
        """Get the free space for each engine rank.

        Call dmg storage query usage for all servers and return free space (avail_bytes)
        for each rank as dictionary.

        Returns:
            dict: Key is rank and value is free space of the rank in bytes as int.

        """
        storage_query_out = self.server_managers[0].dmg.storage_query_usage()
        rank_to_free = {}
        storage_list = storage_query_out["response"]["HostStorage"]
        for storage_hash in storage_list.values():
            for scm_namespace in storage_hash["storage"]["scm_namespaces"]:
                rank = scm_namespace["mount"]["rank"]
                free = scm_namespace["mount"]["avail_bytes"]
                rank_to_free[rank] = free

        return rank_to_free

    def get_pmem_pool_copy_locations(self, pool_rank):
        """Find the hosts, mounts, and destination rank for copying a PMEM pool.

        Args:
            pool_rank (int): Rank containing the source pool.

        Returns:
            tuple: Source host, destination host, source mount, destination mount, and
                destination rank.
        """
        self.log_step("Determine source host and destination host.")
        src_host = dst_host = NodeSet(self.server_managers[0].get_host(pool_rank))
        rank = 1
        while rank < self.server_managers[0].engines and dst_host == src_host:
            dst_host = NodeSet(self.server_managers[0].get_host(rank))
            rank += 1
        self.log.info("src_host = %s; dst_host = %s", src_host, dst_host)

        src_mount = None
        dst_mount = None
        dst_rank = None
        storage_query_out = self.get_dmg_command().storage_query_usage()
        hash_dict = storage_query_out["response"]["HostStorage"]
        for storage_dict in hash_dict.values():
            if str(src_host) in storage_dict["hosts"]:
                for scm_namespace in storage_dict["storage"]["scm_namespaces"]:
                    if scm_namespace["mount"]["rank"] == pool_rank:
                        dst_mount = src_mount = scm_namespace["mount"]["path"]
        for storage_dict in hash_dict.values():
            if str(dst_host) in storage_dict["hosts"]:
                for scm_namespace in storage_dict["storage"]["scm_namespaces"]:
                    if scm_namespace["mount"]["path"] == dst_mount:
                        dst_rank = scm_namespace["mount"]["rank"]

        return src_host, dst_host, src_mount, dst_mount, dst_rank

    def test_orphan_pool_shard(self):
        """Test orphan pool shard.

        Test steps:
        1. Inject orphan pool shard to rank 3 using daos faults.
        2. Create a pool on a rank on a different host from rank 3.
        3. Check that orphan pool shard was created on rank 3 mount.
        4. Stop servers, enable and start the checker.
        5. Query the checker and verify that the issue was fixed. i.e., Current status is COMPLETED.
        6. Disable the checker and start server.
        7. Check that orphan pool shard was removed.

        Jira ID: DAOS-18397

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=recovery,cat_recov,pool_membership,faults
        :avocado: tags=PoolMembershipTest,test_orphan_pool_shard
        """
        rank_to_mount = {}
        fault_rank = 3
        dmg_command = self.get_dmg_command()
        orphan_pool_host = None
        orphan_pool_path = None
        pool_rank = 0

        # Injecting orphan pool shard with daos faults would invoke copying of the pool dir to
        # fault_rank when the pool is created.
        self.log_step(f"Inject orphan pool shard to rank {fault_rank} using daos faults.")
        self.get_daos_command().faults_set_param(
            location="DAOS_CHK_ORPHAN_POOL_SHARD", value=str(fault_rank))

        storage_query_out = dmg_command.storage_query_usage()
        hash_dict = storage_query_out["response"]["HostStorage"]
        for storage_dict in hash_dict.values():
            for scm_namespace in storage_dict["storage"]["scm_namespaces"]:
                rank_to_mount[scm_namespace["mount"]["rank"]] = scm_namespace["mount"]["path"]

        orphan_pool_host = self.server_managers[0].get_host(fault_rank)
        for rank in sorted(rank_to_mount):
            if (rank != fault_rank and self.server_managers[0].get_host(rank) != orphan_pool_host):
                pool_rank = rank
                break
        else:
            self.fail(f"No pool rank found on a different host from rank {fault_rank}!")

        self.log.info("rank_to_mount %s", rank_to_mount)

        self.log_step(f"Create a pool on rank {pool_rank}.")
        pool = self.get_pool(connect=False, target_list=str(pool_rank))

        orphan_pool_path = f"{rank_to_mount[fault_rank]}/{pool.uuid.lower()}"
        self.log_step("Check that orphan pool shard was created on rank 3 mount.")
        orphan_pool_result = check_file_exists(
            hosts=NodeSet(orphan_pool_host), filename=orphan_pool_path, directory=True)
        if not orphan_pool_result[0]:
            self.fail(
                f"Orphan pool wasn't created on rank {fault_rank} on "
                f"{rank_to_mount[fault_rank]} at {orphan_pool_host}!")

        self.log_step("Stop servers, enable and start the checker.")
        dmg_command.check_enable()
        dmg_command.check_start()

        self.log_step("Query the checker and verify that the issue was fixed.")
        errors = []
        repair_reports = wait_for_check_complete(dmg_command)
        if not repair_reports:
            self.fail("Checker repair report not found!")
        rank = repair_reports[0]["rank"]
        pool_uuid = repair_reports[0]["pool_uuid"]
        action_message = repair_reports[0]["act_msgs"][0]
        query_msg = repair_reports[0]["msg"]
        if rank != pool_rank:
            errors.append(f"Unexpected rank! Expected = {pool_rank}; Actual = {rank}")
        if pool_uuid != pool.uuid.lower():
            errors.append(
                f"Unexpected pool UUID! Expected = {pool.uuid.lower()}; Actual = {pool_uuid}")
        if "Discard the target" not in action_message:
            errors.append(f"Unexpected action message! {action_message}")
        if "orphan rank" not in query_msg:
            errors.append(f"Checker didn't fix orphan pool shard! msg = {query_msg}")

        self.log_step("Disable the checker and start server.")
        dmg_command.check_disable()

        self.log_step("Check that orphan pool shard was removed.")
        orphan_pool_result = check_file_exists(
            hosts=NodeSet(orphan_pool_host), filename=orphan_pool_path, directory=True)
        if orphan_pool_result[0]:
            self.fail(
                f"Orphan pool wasn't removed on rank {fault_rank} on "
                f"{rank_to_mount[fault_rank]} at {orphan_pool_host}!")

        self.log_step("Verify checker didn't destroy the pool and it still exists.")
        pool_list_out = dmg_command.pool_list()
        pools = pool_list_out["response"]["pools"]
        if pools:
            out_label = pools[0]["label"]
            self.assertEqual(
                out_label, pool.identifier, "Pool labels don't match after check repair!")
        else:
            errors.append("Pool wasn't found after check repair!")

        report_errors(test=self, errors=errors)

    def test_dangling_pool_map(self):
        """Test dangling pool map.

        PMEM steps:
        1. Create a pool.
        2. Stop servers.
        3. Manually remove /<scm_mount>/<pool_uuid>/vos-0 from rank 0 node.
        4. Enable and start the checker.
        5. Query the checker and verify that the issue was fixed. i.e., Current status is COMPLETED.
        6. Disable the checker and start server.
        7. Verify that the pool has one less target.

        MD-on-SSD steps:
        1. Create a pool.
        2. Stop servers.
        3. Load pool dir to /mnt/daos2 and daos3 for all servers.
        4. Remove vos-0 from one of the ranks. e.g., /mnt/daos2/<pool_uuid>/vos-0
        5. Enable and start the checker.
        6. Query the checker and verify that the issue was fixed. i.e., Current status is COMPLETED.
        7. Disable the checker and start server.
        8. Verify that the pool has one less target.

        PMEM Jira ID: DAOS-11736
        MD-on-SSD Jira ID: DAOS-18398

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=recovery,cat_recov,pool_membership
        :avocado: tags=PoolMembershipTest,test_dangling_pool_map
        """
        hosts = self.hostlist_servers
        md_on_ssd = self.server_managers[0].manager.job.using_control_metadata
        tmpfs_mounts = ["/mnt/daos2", "/mnt/daos3"]

        self.log_step("Create a pool.")
        pool = self.get_pool()

        self.log_step("Stop servers.")
        dmg_command = self.get_dmg_command()
        dmg_command.system_stop()

        if md_on_ssd:
            db_path_0 = os.path.join(self.log_dir, "control_metadata", "daos_control", "engine0")
            db_path_1 = os.path.join(self.log_dir, "control_metadata", "daos_control", "engine1")

            self.log_step("MD-on-SSD: Create a directory to load pool data under /mnt.")
            # Make sure to clean the mounts even if the test hits an error.
            self.register_cleanup(clean_mounts, test=self, tmpfs_mounts=tmpfs_mounts)
            cleanup_errors = clean_mounts(self, tmpfs_mounts=tmpfs_mounts)
            if cleanup_errors:
                self.fail("\n".join(cleanup_errors))
            command = f"mkdir -p {tmpfs_mounts[0]} {tmpfs_mounts[1]}"
            command_root = command_as_user(command=command, user="root")
            result = run_remote(log=self.log, hosts=self.hostlist_servers, command=command_root)
            if not result.passed:
                self.fail(f"{command} failed on {result.failed_hosts}!")

            self.log_step(f"MD-on-SSD: Load pool dir to {tmpfs_mounts}.")
            for host in hosts:
                # We need to call ddb prov_mem for all servers, so use new DdbCommand object with
                # each host.
                ddb_command = DdbCommand(server_host=host, path=self.bin, vos_path='""')
                result = ddb_command.prov_mem(db_path=db_path_0, tmpfs_mount=tmpfs_mounts[0])
                if not result.passed:
                    self.fail(f"prov_mem failed for {db_path_0} on {host}! result = {result}")
                result = ddb_command.prov_mem(db_path=db_path_1, tmpfs_mount=tmpfs_mounts[1])
                if not result.passed:
                    self.fail(f"prov_mem failed for {db_path_1} on {host}! result = {result}")

            self.log_step(f"MD-on-SSD: Remove vos-0 from {tmpfs_mounts[0]} at {hosts[0]}.")
            ddb_command = DdbCommand(server_host=hosts[0], path=self.bin, vos_path=None)
            # Make sure to use the same combination as used in the above prov_mem. In this case,
            # tmpfs_mounts[0] and db_path_0.
            vos_0_path = f"{tmpfs_mounts[0]}/{pool.uuid.lower()}/vos-0"
            result = ddb_command.rm_pool(db_path=db_path_0, removing_path=vos_0_path)
            if not result.passed:
                self.fail(f"rm_pool failed for {vos_0_path} on {hosts[0]}! result = {result}")
        else:
            self.log_step("Manually remove /<scm_mount>/<pool_uuid>/vos-0 from rank 0 node.")
            rank_0_host = NodeSet(self.server_managers[0].get_host(0))
            vos_0_path = f"{self.server_managers[0].get_vos_paths(pool)[0]}/vos-0"
            rm_cmd = f"rm {vos_0_path}"
            command_root = command_as_user(command=rm_cmd, user="root")
            if not run_remote(log=self.log, hosts=rank_0_host, command=command_root).passed:
                self.fail(f"Following command failed on {rank_0_host}! {rm_cmd}")

        self.log_step("Enable and start the checker.")
        dmg_command.check_enable(stop=False)

        dmg_command.check_start()

        self.log_step("Query the checker and verify that the issue was fixed.")
        repair_reports = wait_for_check_complete(dmg_command)

        errors = []
        query_msg = repair_reports[0]["msg"]
        if "dangling target" not in query_msg:
            errors.append(f"Checker didn't fix orphan pool shard! msg = {query_msg}")

        self.log_step("Disable the checker and start server.")
        dmg_command.check_disable()

        self.log_step("Verify that the pool has one less target.")
        query_out = pool.query()
        total_targets = query_out["response"]["total_targets"]
        active_targets = query_out["response"]["active_targets"]
        expected_targets = total_targets - 1
        if active_targets != expected_targets:
            msg = (f"Unexpected number of active targets! Expected = {expected_targets}; "
                   f"Actual = {active_targets}")
            errors.append(msg)

        report_errors(test=self, errors=errors)

    def test_dangling_rank_entry(self):
        """Test dangling targt entry.                                                        

        PMEM steps:
        1. Create a pool and a container.
        2. Write some data with IOR using SX.
        3. Stop servers.
        4. Remove pool directory from one of the mount points.
        5. Enable checker.
        6. Start checker.
        7. Query the checker until expected number of inconsistencies are repaired.
        8. Disable checker and start servers.

        MD-on-SSD steps:
        1. Create a pool and a container.
        2. Write some data with IOR using SX.
        3. Stop servers.
        4. Prepare temporary mount directories on all servers.
        5. Provision pool data for both engines on all servers with ddb prov_mem.
        6. Remove rdb-pool and all vos files for one engine on one server with ddb rm_pool.
        7. Enable checker.
        8. Start checker.
        9. Query the checker and verify the expected repairs, including the dangling rank entry.
        10. Disable checker and start servers.

        PMEM Jira ID: DAOS-11735
        MD-on-SSD Jira ID: DAOS-18399
        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=recovery,cat_recov,pool_membership
        :avocado: tags=PoolMembershipTest,test_dangling_rank_entry
        """
        hosts = self.hostlist_servers
        md_on_ssd = self.server_managers[0].manager.job.using_control_metadata
        targets = self.params.get("targets", "/run/server_config/engines/0/*")
        exp_msg = "dangling rank entry"
        tmpfs_mounts = ["/mnt/daos2", "/mnt/daos3"]

        self.log_step("Create a pool and a container.")
        self.pool = self.get_pool(connect=False)
        self.container = self.get_container(pool=self.pool)

        self.log_step("Write some data with IOR.")
        self.ior_cmd.set_daos_params(self.pool, self.container.identifier)
        self.run_ior_with_pool(create_pool=False, create_cont=False)

        self.log_step("Stop servers.")
        dmg_command = self.get_dmg_command()
        dmg_command.system_stop()

        if md_on_ssd:
            db_path_0 = os.path.join(self.log_dir, "control_metadata", "daos_control", "engine0")
            db_path_1 = os.path.join(self.log_dir, "control_metadata", "daos_control", "engine1")

            self.log_step("MD-on-SSD: Create a directory to load pool data under /mnt.")
            # Make sure to clean the mounts even if the test hits an error.
            self.register_cleanup(clean_mounts, test=self, tmpfs_mounts=tmpfs_mounts)
            cleanup_errors = clean_mounts(self, tmpfs_mounts=tmpfs_mounts)
            if cleanup_errors:
                self.fail("\n".join(cleanup_errors))
            command = f"mkdir -p {tmpfs_mounts[0]} {tmpfs_mounts[1]}"
            command_root = command_as_user(command=command, user="root")
            result = run_remote(log=self.log, hosts=self.hostlist_servers, command=command_root)
            if not result.passed:
                self.fail(f"{command} failed on {result.failed_hosts}!")

            self.log_step(f"MD-on-SSD: Load pool dir to {tmpfs_mounts}.")
            for host in hosts:
                # We need to call ddb prov_mem for all servers, so use new DdbCommand object with
                # each host.
                ddb_command = DdbCommand(server_host=host, path=self.bin, vos_path='""')
                result = ddb_command.prov_mem(db_path=db_path_0, tmpfs_mount=tmpfs_mounts[0])
                if not result.passed:
                    self.fail(f"prov_mem failed for {db_path_0} on {host}! result = {result}")
                result = ddb_command.prov_mem(db_path=db_path_1, tmpfs_mount=tmpfs_mounts[1])
                if not result.passed:
                    self.fail(f"prov_mem failed for {db_path_1} on {host}! result = {result}")

            self.log_step(
                "Remove rdb-pool and vos-[0-7] from one of the ranks from one of the nodes.")
            ddb_command = DdbCommand(server_host=hosts[0], path=self.bin, vos_path=None)
            rdb_pool_path = f"{tmpfs_mounts[0]}/{self.pool.uuid.lower()}/rdb-pool"
            result = ddb_command.rm_pool(db_path=db_path_0, removing_path=rdb_pool_path)
            if not result.passed:
                self.fail(f"rm_pool failed for {rdb_pool_path} on {hosts[0]}! result = {result}")
            # Make sure to use the same combination as used in the above prov_mem. In this case,
            # tmpfs_mounts[0] and db_path_0.
            for i in range(targets):
                vos_path = f"{tmpfs_mounts[0]}/{self.pool.uuid.lower()}/vos-{i}"
                result = ddb_command.rm_pool(db_path=db_path_0, removing_path=vos_path)
                if not result.passed:
                    self.fail(f"rm_pool failed for {vos_path} on {hosts[0]}! result = {result}")
        else:
            self.log_step("Remove pool directory from one of the mount points.")
            rank_1_host = NodeSet(self.server_managers[0].get_host(1))
            pool_directory = self.server_managers[0].get_vos_paths(self.pool)[0]
            rm_cmd = f"rm -rf {pool_directory}"
            command_root = command_as_user(command=rm_cmd, user="root")
            if not run_remote(log=self.log, hosts=rank_1_host, command=command_root).passed:
                self.fail(f"Following command failed on {rank_1_host}! {rm_cmd}")

        self.log_step("Enable checker.")
        dmg_command.check_enable(stop=False)

        self.log_step("Start checker.")
        dmg_command.check_start()

        self.log_step("Query the checker until expected number of inconsistencies are repaired.")
        repair_reports = wait_for_check_complete(dmg_command)

        # Verify that the checker repaired target count + 1 faults. +1 is for rank. Checker marks it
        # as down.
        errors = []
        repair_count = len(repair_reports)
        expected_repair_count = targets + 1
        if repair_count != expected_repair_count:
            msg = (f"Unexpected number of repair count! Expected = "
                   f"{expected_repair_count}, Actual = {repair_count}")
            errors.append(msg)

        # Verify that the message contains dangling rank entry.
        exp_msg_found = False
        for repair_report in repair_reports:
            if exp_msg in repair_report["msg"]:
                exp_msg_found = True
                break
        if not exp_msg_found:
            errors.append(f"{exp_msg} not in repair message!")

        self.log_step("Disable checker.")
        dmg_command.check_disable()

        report_errors(test=self, errors=errors)
