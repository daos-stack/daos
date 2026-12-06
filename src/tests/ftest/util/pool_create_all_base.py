"""
(C) Copyright 2022-2024 Intel Corporation.
(C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import sys
import time

from apricot import TestWithServers
from avocado.core.exceptions import TestFail
from command_utils_base import CommandFailure
from general_utils import bytes_to_human
from test_utils_pool import DEFAULT_POOL_PROPS


class PoolCreateAllTestBase(TestWithServers):
    """Base class for testing pool creation with percentage storage.

    :avocado: recursive
    """

    def __init__(self, *args, **kwargs):
        """Initialize a PoolCreateAllBaseTests object."""
        super().__init__(*args, **kwargs)

        self.dmg = None
        self.engines_count = 0

    def setUp(self):
        """Set up each test case."""
        super().setUp()

        server_manager = self.server_managers[0]
        self.dmg = server_manager.dmg
        self.engines_count = server_manager.engines

    def get_usable_bytes(self):
        """Returns the usable bytes of the tiers storage

        Returns a two elements tuple defining the SCM and NVMe storage space which could be used for
        storing the data of a pool. NVMe capacity is limited by the rank with the least usable
        space.

        Returns:
            tuple: SCM and NVMe usable space.
        """
        self.log.info("Retrieving available size")
        result = self.dmg.storage_query_usage()
        if result["response"]["host_errors"]:
            raise TestFail(f"Storage scan failed: {result['response']['host_errors']}")

        scm_engine_bytes = sys.maxsize
        nvme_rank_bytes = {}
        host_size = 0
        for host_storage in result["response"]["HostStorage"].values():
            host_size += len(host_storage["hosts"].split(','))

            scm_bytes = 0
            for scm_device in host_storage["storage"]["scm_namespaces"]:
                mount = scm_device["mount"]
                if mount is None:
                    raise TestFail("Storage scan returned an unmounted SCM device")
                rank = mount["rank"]
                if rank in nvme_rank_bytes:
                    raise TestFail(f"Storage scan returned multiple SCM devices for rank {rank}")
                nvme_rank_bytes[rank] = 0
                scm_bytes += mount["usable_bytes"]
            scm_engine_bytes = min(scm_engine_bytes, scm_bytes)

            for nvme_device in (host_storage["storage"]["nvme_devices"] or []):
                for smd_device in (nvme_device["smd_devices"] or []):
                    roles = smd_device["roles"]
                    if roles != "NA" and "data" not in roles.split(","):
                        continue
                    state = nvme_device["dev_state"]
                    if state == "NEW":
                        continue
                    if state != "NORMAL":
                        raise TestFail(f"NVMe device for rank {smd_device['rank']} is {state}")
                    rank = smd_device["rank"]
                    if rank not in nvme_rank_bytes:
                        raise TestFail(f"Storage scan returned NVMe for rank {rank} without SCM")
                    nvme_rank_bytes[rank] += smd_device["usable_bytes"]

        if len(nvme_rank_bytes) != self.engines_count or not nvme_rank_bytes:
            raise TestFail(
                f"Storage scan returned {len(nvme_rank_bytes)} ranks; "
                f"expected {self.engines_count}")

        self.log.info("Usable NVMe bytes per rank: %s", nvme_rank_bytes)
        return host_size * scm_engine_bytes, len(nvme_rank_bytes) * min(nvme_rank_bytes.values())

    def find_hosts_low_scm(self, min_ratio):
        """Returns list of hosts with available SCM storage below min_ratio.

        Args:
            min_ratio (int): Minimal storage of available SCM.

        Returns:
            list: List of host storage tuple without enough available SCM storage.
        """
        result = self.dmg.storage_query_usage()
        hosts = []
        for host_storage in result["response"]["HostStorage"].values():
            for scm_device in host_storage["storage"]["scm_namespaces"]:
                avail_ratio = scm_device["mount"]["avail_bytes"] * 100
                avail_ratio /= scm_device["mount"]["total_bytes"]
                if avail_ratio < min_ratio:
                    hosts.append((host_storage["hosts"], scm_device["mount"]["path"], avail_ratio))

        return hosts

    # pylint: disable=too-many-locals, too-many-statements
    def check_pool_full_storage(self, scm_delta_bytes, nvme_delta_bytes=None, ranks=None):
        """Check the creation of one pool with all the storage capacity.

        Create a pool with all the capacity of all servers.  Check that a pool could not be created
        with more SCM or NVME capacity.  The list of rank to use for creating pools could be given.

        Args:
            scm_delta_bytes (int): Oversubscribing storage space to add to the SCM storage.
            nvme_delta_bytes (int, optional): Oversubscribing storage space to add to the NVMe
                storage.  Defaults to None.
            ranks (list, optional): List of rank used for creating pools.  Defaults to None.
        """
        pool_count = 4 if nvme_delta_bytes is None else 5
        pools = []
        pools.extend(self.get_pool(create=False) for _ in range(pool_count))
        pool_idx = len(pools) - pool_count

        self.log_step("Creating a pool with all the available storage: size=100%")
        pools[pool_idx].size.update("100%", f"pools[{pool_idx}].size")
        if ranks is not None:
            pools[pool_idx].target_list.update(ranks, f"pools[{pool_idx}].target_list")
        pools[pool_idx].create()
        pools[pool_idx].get_info()
        tier_bytes = pools[pool_idx].info.pi_space.ps_space.s_total
        if ranks is not None:
            wait_ranks = sorted(ranks)
            data = self.dmg.pool_query(pools[pool_idx].identifier, show_enabled=True)
            got_ranks = sorted(data['response'].get('enabled_ranks'))
            self.assertListEqual(
                wait_ranks,
                got_ranks,
                f"Pool with invalid ranks: wait={wait_ranks} got={got_ranks}")
        self.log.info(
            "%s created successfully: scm_size=%d, nvme_size=%d",
            pools[pool_idx].identifier, *tier_bytes)
        self.log_step(f"Verifying {pools[pool_idx].identifier} default attributes")
        self.__validate_default_pool_properties(pools[pool_idx])
        self.log_step(f"Destroying {pools[pool_idx].identifier}")
        pools[pool_idx].destroy()

        pool_idx += 1
        rank_count = len(ranks) if ranks is not None else self.engines_count
        dmg_scm_size = tier_bytes[0] // rank_count
        dmg_nvme_size = tier_bytes[1] // rank_count
        self.assertEqual(
            dmg_nvme_size == 0,
            nvme_delta_bytes is None,
            "Invalid function call: no NVME delta with usable NVMe storage")
        self.log_step(
            f"Creating a pool with all the available storage: scm_size={dmg_scm_size}, "
            f"nvme_size={dmg_nvme_size}")
        pools[pool_idx].scm_size.update(dmg_scm_size, f"pools[{pool_idx}].scm_size")
        if dmg_nvme_size > 0:
            pools[pool_idx].nvme_size.update(dmg_nvme_size, f"pools[{pool_idx}].nvme_size")
        if ranks is not None:
            pools[pool_idx].target_list.update(ranks, f"pools[{pool_idx}].target_list")
        pools[pool_idx].create()
        self.log.info("%s created successfully", pools[pool_idx].identifier)
        self.log_step(f"Verifying {pools[pool_idx].identifier} default attributes")
        self.__validate_default_pool_properties(pools[pool_idx])
        self.log_step(f"Destroying {pools[pool_idx].identifier}")
        pools[pool_idx].destroy()

        pool_idx += 1
        __scm_size = dmg_scm_size + scm_delta_bytes
        self.log_step(
            f"Creating a pool with SCM oversubscription: scm_size={__scm_size}, "
            f"nvme_size={dmg_nvme_size}")
        pools[pool_idx].scm_size.update(__scm_size, f"pools[{pool_idx}].scm_size")
        if dmg_nvme_size > 0:
            pools[pool_idx].nvme_size.update(dmg_nvme_size, f"pools[{pool_idx}].nvme_size")
        if ranks is not None:
            pools[pool_idx].target_list.update(ranks, f"pools[{pool_idx}].target_list")
        error_msg = r"Pool should not be created: SCM oversubscription"
        with self.assertRaises(TestFail, msg=error_msg) as context_manager:
            pools[pool_idx].create()
        self.assertIn(
            "DER_NOSPACE",
            str(context_manager.exception),
            "Pool creation failed with invalid error message")
        self.log.info("%s creation failed as expected", pools[pool_idx].identifier)

        if dmg_nvme_size > 0:
            pool_idx += 1
            __nvme_size = dmg_nvme_size + nvme_delta_bytes
            self.log_step(
                f"Creating a pool with NVME oversubscription: scm_size={dmg_scm_size}, "
                f"nvme_size={__nvme_size}")
            pools[pool_idx].scm_size.update(dmg_scm_size, f"pools[{pool_idx}].scm_size")
            pools[pool_idx].nvme_size.update(__nvme_size, f"pools[{pool_idx}].nvme_size")
            if ranks is not None:
                pools[pool_idx].target_list.update(ranks, f"pools[{pool_idx}].target_list")
            error_msg = r"Pool should not be created: NVME oversubscription"
            with self.assertRaises(TestFail, msg=error_msg) as context_manager:
                pools[pool_idx].create()
            self.assertIn(
                "DER_NOSPACE",
                str(context_manager.exception),
                "Pool creation failed with invalid error message")
            self.log.info("%s creation failed as expected", pools[pool_idx].identifier)

        pool_idx += 1
        self.log_step(
            f"Creating a pool with 100%% of the available storage: scm_size={dmg_scm_size}, "
            f"nvme_size={dmg_nvme_size}")
        pools[pool_idx].scm_size.update(dmg_scm_size, f"pool[{pool_idx}].scm_size")
        if dmg_nvme_size > 0:
            pools[pool_idx].nvme_size.update(dmg_nvme_size, f"pool[{pool_idx}].nvme_size")
        if ranks is not None:
            pools[pool_idx].target_list.update(ranks, f"pool[{pool_idx}].target_list")
        pools[pool_idx].create()
        self.log.info("%s created successfully", pools[pool_idx].identifier)
        self.log_step(f"Verifying {pools[pool_idx].identifier} default attributes")
        self.__validate_default_pool_properties(pools[pool_idx])
        self.log_step(f"Destroying {pools[pool_idx].identifier}")
        pools[pool_idx].destroy()

    def __validate_default_pool_properties(self, pool):
        """Validate the properties of a pool against the default properties.

        Args:
            pool (TestPool): The pool object to validate.

        Raises:
            AssertionError: If any property does not match the expected value.
        """
        default_props = DEFAULT_POOL_PROPS.copy()
        fault_domains = pool.get_fault_domains(self.server_managers[0].ranks)
        self.log.debug("Fault domains for %s: %s", pool.identifier, fault_domains)
        default_props["rd_fac"] = min(default_props["rd_fac"], len(fault_domains) - 1)
        default_props["label"] = pool.label.value
        default_props["svc_list"] = pool.svc_ranks
        pool.validate_properties(pool.get_prop(), default_props)

    def check_pool_recycling(self, pool_count, scm_delta_bytes, nvme_delta_bytes=None):
        """Check the pool creation and destruction.

        Create and destroy a 100% pool for an arbitrary number of times.  At each iteration check if
        the size of the created pools are always the same.

        Args:
            pool_count (int): Number of pool to create and destroy.
            scm_delta_bytes (int): Allowed difference of the SCM pool storage.
            nvme_delta_bytes (int, optional): Allowed difference of the NVMe pool storage.  Defaults
                to None.
        """
        pools = []
        pools.extend(
            self.get_pool(namespace="/run/pool/*", create=False) for _ in range(pool_count))

        first_pool_size = None
        for index in range(pool_count):
            self.log_step(f"Creating pool {index} with all the available storage: size=100%%")
            pools[index].size.update("100%", f"pool[{index}].size")
            pools[index].create()
            pools[index].get_info()
            s_total = pools[index].info.pi_space.ps_space.s_total
            pool_size = int(s_total[0]), int(s_total[1])
            self.log.info(
                "%d created successfully: scm_size=%d, nvme_size=%d",
                pools[index].identifier, *pool_size)
            self.log_step(f"Destroying {pools[index].identifier}")
            pools[index].destroy()
            # Creating a pool immediately after destroy intermittently causes an error during the
            # create. Wait for a few seconds and check that the pool was destroyed.
            count = 0
            while True:
                self.log.info("Wait for a few seconds for the pool to be destroyed...")
                time.sleep(5)
                try:
                    self.dmg.pool_query(pool=pools[index].identifier)
                    self.log.info(
                        "Pool query worked. Pool hasn't been destroyed. Try again. %d", count)
                    count += 1
                except CommandFailure as error:
                    self.log.info("Pool query failed: %s", error)
                    self.log.info("%s destroyed successfully", pools[index].identifier)
                    break

            self.log_step("Checking SCM available storage")
            timeout = 3
            while timeout > 0:
                hosts = self.find_hosts_low_scm(90)
                if not hosts:
                    break
                for it in hosts:
                    self.log.info(
                        "Find hosts without enough available SCM: "
                        "timeout=%is, hosts=%s, path=%s, ratio=%f%%",
                        timeout, *it)
                time.sleep(1)
                timeout -= 1
            self.assertNotEqual(
                0, timeout,
                f"Destroying {pools[index].identifier} did not restore available SCM storage space")

            if first_pool_size is None:
                first_pool_size = pool_size
                continue
            self.log.info(
                "Difference of size with the pool %d and the first pool:"
                " scm=%s (%d bytes), nvme=%s (%d bytes)",
                index,
                bytes_to_human(abs(pool_size[0] - first_pool_size[0])),
                pool_size[0] - first_pool_size[0],
                bytes_to_human(abs(pool_size[1] - first_pool_size[1])),
                pool_size[1] - first_pool_size[1])

            self.assertAlmostEqual(
                pool_size[0],
                first_pool_size[0],
                delta=scm_delta_bytes,
                msg=f"{pools[index].identifier} with invalid SCM size")

            if nvme_delta_bytes is None:
                continue

            self.assertAlmostEqual(
                pool_size[1],
                first_pool_size[1],
                delta=nvme_delta_bytes,
                msg=f"{pools[index].identifier} with invalid NVMe size")

    def check_pool_distribution(self, scm_delta_bytes, nvme_delta_bytes=None):
        """Check if the storage used on each host is more or less uniform.

        Check if the difference of SCM and NVMe storage space used, by a pool on each engine, is
        acceptable.

        Args:
            scm_delta_bytes (int): Allowed difference of SCM storage size used on each engine.
            nvme_delta_bytes (int, optional): Allowed difference of NVMe storage size used on each
                engine.  Defaults to None.
        """
        self.log_step("Verifying storage used on each host is more or less uniform")
        result = self.dmg.storage_query_usage()

        scm_used_bytes = [sys.maxsize, 0]
        nvme_used_bytes = [sys.maxsize, 0]
        for host_storage in result["response"]["HostStorage"].values():
            scm_bytes = 0
            for scm_devices in host_storage["storage"]["scm_namespaces"]:
                scm_bytes += scm_devices["mount"]["total_bytes"]
                scm_bytes -= scm_devices["mount"]["avail_bytes"]
            if scm_bytes < scm_used_bytes[0]:
                scm_used_bytes[0] = scm_bytes
            if scm_bytes > scm_used_bytes[1]:
                scm_used_bytes[1] = scm_bytes

            if nvme_delta_bytes is None:
                continue

            nvme_bytes = 0
            for nvme_device in host_storage["storage"]["nvme_devices"]:
                if nvme_device["dev_state"] == "NORMAL":
                    for smd_device in (nvme_device["smd_devices"] or []):
                        nvme_bytes += smd_device["total_bytes"]
                        nvme_bytes -= smd_device["avail_bytes"]
            if nvme_bytes < nvme_used_bytes[0]:
                nvme_used_bytes[0] = nvme_bytes
            if nvme_bytes > nvme_used_bytes[1]:
                nvme_used_bytes[1] = nvme_bytes

        self.assertAlmostEqual(
            scm_used_bytes[0],
            scm_used_bytes[1],
            delta=scm_delta_bytes,
            msg="Data not evenly distributed among SCM devices")

        if nvme_delta_bytes is None:
            return

        self.assertAlmostEqual(
            nvme_used_bytes[0],
            nvme_used_bytes[1],
            delta=nvme_delta_bytes,
            msg="Data not evenly distributed among NVME devices")

    def check_pool_half_storage(self, scm_delta_bytes, nvme_delta_bytes=None):
        """Check the creation of one pool with half of the usable storage capacity.

        Create a pool with half the capacity of all servers.  Check the size of the pool created
        compared to the initial usable size.

        Args:
            scm_delta_bytes (int): Allowed difference of the SCM pool storage.
            nvme_delta_bytes (int): Allowed difference of the NVMe pool storage.
        """
        pools = []
        pools.append(self.get_pool(namespace="/run/pool/*", create=False))

        usable_bytes = self.get_usable_bytes()
        self.log.info("Usable bytes: scm_size=%d, nvme_size=%d", *usable_bytes)

        # pylint: disable-next=logging-format-truncated
        self.log_step("Creating pool with half of the available storage: size=50%")
        pools[0].size.update("50%")
        pools[0].create()
        pools[0].get_info()
        s_total = pools[0].info.pi_space.ps_space.s_total
        pool_size = (int(s_total[0]), int(s_total[1]))
        self.log.info(
            "%s created successfully: scm_size=%d, nvme_size=%d", pools[0].identifier, *pool_size)

        self.assertAlmostEqual(
            usable_bytes[0] // 2,
            pool_size[0],
            delta=scm_delta_bytes,
            msg="Pool with invalid SCM size")

        if nvme_delta_bytes is None:
            return

        nvme_bytes_per_rank = usable_bytes[1] // self.engines_count
        self.assertAlmostEqual(
            (nvme_bytes_per_rank // 2) * self.engines_count,
            pool_size[1],
            delta=nvme_delta_bytes,
            msg="Pool with invalid NVME size")
