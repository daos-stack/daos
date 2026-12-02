"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import shlex
import time

from apricot import TestWithServers
from ClusterShell.NodeSet import NodeSet
from run_utils import run_remote, stop_processes

WAIT_TIMEOUT = 60
# Matches replaceableMemberFilter in lib/control/storage.go.
REPLACEABLE_STATES = ("excluded", "stopped", "errored", "unresponsive")


class StorageFormatReplaceTest(TestWithServers):
    """Verify dmg storage format --replace recovers a rank after storage media loss.

    :avocado: recursive
    """

    def simulate_storage_loss(self, host):
        """Stop the selected server, remove its stored identity and restart it for format."""
        server = self.server_managers[0]
        job = server.manager.job
        detected, running = stop_processes(self.log, host, job.command_regex)
        if not detected or running:
            self.fail(f"Cannot simulate storage loss on {host}: detected={detected}, "
                      f"still running={running}")

        scm_mount = job.get_engine_values("scm_mount")[0]
        marker = None
        if job.using_control_metadata:
            # Engine exit may unmount the ramdisk. Leave it mounted and non-empty
            # while wiping the separate control metadata so restart has to clear it.
            mount = shlex.quote(scm_mount)
            ensure_mounted = f"sudo mountpoint -q {mount} || sudo mount -t tmpfs tmpfs {mount}"
            if not run_remote(self.log, host, ensure_mounted).passed:
                self.fail(f"Unable to mount stale ramdisk at {scm_mount} on {host}")
            marker = shlex.quote(f"{scm_mount}/stale-ramdisk-marker")
            if not run_remote(self.log, host, f"sudo touch {marker}").passed:
                self.fail(f"Unable to seed stale ramdisk at {scm_mount} on {host}")
            server.clean_mount(host, job.control_metadata.path.value)
        else:
            server.clean_mount(host, scm_mount, index=0)
            if job.using_dcpm:
                # Removing files leaves ext4 intact; wipe its signature to require SCM format.
                for device in job.get_engine_values("scm_list")[0]:
                    command = f"sudo wipefs -a {shlex.quote(device)}"
                    if not run_remote(self.log, host, command).passed:
                        self.fail(f"Unable to wipe PMem device {device} on {host}")

        server.restart_for_format(host)
        if marker and not run_remote(self.log, host, f"sudo test ! -e {marker}").passed:
            self.fail(f"Stale ramdisk contents survived restart on {host}")

    def wait_for_rank_states(self, rank, valid_states):
        """Return the snapshot with the target rank in a valid state and all peers joined."""
        server = self.server_managers[0]
        other_ranks = server.ranks.keys() - {rank}
        deadline = time.monotonic() + WAIT_TIMEOUT
        while True:
            data = server.get_current_state()
            rank_ready = rank in data and data[rank]["state"] in valid_states
            others_joined = all(r in data and data[r]["state"] == "joined" for r in other_ranks)
            if rank_ready and others_joined:
                return data
            if time.monotonic() >= deadline:
                self.fail(f"Timed out waiting for rank {rank} in {valid_states} and "
                          f"peers {other_ranks} joined. Last system query: {data}")
            time.sleep(1)

    def test_storage_format_replace(self):
        """A rank whose storage was lost rejoins with the same rank after --replace.

        :avocado: tags=all,daily_regression
        :avocado: tags=vm,hw,medium
        :avocado: tags=control,system_startup,storage_format_replace
        :avocado: tags=StorageFormatReplaceTest,test_storage_format_replace
        """
        self.start_servers()
        server = self.server_managers[0]
        host = NodeSet(self.random.choice(server.hosts.difference(self.mgmt_svc_replicas)))
        rank = server.get_host_ranks(host)[0]
        before_state = server.get_current_state()

        self.log_step(f"Simulate storage media loss for rank {rank} on {host}")
        self.simulate_storage_loss(host)
        self.wait_for_rank_states(rank, REPLACEABLE_STATES)

        self.log_step(f"Replace rank {rank}'s storage with 'dmg storage format --replace'")
        self.get_dmg_command().storage_format(replace=True, rank=rank, hosts=host)

        self.log_step(f"Rank {rank} rejoins with its original rank reclaimed")
        after_state = self.wait_for_rank_states(rank, ("joined",))

        self.log_step(
            f"Verify rank {rank} rejoined with a new UUID and all other ranks kept theirs")
        self.assertEqual(
            set(before_state), set(after_state),
            f"System membership changed after --replace: before={before_state} "
            f"after={after_state}")
        self.assertNotEqual(
            before_state[rank]["uuid"], after_state[rank]["uuid"],
            f"Rank {rank} kept its original UUID after --replace instead of being reformatted")
        for other_rank in before_state.keys() - {rank}:
            self.assertEqual(
                before_state[other_rank]["uuid"], after_state[other_rank]["uuid"],
                f"Rank {other_rank}'s UUID changed unexpectedly after replacing rank {rank}")

        # Refresh the harness's record of the replaced rank before teardown.
        server.verify_expected_states(set_expected=True)
