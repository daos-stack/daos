"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import json
import os
import re
from shlex import quote
from uuid import uuid4

from apricot import TestWithServers
from dmg_utils import get_storage_query_device_info
from general_utils import get_journalctl, journalctl_time, wait_for_result
from run_utils import command_as_user, run_remote


class StorageSmdStaleTest(TestWithServers):
    """Test Class Description:

    Verify startup RAS events when an SMD-assigned SSD is replaced offline.

    :avocado: recursive
    """

    def setup_servers(self, server_groups=None, version=None):
        """Select one SSD per engine before preparing or formatting either storage mode.

        launch.py generates 'storage: auto' tiers for the requested mode (PMem or MD-on-SSD),
        but assigns every detected SSD and, in MD-on-SSD mode, can split roles across several
        tiers. Trimming to one SSD per engine before the server config is written guarantees
        that the SSD borrowed from engine 1 is the only one unknown to engine 0's SMD and has
        the same roles as the SSD it replaces.
        """
        super().setup_servers(server_groups, version)
        if len(self.hostlist_servers) != 1 or len(self.server_managers) != 1:
            self.fail("Test requires one server host")
        manager = self.server_managers[0]
        job = manager.manager.job
        if len(job.engine_params) != 2:
            self.fail("Test requires two engines")
        if not manager.get_config_value("disable_engine_auto_restart"):
            self.fail("Test requires engine auto-restart to be disabled")

        for engine in job.engine_params:
            tiers = engine.storage.get_yaml_data().get("storage", [])
            if not tiers:
                self.fail("Test requires storage configured by launch.py --nvme")
            scm = tiers[0]
            if job.using_control_metadata:
                if scm["class"] != "ram":
                    self.fail("Test requires RAM SCM in MD-on-SSD mode")
            elif scm["class"] != "dcpm":
                self.fail("Test requires PMem SCM when MD-on-SSD is not configured")

            nvme = next(
                (tier for tier in tiers if tier["class"] == "nvme" and tier.get("bdev_list")), None)
            if nvme is None:
                self.fail("Test requires an NVMe SSD for each engine")
            nvme["bdev_list"] = nvme["bdev_list"][:1]
            if job.using_control_metadata:
                nvme["bdev_roles"] = ["data", "meta", "wal"]
            else:
                nvme.pop("bdev_roles", None)
            engine.storage.override_params({"storage": [scm, nvme]})

    def _run_server_command(self, command):
        """Run a checked root command on the single test server."""
        result = run_remote(
            self.log, self.hostlist_servers,
            command_as_user(f"sh -c {quote(command)}", "root"), timeout=30)
        if not result.passed:
            self.fail(f"Server command failed: {command}\n{result.joined_stdout}")
        return result.joined_stdout

    def _get_devices(self):
        """Return the assigned SSDs for engine 0 and engine 1, in that order."""
        manager = self.server_managers[0]
        addresses = manager.manager.job.get_engine_values("bdev_list")
        if len(addresses) != 2 or any(not value or len(value) != 1 for value in addresses):
            self.fail("Test requires two engines with one NVMe SSD each")

        device_info = get_storage_query_device_info(self.get_dmg_command())
        devices = []
        for engine_addresses in addresses:
            address = engine_addresses[0]
            matches = [
                device for device in device_info
                if device["ctrlr"]["pci_addr"].lower() == address.lower()
                and device["tgt_ids"]]
            if len(matches) != 1:
                self.fail("Test requires one assigned namespace per direct (non-VMD) NVMe SSD")
            devices.append(matches[0])

        old_device = devices[0]
        new_device = devices[1]
        self.assertNotEqual(old_device["rank"], new_device["rank"])
        self.assertNotEqual(old_device["uuid"], new_device["uuid"])
        self.assertEqual(old_device["roles"], new_device["roles"])
        return old_device, new_device

    def _replacement_config(self, old_device, new_device):
        """Build engine 0's replacement configuration without changing the server."""
        job = self.server_managers[0].manager.job
        if job.using_control_metadata:
            config_root = os.path.join(job.control_metadata.path.value, "daos_control", "engine0")
        else:
            config_root = job.get_engine_values("scm_mount")[0]
        config_path = os.path.join(config_root, "daos_nvme.conf")
        config = json.loads(self._run_server_command(f"cat -- {quote(config_path)}"))

        bdev_subsystems = [
            subsystem for subsystem in config["subsystems"] if subsystem["subsystem"] == "bdev"]
        self.assertEqual(len(bdev_subsystems), 1, "Expected one bdev subsystem")
        bdev_config = bdev_subsystems[0]["config"]
        controllers = [
            entry for entry in bdev_config if entry["method"] == "bdev_nvme_attach_controller"]
        self.assertEqual(len(controllers), 1, "Expected exactly one controller for engine 0")
        controller = controllers[0]["params"]
        self.assertEqual(controller["traddr"].lower(), old_device["ctrlr"]["pci_addr"].lower())
        # Retain the controller name, which encodes the storage roles.
        controller["traddr"] = new_device["ctrlr"]["pci_addr"]

        hotplug = [entry for entry in bdev_config if entry["method"] == "bdev_nvme_set_hotplug"]
        self.assertEqual(len(hotplug), 1, "Expected a hotplug configuration entry")
        # The original SSD is still physically present and must not be rediscovered.
        hotplug[0]["params"]["enable"] = False
        return config_path, config

    def _use_replacement(self, old_device, new_device):
        """Stop both engines and change engine 0's SSD, with recovery registered first."""
        manager = self.server_managers[0]
        ranks = [old_device["rank"], new_device["rank"]]
        config_path, config = self._replacement_config(old_device, new_device)
        backup_path = f"{config_path}.smd-stale-{uuid4()}"
        self.register_cleanup(
            self._restore_config, config_path=config_path, backup_path=backup_path, ranks=ranks)

        self.log_step("Stop both engines without clearing their SMD")
        manager.stop_ranks(ranks)
        self.assertFalse(
            manager.check_rank_state(ranks, ["stopped"], max_checks=30),
            "Both engines must stop before changing device assignments")

        self.log_step("Expose engine 1's SSD to engine 0 without updating engine 0's SMD")
        # Moving the original makes the backup atomic; a failed copy/write can still be undone.
        self._run_server_command(
            f"mv -- {quote(config_path)} {quote(backup_path)} && "
            f"cp -p -- {quote(backup_path)} {quote(config_path)} && "
            f"printf '%s\\n' {quote(json.dumps(config))} > {quote(config_path)}")

    def _restore_config(self, config_path, backup_path, ranks):
        """Restore the NVMe configuration and verify both engines can rejoin."""
        manager = self.server_managers[0]
        try:
            manager.stop_ranks(ranks, force=True)
        finally:
            # Restore even after a stop error. Rename consumes the backup on success;
            # on failure it stays intact for recovery. It may not exist if setup failed early.
            self._run_server_command(
                f"if test -e {quote(backup_path)}; then "
                f"mv -f -- {quote(backup_path)} {quote(config_path)}; fi")

        failed = manager.check_rank_state(ranks, ["stopped"], max_checks=30)
        if failed:
            return [f"Ranks did not stop before recovery: {failed}"]

        self.log_step("Restart both engines with their original SSDs and SMD")
        manager.start_ranks(ranks)
        failed = manager.check_rank_state(ranks, ["joined"], max_checks=30)
        if failed:
            return [f"Ranks did not rejoin after restoring the NVMe configuration: {failed}"]
        return []

    def _verify_ras_events(self, since, old_uuid, new_uuid):
        """Find both startup events and an exit event for the same engine PID."""
        expected_messages = {
            "device_unplugged": "",
            "device_smd_stale": (
                rf"msg: \[SMD stale: dev {re.escape(old_uuid)} "
                rf"\(tgt:-?[0-9]+ type:[012]\) replaced by {re.escape(new_uuid)}\]"),
            "engine_died": r"msg: \[DAOS engine 0 exited unexpectedly:",
        }
        matching_pids = set()
        journal = ""

        def _search():
            nonlocal journal, matching_pids
            journal = "\n".join(
                result["data"] for result in get_journalctl(
                    hosts=self.hostlist_servers, since=since, until=journalctl_time(),
                    journalctl_type="daos_server"))
            event_pids = {}
            for event, message in expected_messages.items():
                pattern = (
                    rf"id: \[{event}\].*sev: \[ERROR\].*{message}"
                    r".*pid: \[([1-9][0-9]*)\]")
                event_pids[event] = set(re.findall(pattern, journal))
            matching_pids = set.intersection(*event_pids.values())
            return bool(matching_pids)

        if not wait_for_result(self.log, _search, timeout=30):
            self.fail(
                "Missing ERROR device_unplugged, device_smd_stale or engine_died events "
                f"for the same PID:\n{journal}")
        self.assertEqual(len(matching_pids), 1, "Unexpected multiple engine startup attempts")
        pid = matching_pids.pop()
        self.log.info("Both SSD RAS events and engine exit were received for PID %s", pid)

        def _process_exited():
            return run_remote(
                self.log, self.hostlist_servers,
                command_as_user(f"test ! -d /proc/{pid}", "root"),
                verbose=False, timeout=10).passed

        self.assertTrue(
            wait_for_result(self.log, _process_exited, timeout=10),
            f"Failed engine PID {pid} is still present")

    def test_storage_smd_stale(self):
        """Jira ID: DAOS-20149

        Test Description:
            Verify that an engine reports an offline SSD replacement before it exits.

            Requires one host with two engines and at least two direct (non-VMD) NVMe SSDs;
            one SSD is used per engine. The storage mode is selected at launch time:
              PMem:      launch.py -ts <host> --nvme=auto control/storage_smd_stale.py
              MD-on-SSD: launch.py -ts <host> --nvme=auto_md_on_ssd control/storage_smd_stale.py
            PMem keeps SMD on SCM and uses DATA SSDs; MD-on-SSD keeps SMD in the control
            metadata directory and assigns all roles to each engine's single SSD.

            1. Stop both engines without erasing either SMD.
            2. Point engine 0's NVMe config at engine 1's SSD, which engine 0's SMD does
               not know about.
            3. Start only engine 0 and verify that it fails to start.
            4. Verify device_unplugged, device_smd_stale and engine_died RAS events for the
               same engine PID, and that the process has exited.
            5. Cleanup restores the original NVMe config and restarts both engines.

        :avocado: tags=all,full_regression
        :avocado: tags=hw,medium
        :avocado: tags=control,ras,storage
        :avocado: tags=StorageSmdStaleTest,test_storage_smd_stale
        """
        self.log_step("Identify the assigned SSD UUID and rank for each engine")
        old_device, new_device = self._get_devices()
        self._use_replacement(old_device, new_device)

        self.log_step("Attempt engine 0 startup and verify the RAS events and process exit")
        since = journalctl_time()
        start_dmg = self.get_dmg_command().copy()
        start_dmg.exit_status_exception = False
        start_dmg.system_start(ranks=str(old_device["rank"]))
        self.assertNotEqual(start_dmg.result.exit_status, 0, "Startup unexpectedly succeeded")
        self._verify_ras_events(since, old_device["uuid"].lower(), new_device["uuid"].lower())

        manager = self.server_managers[0]
        self.assertFalse(
            manager.check_rank_state([old_device["rank"]], ["errored", "stopped"], max_checks=30),
            "Engine 0 did not remain stopped after the failed startup")
        self.assertFalse(
            manager.check_rank_state([new_device["rank"]], ["stopped"]),
            "The engine lending its SSD must remain stopped")
