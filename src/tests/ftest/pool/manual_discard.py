"""
  (C) Copyright 2026 Hewlett Packard Enterprise Development LP

  SPDX-License-Identifier: BSD-2-Clause-Patent
"""
import os
import shlex
import time

from apricot import TestWithServers
from run_utils import run_local

# src/include/daos/common.h
DAOS_FAIL_ALWAYS = 0x4000000
DAOS_REBUILD_DISABLE = (1 << 16) | 0x11

# Phase names in dmg pool query-discard JSON output.
NEVER = "never"
DISCARDING = "discarding"
QUIESCING = "quiescing"
DONE = "done"

# Source name in dmg pool query-discard JSON output.
MANUAL_SOURCE = "manual"


class PoolManualDiscard(TestWithServers):
    """Exercise manual discard on a live engine before DATA_SYNC reintegration.

    :avocado: recursive
    """

    def set_rebuild_fault(self, fail_loc=0):
        """Set fail_loc on every engine; return cleanup-compatible errors."""
        errors = []
        command = shlex.quote(os.path.join(self.bin, "daos_debug_set_params"))
        for rank in sorted(self.server_managers[0].ranks):
            result = run_local(
                self.log,
                f"{command} -s {shlex.quote(self.server_group)} -r {rank} -v {fail_loc}",
                timeout=30)
            if not result.passed:
                errors.append(f"Failed to set fail_loc={fail_loc:#x} on rank {rank}")
        return errors

    def verify_exclude_skipped_rebuild(self, pool):
        """Require evidence that exclude returned before scheduling any rebuild task."""
        pattern = f"{pool.uuid.lower()[:8]}: Rebuild is disabled for all pools"
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            result = self.server_managers[0].search_engine_logs(pattern)
            if any(data.passed and data.stdout for data in result.output):
                return
            time.sleep(1)
        self.fail(
            "Missing rebuild-suppression log: use a fault-injection build and enable "
            "DEBUG logging with DD_MASK=rebuild")

    def wait_for_discard(self, pool, rank):
        """Poll the requested rank until DONE, failing on errors or timeout."""
        timeout = self.params.get("discard_timeout", "/run/manual_discard/*", 180)
        deadline = time.monotonic() + timeout
        states = None
        while time.monotonic() < deadline:
            states = pool.dmg.pool_query_discard(pool.identifier, str(rank))["response"]["states"]
            self.assertEqual(len(states), 1, f"Unexpected discard response: {states}")
            state = states[0]
            self.assertEqual(state["rank"], rank, f"Unexpected discard rank: {states}")
            self.assertEqual(state["query_status"], 0, f"Discard query failed: {states}")
            self.assertEqual(state["status"], 0, f"Discard failed: {states}")
            self.assertIn(state["phase"], (DISCARDING, QUIESCING, DONE),
                          f"Unexpected discard phase: {states}")
            if state["phase"] == DONE:
                return
            time.sleep(1)
        self.fail(f"Discard did not finish within {timeout}s: {states}")

    def verify_rank_log(self, pool, rank, message):
        """Require the target rank's engine log to contain the specified message for this pool."""
        manager = self.server_managers[0]
        host = manager.get_host(rank)
        pattern = f"{pool.uuid.lower()[:8]}: {message}"
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            result = manager.search_engine_logs(pattern)
            for data in result.output:
                if host in data.hosts and data.passed and data.stdout:
                    self.log.info("Verified rank %s on %s: %s", rank, host, data.stdout)
                    return
            time.sleep(1)
        self.fail(f"Missing engine log for pool {pool.uuid}, rank {rank} on {host}: {message}")

    def restore_no_map_rank(self, rank):
        """Restore a stopped or system-excluded no-map rank; return cleanup errors."""
        manager = self.server_managers[0]
        state = manager.get_current_state()[rank]["state"]
        if state == "adminexcluded":
            manager.system_clear_exclude([rank])
            if manager.check_rank_state([rank], ["excluded"], max_checks=60):
                return [f"Failed to clear system exclusion of rank {rank}"]
            state = "excluded"
        if state in ("stopped", "excluded"):
            manager.start_ranks([rank])
        elif state != "joined":
            return [f"Cannot safely restore rank {rank} in state {state}"]
        if manager.check_rank_state([rank], ["joined"], max_checks=60):
            return [f"Failed to restore rank {rank} to joined"]
        return []

    def wait_for_rank_domain_exclude(self, pool, rank, excluded):
        """Wait for rank-domain exclusion to commit after all its targets are DOWN."""
        timeout = self.params.get("discard_timeout", "/run/manual_discard/*", 180)
        deadline = time.monotonic() + timeout
        updated = None
        # All targets are already DOWN, so automatic exclusion advances the version
        # through a domain update. Neither disabled_ranks nor dead_ranks alone proves
        # that the domain has been excluded.
        expected_version = excluded["version"] + 1
        while time.monotonic() < deadline:
            updated = pool.query()["response"]
            self.assertEqual(updated["disabled_ranks"], [rank],
                             "Disabled ranks changed during rank-domain exclusion")
            self.assertEqual(updated["disabled_targets"], excluded["disabled_targets"],
                             "Disabled target count changed during rank-domain exclusion")
            self.assertEqual(updated["rebuild"], excluded["rebuild"],
                             "Unexpected rebuild during rank-domain exclusion")
            if updated["version"] > excluded["version"]:
                self.assertEqual(updated["version"], expected_version,
                                 "Unexpected pool map update during rank-domain exclusion")
                self.assertNotIn(rank, updated["svc_reps"],
                                 "Excluded rank is still a pool service replica")
                self.verify_rank_log(
                    pool, updated["svc_ldr"],
                    f"exclude 1 ranks: map_version={expected_version}: ")
                return updated
            time.sleep(1)
        raise AssertionError(f"Rank {rank} domain was not excluded within {timeout}s: {updated}")

    def restart_excluded_rank(self, pool, rank, excluded):
        """Restart a system-excluded non-leader after domain commit, keeping targets DOWN."""
        manager = self.server_managers[0]
        self.assertNotEqual(excluded["svc_ldr"], rank, "Do not restart the pool service leader")
        properties = manager.dmg.system_get_prop(properties="self_heal")["response"]
        self.assertEqual(len(properties), 1, f"Unexpected system properties: {properties}")
        self.assertEqual(properties[0]["key"], "self_heal",
                         f"Unexpected system property: {properties[0]}")
        self.assertIn("pool_exclude", properties[0]["value"].split(";"),
                      "The no-map test requires system self_heal to include pool_exclude")
        # LIFO cleanup restores the engine before clearing the previously registered
        # process-wide rebuild fault.
        self.register_cleanup(self.restore_no_map_rank, rank=rank)
        self.log_step(f"Stop and system-exclude rank {rank} on {manager.get_host(rank)}")
        manager.stop_ranks([rank], force=True)
        self.assertFalse(manager.check_rank_state([rank], ["stopped", "excluded"], max_checks=60),
                         f"Rank {rank} did not stop")
        manager.system_exclude([rank])
        self.assertFalse(manager.check_rank_state([rank], ["adminexcluded"], max_checks=60),
                         f"Rank {rank} was not system-excluded")
        excluded = self.wait_for_rank_domain_exclude(pool, rank, excluded)

        self.log_step(f"Clear system exclusion and restart rank {rank}")
        manager.system_clear_exclude([rank])
        self.assertFalse(manager.check_rank_state([rank], ["excluded"], max_checks=60),
                         f"System exclusion of rank {rank} was not cleared")
        manager.start_ranks([rank])
        self.assertFalse(manager.check_rank_state([rank], ["joined"], max_checks=60),
                         f"Rank {rank} did not rejoin the system")
        self.assertFalse(self.set_rebuild_fault(DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS),
                         "Failed to set the rebuild fault")
        restarted = pool.query()["response"]
        self.assertEqual(restarted["version"], excluded["version"],
                         "Pool map changed while restarting the excluded rank")
        self.assertEqual(restarted["disabled_ranks"], [rank],
                         "Disabled ranks changed after restarting the excluded rank")
        self.assertNotIn(rank, restarted["svc_reps"],
                         f"Restarted rank {rank} is still a pool service replica")
        self.assertEqual(restarted["rebuild"], excluded["rebuild"],
                         "Unexpected rebuild while restarting the excluded rank")
        pool.verify_query_targets_state([rank], "down")
        return restarted

    def discard_rank(self, pool, rank, excluded, require_no_map=False):
        """Wait for whole-rank discard and optionally verify the no-local-map fallback."""
        self.log_step(f"Discard all targets on rank {rank} and wait for DONE")
        quiesce = self.params.get("quiesce_sec", "/run/manual_discard/*", 2)
        pool.dmg.pool_discard(pool.identifier, str(rank), quiesce_sec=quiesce)
        self.wait_for_discard(pool, rank)
        if require_no_map:
            self.log_step(f"Require the no-local-map fallback log for rank {rank}")
            self.verify_rank_log(
                pool, rank, "no local pool map view, trusting the leader that "
                f"rank {rank} is excluded at pool map version {excluded['version']}")
        self.assertEqual(pool.query()["response"]["rebuild"], excluded["rebuild"],
                         "Unexpected rebuild before reintegration")
        pool.verify_query_targets_state([rank], "down")

    def test_manual_discard(self):
        """Write, exclude without a rebuild task, discard, reintegrate and verify.

        Requires fault injection support in the engines. The suppression log is
        required because setting fail_loc can succeed in a release build without
        actually injecting the fault. No engines are stopped in this test.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,rebuild,faults,fault_injection,manual_discard
        :avocado: tags=PoolManualDiscard,test_manual_discard
        """
        self.run_manual_discard()

    def test_manual_discard_no_map(self):
        """Verify no-local-map fallback and data recovery after system exclusion and restart.

        Wait for rank-domain exclusion to commit before clearing system exclusion
        and starting the target engine. Require the target rank's fallback log;
        discard command success alone does not establish coverage.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,rebuild,faults,fault_injection,manual_discard
        :avocado: tags=PoolManualDiscard,test_manual_discard_no_map
        """
        self.run_manual_discard(restart_rank=True)

    def verify_discard_rejected(self, pool, container, rank, target_states, rejection_log):
        """Require leader rejection without changing discard history, pool state or data."""
        before = pool.query(show_enabled=True)["response"]
        self.assertEqual(before["rebuild"]["status"], 0,
                         f"Unexpected rebuild status before discard: {before['rebuild']}")
        self.assertIn(before["rebuild"]["state"], ("idle", "done"),
                      f"Unexpected rebuild state before discard: {before['rebuild']}")
        infos = pool.query_targets(rank=rank)["response"]["Infos"]
        self.assertEqual([info["target_state"] for info in infos], target_states,
                         f"Unexpected target states on rank {rank} before discard: {infos}")
        states = pool.dmg.pool_query_discard(pool.identifier, str(rank))["response"]["states"]
        self.assertEqual(len(states), 1, f"Unexpected discard response: {states}")
        self.assertEqual(states[0]["rank"], rank, f"Unexpected discard rank: {states}")
        self.assertEqual(states[0]["query_status"], 0, f"Discard query failed: {states}")
        self.assertEqual(states[0]["phase"], NEVER,
                         f"Expected no previous discard on rank {rank}: {states}")
        self.assertEqual(states[0]["status"], 0, f"Unexpected initial discard status: {states}")

        # Leader validation fails before any per-rank acceptance results exist.
        with pool.dmg.no_exception():
            result = pool.dmg.pool_discard(pool.identifier, str(rank), quiesce_sec=0)
        self.assertNotEqual(result.exit_status, 0, "Discard unexpectedly accepted an unsafe rank")
        self.assertIn("DER_INVAL", result.stdout_text + result.stderr_text,
                      f"Discard failed for an unexpected reason: {result}")
        self.verify_rank_log(pool, before["svc_ldr"], rejection_log)

        after = pool.query(show_enabled=True)["response"]
        for key in ("version", "enabled_ranks", "disabled_ranks", "disabled_targets", "rebuild"):
            self.assertEqual(after[key], before[key], f"Rejected discard changed {key}")
        infos = pool.query_targets(rank=rank)["response"]["Infos"]
        self.assertEqual([info["target_state"] for info in infos], target_states,
                         f"Rejected discard changed target states on rank {rank}: {infos}")
        self.assertEqual(
            pool.dmg.pool_query_discard(pool.identifier, str(rank))["response"]["states"], states,
            "Rejected discard changed the recorded discard state")
        self.assertTrue(container.read_objects(), "Data verification failed after rejected discard")

    def test_manual_discard_negative(self):
        """Reject UPIN, partially excluded and non-DATA_SYNC ranks in one engine session.

        Reuse a DATA_SYNC pool for the UPIN and single-target exclusion cases.
        Seed separate pools for no_data_sync and incremental in DATA_SYNC mode
        before selecting the required mode, because no_data_sync forbids writes.
        Keep all targets of the selected rank DOWN for each mode rejection so
        that UPIN cannot mask the mode restriction.
        Each rejection must preserve discard history, target states and data.
        Destroy each pool before creating the next, and stop on the first failure.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,rebuild,faults,fault_injection,manual_discard
        :avocado: tags=PoolManualDiscard,test_manual_discard_negative
        """
        ranks = sorted(self.server_managers[0].ranks)
        self.assertEqual(len(ranks), 3, "This test requires exactly three engine ranks")
        rank = self.random.choice(ranks)
        target_rejection = (
            f"discard rank {rank} target [0-9]+: status [0-9]+ is not "
            "DOWN/DOWNOUT, rejecting the whole request")
        for mode in ("data_sync", "no_data_sync", "incremental"):
            self.log_step(f"Create a DATA_SYNC pool for the {mode} case and write objects")
            pool = self.get_pool(properties="rd_fac:2,reintegration:data_sync")
            pool.verify_prop({"reintegration": "data_sync"})
            initial = pool.query(show_enabled=True)["response"]
            self.assertEqual(sorted(initial["enabled_ranks"]), ranks,
                             "Unexpected enabled ranks in the new pool")
            self.assertEqual(initial["disabled_targets"], 0, "New pool has disabled targets")
            self.assertEqual(initial["rebuild"]["state"], "idle",
                             "New pool rebuild state is not idle")
            self.assertEqual(initial["rebuild"]["status"], 0, "New pool reports a rebuild error")
            container = self.get_container(pool)
            container.write_objects(obj_class="OC_RP_3G1")
            self.assertTrue(container.read_objects(), "Initial data verification failed")
            layouts = container.get_target_rank_lists()
            self.assertTrue(layouts, "No objects were written")
            for layout in layouts:
                self.assertEqual(sorted(layout), ranks, "Expected one replica on each engine")
            target_count = len(pool.query_targets(rank=rank)["response"]["Infos"])
            self.assertGreater(target_count, 1, "Partial exclusion requires multiple targets")
            self.assertEqual(initial["total_targets"], target_count * len(ranks),
                             "Unexpected total target count in the new pool")
            if mode != "data_sync":
                self.log_step(f"Switch reintegration to {mode} after data preparation")
                pool.set_property("reintegration", mode)
                pool.verify_prop({"reintegration": mode})
                self.assertTrue(container.read_objects(),
                                f"Data verification failed after setting {mode}")
            if mode == "data_sync":
                self.log_step(f"Require rejection of UPIN rank {rank}")
                self.verify_discard_rejected(
                    pool, container, rank, ["up_in"] * target_count, target_rejection)

            pool.set_property("self_heal", "exclude")
            # LIFO cleanup clears the process-wide fault before this container and pool.
            self.register_cleanup(self.set_rebuild_fault)
            self.assertFalse(self.set_rebuild_fault(DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS),
                             f"Failed to set the rebuild fault for the {mode} case")
            if mode == "data_sync":
                self.log_step(f"Exclude only target 0 and require rejection of rank {rank}")
                pool.exclude(str(rank), tgt_idx="0")
                target_states = ["down"] + ["up_in"] * (target_count - 1)
                rejection_log = target_rejection
            else:
                self.log_step(f"Exclude all targets of rank {rank} and require {mode} rejection")
                pool.exclude(str(rank))
                target_states = ["down"] * target_count
                rejection_log = (r"manual discard requires reintegration mode data_sync "
                                 r"\(current mode [0-9]+\)")
            self.verify_exclude_skipped_rebuild(pool)
            self.verify_discard_rejected(pool, container, rank, target_states, rejection_log)

            self.log_step(f"Clear the fault and destroy the {mode} test pool")
            self.assertFalse(self.set_rebuild_fault(),
                             f"Failed to clear the rebuild fault after the {mode} case")
            self.assertTrue(container.destroy(),
                            f"Failed to destroy the container after the {mode} case")
            self.assertFalse(self.remove_pool(pool),
                             f"Failed to remove the pool after the {mode} case")

    def wait_for_manual_discard_phase(self, pool, rank, phase, map_version, timeout):
        """Require the requested phase of this pool's manual discard, not stale history."""
        deadline = time.monotonic() + timeout
        state = None
        while time.monotonic() < deadline:
            states = pool.dmg.pool_query_discard(pool.identifier, str(rank))["response"]["states"]
            self.assertEqual(len(states), 1, f"Unexpected discard response: {states}")
            state = states[0]
            self.assertEqual(state["rank"], rank, f"Unexpected discard rank: {state}")
            self.assertEqual(state["query_status"], 0, f"Discard query failed: {state}")
            self.assertEqual(state["status"], 0, f"Manual discard failed: {state}")
            self.assertEqual(state["source"], MANUAL_SOURCE,
                             f"Manual discard was replaced: {state}")
            self.assertEqual(state["map_version"], map_version,
                             f"Discard validation version changed: {state}")
            self.assertIn(state["phase"], (DISCARDING, QUIESCING, DONE),
                          f"Unexpected manual discard phase: {state}")
            if state["phase"] == phase:
                self.log.info("Verified manual discard pool=%s rank=%s state=%s",
                              pool.uuid, rank, state)
                return state
            if phase == QUIESCING:
                self.assertNotEqual(state["phase"], DONE, "Missed the manual quiesce window")
            time.sleep(0.2)
        raise AssertionError(
            f"Manual discard did not reach phase {phase} within {timeout}s: {state}")

    def test_manual_discard_quiescing_reintegrate(self):
        """Reintegrate during manual quiescence, requiring reuse, early DONE and data recovery.

        Observe QUIESCING before reintegration and require this pool's target-rank
        reuse logs and logs confirming that the remaining quiescence was skipped.
        Command success or a phase snapshot alone is insufficient. Retain the manual
        source and validation version through DONE.
        This test does not cover reintegration during the shorter DISCARDING phase.

        :avocado: tags=all,daily_regression
        :avocado: tags=hw,medium
        :avocado: tags=pool,rebuild,faults,fault_injection,manual_discard
        :avocado: tags=PoolManualDiscard,test_manual_discard_quiescing_reintegrate
        """
        ranks = sorted(self.server_managers[0].ranks)
        self.assertEqual(len(ranks), 3, "This test requires exactly three engine ranks")
        rank = self.random.choice(ranks)
        self.log_step("Create a DATA_SYNC pool and write replicated objects")
        pool = self.get_pool(properties="rd_fac:2,reintegration:data_sync")
        pool.verify_prop({"reintegration": "data_sync"})
        initial = pool.query(show_enabled=True)["response"]
        self.assertEqual(sorted(initial["enabled_ranks"]), ranks,
                         "Unexpected enabled ranks in the new pool")
        self.assertEqual(initial["disabled_targets"], 0, "New pool has disabled targets")
        self.assertEqual(initial["rebuild"]["state"], "idle",
                         "New pool rebuild state is not idle")
        self.assertEqual(initial["rebuild"]["status"], 0, "New pool reports a rebuild error")
        container = self.get_container(pool)
        container.write_objects(obj_class="OC_RP_3G1")
        self.assertTrue(container.read_objects(), "Initial data verification failed")
        layouts = container.get_target_rank_lists()
        self.assertTrue(layouts, "No objects were written")
        for layout in layouts:
            self.assertEqual(sorted(layout), ranks, "Expected one replica on each engine")
        self.log.info("Quiescing reintegration pool=%s rank=%s host=%s", pool.uuid, rank,
                      self.server_managers[0].get_host(rank))

        self.log_step(f"Exclude rank {rank} without scheduling rebuild")
        original_self_heal = pool.get_property("self_heal")
        pool.set_property("self_heal", "exclude")
        # LIFO cleanup clears the process-wide fault before container and pool teardown.
        self.register_cleanup(self.set_rebuild_fault)
        self.assertFalse(self.set_rebuild_fault(DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS),
                         "Failed to set the rebuild fault")
        pool.exclude(str(rank))
        self.verify_exclude_skipped_rebuild(pool)
        excluded = pool.query()["response"]
        self.assertGreater(excluded["version"], initial["version"],
                           "Pool map version did not advance after exclusion")
        self.assertEqual(excluded["disabled_ranks"], [rank],
                         f"Expected only rank {rank} to be disabled after exclusion")
        self.assertEqual(excluded["rebuild"], dict(
            initial["rebuild"], state="done", derived_state="done", degraded=True),
            "Unexpected rebuild status after suppressed exclude")
        pool.verify_query_targets_state([rank], "down")

        # Clear the fault before discard so reintegration can schedule its rebuild.
        self.assertFalse(self.set_rebuild_fault(), "Failed to clear the rebuild fault")
        quiesce = 120
        self.log_step(f"Submit manual discard with {quiesce}s quiesce and observe QUIESCING")
        pool.dmg.pool_discard(pool.identifier, str(rank), quiesce_sec=quiesce)
        self.wait_for_manual_discard_phase(pool, rank, QUIESCING, excluded["version"], 30)
        self.verify_rank_log(pool, rank, f"discard done, quiesce {quiesce} sec for NVMe GC")
        before_reint = pool.query()["response"]
        for key in ("version", "disabled_ranks", "disabled_targets", "rebuild"):
            self.assertEqual(before_reint[key], excluded[key], f"Manual discard changed {key}")
        pool.verify_query_targets_state([rank], "down")
        self.wait_for_manual_discard_phase(pool, rank, QUIESCING, excluded["version"], 5)

        self.log_step(f"Reintegrate rank {rank} while manual discard is QUIESCING")
        reint_started = time.monotonic()
        pool.reintegrate(str(rank), wait=False)
        completion_timeout = quiesce // 2
        self.wait_for_manual_discard_phase(
            pool, rank, DONE, excluded["version"], completion_timeout)
        self.assertLess(time.monotonic() - reint_started, completion_timeout,
                        "Reintegration did not promptly finish the manual quiesce")
        # These rank-side logs prove arrival during the observed active manual flow.
        self.verify_rank_log(pool, rank, "reintegration reuses active manual discard")
        self.verify_rank_log(
            pool, rank, "reintegration requested, skipping remaining NVMe GC quiesce")

        self.log_step("Wait for reintegration, verify the original data and restore self_heal")
        pool.wait_for_rebuild_to_end()
        reintegrated = pool.query(show_enabled=True)["response"]
        self.assertGreater(reintegrated["version"], excluded["version"],
                           "Pool map version did not advance after reintegration")
        self.assertEqual(reintegrated["rebuild"]["status"], 0,
                         "Reintegration reported a rebuild error")
        self.assertEqual(reintegrated["rebuild"]["state"], "done",
                         "Rebuild did not complete after reintegration")
        self.assertEqual(reintegrated["disabled_targets"], 0,
                         "Disabled targets remain after reintegration")
        self.assertEqual(sorted(reintegrated["enabled_ranks"]), ranks,
                         "Unexpected enabled ranks after reintegration")
        pool.verify_query_targets_state([rank], "up_in")
        self.wait_for_manual_discard_phase(pool, rank, DONE, excluded["version"], 5)
        self.assertTrue(container.read_objects(), "Data verification failed after reintegration")
        pool.set_property("self_heal", original_self_heal)

    def run_manual_discard(self, restart_rank=False):
        """Run the shared write, exclude, discard, reintegrate and data verification flow."""
        self.log_step("Create a DATA_SYNC pool and write replicated objects")
        ranks = sorted(self.server_managers[0].ranks)
        self.assertEqual(len(ranks), 3, "This test requires exactly three engine ranks")
        pool = self.get_pool()
        pool.verify_prop({"reintegration": "data_sync"})
        initial = pool.query(show_enabled=True)["response"]
        self.assertEqual(sorted(initial["enabled_ranks"]), ranks,
                         "Unexpected enabled ranks in the new pool")
        self.assertEqual(initial["disabled_targets"], 0, "New pool has disabled targets")
        self.assertEqual(initial["rebuild"]["state"], "idle",
                         "New pool rebuild state is not idle")
        self.assertEqual(initial["rebuild"]["status"], 0, "New pool reports a rebuild error")

        container = self.get_container(pool)
        container.write_objects(obj_class="OC_RP_3G1")
        self.assertTrue(container.read_objects(), "Initial data verification failed")
        layouts = container.get_target_rank_lists()
        self.assertTrue(layouts, "No objects were written")
        if restart_rank:
            rank = self.random.choice([value for value in ranks if value != initial["svc_ldr"]])
        else:
            rank = self.random.choice(ranks)
        self.log.info("Manual discard pool=%s rank=%s host=%s restart=%s", pool.uuid, rank,
                      self.server_managers[0].get_host(rank), restart_rank)
        for layout in layouts:
            self.assertEqual(sorted(layout), ranks, "Expected one replica on each engine")

        self.log_step(f"Exclude rank {rank} without creating a rebuild task")
        original_self_heal = pool.get_property("self_heal")
        pool.set_property("self_heal", "exclude")
        # On failure, framework teardown destroys this test pool with auto-rebuild
        # still disabled. Clear the process-wide fault before container/pool teardown.
        self.register_cleanup(self.set_rebuild_fault)
        self.assertFalse(self.set_rebuild_fault(DAOS_REBUILD_DISABLE | DAOS_FAIL_ALWAYS),
                         "Failed to set the rebuild fault")
        pool.exclude(str(rank))
        self.verify_exclude_skipped_rebuild(pool)
        excluded = pool.query()["response"]
        self.assertGreater(excluded["version"], initial["version"],
                           "Pool map version did not advance after exclusion")
        expected_rebuild = dict(
            initial["rebuild"], state="done", derived_state="done", degraded=True)
        self.assertEqual(excluded["rebuild"], expected_rebuild,
                         "Unexpected rebuild status after suppressed exclude")
        self.assertEqual(excluded["disabled_ranks"], [rank],
                         f"Expected only rank {rank} to be disabled after exclusion")
        pool.verify_query_targets_state([rank], "down")

        if restart_rank:
            excluded = self.restart_excluded_rank(pool, rank, excluded)
        self.discard_rank(pool, rank, excluded, require_no_map=restart_rank)

        self.log_step(f"Clear the fault and reintegrate rank {rank}")
        self.assertFalse(self.set_rebuild_fault(), "Failed to clear the rebuild fault")
        # Keep self_heal=exclude until reintegration completes, so a leader change
        # cannot regenerate an exclusion task while the rank is still DOWN.
        pool.reintegrate(str(rank))
        pool.wait_for_rebuild_to_end()
        reintegrated = pool.query(show_enabled=True)["response"]
        self.assertEqual(reintegrated["rebuild"]["status"], 0,
                         "Reintegration reported a rebuild error")
        self.assertEqual(reintegrated["rebuild"]["state"], "done",
                         "Rebuild did not complete after reintegration")
        self.assertEqual(reintegrated["disabled_targets"], 0,
                         "Disabled targets remain after reintegration")
        self.assertEqual(sorted(reintegrated["enabled_ranks"]), ranks,
                         "Unexpected enabled ranks after reintegration")
        pool.verify_query_targets_state([rank], "up_in")

        self.log_step("Verify the original data and restore self_heal")
        self.assertTrue(container.read_objects(), "Data verification failed after reintegration")
        pool.set_property("self_heal", original_self_heal)
