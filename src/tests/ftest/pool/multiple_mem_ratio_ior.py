"""
(C) Copyright 2026 Hewlett Packard Enterprise Development LP

SPDX-License-Identifier: BSD-2-Clause-Patent
"""
from ior_test_base import IorTestBase
from test_utils_pool import POOL_NAMESPACE, get_pool_create_percentages


class MultipleMemRatioIor(IorTestBase):
    """Test IOR data integrity across pools with different memory ratios.

    :avocado: recursive
    """

    def test_multiple_mem_ratio_ior(self):
        """Create pools with different memory ratios and verify IOR data.

        Test steps:
        1. Create four pools with memory ratios of 10%, 25%, 50%, and 100%.
        2. Create a container on each pool.
        3. Write data to each container using 4 KiB IOR transfers.
        4. Read and verify the data in each container.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,ior
        :avocado: tags=MultipleMemRatioIor,test_multiple_mem_ratio_ior
        """
        if not self.server_managers[0].manager.job.using_control_metadata:
            self.cancel("This test requires metadata on SSD.")

        mem_ratios = self.params.get("mem_ratios", POOL_NAMESPACE)
        if not mem_ratios:
            self.fail("No pool memory ratios configured")
        sizes = get_pool_create_percentages(
            len(mem_ratios), self.params.get("size", POOL_NAMESPACE))
        write_flags = self.params.get("write_flags", "/run/ior/iorflags/*")
        read_flags = self.params.get("read_flags", "/run/ior/iorflags/*")
        if not write_flags or not read_flags:
            self.fail("Both IOR write_flags and read_flags must be configured")

        self.log_step("Create the pools")
        pools = []
        for ratio, size in zip(mem_ratios, sizes):
            self.log.info("Creating pool with mem-ratio=%s and size=%s", ratio, size)
            pool = self.get_pool(
                connect=False,
                mem_ratio=ratio,
                size=size)
            pools.append((ratio, pool))

        self.log_step("Create a container on each pool")
        datasets = [
            (ratio, pool, self.get_container(pool))
            for ratio, pool in pools
        ]

        self.log_step("Write data to every container with 4 KiB transfers")
        self.ior_cmd.flags.update(write_flags)
        for ratio, pool, container in datasets:
            self.log.info("Writing to %s, mem-ratio=%s", pool.identifier, ratio)
            self.pool = pool
            self.container = container
            self.ior_cmd.set_daos_params(pool, container.identifier)
            self.run_ior_with_pool(create_pool=False, timeout=self.ior_timeout)

        self.log_step("Read and verify data from every container")
        self.ior_cmd.flags.update(read_flags)
        for ratio, pool, container in datasets:
            self.log.info("Reading and verifying %s, mem-ratio=%s", pool.identifier, ratio)
            self.pool = pool
            self.container = container
            self.ior_cmd.set_daos_params(pool, container.identifier)
            self.run_ior_with_pool(create_pool=False, timeout=self.ior_timeout)

        self.log_step("Test passed")
