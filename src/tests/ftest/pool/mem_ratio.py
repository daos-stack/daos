"""
  (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import json

from apricot import TestWithServers
from general_utils import bytes_to_human, list_to_str, report_errors
from test_utils_pool import POOL_NAMESPACE, get_pool_create_percentages


class MemRatioTest(TestWithServers):
    """Test the dmg pool create --mem_ratio argument.

    :avocado: recursive
    """

    def check_insufficient_size(self, error):
        """Check for an insufficient pool size error during pool creation.

        Args:
            error (Exception): the error raised during pool creation
        """
        self.log.debug("Verifying Pool creation failure: %s", error)
        pattern_methods = (
            ("(Insufficient scm size|No space on storage target)",
             self.server_managers[0].search_engine_logs),
            ("requested NVMe capacity too small",
             self.server_managers[0].search_control_logs)
        )
        for pattern, method in pattern_methods:
            result = method(pattern)
            for data in result.output:
                if data.passed and not data.timeout:
                    # Expected failure detected in at least one of the logs
                    self.log.debug("Pool create failure expected due to: '%s'", pattern)
                    return
        raise error

    @staticmethod
    def readable_bytes(size):
        """Get a display string for a bytes value.

        Args:
            size (int): the size in bytes

        Returns:
            str: bytes displayed as human readable with the original value
        """
        return f"{bytes_to_human(int(size)):>9} ({size})"

    def test_mem_ratio(self):
        """Create multiple pools using different --mem_ratio arguments to define which fraction
        of meta blob size is used for the memory file size in each pool.

        Test steps:
        1. Define a list of mem ratio percentages to use to create pools
            a. For PMEM do not specify a --mem_ratio argument (not supported)
            b. For MD on SSD define 5 pools: 1-25%, 26-50%, 51-75%, 76-99%, and 100%
        2. Create a pool for each mem ratio percentage
            a. Verify the listed metadata storage and memory file sizes match the --mem_ratio
        3. Query the pools
            a. Verify the listed metadata storage and memory file sizes match the --mem_ratio

        :avocado: tags=all,pr
        :avocado: tags=hw,medium
        :avocado: tags=pool
        :avocado: tags=MemRatioTest,test_mem_ratio
        """
        MEM_RATIO_TOLERANCE = 2.0  # Percentage points

        dmg = self.get_dmg_command()
        kwargs_list = [{"dmg": dmg.copy()}]
        if self.server_managers[0].manager.job.using_control_metadata:
            # Additional pools for MD on SSD
            _ratios = [
                100,
                None,
                self.random.randint(1, 99) + self.random.randint(1, 99) / 100,
                self.random.randint(1, 25),
                self.random.randint(26, 50),
                self.random.randint(51, 75),
                self.random.randint(76, 99)]
            _sizes = get_pool_create_percentages(len(_ratios), self.params.get("size",
                                                                               POOL_NAMESPACE))

            kwargs_list[0]["size"] = _sizes[0]
            kwargs_list[0]["mem_ratio"] = _ratios[0]
            for index in range(1, len(_ratios)):
                kwargs_list.append({
                    "dmg": dmg.copy(),
                    "size": _sizes[index],
                    "mem_ratio": _ratios[index],
                    "query_on_create_error": True})

        # Create pools with different --mem_ratio arguments
        self.log_step(f"Creating {len(kwargs_list)} pool(s)")
        pools = self.get_pools(kwargs_list, dmg=dmg, error_handler=self.check_insufficient_size)
        if len(pools) < len(kwargs_list):
            self.fail(f"Test failed to create a minimum of {len(kwargs_list)} pools with "
                      "various mem-ratios")

        # Collect the pool create output values
        data = {}
        errors = []
        for pool in pools:
            name = str(pool)
            _result = json.loads(pool.dmg.result.stdout)
            data[name] = {"mem-ratio": pool.mem_ratio.value, "size": pool.size.value}
            try:
                data[name]["tier_bytes"] = _result["response"]["tier_bytes"]
                data[name]["mem_file_bytes"] = _result["response"]["mem_file_bytes"]
                data[name]["create_ratio"] = round(
                    int(data[name]["mem_file_bytes"]) / int(data[name]["tier_bytes"][0]) * 100)
                if data[name]["mem-ratio"]:
                    _difference = abs(data[name]["mem-ratio"] - data[name]["create_ratio"])
                    if _difference > MEM_RATIO_TOLERANCE:
                        errors.append(
                            f"{name} - Mem ratio ({data[name]['mem-ratio']}) differs from pool "
                            f"create ({data[name]['create_ratio']}) by {_difference}")
            except (IndexError, KeyError, TypeError, ValueError) as error:
                # Unexpected response from pool create
                data[name]["tier_bytes"] = "<ERROR>"
                data[name]["mem_file_bytes"] = "<ERROR>"
                data[name]["create_ratio"] = 0
                errors.append(f"{name} - Unexpected dmg pool create response: {error} / {_result}")

        # Verify the pool blob and memory file sizes align with the requested mem ratio
        self.log_step(f"Query the {len(pools)} pool(s)")
        for pool in pools:
            name = str(pool)
            _query = dmg.pool_query(pool.identifier)
            try:
                data[name]["total_engines"] = _query["response"]["total_engines"]
                data[name]["tier_stats(query)"] = {}
                for item in _query["response"]["tier_stats"]:
                    data[name]["tier_stats(query)"][item["media_type"]] = item["total"]
                data[name]["mem_file_bytes(query)"] = _query["response"]["mem_file_bytes"]
                data[name]["query_ratio"] = round(
                    int(data[name]["mem_file_bytes(query)"])
                    / int(data[name]["tier_stats(query)"]["scm"]) * 100)
                if data[name]["mem-ratio"]:
                    _difference = abs(data[name]["mem-ratio"] - data[name]["query_ratio"])
                    if _difference > MEM_RATIO_TOLERANCE:
                        errors.append(
                            f"{name} - Mem ratio ({data[name]['mem-ratio']}) differs from pool "
                            f"query ({data[name]['query_ratio']}) by {_difference}")
            except (IndexError, KeyError, TypeError, ValueError) as error:
                data[name]["total_engines"] = "<ERROR>"
                data[name]["tier_stats(query)"] = "<ERROR>"
                data[name]["mem_file_bytes(query)"] = "<ERROR>"
                data[name]["query_ratio"] = 0
                errors.append(f"{name} - Unexpected dmg pool query response: {error} / {_query}")

        # Report the test results
        if not data:
            self.fail(f"Error collecting data from {len(pools)} pool(s)")
        _format = "%-54s  %-4s  %-9s  %-52s  %-14s  %-12s  %-13s  %-64s  %-21s  %s"
        _keys = ["Pool",
                 "size",
                 "mem-ratio",
                 "tier_bytes",
                 "mem_file_bytes",
                 "create_ratio",
                 "total_engines",
                 "tier_stats(query)",
                 "mem_file_bytes(query)",
                 "query_ratio"]
        self.log.debug(_format, *_keys)
        self.log.debug(
            _format, "-" * 54, "-" * 4, "-" * 9, "-" * 52, "-" * 14, "-" * 12, "-" * 13, "-" * 64,
            "-" * 21, "-" * 11)
        for name, info in data.items():
            items = [name]
            for key in _keys[1:]:
                if isinstance(info[key], list):
                    _display = [self.readable_bytes(value) for value in info[key]]
                    items.append(list_to_str(_display, ", "))
                elif isinstance(info[key], dict):
                    _display = [
                        f"{key}: {self.readable_bytes(value)}" for key, value in info[key].items()]
                    items.append(list_to_str(_display, ", "))
                elif "mem_file_bytes" in name:
                    items.append(self.readable_bytes(info[key]))
                else:
                    items.append(str(info[key]))
            self.log.debug(_format, *items)

        report_errors(self, errors)
        self.log.info("Test passed")
