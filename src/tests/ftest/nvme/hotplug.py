"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import threading
import time
from queue import Empty, Queue

from apricot import TestWithServers
from ClusterShell.NodeSet import NodeSet
from dmg_utils import get_storage_query_device_info
from general_utils import nodeset_append_suffix
from ior_utils import thread_run_ior
from job_manager_utils import get_job_manager
from run_utils import command_as_user, run_remote

HOTPLUG_DEVICE_TIMEOUT = 300
MIN_CTRLRS_PER_ENGINE = 2


class NvmeHotplug(TestWithServers):
    """Test Class Description: Exercises NVMe hotplug handling, including a basic live
    unplug/re-plug/rebind cycle, and the full disk-replacement procedure (fault, hot-swap,
    replace, LED reset).

    :avocado: recursive
    """

    def setUp(self):
        """Set up for test case."""
        super().setUp()
        self.dmg = self.get_dmg_command().copy()
        self.dmg_host = self.hostlist_servers[0]
        if self.dmg.hostlist_suffix:
            self.dmg_host = nodeset_append_suffix([self.dmg_host], self.dmg.hostlist_suffix)[0]
        self.verify_device_count()

    def verify_device_count(self):
        """Verify each engine on the first server host has enough NVMe controllers to hot-swap.

        An engine's system xstream (sys target) uses one SSD and the engine stops if that SSD is
        removed, so every engine needs at least one other controller that can be hot-removed while
        it keeps running. A host without enough NVMe controllers for the configured engines cannot
        run this test, so fail with the controller count found for each rank.
        """
        ranks = self.server_managers[0].get_host_ranks(NodeSet(self.hostlist_servers[0]))
        if not ranks:
            self.fail(f"No engine ranks found on {self.hostlist_servers[0]}")
        ctrlrs = {str(rank): set() for rank in ranks}
        for device in get_storage_query_device_info(self.dmg, host=self.dmg_host):
            ctrlrs.setdefault(str(device['rank']), set()).add(device['ctrlr']['pci_addr'])
        self.log.info(
            "NVMe controllers per engine rank on %s: %s",
            self.dmg_host, {rank: sorted(addrs) for rank, addrs in ctrlrs.items()})
        too_few = {
            rank: len(ctrlrs[str(rank)]) for rank in ranks
            if len(ctrlrs[str(rank)]) < MIN_CTRLRS_PER_ENGINE}
        if too_few:
            self.fail(
                f"Each of the {len(ranks)} engine(s) on {self.hostlist_servers[0]} needs at least "
                f"{MIN_CTRLRS_PER_ENGINE} NVMe controllers (one is used by the sys target); "
                f"controllers found per rank: {too_few}")

    def select_device(self):
        """Select a device on the first server that can be hot-removed while its engine runs.

        Setting faulty or removing an SSD used by an engine's system xstream (sys target) stops
        the engine. Hot-removal applies to a whole PCI controller, so a controller is excluded if
        any of its namespaces is used by the sys target.

        Returns:
            dict: device information for the selected device.

        """
        devices = get_storage_query_device_info(self.dmg, host=self.dmg_host)
        sys_ctrlrs = set()
        self.log.info("Devices on %s:", self.dmg_host)
        for device in devices:
            self.log.info(
                "  %s: pci_addr=%s, rank=%s, roles=%s, has_sys_xs=%s, dev_state=%s, tgt_ids=%s",
                device['uuid'], device['ctrlr']['pci_addr'], device['rank'], device['roles'],
                device['has_sys_xs'], device['ctrlr']['dev_state'], device['tgt_ids'])
            if str(device['has_sys_xs']).lower() == 'true':
                sys_ctrlrs.add(device['ctrlr']['pci_addr'])
        candidates = [
            device for device in devices
            if device['ctrlr']['pci_addr'] not in sys_ctrlrs
            and device['ctrlr']['dev_state'] == 'NORMAL' and device['tgt_ids']]
        if not candidates:
            self.fail(
                f"No NVMe device without sys target (has_sys_xs) usage found on "
                f"{self.dmg_host}; each engine needs multiple SSDs in an all-role tier")
        device = self.random.choice(candidates)
        self.log.info(
            "Selected device %s (%s) on rank %s",
            device['uuid'], device['ctrlr']['pci_addr'], device['rank'])
        return device

    def wait_for_device(self, description, check, timeout=90, interval=5):
        """Poll the devices on the first server until one passes the check.

        Args:
            description (str): description of the expected device for log messages.
            check (callable): returns True for the device information being waited for.
            timeout (int, optional): seconds to wait before giving up. Defaults to 90.
            interval (int, optional): seconds to sleep between checks. Defaults to 5.

        Returns:
            dict: the matching device information, or None if the timeout was reached.

        """
        self.log.info("Waiting up to %ss for %s", timeout, description)
        start = time.time()
        while True:
            for device in get_storage_query_device_info(self.dmg, host=self.dmg_host):
                if check(device):
                    return device
            if time.time() - start >= timeout:
                self.log_device_inventory(f"after waiting for {description}")
                return None
            time.sleep(interval)

    def log_device_inventory(self, reason):
        """Log all discovered devices and states to aid hotplug failure diagnosis.

        Args:
            reason (str): reason for capturing the inventory.

        """
        self.log.error("Storage device inventory %s:", reason)
        for device in get_storage_query_device_info(self.dmg, host=self.dmg_host):
            self.log.error(
                "  %s: pci_addr=%s, rank=%s, roles=%s, has_sys_xs=%s, dev_state=%s, tgt_ids=%s",
                device['uuid'], device['ctrlr']['pci_addr'], device['rank'], device['roles'],
                device['has_sys_xs'], device['ctrlr']['dev_state'], device['tgt_ids'])

    def wait_for_device_state(self, uuid, dev_state, timeout=90):
        """Poll until the device with a UUID reaches an expected dev_state.

        Args:
            uuid (str): UUID of the device to check.
            dev_state (str): expected dev_state, e.g. NORMAL/NEW/EVICTED/UNPLUGGED.
            timeout (int, optional): seconds to wait before giving up. Defaults to 90.

        Returns:
            dict: the matching device information, or None if the timeout was reached.

        """
        return self.wait_for_device(
            f"device {uuid} to reach the {dev_state} state",
            lambda device: device['uuid'] == uuid and device['ctrlr']['dev_state'] == dev_state,
            timeout)

    def write_sysfs(self, host, path):
        """Write '1' to a sysfs PCI control file as root.

        Args:
            host (str): host on which to write the file.
            path (str): sysfs file to write.

        Returns:
            bool: whether the write succeeded.

        """
        command = f"echo 1 | {command_as_user(f'tee {path}', 'root')} > /dev/null"
        return run_remote(self.log, NodeSet(host), command).passed

    def rescan_pci_bus(self, host):
        """Rescan the PCI bus to re-plug any removed devices.

        Args:
            host (str): host on which to rescan the PCI bus.

        Returns:
            list: a list of any errors detected.

        """
        if self.write_sysfs(host, "/sys/bus/pci/rescan"):
            return []
        return [f"Failed to rescan the PCI bus on {host}"]

    def remove_device(self, host, device):
        """Simulate an unplug of a device via sysfs and wait for it to be reported as unplugged.

        Args:
            host (str): host on which to remove the device.
            device (dict): device information of the device to remove.

        """
        uuid = device['uuid']
        pci_addr = device['ctrlr']['pci_addr']
        self.log_step(f"Simulating unplug of device {uuid} ({pci_addr}) on {host}")
        # Restore the device on the PCI bus if the test ends before it is re-plugged
        self.register_cleanup(self.rescan_pci_bus, host=host)
        if not self.write_sysfs(host, f"/sys/bus/pci/devices/{pci_addr}/remove"):
            self.fail(f"Failed to remove device {pci_addr} on {host}")
        if self.wait_for_device_state(uuid, "UNPLUGGED") is None:
            self.fail(f"Device {uuid} not in expected UNPLUGGED state after removal")
        # The engine only reattaches a re-plugged device once teardown of the removed one is done
        time.sleep(10)

    def replug_device(self, host, device, wipe=False):
        """Simulate a re-plug of a removed device and rebind it to the user space driver.

        Args:
            host (str): host on which to re-plug the device.
            device (dict): device information of the removed device.
            wipe (bool, optional): wipe the device's existing metadata header before rebinding,
                to simulate a blank replacement drive, since the same physical device is reused.
                Only safe to use while the owning engine remains running throughout (e.g. a live
                disk-replacement); an offline engine restarted against a wiped device whose SMD
                record no longer matches will fail to start. Defaults to False.

        """
        pci_addr = device['ctrlr']['pci_addr']
        self.log_step(f"Simulating re-plug of device {pci_addr} via a PCI bus rescan on {host}")
        errors = self.rescan_pci_bus(host)
        if errors:
            self.fail(errors[0])
        if wipe:
            self.wipe_device_header(host, pci_addr, device['ctrlr_namespace_id'])
        self.rebind_device(host, pci_addr)

    def wipe_device_header(self, host, pci_addr, nsid):
        """Wipe the start of a kernel-bound NVMe namespace block device.

        Erase the SPDK blobstore/SMD metadata header while the kernel NVMe driver owns the
        device. When rebound to the user space driver, it appears as a blank replacement
        without requiring a physical swap.

        Args:
            host (str): host on which to run the wipe command.
            pci_addr (str): PCI address of the device to wipe.
            nsid (int): NVMe namespace ID used by DAOS on the device.

        """
        self.log_step(f"Wiping device {pci_addr} to simulate a blank replacement drive on {host}")
        # With native NVMe multipath the controller lists the nvme<S>c<C>n<N> path device, whose
        # block device is the nvme<S>n<N> head
        find_dev = (
            f"for ns in /sys/bus/pci/devices/{pci_addr}/nvme/nvme*/nvme*n*; do "
            f"if [ \"$(cat $ns/nsid 2>/dev/null)\" = \"{nsid}\" ]; then "
            "basename $ns | sed -E 's/^(nvme[0-9]+)c[0-9]+(n[0-9]+)$/\\1\\2/'; break; fi; done")
        dd_cmd = command_as_user(
            "dd if=/dev/zero of=/dev/$dev bs=1M count=10 oflag=direct status=none", "root")
        wipe_cmd = (
            "dev=''; for _ in $(seq 30); do "
            f"dev=$({find_dev}); "
            "if [ -n \"$dev\" ] && [ -b \"/dev/$dev\" ]; then break; fi; dev=''; sleep 1; done; "
            "if [ -z \"$dev\" ]; then "
            f"echo \"No kernel block device found for {pci_addr} namespace {nsid}\" >&2; exit 1; "
            f"fi; echo \"Wiping /dev/$dev\"; {dd_cmd}")
        if not run_remote(self.log, NodeSet(host), wipe_cmd).passed:
            self.fail(f"Failed to wipe device {pci_addr} on {host}")

    def rebind_device(self, host, pci_addr):
        """Rebind a hot-plugged NVMe SSD from the kernel driver to the user space driver.

        Args:
            host (str): host on which to issue the dmg storage nvme-rebind command.
            pci_addr (str): PCI address of the device to rebind.

        """
        self.log_step(f"Rebinding device {pci_addr} to the user space driver on {host}")
        self.dmg.storage_nvme_rebind(host=host, pci_address=pci_addr)
        driver_path = f"/sys/bus/pci/devices/{pci_addr}/driver"
        command = (
            f"driver_path=$(readlink -f {driver_path}) || exit 1; "
            'driver=${driver_path##*/}; echo "$driver"; '
            'case "$driver" in vfio-pci|uio_pci_generic|igb_uio) exit 0;; *) exit 1;; esac')
        result = run_remote(self.log, NodeSet(host), command)
        if not result.passed:
            self.fail(f"Device {pci_addr} on {host} is not bound to a supported user space driver")
        for hosts, output in result.all_stdout.items():
            self.log.info("Device %s on %s is bound to %s", pci_addr, hosts, output.strip())

    def check_ior_result(self, ior_thread, thread_queue):
        """Wait for the single IOR job and require a successful result."""
        ior_thread.join()
        try:
            result = thread_queue.get_nowait()
        except Empty:
            self.fail("IOR thread exited without reporting a result")
        if result["result"].exit_status != 0:
            self.fail(f"IOR job {result['job_id']} failed: {result['result']}")

    def wait_for_ior_writes(self, ior_thread, thread_queue, initial_free, timeout=120):
        """Wait for IOR to consume NVMe space in the test pool before faulting the device.

        Args:
            ior_thread (threading.Thread): thread running the IOR command.
            thread_queue (Queue): queue receiving the IOR result.
            initial_free (int): free NVMe bytes before starting IOR.
            timeout (int, optional): maximum seconds to wait for writes. Defaults to 120.

        """
        self.log.info("Waiting up to %ss for IOR writes to consume NVMe space", timeout)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            free = self.pool.get_pool_free_space("nvme")
            if not ior_thread.is_alive():
                self.check_ior_result(ior_thread, thread_queue)
                self.fail("IOR finished before the device could be marked faulty")
            if free < initial_free:
                self.log.info("Free NVMe space dropped from %s to %s bytes", initial_free, free)
                return
            ior_thread.join(timeout=0.5)
        self.fail(f"No decrease in free NVMe space detected within {timeout}s")

    def test_nvme_online_disk_replug(self):
        """Verify a basic, live NVMe hotplug: with the owning engine kept running throughout,
        simulate an unplug/re-plug of one of its devices, rebind it to the user space driver, and
        verify the engine automatically reattaches it to a 'NORMAL' state on the same rank.

        This models a real maintenance scenario, e.g. a drive being reseated or a transient PCI
        disconnect/reconnect, without requiring the engine to be taken down. Since the same
        physical device is reused (this harness has no way to physically swap a drive) and its
        on-disk metadata is preserved, the engine recognizes it as the device it already owns
        and reattaches it automatically; no rank/target restart is needed or performed.

        Test steps:
            1. Start the DAOS servers with multiple engines per host, each engine with multiple
               SSDs in a single all-role tier.
            2. Select a device not used by its engine's sys target, with the engine left running.
            3. Simulate an unplug of the device via sysfs and verify it becomes 'UNPLUGGED'.
            4. Simulate a re-plug via a PCI bus rescan.
            5. Rebind the device to the user space driver with 'dmg storage nvme-rebind'.
            6. Verify 'dmg storage query list-devices' shows the engine automatically
               reattached the device to the same rank, in a 'NORMAL' state.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=nvme,hotplug
        :avocado: tags=NvmeHotplug,test_nvme_online_disk_replug
        """
        host = self.hostlist_servers[0]

        self.log_step("Selecting a device not used by the sys target")
        device = self.select_device()
        uuid = device['uuid']
        pci_addr = device['ctrlr']['pci_addr']
        rank = device['rank']

        self.remove_device(host, device)
        self.replug_device(host, device)

        self.log_step("Verifying the engine automatically reattached the device")
        new_device = self.wait_for_device_state(
            uuid, "NORMAL", timeout=HOTPLUG_DEVICE_TIMEOUT)
        if new_device is None:
            self.fail(f"Device {uuid} not in expected NORMAL state after rebind")
        if new_device['ctrlr']['pci_addr'] != pci_addr:
            self.fail(
                f"Device {uuid} reattached at unexpected PCI address "
                f"{new_device['ctrlr']['pci_addr']}, expected {pci_addr}")
        if new_device['rank'] != rank:
            self.fail(f"Device {uuid} attributed to rank {new_device['rank']}, expected {rank}")

        self.log.info("Test passed")

    def test_nvme_online_disk_replacement(self):
        """Verify the full disk-replacement procedure: fault a device during I/O, simulate a
        physical hot-swap, replace the faulty device with the new one, and verify the pool
        recovers its usable space.

        Test steps:
            1. Select a device not used by its engine's sys target.
            2. Create a pool and container, and start an IOR write workload in the background.
            3. Once IOR starts consuming NVMe space, mark the device faulty with
               'dmg storage set nvme-faulty' and wait for rebuild to complete.
            4. Verify the device state becomes 'EVICTED'.
            5. Wait for IOR to complete and verify it reported no errors.
            6. Simulate a hot-swap of the faulty device via sysfs, verifying it becomes
               'UNPLUGGED', then wipe its existing metadata header to simulate a blank
               replacement drive, since the same physical device is reused, and rebind it to the
               user space driver.
            7. Verify 'dmg storage query list-devices' shows the new device as 'NEW'.
            8. Replace the old device entry with the new one using 'dmg storage replace nvme'.
            9. Verify the new device reaches the 'NORMAL' state.
            10. Verify the pool's usable NVMe space increases after the replacement.
            11. Reset the LED state of the replaced device.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=nvme,hotplug
        :avocado: tags=NvmeHotplug,test_nvme_online_disk_replacement
        """
        host = self.hostlist_servers[0]

        self.log_step("Selecting a device not used by the sys target")
        device = self.select_device()
        old_uuid = device['uuid']
        pci_addr = device['ctrlr']['pci_addr']

        self.log_step("Creating a pool and container, and starting an IOR write workload")
        self.pool = self.get_pool(connect=False)
        self.container = self.get_container(self.pool)
        job_manager = get_job_manager(self, subprocess=None, timeout=120)
        thread_queue = Queue()
        ior_kwargs = {
            "thread_queue": thread_queue,
            "job_id": 1,
            "test": self,
            "manager": job_manager,
            "log": "ior_write_hotplug.log",
            "hosts": self.hostlist_clients,
            "path": self.workdir,
            "slots": None,
            "pool": self.pool,
            "container": self.container,
            "processes": self.params.get("np", "/run/ior/client_processes/*"),
            "ppn": self.params.get("ppn", "/run/ior/client_processes/*"),
            "intercept": None,
            "plugin_path": None,
            "dfuse": None,
            "display_space": False,
            "fail_on_warning": False,
            "namespace": "/run/ior/*",
        }
        ior_thread = threading.Thread(target=thread_run_ior, kwargs=ior_kwargs)
        initial_free = self.pool.get_pool_free_space("nvme")
        ior_thread.start()
        self.wait_for_ior_writes(ior_thread, thread_queue, initial_free)

        self.log_step(f"Marking device {old_uuid} ({pci_addr}) faulty after detecting IOR writes")
        self.dmg.storage_set_faulty(host=host, uuid=old_uuid)
        self.pool.wait_for_rebuild_to_start()
        self.pool.wait_for_rebuild_to_end()

        self.log_step("Verifying the device state is 'EVICTED'")
        if self.wait_for_device_state(old_uuid, "EVICTED") is None:
            self.fail(f"Device {old_uuid} not in expected EVICTED state")

        self.log_step("Waiting for IOR to complete and checking for errors")
        self.check_ior_result(ior_thread, thread_queue)
        free_nvme_degraded = self.pool.get_pool_free_space("nvme")
        self.log.info(
            "Free NVMe space with device %s evicted: %s", old_uuid, free_nvme_degraded)

        self.remove_device(host, device)
        self.replug_device(host, device, wipe=True)

        self.log_step("Verifying the new device is 'NEW'")
        new_device = self.wait_for_device(
            f"a new device at {pci_addr} in the NEW state",
            lambda dev: (dev['ctrlr']['pci_addr'] == pci_addr and dev['uuid'] != old_uuid
                         and dev['ctrlr']['dev_state'] == "NEW"),
            timeout=HOTPLUG_DEVICE_TIMEOUT)
        if new_device is None:
            self.fail(f"No new device in expected NEW state found at {pci_addr}")
        new_uuid = new_device['uuid']

        self.log_step(f"Replacing device {old_uuid} with {new_uuid}")
        self.dmg.storage_replace_nvme(host=host, old_uuid=old_uuid, new_uuid=new_uuid)
        self.pool.wait_for_rebuild_to_start()
        self.pool.wait_for_rebuild_to_end()

        self.log_step("Verifying the replaced device reaches the 'NORMAL' state")
        if self.wait_for_device_state(
                new_uuid, "NORMAL", timeout=HOTPLUG_DEVICE_TIMEOUT) is None:
            self.fail(f"Device {new_uuid} not in expected NORMAL state after replacement")

        self.log_step("Verifying the pool usable NVMe space increases after replacement")
        if not self.pool.check_free_space(
                expected_nvme=">" + str(free_nvme_degraded), timeout=120):
            self.fail("Pool usable NVMe space did not increase after device replacement")

        self.log_step(f"Resetting the LED state of device {new_uuid}")
        self.dmg.storage_led_identify(host=self.dmg_host, reset=True, ids=new_uuid)
        self.log.info("Test passed")
