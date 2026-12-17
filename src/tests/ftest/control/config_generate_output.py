'''
  (C) Copyright 2018-2024 Intel Corporation.
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
'''
import os
from collections import defaultdict

import yaml
from apricot import TestWithServers
from dmg_utils import DmgCommand
from exception_utils import CommandFailure, ExpectedFailure
from storage_utils import has_numa_balance


class ConfigGenerateOutput(TestWithServers):
    """Test ID: DAOS-7274

    Verify dmg config generate output.

    :avocado: recursive
    """

    def __init__(self, *args, **kwargs):
        """Initialize a ConfigGenerateOutput object."""
        super().__init__(*args, **kwargs)

        self.def_provider = "ofi+tcp"
        self.allow_numa_imbalance = not has_numa_balance(
            os.path.join(self.test_env.common_dir, "storage.yaml"), self.log)
        self.use_tmpfs_scm = False
        self.storage_info = None

        # Data structure that store expected values.
        self.numa_node_to_pci_addrs = defaultdict(set)
        self.numa_node_to_blockdev = defaultdict(set)
        self.numa_node_to_interfaces = defaultdict(set)
        self.interface_to_providers = defaultdict(set)
        self.interface_set = set()

    def setUp(self):
        """Set up the test environment."""
        super().setUp()

        # Run a fresh dmg storage scan in case servers are continually running
        data = self.get_dmg_command().storage_scan()["response"]["HostStorage"]
        struct_hash = list(data.keys())[0]
        self.storage_info = data[struct_hash]["storage"]
        if self.storage_info["scm_namespaces"] is None:
            self.log.info("SCM namespaces are not configured, forcing tmpfs with --use-tmpfs-scm.")
            self.storage_info["scm_namespaces"] = []
            self.use_tmpfs_scm = True

    def prepare_expected_data(self):
        """Prepare expected values.

        Call dmg storage scan and network scan to collect expected values for NVMe, PMEM,
        and networking and create the following 4 dictionaries and 1 set.

        1. Create numa_node_to_pci_addrs. Key is socket_id from the output and value is a
        set of pci_addr(s) from the output.
        2. Create numa_node_to_blockdev. Key is numa_node from the output and value is a
        set of blockdev(s) from the output. (In the current CI env, there's only one
        blockdev per numa_node. However, dmg config generate output supports multiple
        SCM devices per engine, so make this as a set to support multiple blockdev(s) per
        numa_node.)
        3. Create numa_node_to_interfaces. Key is NumaNode from the output and value is a
        set of Device(s) from the output.
        4. Create interface_to_providers. Key is Device from the output and value is a
        set of Provider(s) from the output.
        5. Create interface_set. Set of Device(s) from the output.
        """
        dmg = self.get_dmg_command()

        # 1. Create numa_node_to_pci_addrs. Key is socket_id from the output and value is
        # a set of pci_addr(s) from the output.
        for nvme_device in self.storage_info["nvme_devices"]:
            socket_id = nvme_device["socket_id"]
            pci_addr = nvme_device["pci_addr"]
            bus_dev_fn = pci_addr.split(":", 1)[0]
            if len(bus_dev_fn) > 4:
                # Convert a dmg VMD style address to a standard PCI address:
                # e.g.,  -> d70605:01.00.0 -> 0000:d7:06.5
                pci_addr = f"0000:{bus_dev_fn[0:2]}:{bus_dev_fn[2:4]}.{int(bus_dev_fn[4:6])}"
            self.numa_node_to_pci_addrs[socket_id].add(pci_addr)
            self.numa_node_to_pci_addrs["all"].add(pci_addr)

        # 2. Create numa_node_to_blockdev. Key is numa_node from the output and value is a
        # set of blockdev(s) from the output.
        for scm_namespace in self.storage_info["scm_namespaces"]:
            numa_node = scm_namespace["numa_node"]
            blockdev = scm_namespace["blockdev"]
            self.numa_node_to_blockdev[numa_node].add(blockdev)
            self.numa_node_to_blockdev["all"].add(blockdev)

        # Call dmg network scan --provider=all --json for step 3, 4, and 5.
        network_out = dmg.network_scan(provider="all")

        # Check the status.
        if network_out["status"] != 0:
            self.log.error(network_out["error"])
            self.fail("dmg network scan failed!")

        # Get the hash and the Interfaces list.
        temp_dict = network_out["response"]["HostFabrics"]
        struct_hash = list(temp_dict.keys())[0]
        interfaces = temp_dict[struct_hash]["HostFabric"]["Interfaces"]

        # Fill in the dictionary and the set of interfaces.
        for interface in interfaces:
            numa_node = interface["NumaNode"]
            device = interface["Device"]
            provider = interface["Provider"]
            # 3. Create numa_node_to_interfaces. Key is NumaNode from the output and value
            # is a set of Device(s) from the output.
            self.numa_node_to_interfaces[numa_node].add(device)
            self.numa_node_to_interfaces["all"].add(device)
            # 4. Create interface_to_providers. Key is Device from the output and value is
            # a set of Provider(s) from the output.
            self.interface_to_providers[device].add(provider)
            # 5. Create interface_set. Set of Device(s) from the output.
            self.interface_set.add(device)

        self.log.info("numa_node_to_pci_addrs = %s", self.numa_node_to_pci_addrs)
        self.log.info("numa_node_to_blockdev = %s", self.numa_node_to_blockdev)
        self.log.info("numa_node_to_interfaces = %s", self.numa_node_to_interfaces)
        self.log.info("interface_to_providers = %s", self.interface_to_providers)
        self.log.info("interface_set = %s", self.interface_set)

    def check_errors(self, errors):
        """Check if there's any error in given list. If so, fail the test.

        Args:
            errors (list): List of errors.
        """
        if errors:
            self.fail("\n----- Errors detected! -----\n{}".format("\n".join(errors)))
        self.log.info("Test passed")

    def verify_ms_replica(self, host_port_input, failure_expected=None):
        """Run with given MS replica and verify the MS replica in the output.

        Args:
            host_port_input (str): Host:Port or just Host. Supports multiple MS replicas
                that are separated by comma.
            failure_expected (str): Expected error message. Set it to None if
                not expecting any error. Defaults to None.

        Returns:
            list: List or errors.
        """
        errors = []
        check = {}

        check["expected"] = host_port_input.split(",")
        if ":" not in host_port_input:
            # dmg automatically sets 10001 if it's not given in the input.
            check["expected"] = [f"{host}:10001" for host in check["expected"]]

        # Create a new DmgCommand and set its exit_status_exception to False to
        # make it not raise a TestFailure when the command failed. Then we'll be
        # able to check result.exit_status for our testing purpose.
        dmg = DmgCommand(self.bin)
        dmg.exit_status_exception = False

        try:
            result = dmg.config_generate(
                mgmt_svc_replicas=host_port_input, net_provider=self.def_provider,
                allow_numa_imbalance=self.allow_numa_imbalance, use_tmpfs_scm=self.use_tmpfs_scm)
        except CommandFailure as err:
            errors.append(f"Unexpected failure! {err}")

        if result.exit_status == 0 and failure_expected is None:
            try:
                yaml_data = yaml.safe_load(result.stdout)
                check["actual"] = yaml_data["mgmt_svc_replicas"]
                if sorted(check["expected"]) != sorted(check["actual"]):
                    errors.append(
                        f"Unexpected MS replica: {check['expected']} != {check['actual']}")
            except yaml.YAMLError as error:
                errors.append(f"Error loading dmg generated config!: {error}")
        elif result.exit_status == 0 and failure_expected is not None:
            errors.append(f"dmg command passed when expected to fail!: {result}")
        elif result.exit_status != 0 and failure_expected is not None:
            if failure_expected not in result.stderr_text:
                errors.append(
                    f"Missing expected error message in failed dmg command!: {result}")
        else:
            errors.append(f"dmg command failed when expected to pass!: {result}")

        return errors

    def gen_config_with_num_engines(self, num_engines, **kwargs):
        """Generate a configuration with the specified number of engines.

        Args:
            num_engines (int): number of engines to generate in the configuration.

        Raises:
            ExpectedFailure: if the configuration generation fails as expected.
            CommandFailure: if the configuration generation fails unexpectedly.

        Returns:
            dict: the generated configuration.
        """
        result = self.get_dmg_command().config_generate(
            num_engines=num_engines, allow_numa_imbalance=self.allow_numa_imbalance,
            use_tmpfs_scm=self.use_tmpfs_scm, **kwargs)
        if result.exit_status != 0:
            expected = ("ERROR: dmg: --num-engines and --allow-numa-imbalance flags are mutually "
                        "exclusive")
            if self.allow_numa_imbalance and expected in result.stdout:
                raise ExpectedFailure(
                    "Failed to generate config due to mutually exclusive --num-engines and "
                    "--allow-numa-imbalance flags")
            raise CommandFailure(f"Failed to generate config for {num_engines} engine(s)!")
        return yaml.safe_load(result.stdout)

    def test_basic_config(self):
        """Test basic configuration.

        Sanity check for the default arguments.

        1. Call dmg config generate (using default values)
        2. Verify scm_list value is in the SCM Namespace set of the correct numa node.
        e.g., /dev/pmem0 is in pinned_numa_node: 0 -> Verify that pmem0 is in the set of
        numa node 0.
        3. Verify bdev_list is in the NVMe PCI address set of correct socket ID.
        4. Verify fabric_iface is in the interface set of the correct numa node.
        5. Repeat for all engines.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate
        :avocado: tags=ConfigGenerateOutput,test_basic_config
        """
        # Get necessary storage and network info.
        self.prepare_expected_data()

        # 1. Call dmg config generate.
        self.log_step("Generating server configuration")
        result = self.get_dmg_command().config_generate(
            mgmt_svc_replicas="wolf-a", net_provider=self.def_provider,
            allow_numa_imbalance=self.allow_numa_imbalance, use_tmpfs_scm=self.use_tmpfs_scm)
        generated_yaml = yaml.safe_load(result.stdout)

        errors = []

        # Iterate engines and verify scm_list, bdev_list, and fabric_iface.
        engines = generated_yaml["engines"]
        for index, engine in enumerate(engines):
            scm_found = False
            nvme_found = False
            pinned_numa_node = engine["pinned_numa_node"]
            if self.allow_numa_imbalance:
                pinned_numa_node = "all"

            for storage in engine["storage"]:
                self.log_step(f"Verifying storage configuration for engine {index}")
                if storage["class"] == "ram":
                    scm_found = True
                    # Verify scm_list value is not set:
                    if "scm_list" in storage:
                        errors.append("unexpected scm_list field exists in ram tier")
                    # Verify scm_size value is not set:
                    if "scm_size" in storage:
                        errors.append("unexpected scm_size field exists in ram tier")

                if storage["class"] == "dcpm":
                    # 2. Verify the scm_list value is in the SCM Namespace set of the
                    # correct pinned numa node. e.g., If the value is /dev/pmem0 with
                    # pinned_numa_node: 0, check pmem0 is in the set for numa node 0.
                    scm_list = storage["scm_list"]
                    for scm_dev in scm_list:
                        device_name = scm_dev.split("/")[-1]
                        if device_name not in self.numa_node_to_blockdev[pinned_numa_node]:
                            errors.append(
                                f"Cannot find SCM device name {device_name} in expected list "
                                f"{self.numa_node_to_blockdev[pinned_numa_node]}")
                        scm_found = True

                # 3. Verify the bdev_list values are in the NVMe PCI address set of the
                # correct pinned numa node.
                if storage["class"] == "nvme":
                    bdev_list = storage["bdev_list"]
                    for pci_addr in bdev_list:
                        if pci_addr not in self.numa_node_to_pci_addrs[pinned_numa_node]:
                            errors.append(
                                f"Cannot find PCI address {pci_addr} in expected set "
                                f"{self.numa_node_to_pci_addrs[pinned_numa_node]}")
                        nvme_found = True

            if not scm_found:
                errors.append("No SCM devices found")
            if not nvme_found:
                errors.append("No NVMe devices found")

            # Verify fabric interface is in the interface set of the correct numa node.
            self.log_step(f"Verifying fabric configuration for engine {index}")
            fabric_iface = engine["fabric_iface"]
            if fabric_iface not in self.numa_node_to_interfaces[pinned_numa_node]:
                errors.append(
                    f"Cannot find fabric interface {fabric_iface} in expected set "
                    f"{self.numa_node_to_interfaces[pinned_numa_node]}")

        self.check_errors(errors)

    def test_tmpfs_scm_config(self):
        """Test tmpfs scm configuration.

        Sanity check for tmpfs scm parameters generated in config file when --use-tmpfs-scm flag
        is set.

        1. Call dmg config generate (using --use-tmpfs-scm flag)
        2. Verify class value is set to ram.
        3. Verify the scm_list value is not set.
        4. Verify the scm_size value is not set (as auto calculated on start).
        5. Iterate bdev_list address list and verify that it's in the NVMe PCI address set
        of the correct numa node.
        6. Get fabric_iface and verify that it's in the interface set.
        7. Repeat for all engines.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate
        :avocado: tags=ConfigGenerateOutput,test_tmpfs_scm_config
        """
        # Get necessary storage and network info.
        self.prepare_expected_data()

        errors = []

        # Call dmg config generate.
        self.log_step("Generating server configuration with --use-tmpfs-scm")
        result = self.get_dmg_command().config_generate(
            mgmt_svc_replicas="wolf-a", net_provider=self.def_provider, use_tmpfs_scm=True,
            control_metadata_path=self.test_dir, allow_numa_imbalance=self.allow_numa_imbalance)
        if result.exit_status != 0:
            errors.append("Config generate failed with use_tmpfs_scm = True!")
        generated_yaml = yaml.safe_load(result.stdout)

        # Iterate engines and verify class, scm_size, bdev_list, and fabric_iface.
        engines = generated_yaml["engines"]
        for index, engine in enumerate(engines):
            scm_found = False
            nvme_found = False
            pinned_numa_node = engine["pinned_numa_node"]
            if self.allow_numa_imbalance:
                pinned_numa_node = "all"

            for storage in engine["storage"]:
                self.log_step(f"Verifying storage configuration for engine {index}")
                if storage["class"] == "ram":
                    scm_found = True
                    # Verify scm_list value is not set:
                    if "scm_list" in storage:
                        errors.append("unexpected scm_list field exists in ram tier")
                    # Verify scm_size value is not set:
                    if "scm_size" in storage:
                        errors.append("unexpected scm_size field exists in ram tier")
                elif storage["class"] == "dcpm":
                    scm_found = True
                    errors.append("Unexpected storage tier class dcpm, want ram")

                # Verify the bdev_list values are in the NVMe PCI address set of the
                # correct numa node.
                if storage["class"] == "nvme":
                    bdev_list = storage["bdev_list"]
                    for pci_addr in bdev_list:
                        if pci_addr not in self.numa_node_to_pci_addrs[pinned_numa_node]:
                            errors.append(
                                f"Cannot find PCI address {pci_addr} in expected set "
                                f"{self.numa_node_to_pci_addrs[pinned_numa_node]}")
                        nvme_found = True

            if not scm_found:
                errors.append("No SCM devices found")
            if not nvme_found:
                errors.append("No NVMe devices found")

            # Verify fabric interface values are in the interface set of the correct numa
            # node.
            self.log_step(f"Verifying fabric configuration for engine {index}")
            fabric_iface = engine["fabric_iface"]
            if fabric_iface not in self.numa_node_to_interfaces[pinned_numa_node]:
                errors.append(
                    f"Cannot find fabric interface {fabric_iface} in expected set "
                    f"{self.numa_node_to_interfaces[pinned_numa_node]}")

        self.check_errors(errors)

    def test_mgmt_svc_replicas_single(self):
        """Test --ms-replica with single MS replica with and without port.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate,mgmt_svc_replicas
        :avocado: tags=ConfigGenerateOutput,test_mgmt_svc_replicas_single
        """
        errors = []

        # Single AP.
        errors.extend(self.verify_ms_replica("wolf-a"))

        # Single AP with a valid port.
        errors.extend(self.verify_ms_replica("wolf-a:12345"))

        self.check_errors(errors)

    def test_mgmt_svc_replicas_odd(self):
        """Test --ms-replicas with odd number of MS replicas.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate,mgmt_svc_replicas
        :avocado: tags=ConfigGenerateOutput,test_mgmt_svc_replicas_odd
        """
        errors = []

        # Odd AP.
        errors.extend(self.verify_ms_replica("wolf-a,wolf-b,wolf-c"))

        # Odd AP with port.
        errors.extend(self.verify_ms_replica("wolf-a:12345,wolf-b:12345,wolf-c:12345"))

        self.check_errors(errors)

    def test_mgmt_svc_replicas_invalid(self):
        """Test --ms-replicas with invalid port.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate,mgmt_svc_replicas
        :avocado: tags=ConfigGenerateOutput,test_mgmt_svc_replicas_invalid
        """
        errors = []

        # Even AP.
        errors.extend(self.verify_ms_replica("wolf-a,wolf-b", "non-odd"))

        # Single AP with an invalid port.
        errors.extend(self.verify_ms_replica("wolf-a:abcd", "invalid MS replica port"))

        # Odd AP with both valid and invalid port.
        errors.extend(
            self.verify_ms_replica(
                "wolf-a:12345,wolf-b:12345,wolf-c:abcd", "invalid MS replica port"))

        self.check_errors(errors)

    def test_mgmt_svc_replicas_same_ap_repeated(self):
        """Test --ms-replicas with the same MS replicas repeated.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate,mgmt_svc_replicas
        :avocado: tags=ConfigGenerateOutput,test_mgmt_svc_replicas_same_ap_repeated
        """
        errors = []

        errors.extend(self.verify_ms_replica("wolf-a,wolf-a,wolf-a",
                                             "duplicate MS replica addresses"))

        self.check_errors(errors)

    def test_num_engines(self):
        """Test --num-engines.

        1. Using the NVMe PCI dictionary, find the number of keys. i.e., number
        of Socket IDs. This would determine the maximum number of engines.
        2. Call dmg config generate --num-engines=<1 to max_engines>. Should
        pass.
        3. Call dmg config generate --num-engines=<max_engines + 1> Should fail.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate
        :avocado: tags=ConfigGenerateOutput,test_num_engines
        """
        # Get necessary storage and network info.
        self.prepare_expected_data()

        # Find the maximum number of engines we can use. With the possibility of NUMA imbalance,
        # use 2.
        max_engines = self.params.get("max_engines", "/run/test_params/*")
        self.log.info("max_engines threshold = %s", max_engines)

        dmg = DmgCommand(self.bin)
        dmg.exit_status_exception = False
        errors = []

        # Call dmg config generate --num-engines=<1 to max_engines>
        for num_engines in range(1, max_engines + 1):
            self.log_step(f"Generating server config for {num_engines} engine(s)")
            try:
                generated_config = self.gen_config_with_num_engines(
                    num_engines, mgmt_svc_replicas="wolf-a", net_provider=self.def_provider)
            except ExpectedFailure as e:
                self.log.info(
                    "Expected failure generating config for %s engine(s): %s", num_engines, e)
                continue
            except CommandFailure as e:
                errors.append(f"Failed to generate config for {num_engines} engine(s): {e}")
                continue
            actual_num_engines = len(generated_config["engines"])

            # Verify the number of engine field.
            self.log_step(f"Verifying number of engine field for {num_engines} engine(s)")
            if actual_num_engines != num_engines:
                errors.append(
                    f"Unexpected number of engine field! Expected = {num_engines}; "
                    f"Actual = {actual_num_engines}")

        # Verify that max_engines + 1 fails.
        self.log_step(f"Generating server config for {num_engines + 1} engine(s) - should fail")
        try:
            self.gen_config_with_num_engines(
                num_engines + 1, mgmt_svc_replicas="wolf-a", net_provider=self.def_provider)
            errors.append(f"Host + invalid num engines succeeded with {max_engines + 1}!")
        except (ExpectedFailure, CommandFailure) as e:
            self.log.info(
                "Expected failure generating config for %s engine(s): %s", num_engines + 1, e)

        self.check_errors(errors)

    def test_scm_only(self):
        """Test --scm-only.

        1. Call dmg config generate --scm-only=False. Iterate the engines field and
        verify that there's a bdev_list field.
        2. Call dmg config generate --scm-only=True. Iterate the engines field and
        verify that there's no bdev_list field.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate
        :avocado: tags=ConfigGenerateOutput,test_scm_only
        """
        # Get necessary storage and network info.
        self.prepare_expected_data()

        dmg = DmgCommand(self.bin)
        dmg.exit_status_exception = False

        errors = []

        # Call dmg config generate with --scm-only=False
        self.log_step("Generating server config with --scm-only=False")
        result = dmg.config_generate(
            mgmt_svc_replicas="wolf-a", scm_only=False, net_provider=self.def_provider,
            allow_numa_imbalance=self.allow_numa_imbalance, use_tmpfs_scm=self.use_tmpfs_scm)
        if result.exit_status != 0:
            errors.append("config generate failed with scm_only = False!")
        generated_yaml = yaml.safe_load(result.stdout)

        # Iterate the engines and verify that there is a bdev_list field in each nvme tier.
        engines = generated_yaml["engines"]
        for index, engine in enumerate(engines):
            self.log_step(f"Verifying storage configuration for engine {index}")
            nvme_found = False
            for tier in engine["storage"]:
                if tier["class"] == "nvme":
                    nvme_found = True
                    if "bdev_list" not in tier:
                        errors.append("no bdev_list field exists with --scm-only=False!")
            if not nvme_found:
                errors.append("no nvme tier exists with --scm-only=False!")

        self.log_step("Generating server config with --scm-only=True")
        # Call dmg config generate with --scm-only=True
        result = dmg.config_generate(
            mgmt_svc_replicas="wolf-a", scm_only=True, net_provider=self.def_provider,
            allow_numa_imbalance=self.allow_numa_imbalance, use_tmpfs_scm=self.use_tmpfs_scm)
        if result.exit_status != 0:
            errors.append("config generate failed with scm_only = True!")
        generated_yaml = yaml.safe_load(result.stdout)

        # Iterate the engines and verify that there is no nvme tier.
        engines = generated_yaml["engines"]
        for index, engine in enumerate(engines):
            self.log_step(f"Verifying storage configuration for engine {index}")
            for tier in engine["storage"]:
                if tier["class"] == "nvme":
                    errors.append("nvme tier exists with --scm-only=True!")

        self.check_errors(errors)

    def test_net_class(self):
        """Test --net-class.

        1. Iterate the interface set and count the number of elements that
        starts with "ib". This would be our ib_count threshold that we can set
        --num-engines with --net-class=infiniband.
        2. Call dmg config generate --net-class=infiniband
        --num-engines=<1 to ib_count> and verify that it works.
        3. In addition, verify provider using the dictionary. i.e., iterate
        "engines" fields and verify "provider" is in the list where key is
        "fabric_iface".
        4. Similarly find eth_count and call dmg config generate
        --net-class=ethernet --num-engines=<1 to eth_count> and verify that it
        works.
        5. As in ib, also verify provider using the dictionary. i.e., iterate
        "engines" fields and verify "provider" is in the list where key is
        "fabric_iface".

        :avocado: tags=all,full_regression
        :avocado: tags=hw,hw_vmd,medium
        :avocado: tags=control,dmg_config_generate
        :avocado: tags=ConfigGenerateOutput,test_net_class
        """
        # Get necessary storage and network info.
        self.prepare_expected_data()

        # Get ib_count threshold.
        ib_count = 0
        for interface in self.interface_set:
            if interface[:2] == "ib":
                ib_count += 1
        self.log.info("ib_count = %d", ib_count)

        dmg = DmgCommand(self.bin)
        dmg.exit_status_exception = False
        errors = []

        # Call dmg config generate --num-engines=<1 to ib_count>
        # --net-class=infiniband. Should pass.
        for num_engines in range(1, ib_count + 1):
            # dmg config generate should pass.
            self.log_step(f"Generating server config for {num_engines} engine(s) with infiniband")
            try:
                generated_config = self.gen_config_with_num_engines(
                    num_engines, mgmt_svc_replicas="wolf-a", net_class="infiniband",
                    net_provider=self.def_provider)
            except ExpectedFailure as e:
                self.log.info(
                    "Expected failure generating config for %s engine(s): %s", num_engines, e)
                continue
            except CommandFailure as e:
                errors.append(
                    f"Failed to generate config for {num_engines} engine(s) with "
                    f"--net-class=infiniband: {e}")
                continue

            for index, engine in enumerate(generated_config["engines"]):
                self.log_step(f"Verifying fabric configuration for engine {index}")
                fabric_iface = engine["fabric_iface"]
                provider = engine["provider"]
                # Verify fabric_iface field, e.g., ib0 by checking the
                # dictionary keys.
                if not self.interface_to_providers[fabric_iface]:
                    errors.append(f"Unexpected fabric_iface! {fabric_iface}")
                elif provider not in self.interface_to_providers[fabric_iface]:
                    # Now check the provider field, e.g., ofi+tcp by
                    # checking the corresponding list in the dictionary.
                    errors.append(
                        f"Unexpected provider in fabric_iface! provider = {provider}; "
                        f"fabric_iface = {fabric_iface}")

        # Call dmg config generate --num-engines=<ib_count + 1>
        # --net-class=infiniband. Too many engines. Should fail.
        self.log_step(
            f"Generating server config for {ib_count + 1} engine(s) with infiniband - should fail")
        try:
            self.gen_config_with_num_engines(
                ib_count + 1, mgmt_svc_replicas="wolf-a", net_class="infiniband",
                net_provider=self.def_provider)
            errors.append(
                f"config generate succeeded with --net-class=infiniband num_engines "
                f"= {ib_count + 1}!")
        except (ExpectedFailure, CommandFailure) as e:
            self.log.info(
                "Expected failure generating config for %s engine(s) with --net-class=infiniband: "
                "%s", ib_count + 1, e)

        # Get eth_count threshold.
        eth_count = 0
        for interface in self.interface_set:
            if interface[:3] == "eth":
                eth_count += 1
        self.log.info("eth_count = %d", eth_count)

        # Call dmg config generate --num-engines=<1 to eth_count>
        # --net-class=ethernet. Should pass.
        for num_engines in range(1, eth_count + 1):
            # dmg config generate should pass.
            self.log_step(f"Generating server config for {num_engines} engine(s) with ethernet")
            try:
                generated_config = self.gen_config_with_num_engines(
                    num_engines, mgmt_svc_replicas="wolf-a", net_class="ethernet",
                    net_provider=self.def_provider)
            except ExpectedFailure as e:
                self.log.info(
                    "Expected failure generating config for %s engine(s): %s", num_engines, e)
                continue
            except CommandFailure as e:
                errors.append(
                    f"Failed to generate config for {num_engines} engine(s) with "
                    f"--net-class=ethernet: {e}")
                continue

            for index, engine in enumerate(generated_config["engines"]):
                self.log_step(f"Verifying fabric configuration for engine {index}")
                fabric_iface = engine["fabric_iface"]
                provider = engine["provider"]
                # Verify fabric_iface field, e.g., eth0 by checking the
                # dictionary keys.
                if not self.interface_to_providers[fabric_iface]:
                    errors.append(f"Unexpected fabric_iface! {fabric_iface}")
                elif provider not in self.interface_to_providers[fabric_iface]:
                    # Now check the provider field, e.g., ofi+tcp by
                    # checking the corresponding list in the dictionary.
                    errors.append(
                        f"Unexpected provider in fabric_iface! provider = {provider}; "
                        f"fabric_iface = {fabric_iface}")

        # Call dmg config generate --num-engines=<eth_count + 1>
        # --net-class=ethernet. Too many engines. Should fail.
        self.log_step(
            f"Generating server config for {eth_count + 1} engine(s) with ethernet - should fail")
        try:
            self.gen_config_with_num_engines(
                eth_count + 1, mgmt_svc_replicas="wolf-a", net_class="ethernet",
                net_provider=self.def_provider)
            errors.append(
                f"config generate succeeded with --net-class=ethernet num_engines "
                f"= {eth_count + 1}!")
        except (ExpectedFailure, CommandFailure) as e:
            self.log.info(
                "Expected failure generating config for %s engine(s) with --net-class=ethernet: "
                "%s", eth_count + 1, e)

        self.check_errors(errors)
