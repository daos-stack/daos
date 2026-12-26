/**
 * (C) Copyright 2023-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of daos, basic testing for catastrophic recovery.
 */
#define D_LOGFAC	DD_FAC(tests)
#include "daos_test.h"

#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos_mgmt.h>

#include "daos_iotest.h"

/*
 * Will enable accurate query result verification after DAOS-13520 resolved.
 * #define CR_ACCURATE_QUERY_RESULT	1
 */

/*
 * Wall-clock budget for checker-progress waits. The pre-bindings dmg helpers
 * fork/exec'd dmg for every query (~1-2s each), so the historical
 * 45-iteration polls implied roughly three minutes of wall time; the
 * bindings answer in milliseconds, which silently halved the wait. Budget
 * time, not iterations.
 */
#define CR_WAIT_SECS    300
/* 256MB for CR pool size. */
#define CR_POOL_SIZE	(1 << 28)

/* Instance Status */

static inline bool
cr_ins_status_init(const char *status)
{
	return status != NULL && strcmp(status, "INIT") == 0;
}

static inline bool
cr_ins_status_running(const char *status)
{
	return status != NULL && strcmp(status, "RUNNING") == 0;
}

static inline bool
cr_ins_status_completed(const char *status)
{
	return status != NULL && strcmp(status, "COMPLETED") == 0;
}

static inline bool
cr_ins_status_stopped(const char *status)
{
	return status != NULL && strcmp(status, "STOPPED") == 0;
}

static inline bool
cr_ins_status_failed(const char *status)
{
	return status != NULL && strcmp(status, "FAILED") == 0;
}

static inline bool
cr_ins_status_paused(const char *status)
{
	return status != NULL && strcmp(status, "PAUSED") == 0;
}

static inline bool
cr_ins_status_implicated(const char *status)
{
	return status != NULL && strcmp(status, "IMPLICATED") == 0;
}

/* Instance Scan Phase */

static inline bool
cr_ins_phase_is_prepare(const char *phase)
{
	return phase != NULL && strcmp(phase, "PREPARE") == 0;
}

static inline bool
cr_ins_phase_is_done(const char *phase)
{
	return phase != NULL && strcmp(phase, "DONE") == 0;
}

/* Pool Status */

static inline bool
cr_pool_status_unchecked(const char *status)
{
	return status != NULL && strcmp(status, "CPS_UNCHECKED") == 0;
}

static inline bool
cr_pool_status_checking(const char *status)
{
	return status != NULL && strcmp(status, "CPS_CHECKING") == 0;
}

static inline bool
cr_pool_status_checked(const char *status)
{
	return status != NULL && strcmp(status, "CPS_CHECKED") == 0;
}

static inline bool
cr_pool_status_failed(const char *status)
{
	return status != NULL && strcmp(status, "CPS_FAILED") == 0;
}

static inline bool
cr_pool_status_paused(const char *status)
{
	return status != NULL && strcmp(status, "CPS_PAUSED") == 0;
}

static inline bool
cr_pool_status_pending(const char *status)
{
	return status != NULL && strcmp(status, "CPS_PENDING") == 0;
}

static inline bool
cr_pool_status_stopped(const char *status)
{
	return status != NULL && strcmp(status, "CPS_STOPPED") == 0;
}

static inline bool
cr_pool_status_implicated(const char *status)
{
	return status != NULL && strcmp(status, "CPS_IMPLICATED") == 0;
}

/* Pool Scan Phase */

static inline bool
cr_pool_phase_is_prepare(const char *phase)
{
	return phase != NULL && strcmp(phase, "CSP_PREPARE") == 0;
}

static inline bool
cr_pool_phase_is_done(const char *phase)
{
	return phase != NULL && strcmp(phase, "CSP_DONE") == 0;
}

static inline void
cr_dump_pools(uint32_t pool_nr, uuid_t uuids[])
{
	int	i;

	if (pool_nr > 0) {
		print_message("For the following %d pool(s):\n", pool_nr);
		for (i = 0; i < pool_nr; i++)
			print_message(DF_UUIDF "\n", DP_UUID(uuids[i]));
	}
}

/* dmg command */

static inline int
cr_debug_set_fail_val(test_arg_t *arg, uint64_t fail_val)
{
	int rc;

	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, fail_val, 0, NULL);

	print_message("CR: set fail_val as " DF_X64 ": " DF_RC "\n", fail_val, DP_RC(rc));

	return rc;
}

static inline int
cr_debug_set_fail_loc(test_arg_t *arg, uint64_t fail_loc, bool nowait)
{
	int	rc;
	int	i = 0;

	print_message("CR: setting fail_loc as " DF_X64 "\n", fail_loc);

	/* The system maybe just started, wait for a while for primary group initialization. */
	if (fail_loc != 0 && !nowait)
		sleep(5);

	for (i = 0; i < 10; i++) {
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, fail_loc, 0, NULL);
		if (rc == 0 || (rc != -DER_TIMEDOUT && rc != -DER_CANCELED) || nowait)
			break;

		sleep(2);
	}

	print_message("CR: set fail_loc as " DF_X64 ": " DF_RC "\n", fail_loc, DP_RC(rc));

	return rc;
}

static inline int
cr_debug_set_params(test_arg_t *arg, uint64_t fail_loc)
{
	return cr_debug_set_fail_loc(arg, fail_loc, false);
}

static inline int
cr_debug_set_params_nowait(test_arg_t *arg, uint64_t fail_loc)
{
	return cr_debug_set_fail_loc(arg, fail_loc, true);
}

static inline int
cr_fault_inject(uuid_t uuid, bool mgmt, const char *fault)
{
	int	rc;

	print_message("CR: injecting fault %s for pool " DF_UUID "\n", fault, DP_UUID(uuid));
	rc = ctl_fault_inject(dmg_config_file, uuid, mgmt, fault);
	if (rc != 0)
		print_message("CR: pool " DF_UUID " inject fault %s failed: "DF_RC"\n",
			       DP_UUID(uuid), fault, DP_RC(rc));

	return rc;
}

static inline int
cr_mode_switch(bool enable)
{
	time_t deadline = time(NULL) + CR_WAIT_SECS;
	int    rc;

	print_message("CR: %s check mode\n", enable ? "enable" : "disable");
	/* member states may not have settled yet after a system stop/start */
	while ((rc = ctl_check_switch(dmg_config_file, enable)) == -DER_AGAIN &&
	       time(NULL) < deadline)
		sleep(1);
	return rc;
}

static inline int
cr_system_start(void)
{
	print_message("CR: starting system ...\n");
	return ctl_system_start(dmg_config_file);
}

static inline int
cr_system_stop(bool force)
{
	print_message("CR: stopping system with %s ...\n", force ? "force" : "non-force");
	return ctl_system_stop(dmg_config_file, force);
}

static inline int
cr_rank_reint(uint32_t rank, bool start)
{
	time_t deadline;
	char   state[32];
	int    rc;

	print_message("CR: reintegrating the rank %u ...\n", rank);
	rc = ctl_system_reint_rank(dmg_config_file, rank);
	if (rc != 0)
		return rc;

	if (start) {
		print_message("CR: starting the rank %u ...\n", rank);
		rc = ctl_system_start_rank(dmg_config_file, rank);
		if (rc != 0)
			return rc;

		deadline = time(NULL) + CR_WAIT_SECS;
		do {
			rc = ctl_system_query_rank_state(dmg_config_file, rank, state,
							 sizeof(state));
			if (rc == 0 && strcmp(state, "checkerstarted") == 0) {
				print_message("Rank %u is 'checkerstarted' after %d seconds\n",
					      rank, CR_WAIT_SECS - (int)(deadline - time(NULL)));
				return 0;
			}

			sleep(2);
		} while (time(NULL) < deadline);

		print_message("Rank %u is not 'checkerstarted' after %d seconds: rc %d, state %s\n",
			      rank, CR_WAIT_SECS, rc, rc == 0 ? state : "unknown");
		return rc != 0 ? rc : -DER_TIMEDOUT;
	}

	return 0;
}

static struct daos_check_report_info *
cr_locate_dcri(struct daos_check_info *dci, struct daos_check_report_info *base, uuid_t uuid);

/* Stop the rank without notifying the check leader, then exclude it from the system. */
static inline int
cr_rank_kill(test_arg_t *arg, int rank, bool wait)
{
	int rc;

	rc = cr_debug_set_params(arg, DAOS_CHK_ENGINE_DEATH | DAOS_FAIL_ALWAYS);
	if (rc != 0)
		return rc;

	print_message("CR: stopping the rank %d ...\n", rank);
	rc = ctl_system_stop_rank(dmg_config_file, rank, false);
	if (rc != 0)
		return rc;

	print_message("CR: excluding the rank %d ...\n", rank);
	rc = ctl_system_exclude_rank(dmg_config_file, rank);

	/* Reset fault injection even if exclusion failed, without delaying exclusion on timeout. */
	cr_debug_set_params_nowait(arg, 0);

	if (rc == 0 && wait) {
		print_message("CR: sleep 30 seconds for the rank death event\n");
		sleep(30);
	}

	return rc;
}

static inline int
cr_rank_exclude(test_arg_t *arg, struct daos_check_info *dci, struct test_pool *pool, int *rank,
		bool wait)
{
	struct daos_check_report_info *dcri;
	int                            i;
	int                            j;

	D_ASSERT(pool->svc != NULL);

	/*
	 * Do not exclude PS leader. Since we do not know which one is the leader, then the one to
	 * be excluded will be not any pool service replica. On the other hand, do not exclude the
	 * rank that needs to interact with user, this rank maybe (or maybe not) one of above pool
	 * service replicas.
	 */

	dcri = cr_locate_dcri(dci, NULL, pool->pool_uuid);

	for (i = 1, *rank = -1; i < arg->srv_nnodes && *rank < 0; i++) {
		for (j = 0; j < pool->svc->rl_nr; j++) {
			if (pool->svc->rl_ranks[j] == i)
				break;
		}

		if (j >= pool->svc->rl_nr && i != dci->dci_leader && i != dcri->dcri_rank)
			*rank = i;
	}

	if (unlikely(*rank < 0)) {
		print_message("Not enough ranks (%u) for test, skip\n", arg->srv_nnodes);
		return 1;
	}

	return cr_rank_kill(arg, *rank, wait);
}

static inline int
cr_check_start(uint32_t flags, uint32_t pool_nr, uuid_t uuids[], const char *policies)
{
	print_message("CR: starting checker with flags %x, policies %s ...\n", flags,
		      policies != NULL ? policies : "(null)");
	cr_dump_pools(pool_nr, uuids);

	return ctl_check_start(dmg_config_file, flags, pool_nr, uuids, policies);
}

static inline int
cr_check_stop(uint32_t pool_nr, uuid_t uuids[])
{
	print_message("CR: stopping checker ...\n");
	cr_dump_pools(pool_nr, uuids);
	return ctl_check_stop(dmg_config_file, pool_nr, uuids);
}

static inline int
cr_check_query(uint32_t pool_nr, uuid_t uuids[], struct daos_check_info *dci)
{
	print_message("CR: query checker ...\n");
	cr_dump_pools(pool_nr, uuids);
	return ctl_check_query(dmg_config_file, pool_nr, uuids, dci);
}

static inline int
cr_check_repair(uint64_t seq, uint32_t action)
{
	print_message("CR: handle check interaction for seq %lu, action %u ...\n",
		      (unsigned long)seq, action);
	return ctl_check_repair(dmg_config_file, seq, action);
}

static inline int
cr_check_set_policy(uint32_t flags, const char *policies)
{
	print_message("CR: set checker policy with flags %x, policy %s ...\n",
		      flags, policies != NULL ? policies : "(null)");
	return ctl_check_set_policy(dmg_config_file, flags, policies);
}

static struct daos_check_report_info *
cr_locate_dcri(struct daos_check_info *dci, struct daos_check_report_info *base, uuid_t uuid)
{
	struct daos_check_report_info   *last  = &dci->dci_reports[dci->dci_report_nr - 1];
	struct daos_check_report_info	*dcri = NULL;
	bool				 found = false;

	if (base != NULL)
		dcri = base + 1;
	else
		dcri = &dci->dci_reports[0];

	while (dcri <= last) {
		if (uuid_compare(dcri->dcri_uuid, uuid) == 0) {
			found = true;
			break;
		}

		dcri++;
	}

	D_ASSERTF(found, "Cannot found inconsistency report for "DF_UUIDF"\n", DP_UUID(uuid));

	return dcri;
}

static void
cr_dci_fini(struct daos_check_info *dci)
{
	int	i;

	D_FREE(dci->dci_status);
	D_FREE(dci->dci_phase);

	if (dci->dci_pools != NULL) {
		for (i = 0; i < dci->dci_pool_nr; i++) {
			D_FREE(dci->dci_pools[i].dcpi_status);
			D_FREE(dci->dci_pools[i].dcpi_phase);
		}

		D_FREE(dci->dci_pools);
	}

	D_FREE(dci->dci_reports);
}

static void
cr_cleanup(test_arg_t *arg, struct test_pool *pools, uint32_t nr)
{
	int	rc;
	int	i;

	for (i = 0; i < nr; i++) {
		d_rank_list_free(pools[i].svc);
		d_rank_list_free(pools[i].alive_svc);
		D_FREE(pools[i].label);

		if (uuid_is_null(pools[i].pool_uuid) || pools[i].destroyed)
			continue;

		if (daos_handle_is_valid(pools[i].poh)) {
			print_message("CR: disconnecting pool " DF_UUID "\n",
				      DP_UUID(pools[i].pool_uuid));
			/*
			 * The connection may have already been evicted by checker. So disconnect()
			 * may fail. It is not fatal as long as there is not corruption.
			 */
			daos_pool_disconnect(pools[i].poh, NULL);
		}

		rc = ctl_pool_destroy(dmg_config_file, pools[i].pool_uuid, arg->group, 1);
		if (rc != 0 && rc != -DER_NONEXIST)
			print_message("CR: ctl_pool_destroy failed: " DF_RC "\n", DP_RC(rc));
	}
}

static void
cr_ins_wait(uint32_t pool_nr, uuid_t uuids[], struct daos_check_info *dci)
{
	int	rc;

	time_t  deadline = time(NULL) + CR_WAIT_SECS;

	print_message("CR: waiting check instance ...\n");

	for (;;) {
		/* An immediate query can keep the checker from destroying a pool. */
		sleep(2);
		cr_dci_fini(dci);

		rc = ctl_check_query(dmg_config_file, pool_nr, uuids, dci);
		if (rc != 0)
			print_message("CR: check query failed (" DF_RC "), retrying\n", DP_RC(rc));
		else if (!cr_ins_status_init(dci->dci_status) &&
			 !cr_ins_status_running(dci->dci_status))
			break;

		if (time(NULL) >= deadline) {
			/* tolerate transient query failures, not persistent ones */
			assert_rc_equal(rc, 0);
			break;
		}
	}
}

static void
cr_pool_wait(uint32_t pool_nr, uuid_t uuids[], struct daos_check_info *dci)
{
	time_t deadline = time(NULL) + CR_WAIT_SECS;
	int    rc;

	print_message("CR: waiting check pool ...\n");
	cr_dump_pools(pool_nr, uuids);

	for (;;) {
		sleep(2);
		cr_dci_fini(dci);

		rc = ctl_check_query(dmg_config_file, pool_nr, uuids, dci);
		if (rc != 0)
			print_message("CR: check query failed (" DF_RC "), retrying\n", DP_RC(rc));
		else if (!cr_ins_status_init(dci->dci_status) && dci->dci_pools != NULL &&
			 !cr_pool_status_checking(dci->dci_pools[0].dcpi_status))
			break;

		if (time(NULL) >= deadline) {
			/* tolerate transient query failures, not persistent ones */
			assert_rc_equal(rc, 0);
			break;
		}
	}
}

static void
cr_skip_rank_loss(test_arg_t *arg, struct test_pool *pool, struct daos_check_info *dci)
{
	struct daos_check_report_info *report = cr_locate_dcri(dci, NULL, pool->pool_uuid);

	/* An orphan cannot be destroyed through the management service. */
	if (report->dcri_class == TCC_POOL_NONEXIST_ON_MS)
		assert_rc_equal(cr_check_repair(report->dcri_seq, TCA_DISCARD), 0);
	else
		assert_rc_equal(cr_check_stop(1, &pool->pool_uuid), 0);
	cr_ins_wait(1, &pool->pool_uuid, dci);
	assert_rc_equal(cr_mode_switch(false), 0);
	assert_rc_equal(cr_system_start(), 0);
	cr_dci_fini(dci);
	cr_cleanup(arg, pool, 1);
	skip();
}

static int
cr_ins_verify(struct daos_check_info *dci, uint32_t exp_status)
{
	print_message("CR: verify instance status, expected %u\n", exp_status);

	switch (exp_status) {
	case TCIS_INIT:
		if (!cr_ins_status_init(dci->dci_status)) {
			print_message("CR instance status %s is not init\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (!cr_ins_phase_is_prepare(dci->dci_phase)) {
			print_message("CR instance phase %s is not prepare\n", dci->dci_phase);
			return -DER_INVAL;
		}
		break;
	case TCIS_RUNNING:
		if (!cr_ins_status_running(dci->dci_status)) {
			print_message("CR instance status %s is not running\n", dci->dci_status);
			return -DER_INVAL;
		}
		break;
	case TCIS_COMPLETED:
		if (!cr_ins_status_completed(dci->dci_status)) {
			print_message("CR instance status %s is not completed\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (!cr_ins_phase_is_done(dci->dci_phase)) {
			print_message("CR instance phase %s is not done\n", dci->dci_phase);
			return -DER_INVAL;
		}
		break;
	case TCIS_STOPPED:
		if (!cr_ins_status_stopped(dci->dci_status)) {
			print_message("CR instance status %s is not stopped\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (cr_ins_phase_is_done(dci->dci_phase)) {
			print_message("CR instance phase should not be done\n");
			return -DER_INVAL;
		}
		break;
	case TCIS_FAILED:
		if (!cr_ins_status_failed(dci->dci_status)) {
			print_message("CR instance status %s is not failed\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (cr_ins_phase_is_done(dci->dci_phase)) {
			print_message("CR instance phase should not be done\n");
			return -DER_INVAL;
		}
		break;
	case TCIS_PAUSED:
		if (!cr_ins_status_paused(dci->dci_status)) {
			print_message("CR instance status %s is not paused\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (cr_ins_phase_is_done(dci->dci_phase)) {
			print_message("CR instance phase should not be done\n");
			return -DER_INVAL;
		}
		break;
	case TCIS_IMPLICATED:
		if (!cr_ins_status_implicated(dci->dci_status)) {
			print_message("CR instance status %s is not implicated\n", dci->dci_status);
			return -DER_INVAL;
		}
		if (cr_ins_phase_is_done(dci->dci_phase)) {
			print_message("CR instance phase should not be done\n");
			return -DER_INVAL;
		}
		break;
	default:
		print_message("CR: invalid expected instance status %d\n", exp_status);
		break;
	}

	return 0;
}

static int
cr_pool_verify(struct daos_check_info *dci, uuid_t uuid, uint32_t exp_status,
	       uint32_t inconsistency_nr, uint32_t *classes, uint32_t *actions, int *exp_results)
{
	struct daos_check_pool_info	*dcpi;
	struct daos_check_report_info	*dcri;
	int				 result;
	int				 i;
	int				 j;

	print_message("CR: verify pool " DF_UUID " status, expected %u, inconsistency_nr %u\n",
		      DP_UUID(uuid), exp_status, inconsistency_nr);

	if (dci->dci_pool_nr != 1) {
		print_message("CR pool count %d (pool " DF_UUID ") is not 1\n",
			      dci->dci_pool_nr, DP_UUID(uuid));
		return -DER_INVAL;
	}

	dcpi = &dci->dci_pools[0];
	D_ASSERTF(uuid_compare(dcpi->dcpi_uuid, uuid) == 0,
		  "Unmatched pool UUID (1): " DF_UUID " vs " DF_UUID "\n",
		  DP_UUID(dcpi->dcpi_uuid), DP_UUID(uuid));

	switch (exp_status) {
	case TCPS_UNCHECKED:
		if (!cr_pool_status_unchecked(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not unchecked\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (!cr_pool_phase_is_prepare(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase %s is not prepare\n",
				      DP_UUID(uuid), dcpi->dcpi_phase);
			return -DER_INVAL;
		}
		break;
	case TCPS_CHECKING:
		if (!cr_pool_status_checking(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not checking\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		break;
	case TCPS_CHECKED:
		if (!cr_pool_status_checked(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not checked\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (inconsistency_nr == 0 && !cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase %s is not done\n",
				      DP_UUID(uuid), dcpi->dcpi_phase);
			return -DER_INVAL;
		}
		break;
	case TCPS_FAILED:
		if (!cr_pool_status_failed(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not failed\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase should not be done\n",
				      DP_UUID(uuid));
			return -DER_INVAL;
		}
		break;
	case TCPS_PAUSED:
		if (!cr_pool_status_paused(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not paused\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase should not be done\n",
				      DP_UUID(uuid));
			return -DER_INVAL;
		}
		break;
	case TCPS_PENDING:
		if (!cr_pool_status_pending(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not pending\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase should not be done\n",
				      DP_UUID(uuid));
			return -DER_INVAL;
		}
		break;
	case TCPS_STOPPED:
		if (!cr_pool_status_stopped(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not stopped\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase should not be done\n",
				      DP_UUID(uuid));
			return -DER_INVAL;
		}
		break;
	case TCPS_IMPLICATED:
		if (!cr_pool_status_implicated(dcpi->dcpi_status)) {
			print_message("CR pool " DF_UUID " status %s is not implicated\n",
				      DP_UUID(uuid), dcpi->dcpi_status);
			return -DER_INVAL;
		}
		if (cr_pool_phase_is_done(dcpi->dcpi_phase)) {
			print_message("CR pool " DF_UUID " phase should not be done\n",
				      DP_UUID(uuid));
			return -DER_INVAL;
		}
		break;
	default:
		print_message("CR: invalid expected pool status %d\n", exp_status);
		break;
	}

#ifdef CR_ACCURATE_QUERY_RESULT
	if (dci->dci_report_nr != inconsistency_nr) {
		print_message("CR pool " DF_UUID " has unexpected reports: %d vs %d\n",
			      DP_UUID(uuid), dci->dci_report_nr, inconsistency_nr);
		return -DER_INVAL;
	}
#endif

	for (i = 0, j = 0; i < dci->dci_report_nr && j < inconsistency_nr; i++) {
		dcri = &dci->dci_reports[i];
		if (uuid_compare(dcri->dcri_uuid, uuid) != 0) {
#ifdef CR_ACCURATE_QUERY_RESULT
			print_message("Detect unrelated inconsistency report: "
				      DF_UUID " vs " DF_UUID "\n",
				      DP_UUID(dcpi->dcpi_uuid), DP_UUID(uuid));
			return -DER_INVAL;
#else
			continue;
#endif
		}

		if (dcri->dcri_class != classes[j]) {
			print_message("CR pool " DF_UUID " reports unexpected inconsistency at "
				      "%d/%d: %u vs %u\n",
				      DP_UUID(uuid), i, j, dcri->dcri_class, classes[j]);
			return -DER_INVAL;
		}

		if (dcri->dcri_act != actions[j]) {
			print_message("CR pool " DF_UUID " reports unexpected solution at %d/%d: "
				      "%u vs %u\n",
				      DP_UUID(uuid), i, j, dcri->dcri_act, actions[j]);
			return -DER_INVAL;
		}

		if (exp_results != NULL)
			result = exp_results[j];
		else
			result = 0;

		if (dcri->dcri_result != result) {
			print_message("CR pool " DF_UUID " unexpected result at %d/%d: %d vs %d\n",
				      DP_UUID(uuid), i, j, dcri->dcri_result, result);
			return -DER_INVAL;
		}

		j++;
	}

	if (j != inconsistency_nr) {
		print_message("CR pool " DF_UUID " miss some inconsistency reports: %d vs %d\n",
			      DP_UUID(uuid), j, inconsistency_nr);
		return -DER_INVAL;
	}

	return 0;
}

static int
cr_pool_create(void **state, struct test_pool *pool, bool connect, uint32_t fault)
{
	test_arg_t	*arg = *state;
	char		*ptr;
	int		 rc;

	pool->pool_size = CR_POOL_SIZE;
	print_message("CR: creating pool ...\n");
	rc = test_setup_pool_create(state, NULL, pool, NULL);
	if (rc != 0) {
		print_message("CR: pool creation failed: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	print_message("CR: getting label for pool " DF_UUID "\n", DP_UUID(pool->pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, NULL, pool->pool_uuid, "label", &pool->label);
	if (rc != 0) {
		print_message("CR: pool " DF_UUID " get label failed: "DF_RC"\n",
			      DP_UUID(pool->pool_uuid), DP_RC(rc));
		return rc;
	}

	if (connect) {
		print_message("CR: connecting pool " DF_UUID "\n", DP_UUID(pool->pool_uuid));
		rc = daos_pool_connect(pool->pool_str, arg->group, DAOS_PC_RW, &pool->poh, NULL,
				       NULL);
		if (rc != 0) {
			print_message("CR: pool " DF_UUID " connect failed: "DF_RC"\n",
				      DP_UUID(pool->pool_uuid), DP_RC(rc));
			return rc;
		}

		if (arg->srv_ntgts == 0) {
			daos_pool_info_t	info = {0};

			rc = daos_pool_query(pool->poh, NULL, &info, NULL, NULL);
			if (rc != 0) {
				print_message("CR: pool " DF_UUID " query failed: "DF_RC"\n",
					      DP_UUID(pool->pool_uuid), DP_RC(rc));
				return rc;
			}

			arg->srv_ntgts = info.pi_ntargets;
			arg->srv_nnodes = info.pi_nnodes;
			arg->srv_disabled_ntgts = info.pi_ndisabled;
		}
	}

	switch (fault) {
	case TCC_NONE:
		break;
	case TCC_POOL_NONEXIST_ON_MS:
		rc = cr_fault_inject(pool->pool_uuid, true, "CIC_POOL_NONEXIST_ON_MS");
		break;
	case TCC_POOL_NONEXIST_ON_ENGINE:
		rc = cr_fault_inject(pool->pool_uuid, false, "CIC_POOL_NONEXIST_ON_ENGINE");
		break;
	case TCC_POOL_BAD_LABEL:
		rc = cr_fault_inject(pool->pool_uuid, true, "CIC_POOL_BAD_LABEL");
		if (rc == 0) {
			rc = strlen(pool->label);
			D_REALLOC(ptr, pool->label, rc, rc + 7);
			if (ptr == NULL) {
				print_message("CR: pool " DF_UUID " refresh label failed\n",
					      DP_UUID(pool->pool_uuid));
				rc = -DER_NOMEM;
			} else {
				strcat(ptr, "-fault");
				pool->label = ptr;
				rc = 0;
			}
		}
		break;
	default:
		print_message("CR: invalid type %d for pool " DF_UUID " fault injection\n", fault,
			       DP_UUID(pool->pool_uuid));
		rc = -DER_INVAL;
		break;
	}

	return rc;
}

static int
cr_pool_create_with_svc(void **state, struct test_pool *pool, bool connect, uint32_t fault)
{
	pool->svc = d_rank_list_alloc(1);
	if (pool->svc == NULL) {
		print_message("CR: failed to create svc list for create pool\n");
		return -DER_NOMEM;
	}

	return cr_pool_create(state, pool, connect, fault);
}

static int
cr_cont_create(void **state, struct test_pool *pool, struct test_cont *cont, int fault)
{
	char		 uuid_str[DAOS_UUID_STR_SIZE];
	test_arg_t	*arg = *state;
	daos_prop_t	*prop = NULL;
	mode_t		 saved;
	daos_handle_t	 coh;
	int		 fd;
	int		 rc;
	int		 rc1;

	saved = umask(0);
	strncpy(cont->label, "/tmp/cr_cont_XXXXXX", sizeof(cont->label) - 1);
	fd = mkstemp(cont->label);
	umask(saved);
	if (fd < 0) {
		print_message("CR: cont generate label failed: %s\n", strerror(errno));
		return d_errno2der(errno);
	}

	close(fd);
	unlink(cont->label);

	/* Move cr_cont_XXXXXX (including the terminated '\0') ahead to overwrite '/tmp/' */
	memmove(cont->label, &cont->label[5], strlen(cont->label) - 4);
	print_message("CR: creating container ...\n");
	if (fault >= 0)
		rc = daos_cont_create_with_label(pool->poh, cont->label, NULL, &cont->uuid, NULL);
	else
		rc = daos_cont_create(pool->poh, &cont->uuid, NULL, NULL);
	if (rc != 0) {
		print_message("CR: cont creation failed: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	if (fault != 0) {
		print_message("CR: opening container " DF_UUID " ...\n", DP_UUID(cont->uuid));
		if (fault < 0) {
			uuid_unparse_lower(cont->uuid, uuid_str);
			rc = daos_cont_open(pool->poh, uuid_str, DAOS_COO_RW, &coh, NULL, NULL);
		} else {
			rc = daos_cont_open(pool->poh, cont->label, DAOS_COO_RW, &coh, NULL, NULL);
		}
		if (rc != 0) {
			print_message("CR: cont " DF_UUID " open failed: "DF_RC"\n",
				      DP_UUID(cont->uuid), DP_RC(rc));
			return rc;
		}

		/* Inject fail_loc to generate inconsistent container label. */
		rc = cr_debug_set_params(arg, DAOS_CHK_CONT_BAD_LABEL | DAOS_FAIL_ALWAYS);
		assert_rc_equal(rc, 0);

		prop = daos_prop_alloc(1);
		assert_non_null(prop);

		/* cont->label is large enough to hold the new label. */
		D_ASSERT(sizeof(cont->label) > strlen(cont->label) + 7);
		strcat(cont->label, "-fault");
		prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_LABEL;
		D_STRNDUP(prop->dpp_entries[0].dpe_str, cont->label, strlen(cont->label));

		print_message("CR: set label for container " DF_UUID "\n", DP_UUID(cont->uuid));
		rc = daos_cont_set_prop(coh, prop, NULL);
		if (rc != 0)
			print_message("CR: cont " DF_UUID " set label failed: "DF_RC"\n",
				      DP_UUID(cont->uuid), DP_RC(rc));

		daos_prop_free(prop);
		cr_debug_set_params(arg, 0);

		print_message("CR: closing container " DF_UUID " ...\n", DP_UUID(cont->uuid));
		rc1 = daos_cont_close(coh, NULL);
		if (rc1 != 0) {
			print_message("CR: cont " DF_UUID " close failed: "DF_RC"\n",
				      DP_UUID(cont->uuid), DP_RC(rc1));
			if (rc == 0)
				rc = rc1;
		}
	}

	return rc;
}

static int
cr_cont_get_label(void **state, struct test_pool *pool, struct test_cont *cont, bool connect,
		  char **label)
{
	char		 uuid_str[DAOS_UUID_STR_SIZE];
	test_arg_t	*arg = *state;
	daos_prop_t	*prop = NULL;
	daos_handle_t	 coh;
	int		 rc;
	int		 rc1;

	if (connect) {
		print_message("CR: connecting pool " DF_UUID "\n", DP_UUID(pool->pool_uuid));
		rc = daos_pool_connect(pool->pool_str, arg->group, DAOS_PC_RW, &pool->poh, NULL,
				       NULL);
		if (rc != 0) {
			print_message("CR: pool " DF_UUID " connect failed: "DF_RC"\n",
				      DP_UUID(pool->pool_uuid), DP_RC(rc));
			return rc;
		}
	}

	print_message("CR: opening container " DF_UUID " ...\n", DP_UUID(cont->uuid));
	uuid_unparse_lower(cont->uuid, uuid_str);
	rc = daos_cont_open(pool->poh, uuid_str, DAOS_COO_RW, &coh, NULL, NULL);
	if (rc != 0) {
		print_message("CR: cont " DF_UUID " open failed: "DF_RC"\n",
			      DP_UUID(cont->uuid), DP_RC(rc));
		return rc;
	}

	prop = daos_prop_alloc(1);
	assert_non_null(prop);

	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_LABEL;
	print_message("CR: getting label for container " DF_UUID "\n", DP_UUID(cont->uuid));

	rc = daos_cont_query(coh, NULL, prop, NULL);
	if (rc != 0)
		print_message("CR: cont " DF_UUID " set label failed: "DF_RC"\n",
			      DP_UUID(cont->uuid), DP_RC(rc));
	else
		D_STRNDUP(*label, prop->dpp_entries[0].dpe_str,
			  strlen(prop->dpp_entries[0].dpe_str));

	daos_prop_free(prop);

	print_message("CR: closing container " DF_UUID " ...\n", DP_UUID(cont->uuid));
	rc1 = daos_cont_close(coh, NULL);
	if (rc1 != 0) {
		print_message("CR: cont " DF_UUID " close failed: "DF_RC"\n",
			      DP_UUID(cont->uuid), DP_RC(rc1));
		if (rc == 0)
			rc = rc1;
	}

	/*
	 * Do not disconnect the pool that may be reused by subsequent operation. cr_cleanup() will
	 * handle that finally.
	 */

	return rc;
}

static int
cr_pool_is_healthy(struct daos_check_info *dci, uuid_t uuid)
{
	struct daos_check_pool_info *dcpi;

	print_message("CR: verify whether the pool " DF_UUID " is healthy\n", DP_UUID(uuid));

	if (dci->dci_pool_nr != 1) {
		print_message("CR pool count %d is not 1\n", dci->dci_pool_nr);
		return -DER_INVAL;
	}

	dcpi = &dci->dci_pools[0];
	D_ASSERTF(uuid_compare(dcpi->dcpi_uuid, uuid) == 0,
		  "Unmatched pool UUID: " DF_UUID " vs " DF_UUID "\n", DP_UUID(dcpi->dcpi_uuid),
		  DP_UUID(uuid));

	if (!cr_pool_status_checked(dcpi->dcpi_status)) {
		print_message("CR pool " DF_UUID " status %s is not CHECKED\n", DP_UUID(uuid),
			      dcpi->dcpi_status);
		return -DER_INVAL;
	}

	if (!cr_pool_phase_is_done(dcpi->dcpi_phase)) {
		print_message("CR pool " DF_UUID " phase %s is not DONE\n", DP_UUID(uuid),
			      dcpi->dcpi_phase);
		return -DER_INVAL;
	}

	if (dci->dci_report_nr != 0) {
		print_message("CR pool " DF_UUID " expect zero report, but got %u\n", DP_UUID(uuid),
			      dci->dci_report_nr);
		return -DER_INVAL;
	}

	return 0;
}

void
test_verify_cont(test_arg_t *arg, struct test_pool *pool, struct test_cont *conts, int cont_nr)
{
	struct daos_check_info dci     = {0};
	uint32_t               rank_nr = pool->pool_info.pi_nnodes;
	int                    rc;
	int                    i;

	print_message("closing containers ...\n");

	for (i = 0; i < cont_nr; i++) {
		if (daos_handle_is_valid(conts[i].coh)) {
			rc = daos_cont_close(conts[i].coh, NULL);
			assert_rc_equal(rc, 0);
			conts[i].coh = DAOS_HDL_INVAL;
		}
	}

	print_message("disconnecting pool ...\n");

	if (daos_handle_is_valid(pool->poh)) {
		rc = daos_pool_disconnect(pool->poh, NULL);
		assert_rc_equal(rc, 0);
		pool->poh = DAOS_HDL_INVAL;
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_params(arg, DAOS_CHK_VERIFY_CONT_SHARDS | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_fail_val(arg, rank_nr);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 1, &pool->pool_uuid, "CONT_NONEXIST_ON_PS:CIA_IGNORE");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool->pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_is_healthy(&dci, pool->pool_uuid);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_params_nowait(arg, 0);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_fail_val(arg, 0);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
}

/* Test Cases. */

/*
 * 1. Create pool1, pool2 and pool3.
 * 2. Fault injection to generate inconsistent pool label for all of them.
 * 3. Start checker on pool1 and pool2.
 * 4. Query checker, pool1 and pool2 should have been repaired, pool3 should not be repaired.
 * 5. Switch to normal mode and verify the labels.
 * 6. Cleanup.
 */
static void
cr_start_specified(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pools[3] = { 0 };
	uuid_t			 uuids[3] = { 0 };
	struct daos_check_info	 dcis[3] = { 0 };
	char			*label = NULL;
	uint32_t		 class = TCC_POOL_BAD_LABEL;
	uint32_t		 action = TCA_TRUST_MS;
	int			 rc;
	int			 i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR1: start checker for specified pools\n");

	for (i = 0; i < 3; i++) {
		rc = cr_pool_create(state, &pools[i], false, class);
		assert_rc_equal(rc, 0);

		uuid_copy(uuids[i], pools[i].pool_uuid);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 2, uuids, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &uuids[0], &dcis[0]);

	for (i = 1; i < 3; i++) {
		rc = cr_check_query(1, &uuids[i], &dcis[i]);
		assert_rc_equal(rc, 0);
	}

	for (i = 0; i < 3; i++) {
		rc = cr_ins_verify(&dcis[i], TCIS_COMPLETED);
		assert_rc_equal(rc, 0);
	}

	for (i = 0; i < 2; i++) {
		rc = cr_pool_verify(&dcis[i], uuids[i], TCPS_CHECKED, 1, &class, &action, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_pool_verify(&dcis[2], uuids[2], TCPS_UNCHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		print_message("CR: getting label for pool " DF_UUID " after check\n",
			      DP_UUID(pools[i].pool_uuid));
		rc = ctl_pool_get_prop(dmg_config_file, pools[i].label, pools[i].pool_uuid, "label",
				       &label);
		assert_rc_equal(rc, 0);

		if (i < 2)
			D_ASSERTF(strcmp(label, pools[i].label) == 0,
				  "Pool (" DF_UUID ") label is not repaired: %s vs %s\n",
				  DP_UUID(pools[i].pool_uuid), label, pools[i].label);
		else
			D_ASSERTF(strcmp(label, pools[i].label) != 0,
				  "Pool (" DF_UUID ") label should not be repaired: %s\n",
				  DP_UUID(pools[i].pool_uuid), label);

		D_FREE(label);
		cr_dci_fini(&dcis[i]);
	}

	cr_cleanup(arg, pools, 3);
}

/*
 * 1. Create pool.
 * 2. Fault injection to make pool as orphan.
 * 3. Start checker with POOL_NONEXIST_ON_MS:CIA_INTERACT.
 * 4. Query checker, should show interaction.
 * 5. Check repair with re-add the orphan pool.
 * 6. Query checker, orphan pool should have been repaired.
 * 7. Switch to normal mode and verify the pool.
 * 8. Cleanup.
 */
static void
cr_leader_interaction(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	daos_mgmt_pool_info_t		 mgmt_pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action;
	daos_size_t			 pool_nr = 1;
	int				 rc;
	int				 i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR2: check leader side interaction\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_NONEXIST_ON_MS:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_READD;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = ctl_pool_list(dmg_config_file, arg->group, &pool_nr, &mgmt_pool);
	assert_rc_equal(rc, 0);

	assert_rc_equal(pool_nr, 1);
	D_ASSERTF(uuid_compare(pool.pool_uuid, mgmt_pool.mgpi_uuid) == 0,
		  "Unmatched pool UUID: " DF_UUID " vs " DF_UUID "\n",
		  DP_UUID(pool.pool_uuid), DP_UUID(mgmt_pool.mgpi_uuid));

	cr_dci_fini(&dci);
	clean_pool_info(1, &mgmt_pool);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Start checker with CONT_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show interaction.
 * 5. Check repair the container label with trust PS (pool/container service).
 * 6. Query checker, container label should have been repaired.
 * 7. Switch to normal mode and verify the container label.
 * 8. Cleanup.
 */
static void
cr_engine_interaction(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct test_cont		 cont = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	char				*label = NULL;
	uint32_t			 class = TCC_CONT_BAD_LABEL;
	uint32_t			 action;
	int				 rc;
	int				 i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR3: check engine side interaction\n");

	rc = cr_pool_create(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_TRUST_PS;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	/* Former connection for the pool has been evicted by checker. Let's re-connect the pool. */
	rc = cr_cont_get_label(state, &pool, &cont, true, &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, cont.label) == 0,
		  "Cont (" DF_UUID ") label is not repaired: %s vs %s\n",
		  DP_UUID(cont.uuid), label, cont.label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool1 and pool2.
 * 2. Fault injection to make inconsistent label for both of them.
 * 3. Start checker on pool1 and pool2 with POOL_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show interaction.
 * 5. Check repair pool1's label with trust PS (trust MS is the default) and "for-all" option.
 * 6. Query checker, should be completed, both pool1 and pool2 label should have been repaired.
 * 7. Switch to normal mode and verify pools' labels.
 * 8. Cleanup.
 */
static void
cr_repair_forall_leader(void **state)
{
#if 0
	test_arg_t			*arg = *state;
	struct test_pool		 pools[2] = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	char				*ps_label = NULL;
	char				*ptr;
	char				 ms_label[DAOS_PROP_LABEL_MAX_LEN];
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action;
	int				 rc;
	int				 i;
#endif

	/* Skip for DAOS-17422. */
	print_message("Skip obsolete test\n");
	skip();

#if 0
	FAULT_INJECTION_REQUIRED();

	print_message("CR4: check repair option - for-all, on leader\n");

	for (i = 0; i < 2; i++) {
		rc = cr_pool_create(state, &pools[i], false, class);
		assert_rc_equal(rc, 0);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pools[0].pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pools[0].pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pools[0].pool_uuid);
	action = TCA_TRUST_PS;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_ins_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_COMPLETED);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_CHECKED, 1, &class, &action,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		/* The last 6 characters of pools[i].label is '-fault'. */
		ptr = strrchr(pools[i].label, '-');
		assert_non_null(ptr);

		memcpy(ms_label, pools[i].label, ptr - pools[i].label);
		ms_label[ptr - pools[i].label] = '\0';

		print_message("CR: getting label for pool " DF_UUID " after check\n",
			      DP_UUID(pools[i].pool_uuid));
		rc = ctl_pool_get_prop(dmg_config_file, ms_label, pools[i].pool_uuid, "label",
				       &ps_label);
		assert_rc_equal(rc, 0);

		D_ASSERTF(strcmp(ps_label, ms_label) == 0,
			  "Pool (" DF_UUID ") label is not repaired: %s vs %s\n",
			  DP_UUID(pools[i].pool_uuid), ps_label, ms_label);
		D_FREE(ps_label);
	}

	cr_dci_fini(&dci);
	cr_cleanup(arg, pools, 2);
#endif
}

/*
 * 1. Create pool1 and pool2. Create container under both of them.
 * 2. Fault injection to make inconsistent container label for both of them.
 * 3. Start checker on pool1 and pool2 with CONT_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show interaction.
 * 5. Check repair pool1/cont's label with trust target (trust PS/CS is the default) and "for-all".
 * 6. Query checker, should be completed, both containers' label should have been repaired.
 * 7. Switch to normal mode and verify containers' labels.
 * 8. Cleanup.
 */
static void
cr_repair_forall_engine(void **state)
{
#if 0
	test_arg_t			*arg = *state;
	struct test_pool		 pools[2] = { 0 };
	struct test_cont		 conts[2] = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	char				*target_label = NULL;
	char				*ptr;
	char				 ps_label[DAOS_PROP_LABEL_MAX_LEN];
	uint32_t			 class = TCC_CONT_BAD_LABEL;
	uint32_t			 action;
	int				 rc;
	int				 i;
#endif

	/* Skip for DAOS-17422. */
	print_message("Skip obsolete test\n");
	skip();

#if 0
	FAULT_INJECTION_REQUIRED();

	print_message("CR5: check repair option - for-all, on engine\n");

	for (i = 0; i < 2; i++) {
		rc = cr_pool_create(state, &pools[i], true, TCC_NONE);
		assert_rc_equal(rc, 0);

		rc = cr_cont_create(state, &pools[i], &conts[i], 1);
		assert_rc_equal(rc, 0);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pools[0].pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pools[0].pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pools[0].pool_uuid);
	action = TCA_TRUST_TARGET;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_ins_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_COMPLETED);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_CHECKED, 1, &class, &action,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		/* The last 6 characters of conts[i].label is '-fault'. */
		ptr = strrchr(conts[i].label, '-');
		assert_non_null(ptr);

		memcpy(ps_label, conts[i].label, ptr - conts[i].label);
		ps_label[ptr - conts[i].label] = '\0';

		rc = cr_cont_get_label(state, &pools[i], &conts[i], true, &target_label);
		assert_rc_equal(rc, 0);

		D_ASSERTF(strcmp(target_label, ps_label) == 0,
			  "Cont (" DF_UUID ") label is not repaired: %s vs %s\n",
			  DP_UUID(conts[i].uuid), target_label, ps_label);
		D_FREE(target_label);
	}

	cr_dci_fini(&dci);
	cr_cleanup(arg, pools, 2);
#endif
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with POOL_NONEXIST_ON_MS:CIA_INTERACT.
 * 4. Query checker, should show interaction.
 * 5. Stop checker.
 * 6. Query checker, instance should be stopped.
 * 7. Switch to normal mode to verify the pool label that should not be repaired.
 * 8. Cleanup.
 */
static void
cr_stop_leader_interaction(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct daos_check_info	 dci = { 0 };
	char			*label = NULL;
	uint32_t		 class = TCC_POOL_BAD_LABEL;
	uint32_t		 action = TCA_INTERACT;
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR6: stop checker with pending check leader interaction\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_STOPPED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_STOPPED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	print_message("CR: getting label for pool " DF_UUID " after check\n",
		       DP_UUID(pool.pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, pool.label) != 0,
		  "Pool (" DF_UUID ") label should not be repaired: %s\n",
		  DP_UUID(pool.pool_uuid), label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Start checker with CONT_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show interaction.
 * 5. Stop checker.
 * 6. Query checker, instance should be stopped.
 * 7. Switch to normal mode to verify the container label that should not be repaired.
 * 8. Cleanup.
 */
static void
cr_stop_engine_interaction(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct test_cont	 cont = { 0 };
	struct daos_check_info	 dci = { 0 };
	char			*label = NULL;
	uint32_t		 class = TCC_CONT_BAD_LABEL;
	uint32_t		 action = TCA_INTERACT;
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR7: stop checker with pending check engine interaction\n");

	rc = cr_pool_create(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_STOPPED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_STOPPED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	/* Former connection for the pool has been evicted by checker. Let's re-connect the pool. */
	rc = cr_cont_get_label(state, &pool, &cont, true, &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, cont.label) != 0,
		  "Cont (" DF_UUID ") label should not be repaired: %s\n",
		  DP_UUID(cont.uuid), label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool1, pool2 and pool3.
 * 2. Fault injection to generate inconsistent pool label for all of them.
 * 3. Start checker on pools with BAD_POOL_LABEL:CIA_INTERACT.
 * 4. Query checker, should show interaction.
 * 5. Stop checker on pool1 and pool2.
 * 6. Query checker, instance should still run, but checking of pool1 and pool2 should be stopped.
 * 7. Check repair pool3's label with trust MS.
 * 8. Query checker, instance should be completed.
 * 9. Switch to normal mode to verify the labels:
 *    pool1 and pool2 should not be fixed, pool3 should have been fixed.
 * 10. Cleanup.
 */
static void
cr_stop_specified(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pools[3] = { 0 };
	uuid_t				 uuids[3] = { 0 };
	struct daos_check_info		 dcis[3] = { 0 };
	struct daos_check_report_info	*dcri;
	char				*label = NULL;
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action;
	int				 rc;
	int				 i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR8: stop checker for specified pools\n");

	for (i = 0; i < 3; i++) {
		rc = cr_pool_create(state, &pools[i], false, class);
		assert_rc_equal(rc, 0);

		uuid_copy(uuids[i], pools[i].pool_uuid);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	for (i = 0; i < 3; i++) {
		cr_pool_wait(1, &uuids[i], &dcis[i]);

		rc = cr_ins_verify(&dcis[i], TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dcis[i], uuids[i], TCPS_PENDING, 1, &class, &action, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_check_stop(2, uuids);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		cr_dci_fini(&dcis[i]);
		rc = cr_check_query(1, &uuids[i], &dcis[i]);
		assert_rc_equal(rc, 0);
	}

	for (i = 0; i < 2; i++) {
		rc = cr_ins_verify(&dcis[i], TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dcis[i], uuids[i], TCPS_STOPPED, 1, &class, &action, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_ins_verify(&dcis[2], TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dcis[2], uuids[2], TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dcis[2], NULL, uuids[2]);
	action = TCA_TRUST_MS;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &uuids[2], &dcis[2]);

	rc = cr_ins_verify(&dcis[2], TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dcis[2], uuids[2], TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		print_message("CR: getting label for pool " DF_UUID " after check\n",
			      DP_UUID(pools[i].pool_uuid));
		rc = ctl_pool_get_prop(dmg_config_file, pools[i].label, pools[i].pool_uuid, "label",
				       &label);
		assert_rc_equal(rc, 0);

		if (i > 1)
			D_ASSERTF(strcmp(label, pools[i].label) == 0,
				  "Pool (" DF_UUID ") label is not repaired: %s vs %s\n",
				  DP_UUID(pools[i].pool_uuid), label, pools[i].label);
		else
			D_ASSERTF(strcmp(label, pools[i].label) != 0,
				  "Pool (" DF_UUID ") label should not be repaired: %s\n",
				  DP_UUID(pools[i].pool_uuid), label);

		D_FREE(label);
		cr_dci_fini(&dcis[i]);
	}

	cr_cleanup(arg, pools, 3);
}

/*
 * 1. Create pool.
 * 2. Fault injection to make the pool as orphan.
 * 3. Start checker with POOL_NONEXIST_ON_MS:CIA_IGNORE
 * 4. Query checker, instance should be completed, but orphan pool is ignored.
 * 5. Restart checker with specified pool uuid and POOL_NONEXIST_ON_MS:CIA_INTERACT.
 * 6. Query checker, that should show interaction for the orphan pool.
 * 7. Check repair with ignore the orphan pool.
 * 8. Restart checker with POOL_NONEXIST_ON_MS:CIA_DEFAULT but not specify pool uuid.
 * 9. Query checker, the orphan pool should have been repaired.
 * 10. Switch to normal mode and verify the pool.
 * 11. Cleanup.
 */
static void
cr_auto_reset(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	daos_mgmt_pool_info_t		 mgmt_pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action;
	daos_size_t			 pool_nr = 1;
	int				 rc;
	int				 i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR9: reset checker automatically if former instance completed\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_NONEXIST_ON_MS:CIA_IGNORE");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	action = TCA_IGNORE;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 1, &pool.pool_uuid, "POOL_NONEXIST_ON_MS:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_IGNORE;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 0, NULL, "POOL_NONEXIST_ON_MS:CIA_DEFAULT");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	action = TCA_READD;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = ctl_pool_list(dmg_config_file, arg->group, &pool_nr, &mgmt_pool);
	assert_rc_equal(rc, 0);

	assert_rc_equal(pool_nr, 1);
	D_ASSERTF(uuid_compare(pool.pool_uuid, mgmt_pool.mgpi_uuid) == 0,
		  "Unmatched pool UUID: " DF_UUID " vs " DF_UUID "\n",
		  DP_UUID(pool.pool_uuid), DP_UUID(mgmt_pool.mgpi_uuid));

	cr_dci_fini(&dci);
	clean_pool_info(1, &mgmt_pool);
	cr_cleanup(arg, &pool, 1);
}

static void
cr_pause(void **state, bool force)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action = TCA_INTERACT;
	time_t                           deadline;
	int                              rc;

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(force);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	deadline = time(NULL) + CR_WAIT_SECS;
	do {
		/* Sleep for a while after system re-started under check mode. */
		sleep(2);

		cr_dci_fini(&dci);
		rc = cr_check_query(1, &pool.pool_uuid, &dci);
		if (rc == 0)
			break;

		assert_rc_equal(rc, -DER_INVAL);
	} while (time(NULL) < deadline);

	rc = cr_ins_verify(&dci, TCIS_PAUSED);
	assert_rc_equal(rc, 0);

	/* Only show the old repair information. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PAUSED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with "-p POOL_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it will show the interaction.
 * 5. Stop the system, that will pause the check instance.
 * 6. Start the system and query the checker, it should show 'pause' status.
 * 7. Switch to normal mode and cleanup.
 */
static void
cr_shutdown(void **state)
{
	FAULT_INJECTION_REQUIRED();

	print_message("CR10: checker shutdown\n");

	cr_pause(state, false);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with "-p POOL_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it will show the interaction.
 * 5. Stop the system by force, that will stop the check instance without cleanup.
 * 6. Start the system and query the checker, it should show 'pause' status.
 * 7. Switch to normal mode and cleanup.
 */
static void
cr_crash(void **state)
{
	FAULT_INJECTION_REQUIRED();

	print_message("CR11: checker crash\n");

	cr_pause(state, true);
}

/*
 * 1. Create pool.
 * 2. Fault injection to make the pool as orphan.
 * 3. Set fail_loc to make check leader to be blocked after CHK__CHECK_SCAN_PHASE__CSP_POOL_LIST.
 * 4. Start checker.
 * 5. Query checker, it will show that the orphan pool has been repaired.
 * 6. Switch to normal mode that will pause the check instance.
 * 7. Start the system.
 * 8. Fault injection to make the pool as orphan again.
 * 9. Start checker again without any option.
 * 10. Query checker, it will only show the old repair information, the new orphan inconsistency
 *     should be skipped.
 * 11. Switch to normal mode.
 * 12. Verify the pool is still orphan.
 * 13. Reset fail_loc and cleanup.
 */
static void
cr_leader_resume(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	daos_mgmt_pool_info_t		 mgmt_pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action = TCA_READD;
	daos_size_t			 pool_nr = 1;
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR12: check leader resume from former stop/paused phase\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to block pool ult and wait for the pause signal. */
	rc = cr_debug_set_params(arg, DAOS_CHK_LEADER_BLOCK | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = cr_fault_inject(pool.pool_uuid, true, "CIC_POOL_NONEXIST_ON_MS");
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	/* Only show the old repair information. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = ctl_pool_list(dmg_config_file, arg->group, &pool_nr, &mgmt_pool);
	assert_rc_equal(rc, 0);

	/* No pool will be found since the pool become orphan again and is not repaired. */
	assert_rc_equal(pool_nr, 0);

	/* The following is for cleanup, include the repairing of orphan pool before destroy. */

	cr_debug_set_params(arg, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Set fail_loc to make check engine to be blocked after CHK__CHECK_SCAN_PHASE__CSP_POOL_CLEANUP.
 * 4. Start checker with option "-p POOL_BAD_LABEL:CIA_TRUST_PS".
 * 5. Query checker, it will show that the inconsistent pool label has been repaired.
 * 6. Switch to normal mode that will pause the check instance.
 * 7. Start the system.
 * 8. Fault injection to make the pool label to be inconsistent again.
 * 9. Start checker again without any option.
 * 10. Query checker, it will only show the old repair information, the new inconsistent pool label
 *     should be skipped.
 * 11. Switch to normal mode.
 * 12. Verify the pool label is still inconsistent since related phase is skipped.
 * 13. Reset fail_loc and cleanup.
 */
static void
cr_engine_resume(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	char				*label = NULL;
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action = TCA_TRUST_PS;
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR13: check engine resume from former stop/paused phase\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to block pool ult and wait for the pause signal. */
	rc = cr_debug_set_params(arg, DAOS_CHK_LEADER_BLOCK | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = cr_fault_inject(pool.pool_uuid, true, "CIC_POOL_BAD_LABEL");
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	/* Only show the old repair information. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	print_message("CR: getting label for pool " DF_UUID " after check\n",
		      DP_UUID(pool.pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, pool.label) != 0,
		  "Pool (" DF_UUID ") label should not be repaired: %s\n", DP_UUID(pool.pool_uuid),
		  label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool1 and pool2.
 * 2. Create pool1/cont1, pool2/cont2.
 * 3. Fault injection to generate inconsistent label for both pool1 and pool2.
 * 4. Fault injection to generate inconsistent label for both cont1 and cont2.
 * 5. Start checker with "POOL_BAD_LABEL:CIA_IGNORE,CONT_BAD_LABEL:CIA_INTERACT".
 * 6. Query checker, should show interaction for cont1's label and cont2's label.
 * 7. Stop checker.
 * 8. Restart checker on pool1 with "POOL_BAD_LABEL:CIA_INTERACT" and 'reset' option.
 * 9. Query checker, should show interaction for pool1's label, pool2 should be in stopped status.
 * 10. Stop checker.
 * 11. Query checker, instance should be stopped.
 * 12. Restart checker on pool2 with "POOL_BAD_LABEL:CIA_INTERACT,CONT_BAD_LABEL:CIA_INTERACT".
 * 13. Query checker, should show interaction for cont2's label.
 * 14. Stop checker and switch to normal mode.
 * 15. Cleanup.
 */
static void
cr_reset_specified(void **state)
{
	test_arg_t            *arg        = *state;
	struct test_pool       pools[2]   = {0};
	struct test_cont       conts[2]   = {0};
	struct daos_check_info dcis[2]    = {0};
	const int              NR_REPORTS = 3;
	uint32_t               classes[NR_REPORTS];
	uint32_t               actions[NR_REPORTS];
	uint32_t               stale_actions[NR_REPORTS];
	int                    rc;
	int                    i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR14: reset checker for specified pools\n");

	/*
	 * The classes are sorted with order, otherwise the subsequent
	 * cr_pool_verify with multiple inconsistency will hit toruble.
	 */
	classes[0] = TCC_POOL_BAD_LABEL;
	classes[1] = TCC_CONT_BAD_LABEL;
	classes[2] = TCC_CONT_BAD_LABEL;
	actions[0] = TCA_IGNORE;
	actions[1] = TCA_INTERACT;
	actions[2] = TCA_INTERACT;

	for (i = 0; i < NR_REPORTS; i++) {
		stale_actions[i] = actions[i];
		if (stale_actions[i] == TCA_INTERACT)
			stale_actions[i] = TCA_STALE;
	}

	for (i = 0; i < 2; i++) {
		rc = cr_pool_create(state, &pools[i], true, classes[0]);
		assert_rc_equal(rc, 0);

		rc = cr_cont_create(state, &pools[i], &conts[i], 1);
		assert_rc_equal(rc, 0);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL,
			    "POOL_BAD_LABEL:CIA_IGNORE,CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_pool_wait(1, &pools[i].pool_uuid, &dcis[i]);

		rc = cr_ins_verify(&dcis[i], TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dcis[i], pools[i].pool_uuid, TCPS_PENDING, 2, classes, actions,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 1, &pools[0].pool_uuid, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pools[0].pool_uuid, &dcis[0]);

	rc = cr_ins_verify(&dcis[0], TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	/* Pool1's report is for pool label interaction. */
	rc = cr_pool_verify(&dcis[0], pools[0].pool_uuid, TCPS_PENDING, 1, &classes[0], &actions[1],
			    NULL);
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dcis[1]);
	rc = cr_check_query(1,  &pools[1].pool_uuid, &dcis[1]);
	assert_rc_equal(rc, 0);

	/* Pool2's (old) report should be still there. */
	rc = cr_pool_verify(&dcis[1], pools[1].pool_uuid, TCPS_STOPPED, 2, classes, stale_actions,
			    NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 1, &pools[1].pool_uuid,
			    "POOL_BAD_LABEL:CIA_INTERACT,CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pools[1].pool_uuid, &dcis[1]);

	rc = cr_ins_verify(&dcis[1], TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	/* Pool2's stale report is re-generated */
	rc = cr_pool_verify(&dcis[1], pools[1].pool_uuid, TCPS_PENDING, 2, classes, actions, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++)
		cr_dci_fini(&dcis[i]);
	cr_cleanup(arg, pools, 2);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Set fail_loc to fail pool label update.
 * 4. Start checker with option "--failout=on" and "POOL_BAD_LABEL:CIA_TRUST_PS".
 * 5. Query checker, instance should failed, pool should be "failed".
 * 6. Restart checker with option "--reset --failout=off" and "POOL_BAD_LABEL:CIA_TRUST_PS".
 * 7. Query checker, pool should be "checked" with failed inconsistency repair report.
 * 8. Reset fail_loc.
 * 9. Switch to normal mode to verify the pool label.
 * 10. Cleanup.
 */
static void
cr_failout(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	char				*label = NULL;
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action = TCA_TRUST_PS;
	int				 result = -DER_IO;
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR15: check start option - failout\n");

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to fail pool label repair. */
	rc = cr_debug_set_params(arg, DAOS_CHK_LEADER_FAIL_REGPOOL | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_FAILOUT | TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_FAILED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_FAILED, 1, &class, &action, &result);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET | TCSF_NO_FAILOUT, 0, NULL, "POOL_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, &result);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	print_message("CR: getting label for pool " DF_UUID " after check\n",
		      DP_UUID(pool.pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, pool.label) != 0,
		  "Pool (" DF_UUID ") label should not be repaired: %s\n", DP_UUID(pool.pool_uuid),
		  label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool and cont.
 * 2. Fault injection to generate empty label for the container property.
 * 3. Start checker with option "--auto=on -p CONT_BAD_LABEL:CIA_TRUST_TARGET".
 * 4. For bad container label, if the trusted label is empty, then need interaction by default,
 *    but under auto mode, it will be ignored.
 * 5. Query checker, should be completed, inconsistent container label should be "ignored".
 * 6. Restart checker with option "--reset --auto=off" and "-p CONT_BAD_LABEL:CIA_TRUST_TARGET".
 * 7. Query checker, it will show the interaction for the inconsistent container label.
 * 8. Switch to normal mode and cleanup.
 */
static void
cr_auto_repair(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct test_cont		 cont = { 0 };
	struct daos_check_info		 dci = { 0 };
	uint32_t			 class = TCC_CONT_BAD_LABEL;
	uint32_t			 action;
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR16: check start option - auto repair\n");

	rc = cr_pool_create(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, -1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_AUTO | TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_TRUST_TARGET");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	action = TCA_IGNORE;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET | TCSF_NO_AUTO, 0, NULL, "CONT_BAD_LABEL:CIA_TRUST_TARGET");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool1 and pool2.
 * 2. Fault injection to make pool2 as orphan.
 * 3. Start checker on pool1 without any option.
 * 4. Query checker, no inconsistency should be reported.
 * 5. Restart checker on pool1 with option "-O".
 * 6. Query checker, it should find out the orphan pool2 and repair it.
 * 7. Switch to normal mode to verify the pools.
 * 8. Cleanup.
 */
static void
cr_orphan_pool(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pools[2] = { 0 };
	daos_mgmt_pool_info_t		 mgmt_pools[2] = { 0 };
	struct daos_check_info		 dci = { 0 };
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action = TCA_READD;
	daos_size_t			 pool_nr = 2;
	int				 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR17: check start option - scan orphan pools by force\n");

	rc = cr_pool_create(state, &pools[0], false, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_pool_create(state, &pools[1], false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 1, &pools[0].pool_uuid, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pools[0].pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pools[0].pool_uuid, TCPS_CHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pools[1].pool_uuid, &dci);

	rc = cr_pool_verify(&dci, pools[1].pool_uuid, TCPS_UNCHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_ORPHAN, 1, &pools[0].pool_uuid, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pools[1].pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pools[1].pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = ctl_pool_list(dmg_config_file, arg->group, &pool_nr, mgmt_pools);
	assert_rc_equal(rc, 0);

	assert_rc_equal(pool_nr, 2);

	cr_dci_fini(&dci);
	clean_pool_info(2, mgmt_pools);
	cr_cleanup(arg, pools, 2);
}

static void
cr_fail_ps_sync(void **state, bool leader)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action = TCA_TRUST_PS;
	uint32_t			 fail_loc;
	int				 rc;

	rc = cr_pool_create(state, &pool, false, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	if (leader)
		fail_loc = DAOS_CHK_PS_NOTIFY_LEADER;
	else
		fail_loc = DAOS_CHK_PS_NOTIFY_ENGINE;

	/* Inject fail_loc to skip notification from PS leader to check leader or pool shards. */
	rc = cr_debug_set_params(arg, fail_loc | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	/* The pool wait will timeout since failed to notify some check engine/leader when done. */
	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

#if 0
	/* Disable the check because of DAOS-13989. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);
#endif

	/* Start checker should fail since some check leader/engines are still running. */
	rc = cr_check_start(TCSF_NONE, 0, NULL, NULL);
	assert_rc_equal(rc, -DER_ALREADY);

	/* The pool wait will timeout. */
	cr_pool_wait(1, &pool.pool_uuid, &dci);

	/* Current running instance should not be affected by above failed check start. */
	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

#if 0
	/* Disable the check because of DAOS-13989. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);
#endif

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_STOPPED);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_check_start(TCSF_NONE, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	if (leader)
		/* The instance is resumed, so still hold former inconsistency report. */
		rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	else
		/* Instance is reset automatically, old inconsistency report should have been discarded. */
		rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Set fail_loc to simulate PS leader failed to notify status update to check leader.
 * 4. Start checker with option "-p POOL_BAD_LABEL:CIA_TRUST_PS".
 * 5. Query checker, the instance should be in running with pool label repaired, although all
 *    engines have completed.
 * 6. Restart checker should fail since leader is still running.
 * 7. Query checker, the instance should still be in running, not stopped for the failed restart.
 * 8. Stop checker.
 * 9. Reset fail_loc.
 * 10. Restart checker without any option. The leader should resume from stopped point,
 *     engines will notify the completion.
 * 11. Query checker, it should be completed without repeatedly repairing the pool label.
 * 12. Switch to normal mode and cleanup.
 */
static void
cr_fail_sync_leader(void **state)
{
	FAULT_INJECTION_REQUIRED();

	print_message("CR18: PS leader fails to sync pool status with check leader\n");

	cr_fail_ps_sync(state, true);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Set fail_loc to simulate PS leader failed to notify status update to pool shards.
 * 4. Start checker with option "-p POOL_BAD_LABEL:CIA_TRUST_PS".
 * 5. Query checker, the instance should be in running, although the leader is already completed.
 * 6. Restart checker should fail since some engines are still running.
 * 7. Query checker, the instance should still be in running, not stopped for the failed restart.
 * 8. Stop checker.
 * 9. Reset fail_loc.
 * 10. Restart checker without any option. The leader instance will reset automatically since former
 *     leader was completed. Then the engines will be also reset accordingly.
 * 11. Query checker, it should be completed without repeatedly repairing the pool label.
 * 12. Switch to normal mode and cleanup.
 */
static void
cr_fail_sync_engine(void **state)
{
	FAULT_INJECTION_REQUIRED();

	print_message("CR19: PS leader fails to sync pool status with check engines\n");

	cr_fail_ps_sync(state, false);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with option "-p POOL_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system.
 * 6. Check repair with trust MS to repair the pool label.
 * 7. Query checker, instance should be completed, the pool label should has been repaired.
 * 8. Switch to normal mode to verify the pool label.
 * 9. Cleanup.
 */
static void
cr_engine_death(void **state)
{
#if 0
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	char				*label = NULL;
	uint32_t			 class = TCC_POOL_BAD_LABEL;
	uint32_t			 action;
	int				 rank = -1;
	int				 rc;
	int				 i;
#endif

	/* Replaced by CR33 */
	print_message("Skip obsolete test\n");
	skip();

#if 0
	FAULT_INJECTION_REQUIRED();

	print_message("CR20: check engine death during check\n");

	rc = cr_pool_create_with_svc(state, &pool, true, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
	if (rc > 0)
		goto cleanup;
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_TRUST_MS;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			/* Repair the pool label with the lost rank. */
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	/* Reint the rank for subsequent test. */
	rc = cr_rank_reint(rank, false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	print_message("CR: getting label for pool " DF_UUID " after check\n",
		      DP_UUID(pool.pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, pool.label) == 0,
		  "Pool (" DF_UUID ") label is not repaired: %s vs %s\n", DP_UUID(pool.pool_uuid),
		  label, pool.label);

	D_FREE(label);
	cr_dci_fini(&dci);

cleanup:
	cr_cleanup(arg, &pool, 1);
#endif
}

/*
 * 1. Create pool.
 * 2. Fault injection to make the pool as orphan.
 * 3. Start checker with option "-p POOL_NONEXIST_ON_MS:CIA_INTERACT".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system.
 * 6. Start the rank that is stopped just now - rejoin succeed.
 * 7. Query checker, it should still wait for the interaction.
 * 8. Check repair with destroying the orphan pool.
 * 9. Query checker, instance should be completed, the pool should has been destroyed.
 * 10. Restart checker with option "--reset".
 * 11. Query checker, it should complete without any inconsistency reported.
 * 12. Switch to normal mode and cleanup.
 */
static void
cr_engine_rejoin_succ(void **state)
{
#if 0
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action;
	int				 rank = -1;
	int				 rc;
	int				 i;
#endif

	/* Replaced by CR37 */
	print_message("Skip obsolete test\n");
	skip();

#if 0
	FAULT_INJECTION_REQUIRED();

	print_message("CR21: check engine rejoins check instance successfully\n");

	rc = cr_pool_create_with_svc(state, &pool, true, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_NONEXIST_ON_MS:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, false);
	if (rc > 0)
		goto cleanup;
	assert_rc_equal(rc, 0);

	/* Reint the rank immediately before the rank death event being detected. */
	rc = cr_rank_reint(rank, true);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	/* Still wait for the interaction. */
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_DISCARD;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(0, NULL, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	cr_dci_drop_pools(&dci);

	/* Neither pools nor inconsistency reports. */
	D_ASSERTF(dci.dci_pool_nr == 0, "The pool " DF_UUID "was not destroyed completedly (%d)\n",
		  DP_UUID(pool.pool_uuid), dci.dci_pool_nr);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);

cleanup:
	cr_cleanup(arg, &pool, 1);
#endif
}

/*
 * 1. Create pool.
 * 2. Fault injection to make the pool as orphan.
 * 3. Start checker with option "-p POOL_NONEXIST_ON_MS:CIA_INTERACT".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system.
 * 6. Check repair with destroying the orphan pool, that should succeed even if some pool shards
 *    is dead during the check.
 * 7. Query checker, the instance should be completed, the pool should has been checked.
 * 8. Start the rank that is stopped just now - rejoin failed since the former checker instance has
 *    already completed.
 * 9. Restart checker with option "--reset" and
 *    "POOL_LESS_SVC_WITHOUT_QUORUM:CIA_DISCARD,POOL_NONEXIST_ON_MS:CIA_DISCARD".
 * 10. Query checker, it should complete with the orphan pool destroyed.
 * 11. Switch to normal mode and cleanup.
 */
static void
cr_engine_rejoin_fail(void **state)
{
#if 0
	test_arg_t			*arg = *state;
	struct test_pool		 pool = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	uint32_t			 class = TCC_POOL_NONEXIST_ON_MS;
	uint32_t			 action;
	int                              rank = -1;
	int				 rc;
	int				 i;
#endif

	/* Replaced by CR33 */
	print_message("Skip obsolete test\n");
	skip();

#if 0
	FAULT_INJECTION_REQUIRED();

	print_message("CR22: check engine fails to rejoin check instance\n");

	rc = cr_pool_create_with_svc(state, &pool, true, class);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_NONEXIST_ON_MS:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
	if (rc > 0)
		goto cleanup;
	assert_rc_equal(rc, 0);

	/* Destroy the pool, then related shard will be left on the stopped rank. */
	dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_DISCARD;
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			/* Repair the inconsistency with the lost rank. */
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	/* Reint the rank, rejoin will fail but not affect the rank start. */
	rc = cr_rank_reint(rank, true);
	assert_rc_equal(rc, 0);

	/* Wait for a while until the control plane to be ready for new check start. */
	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_check_start(TCSF_RESET, 0, NULL,
			    "POOL_LESS_SVC_WITHOUT_QUORUM:CIA_DISCARD,POOL_NONEXIST_ON_MS:CIA_DISCARD");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	/* Some pool shards may have been destroyed, the left ones may have (or not) quorum. */
	class = TCC_POOL_LESS_SVC_WITHOUT_QUORUM;
	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	if (rc == -DER_INVAL) {
		class = TCC_POOL_NONEXIST_ON_MS;
		rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 1, &class, &action, NULL);
	}
	assert_rc_equal(rc, 0);

	/* The former excluded rank is not in the check ranks set, stop it explicitly. */
	rc = ctl_system_stop_rank(dmg_config_file, rank, false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);

cleanup:
	cr_cleanup(arg, &pool, 1);
#endif
}
/*
 * 1. Create pool1, pool2, pool3 and pool4. Create container under each of them.
 * 2. Fault injection to generate inconsistent pool label for pool1 and pool2, inconsistent
 *    container label for pool3/cont and pool4/cont.
 * 3. Set checker policies as all-interactive.
 * 4. Start checker on pool1 and pool3.
 * 5. Query checker, should show interaction.
 * 6. Stop checker on pool1.
 * 7. Start checker on pool2, should fail since former checker is still running for pool3.
 * 8. Check repair pool3/cont's label.
 * 9. Query checker, it should be completed, pool3/cont's label should have been fixed.
 * 10. Restart checker on pool1 (from stopped point) and pool2 (from beginning).
 * 11. Query checker, should show interaction.
 * 12. Stop checker on all pools.
 * 13. Query checker, should show stopped.
 * 14. Restart checker without any option, resume former check for pool1 and pool2.
 * 15. Check repair all reported inconsistency.
 * 16. Query checker, it should be completed.
 * 17. Restart checker without any option, it should check all pools.
 * 18. Query checker, it should be running, only pool4/cont's bad label needs interaction.
 * 19. Check repair pool4/cont's bad label.
 * 20. Query checker, it should be completed.
 * 21. Switch to normal mode and cleanup.
 */
static void
cr_multiple_pools(void **state)
{
	test_arg_t			*arg = *state;
	struct test_pool		 pools[4] = { 0 };
	struct test_cont		 conts[4] = { 0 };
	uuid_t				 uuids[4] = { 0 };
	struct daos_check_info		 dci = { 0 };
	struct daos_check_report_info	*dcri;
	uint32_t			 classes[2];
	uint32_t			 actions[3];
	int				 rc;
	int				 i;
	int				 j;

	FAULT_INJECTION_REQUIRED();

	print_message("CR23: control multiple pools check start/stop sequence\n");

	classes[0] = TCC_POOL_BAD_LABEL;
	classes[1] = TCC_CONT_BAD_LABEL;
	actions[0] = TCA_TRUST_MS;
	actions[1] = TCA_TRUST_PS;
	actions[2] = TCA_INTERACT;

	for (i = 0; i < 4; i++) {
		rc = cr_pool_create(state, &pools[i], true, i < 2 ? classes[0] : TCC_NONE);
		assert_rc_equal(rc, 0);

		rc = cr_cont_create(state, &pools[i], &conts[i], i < 2 ? 0 : 1);
		assert_rc_equal(rc, 0);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_set_policy(TCPF_INTERACT, NULL);
	assert_rc_equal(rc, 0);

	uuid_copy(uuids[0], pools[0].pool_uuid);
	uuid_copy(uuids[1], pools[2].pool_uuid);

	rc = cr_check_start(TCSF_RESET, 2, uuids, NULL);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &uuids[1], &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, uuids[1], TCPS_PENDING, 1, &classes[1], &actions[2], NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(1, &uuids[0]);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 1, &pools[1].pool_uuid, NULL);
	assert_rc_equal(rc, -DER_ALREADY);

	dcri = cr_locate_dcri(&dci, NULL, uuids[1]);
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == actions[1]) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &uuids[1], &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, uuids[1], TCPS_CHECKED, 1, &classes[1], &actions[1], NULL);
	assert_rc_equal(rc, 0);

	uuid_copy(uuids[1], pools[1].pool_uuid);

	rc = cr_check_start(TCSF_NONE, 2, uuids, NULL);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &uuids[1], &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, uuids[1], TCPS_PENDING, 1, &classes[0], &actions[2], NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_stop(0, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &uuids[1], &dci);

	rc = cr_ins_verify(&dci, TCIS_STOPPED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, uuids[1], TCPS_STOPPED, 1, &classes[0], &actions[2], NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 2, uuids, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_pool_wait(1, &uuids[i], &dci);

		rc = cr_ins_verify(&dci, TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, uuids[i], TCPS_PENDING, 1, &classes[0], &actions[2], NULL);
		assert_rc_equal(rc, 0);

		dcri = NULL;
		rc = -DER_MISC;

again:
		dcri = cr_locate_dcri(&dci, dcri, uuids[i]);
		for (j = 0; j < dcri->dcri_option_nr; j++) {
			if (dcri->dcri_options[j] == actions[0]) {
				rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[j]);
				break;
			}
		}

		/*
		 * Because of DAOS-13205, the inconsistency report may contain stale information,
		 * let's try next one.
		 */
		if (rc != 0)
			goto again;
	}

	cr_ins_wait(0, NULL, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_NONE, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 4; i++) {
		cr_pool_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		if (i < 3)
			rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_CHECKED, 0, NULL, NULL,
					    NULL);
		else
			rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_PENDING, 1, &classes[1],
					    &actions[2], NULL);
		assert_rc_equal(rc, 0);
	}

	dcri = cr_locate_dcri(&dci, NULL, pools[3].pool_uuid);
	rc = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == actions[1]) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(0, NULL, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, pools, 4);
}

/*
 * 1. Create pool.
 * 2. Set fail_loc to bypass notification about orphan process to check engines.
 * 3. Start checker without any option.
 * 4. Query checker, it should be completed.
 * 5. Switch to normal mode and cleanup.
 */
static void
cr_fail_sync_orphan(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct daos_check_info	 dci = { 0 };
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR24: check leader failed to notify check engine about orphan process\n");

	rc = cr_pool_create(state, &pool, false, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to bypass notification about orphan process to check engines. */
	rc = cr_debug_set_params(arg, DAOS_CHK_SYNC_ORPHAN_PROCESS | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool1 and pool2.
 * 2. Fault injection to make inconsistent label for both of them.
 * 3. Start checker on pool1 and pool2 with POOL_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show interaction for both pool1 and pool2.
 * 5. Check set-policy with POOL_BAD_LABEL:CIA_TRUST_PS.
 * 6. Query checker, both pool1's and pool2's label should be fixed with trust PS.
 * 7. Switch to normal mode and verify pools' labels.
 * 8. Cleanup.
 */
static void
cr_set_policy_after(void **state)
{
	test_arg_t            *arg      = *state;
	struct test_pool       pools[2] = {0};
	struct daos_check_info dci      = {0};
	char                  *ps_label = NULL;
	char                  *ptr;
	char                   ms_label[DAOS_PROP_LABEL_MAX_LEN];
	uint32_t class = TCC_POOL_BAD_LABEL;
	uint32_t action;
	int      rc;
	int      i;

	FAULT_INJECTION_REQUIRED();

	print_message("CR25: set policy after checker start\n");

	for (i = 0; i < 2; i++) {
		rc = cr_pool_create(state, &pools[i], false, class);
		assert_rc_equal(rc, 0);
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;

	for (i = 0; i < 2; i++) {
		cr_pool_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_PENDING, 1, &class, &action,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	/* Set irrelevant policy will not affect the interaction. */
	rc = cr_check_set_policy(TCPF_NONE, "POOL_BAD_LABEL:CIA_TRUST_OLDEST");
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_pool_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_PENDING, 1, &class, &action,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	action = TCA_TRUST_PS;

	/* Set valid policy will resolve related interaction. */
	rc = cr_check_set_policy(TCPF_NONE, "POOL_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		cr_ins_wait(1, &pools[i].pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_COMPLETED);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dci, pools[i].pool_uuid, TCPS_CHECKED, 1, &class, &action,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		/* The last 6 characters of pools[i].label is '-fault'. */
		ptr = strrchr(pools[i].label, '-');
		assert_non_null(ptr);

		memcpy(ms_label, pools[i].label, ptr - pools[i].label);
		ms_label[ptr - pools[i].label] = '\0';

		print_message("CR: getting label for pool " DF_UUID " after check\n",
			      DP_UUID(pools[i].pool_uuid));
		rc = ctl_pool_get_prop(dmg_config_file, ms_label, pools[i].pool_uuid, "label",
				       &ps_label);
		assert_rc_equal(rc, 0);

		D_ASSERTF(strcmp(ps_label, ms_label) == 0,
			  "Pool (" DF_UUID ") label is not repaired: %s vs %s\n",
			  DP_UUID(pools[i].pool_uuid), ps_label, ms_label);
		D_FREE(ps_label);
	}

	cr_dci_fini(&dci);
	cr_cleanup(arg, pools, 2);
}

/*
 * 1. Create pool without inconsistency.
 * 2. Set fail_loc to simulate some engine failed to report pool shard when start checker.
 * 3. Start checker without options.
 * 4. Query checker, it should be completed, but the check for the pool should be failed.
 * 5. Switch to normal mode and cleanup.
 */
static void
cr_handle_fail_pool1(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct daos_check_info	 dci = { 0 };
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR26: skip the pool if some engine failed to report some pool shard\n");

	rc = cr_pool_create(state, &pool, false, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_params(arg, DAOS_CHK_FAIL_REPORT_POOL1 | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_FAILED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool without inconsistency.
 * 2. Set fail_loc to simulate some engine failed to report pool shard when start checker.
 * 3. Start checker without options.
 * 4. Query checker, it should be completed, but the check for the pool maybe failed,
 *    depends on PS replicas count.
 * 5. Switch to normal mode and cleanup.
 */
static void
cr_handle_fail_pool2(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct daos_check_info	 dci = { 0 };
	daos_mgmt_pool_info_t	 mgmt_pool = { 0 };
	daos_size_t		 pool_nr = 1;
	uint32_t		 class;
	uint32_t		 action;
	uint32_t		 count;
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR27: handle the pool if some engine failed to report some pool service\n");

	rc = cr_pool_create(state, &pool, false, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = ctl_pool_list(dmg_config_file, arg->group, &pool_nr, &mgmt_pool);
	assert_rc_equal(rc, 0);

	assert_rc_equal(pool_nr, 1);

	if (mgmt_pool.mgpi_svc->rl_nr == 1) {
		count = 1;
		class = TCC_POOL_LESS_SVC_WITHOUT_QUORUM;
		action = TCA_DISCARD;
	} else if (mgmt_pool.mgpi_svc->rl_nr == 2) {
		count = 1;
		class = TCC_POOL_LESS_SVC_WITHOUT_QUORUM;
		action = TCA_TRUST_PS;
	} else {
		count = 0;
		class = TCC_NONE;
		action = TCA_DEFAULT;
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_debug_set_params(arg, DAOS_CHK_FAIL_REPORT_POOL2 | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE,
				   mgmt_pool.mgpi_svc->rl_ranks[0], 0, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, count, &class, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_VALUE, 0, 0, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	clean_pool_info(1, &mgmt_pool);
	cr_cleanup(arg, &pool, 1);
}

#define CR_IO_SIZE	16

/*
 * 1. Create pool and container without inconsistency.
 * 2. Write something to the container.
 * 3. Start checker with --dry-run option.
 * 4. Query checker, it should be completed without any inconsistency reported.
 * 5. Verify the pool only can be connected with read-only permission.
 * 6. Verify the container only can be opened with read-only permission.
 * 7. Verify the object only can be opened with read-only permission.
 * 8. Verify the object cannot be written.
 * 9. Read former wrote data and verify its correctness.
 * 10. Switch to normal mode and cleanup.
 */
static void
cr_maintenance_mode(void **state)
{
	test_arg_t		*arg = *state;
	struct test_pool	 pool = { 0 };
	struct test_cont	 cont = { 0 };
	daos_handle_t		 coh;
	daos_obj_id_t		 oid;
	struct ioreq		 req;
	const char		*dkey = "cr_dkey";
	const char		*akey = "cr_akey";
	char			 update_buf[CR_IO_SIZE];
	char			 fetch_buf[CR_IO_SIZE];
	struct daos_check_info	 dci = { 0 };
	int			 rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR28: maintenance mode after dry-run check\n");

	rc = cr_pool_create(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 0);
	assert_rc_equal(rc, 0);

	rc = daos_cont_open(pool.poh, cont.label, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);

	oid = daos_test_oid_gen(coh, OC_SX, 0, 0, arg->myrank);
	arg->fail_loc = DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS;
	arg->async = 0;
	ioreq_init(&req, coh, oid, DAOS_IOD_SINGLE, arg);
	dts_buf_render(update_buf, CR_IO_SIZE);

	print_message("Generate some data.\n");

	insert_single(dkey, akey, 0, update_buf, CR_IO_SIZE, DAOS_TX_NONE, &req);
	daos_fail_loc_set(0);

	rc = daos_obj_close(req.oh, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_pool_disconnect(pool.poh, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_DRYRUN, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("Verify the pool only can be connected as RDONLY mode.\n");

	rc = daos_pool_connect(pool.pool_str, arg->group, DAOS_PC_RW, &pool.poh, NULL, NULL);
	assert_rc_equal(rc, -DER_NO_PERM);

	rc = daos_pool_connect(pool.pool_str, arg->group, DAOS_PC_RO, &pool.poh, NULL, NULL);
	assert_rc_equal(rc, 0);

	print_message("Verify the container only can be opened as RDONLY mode.\n");

	rc = daos_cont_open(pool.poh, cont.label, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, -DER_NO_PERM);

	rc = daos_cont_open(pool.poh, cont.label, DAOS_COO_RO, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);

#if 0
	/*
	 * NOTE: Currently, DAOS security check is server-side logic, but object open may not
	 *	 talk with server. So related permission check will not be done until read or
	 *	 write really happened. If not consider exclusively open and cache case, then
	 *	 it seems fine; otherwise, need some enhancement in future.
	 */

	print_message("Verify the object only can be opened as RDONLY mode.\n");

	rc = daos_obj_open(coh, oid, DAOS_OO_RW, &req.oh, NULL);
	assert_rc_equal(rc, -DER_NO_PERM);
#endif

	rc = daos_obj_open(coh, oid, DAOS_OO_RO, &req.oh, NULL);
	assert_rc_equal(rc, 0);

	print_message("Verify the object cannot be modified.\n");

	req.arg->expect_result = -DER_NO_PERM;
	insert_single(dkey, akey, 100, update_buf, CR_IO_SIZE, DAOS_TX_NONE, &req);
	daos_fail_loc_set(0);

	print_message("Verify former wrote data.\n");

	req.arg->expect_result = 0;
	lookup_single(dkey, akey, 0, fetch_buf, CR_IO_SIZE, DAOS_TX_NONE, &req);
	assert_int_equal(req.iod[0].iod_size, CR_IO_SIZE);
	assert_memory_equal(update_buf, fetch_buf, CR_IO_SIZE);

	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_pool_disconnect(pool.poh, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Exclude rank 0.
 * 2. Create pool without inconsistency.
 * 3. Start checker without options.
 * 4. Query checker, it should be completed instead of being blocked.
 * 5. Switch to normal mode and cleanup.
 */
static void
cr_lost_rank0(void **state)
{
	test_arg_t            *arg  = *state;
	struct test_pool       pool = {0};
	struct daos_check_info dci  = {0};
	int                    rc;

	print_message("CR29: CR with rank 0 excluded at the beginning\n");

	print_message("CR: excluding the rank 0 ...\n");
	rc = ctl_system_exclude_rank(dmg_config_file, 0);
	assert_rc_equal(rc, 0);

	/* Wait a while for group membership synchornization. */
	sleep(3);

	rc = cr_pool_create(state, &pool, false, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_CHECKED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	/* Reint the rank for subsequent test. */
	rc = cr_rank_reint(0, true);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Set fail_loc to fail interaction report.
 * 4. Start checker with option "--failout=on" and "POOL_BAD_LABEL:CIA_INTERACT". Should not crash.
 * 5. Query checker, instance should failed, pool should be "failed".
 * 6. Reset fail_loc.
 * 7. Switch to normal mode to verify the pool label.
 * 8. Cleanup.
 */
static void
cr_leader_report_fail(void **state)
{
	test_arg_t            *arg   = *state;
	struct test_pool       pool  = {0};
	struct daos_check_info dci   = {0};
	char                  *label = NULL;
	int                    rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR30: Leader handle report failure\n");

	rc = cr_pool_create(state, &pool, false, TCC_POOL_BAD_LABEL);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to fail interaction report. */
	rc = cr_debug_set_params(arg, DAOS_CHK_REPORT_FAILURE | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_FAILOUT | TCSF_RESET, 0, NULL, "POOL_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_FAILED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_FAILED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	print_message("CR: getting label for pool " DF_UUID " after check\n",
		      DP_UUID(pool.pool_uuid));
	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, pool.label) != 0,
		  "Pool (" DF_UUID ") label should not be repaired: %s\n", DP_UUID(pool.pool_uuid),
		  label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Set fail_loc to fail interaction report.
 * 4. Start checker with option "--failout=on" and "CONT_BAD_LABEL:CIA_INTERACT". Should not crash.
 * 5. Query checker, instance should failed, pool should be "failed".
 * 6. Reset fail_loc.
 * 7. Switch to normal mode to verify the container label.
 * 8. Cleanup.
 */
static void
cr_engine_report_fail(void **state)
{
	test_arg_t            *arg   = *state;
	struct test_pool       pool  = {0};
	struct test_cont       cont  = {0};
	struct daos_check_info dci   = {0};
	char                  *label = NULL;
	int                    rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR31: Engine handle report failure\n");

	rc = cr_pool_create(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	/* Inject fail_loc to fail interaction report. */
	rc = cr_debug_set_params(arg, DAOS_CHK_REPORT_FAILURE | DAOS_FAIL_ALWAYS);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_FAILOUT | TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_FAILED);
	assert_rc_equal(rc, 0);

	rc = cr_pool_verify(&dci, pool.pool_uuid, TCPS_FAILED, 0, NULL, NULL, NULL);
	assert_rc_equal(rc, 0);

	cr_debug_set_params(arg, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	/* Former connection for the pool has been evicted by checker. Let's re-connect the pool. */
	rc = cr_cont_get_label(state, &pool, &cont, true, &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, cont.label) != 0,
		  "Cont (" DF_UUID ") label should not be repaired: %s\n", DP_UUID(cont.uuid),
		  label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create two pools and three containers for each.
 * 2. Fault injection to make all containers' label inconsistent.
 * 3. Start checker with CONT_BAD_LABEL:CIA_INTERACT
 * 4. Query checker, should show six interactions.
 * 5. Check repair the container label with trust PS (pool/container service).
 * 6. Query checker, container label should have been repaired.
 * 7. Switch to normal mode and verify the container label.
 * 8. Cleanup.
 */
static void
cr_scan_cont_parallel(void **state)
{
	test_arg_t            *arg      = *state;
	struct test_pool       pools[2] = {0};
	struct test_cont       conts[6] = {0};
	struct daos_check_info dcis[2]  = {0};
	char                  *label    = NULL;
	uint32_t               classes[3];
	uint32_t               actions[3];
	int                    rc;
	int                    i;
	int                    j;
	bool                   once;

	FAULT_INJECTION_REQUIRED();

	print_message("CR32: scan multiple containers in parallel\n");

	for (i = 0; i < 2; i++) {
		rc = cr_pool_create(state, &pools[i], true, TCC_NONE);
		assert_rc_equal(rc, 0);

		for (j = 0; j < 3; j++) {
			rc = cr_cont_create(state, &pools[i], &conts[i * 3 + j], 1);
			assert_rc_equal(rc, 0);
		}
	}

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, "CONT_BAD_LABEL:CIA_INTERACT");
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++) {
		classes[i] = TCC_CONT_BAD_LABEL;
		actions[i] = TCA_INTERACT;
	}

	for (i = 0, once = false; i < 2; i++) {
again:
		cr_pool_wait(1, &pools[i].pool_uuid, &dcis[i]);

		rc = cr_ins_verify(&dcis[i], TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dcis[i], pools[i].pool_uuid, TCPS_PENDING, 3, classes, actions,
				    NULL);
		/* Report for different containers maybe asynchronously, wait 3 seconds and retry */
		if (rc == -DER_INVAL && !once) {
			sleep(3);
			once = true;
			goto again;
		}

		assert_rc_equal(rc, 0);
	}

	rc = cr_check_set_policy(TCPF_NONE, "CONT_BAD_LABEL:CIA_TRUST_PS");
	assert_rc_equal(rc, 0);

	for (i = 0; i < 3; i++)
		actions[i] = TCA_TRUST_PS;

	for (i = 0; i < 2; i++) {
		cr_ins_wait(1, &pools[i].pool_uuid, &dcis[i]);

		rc = cr_ins_verify(&dcis[i], TCIS_COMPLETED);
		assert_rc_equal(rc, 0);

		rc = cr_pool_verify(&dcis[i], pools[i].pool_uuid, TCPS_CHECKED, 3, classes, actions,
				    NULL);
		assert_rc_equal(rc, 0);
	}

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	for (i = 0; i < 2; i++) {
		for (j = 0; j < 3; j++) {
			rc = cr_cont_get_label(state, &pools[i], &conts[i * 3 + j], j == 0, &label);
			assert_rc_equal(rc, 0);

			D_ASSERTF(strcmp(label, conts[i * 3 + j].label) == 0,
				  "Cont (" DF_UUID ") label is not repaired: %s vs %s\n",
				  DP_UUID(conts[i * 3 + j].uuid), label, conts[i * 3 + j].label);

			D_FREE(label);
		}

		cr_dci_fini(&dcis[i]);
	}

	cr_cleanup(arg, pools, 2);
}

static int
cr_count_reports(struct daos_check_info *dci, uuid_t uuid, uint32_t cla, uint32_t action)
{
	struct daos_check_report_info *dcri;
	int                            cnt = 0;
	int                            i;

	for (i = 0; i < dci->dci_report_nr; i++) {
		dcri = &dci->dci_reports[i];
		if (uuid_compare(dcri->dcri_uuid, uuid) == 0 && dcri->dcri_class == cla &&
		    dcri->dcri_act == action)
			cnt++;
	}

	return cnt;
}

static int
cr_reports_wait(uuid_t uuid, struct daos_check_info *dci, uint32_t cla, uint32_t action, int nr)
{
	time_t deadline = time(NULL) + CR_WAIT_SECS;
	int    pool_nr  = uuid_is_null(uuid) ? 0 : 1;
	int    cnt      = 0;
	int    rc;

	print_message("CR: waiting %d reports with class %u, action %u for pool " DF_UUID "\n", nr,
		      cla, action, DP_UUID(uuid));

	do {
		sleep(2);
		cr_dci_fini(dci);

		rc = ctl_check_query(dmg_config_file, pool_nr, pool_nr != 0 ? (uuid_t *)uuid : NULL,
				     dci);
		if (rc != 0) {
			print_message("CR: check query failed (" DF_RC "), retrying\n", DP_RC(rc));
			continue;
		}

		cnt = cr_count_reports(dci, uuid, cla, action);
		if (cnt >= nr || (!cr_ins_status_init(dci->dci_status) &&
				  !cr_ins_status_running(dci->dci_status)))
			break;
	} while (time(NULL) < deadline);

	return rc != 0 ? rc : cnt;
}

/* Reconnect the pool (former connection may have been evicted by checker) and query it. */
static int
cr_pool_query_disabled(test_arg_t *arg, struct test_pool *pool, uint32_t *ndisabled)
{
	daos_pool_info_t info = {0};
	int              rc;

	if (daos_handle_is_valid(pool->poh)) {
		daos_pool_disconnect(pool->poh, NULL);
		pool->poh = DAOS_HDL_INVAL;
	}

	print_message("CR: connecting pool " DF_UUID "\n", DP_UUID(pool->pool_uuid));
	rc = daos_pool_connect(pool->pool_str, arg->group, DAOS_PC_RW, &pool->poh, NULL, NULL);
	if (rc != 0) {
		print_message("CR: pool " DF_UUID " connect failed: " DF_RC "\n",
			      DP_UUID(pool->pool_uuid), DP_RC(rc));
		return rc;
	}

	rc = daos_pool_query(pool->poh, NULL, &info, NULL, NULL);
	if (rc != 0) {
		print_message("CR: pool " DF_UUID " query failed: " DF_RC "\n",
			      DP_UUID(pool->pool_uuid), DP_RC(rc));
		return rc;
	}

	print_message("CR: pool " DF_UUID " has %u disabled targets\n", DP_UUID(pool->pool_uuid),
		      info.pi_ndisabled);
	*ndisabled = info.pi_ndisabled;

	return 0;
}

/*
 * Some rank is dead before the pool cleanup: after the check leader collected the pool shards but
 * before the PS leader verifies the pool membership. Then the dead rank is removed from the check,
 * and the pool map entries for it (its targets and the rank itself) become dangling ones.
 */
static void
cr_dangling_pm(void **state, const char *policies, bool break_rf, uint32_t decision)
{
	test_arg_t                    *arg  = *state;
	struct test_pool               pool = {0};
	struct daos_check_info         dci  = {0};
	struct daos_check_report_info *dcri;
	uint32_t                       cla = TCC_POOL_BAD_LABEL;
	uint32_t                       action;
	uint32_t                       ndisabled = 0;
	uint64_t                      *seqs      = NULL;
	char                          *label     = NULL;
	int                            rank      = -1;
	int                            tgt_nr;
	int                            exp_nr;
	int                            cnt;
	int                            rc;
	int                            i;

	FAULT_INJECTION_REQUIRED();

	rc = cr_pool_create_with_svc(state, &pool, true, cla);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL, policies);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc     = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &cla, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
	if (rc > 0)
		cr_skip_rank_loss(arg, &pool, &dci);

	assert_rc_equal(rc, 0);

	assert_true(arg->srv_nnodes > 0 && arg->srv_ntgts >= arg->srv_nnodes);
	tgt_nr = arg->srv_ntgts / arg->srv_nnodes;
	/* All the targets on the dead rank, and the rank itself. */
	exp_nr = tgt_nr + 1;

	if (break_rf) {
		rc = cr_debug_set_params(arg, DAOS_CHK_ZERO_POOL_RF | DAOS_FAIL_ALWAYS);
		assert_rc_equal(rc, 0);
	}

	/* Repair the pool label, then the check leader will go ahead without the dead rank. */
	dcri   = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	action = TCA_TRUST_MS;
	rc     = -DER_MISC;

	for (i = 0; i < dcri->dcri_option_nr; i++) {
		if (dcri->dcri_options[i] == action) {
			rc = cr_check_repair(dcri->dcri_seq, dcri->dcri_options[i]);
			break;
		}
	}
	assert_rc_equal(rc, 0);

	cla = TCC_ENGINE_HAS_NO_STORAGE;

	if (break_rf) {
		/*
		 * Neither the default action nor the policy can break the pool RF silently: need
		 * interaction for each dangling target. The dangling rank entry depends on the
		 * results of its targets, it is handled after them without RF related interaction.
		 */
		cnt = cr_reports_wait(pool.pool_uuid, &dci, cla, TCA_INTERACT, tgt_nr);
		D_ASSERTF(cnt == tgt_nr, "Unexpected interaction count for dangling PM: %d vs %d\n",
			  cnt, tgt_nr);

		rc = cr_ins_verify(&dci, TCIS_RUNNING);
		assert_rc_equal(rc, 0);

		cnt = cr_count_reports(&dci, pool.pool_uuid, cla, TCA_TRUST_TARGET);
		D_ASSERTF(cnt == 0, "%d dangling PM entries are repaired without interaction\n",
			  cnt);

		D_ALLOC_ARRAY(seqs, tgt_nr);
		assert_non_null(seqs);

		for (i = 0, cnt = 0; i < dci.dci_report_nr; i++) {
			dcri = &dci.dci_reports[i];
			if (uuid_compare(dcri->dcri_uuid, pool.pool_uuid) != 0 ||
			    dcri->dcri_class != cla || dcri->dcri_act != TCA_INTERACT)
				continue;

			/* Keeping the dangling entry is the suggested (the 1st) option. */
			D_ASSERTF(
			    dcri->dcri_option_nr == 2 && dcri->dcri_options[0] == TCA_IGNORE &&
				dcri->dcri_options[1] == TCA_TRUST_TARGET,
			    "Unexpected options for dangling PM: nr %d, %d/%d\n",
			    dcri->dcri_option_nr, dcri->dcri_options[0], dcri->dcri_options[1]);
			seqs[cnt++] = dcri->dcri_seq;
		}

		for (i = 0; i < cnt; i++) {
			rc = cr_check_repair(seqs[i], decision);
			assert_rc_equal(rc, 0);
		}

		D_FREE(seqs);
		action = decision;
	} else {
		/* It is safe to mark the dangling entries as DOWN, no interaction. */
		action = TCA_TRUST_TARGET;
	}

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	D_ASSERTF(dci.dci_pool_nr == 1 && cr_pool_status_checked(dci.dci_pools[0].dcpi_status),
		  "Unexpected pool status: nr %d, %s\n", dci.dci_pool_nr,
		  dci.dci_pool_nr > 0 ? dci.dci_pools[0].dcpi_status : "(null)");

	/* The dangling rank entry follows its targets: either all are disabled, or all are kept. */
	assert_int_equal(cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_DISCARD), 1);
	cnt = cr_count_reports(&dci, pool.pool_uuid, cla, action);
	D_ASSERTF(cnt == exp_nr, "Unexpected dangling PM reports with action %u: %d vs %d\n",
		  action, cnt, exp_nr);

	cnt = cr_count_reports(&dci, pool.pool_uuid, cla, TCA_INTERACT);
	D_ASSERTF(cnt == 0, "Still %d dangling PM entries wait for interaction\n", cnt);

	if (break_rf)
		cr_debug_set_params(arg, 0);

	/* Reint the rank for subsequent test. */
	rc = cr_rank_reint(rank, false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	rc = cr_pool_query_disabled(arg, &pool, &ndisabled);
	assert_rc_equal(rc, 0);

	if (action == TCA_IGNORE)
		D_ASSERTF(ndisabled == 0, "Pool map is changed (%u disabled) against decision\n",
			  ndisabled);
	else
		D_ASSERTF(ndisabled >= tgt_nr, "Dangling PM entries are not repaired: %u vs %d\n",
			  ndisabled, tgt_nr);

	rc = ctl_pool_get_prop(dmg_config_file, pool.label, pool.pool_uuid, "label", &label);
	assert_rc_equal(rc, 0);
	assert_string_equal(label, pool.label);
	D_FREE(label);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with option
 *    "-p POOL_BAD_LABEL:CIA_INTERACT,ENGINE_HAS_NO_STORAGE:CIA_DEFAULT".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system, it is before pool cleanup, then the rank will be removed from
 *    the check and its pool shard will not be offered to the PS leader.
 * 6. Check repair with trust MS to repair the pool label.
 * 7. Query checker, instance should be completed. The pool map entries for the dead rank should
 *    have been marked as DOWN without interaction since that does not break the pool RF.
 * 8. Switch to normal mode to verify the pool map.
 * 9. Cleanup.
 */
static void
cr_dangling_pm_in_rf(void **state)
{
	print_message("CR33: dangling pool map entries for dead rank, within pool RF\n");

	cr_dangling_pm(state,
		       "POOL_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DISCARD,"
		       "ENGINE_HAS_NO_STORAGE:CIA_DEFAULT",
		       false, TCA_TRUST_TARGET);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with option
 *    "-p POOL_BAD_LABEL:CIA_INTERACT,ENGINE_HAS_NO_STORAGE:CIA_DEFAULT".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system, it is before pool cleanup, then the rank will be removed from
 *    the check and its pool shard will not be offered to the PS leader.
 * 6. Set fail_loc to make single lost rank to break the pool RF.
 * 7. Check repair with trust MS to repair the pool label.
 * 8. Query checker, it should show the interactions for the dead rank's targets instead of
 *    marking them as DOWN silently, keeping these entries is the suggested option.
 * 9. Check repair with ignore for all these interactions.
 * 10. Query checker, instance should be completed, the dangling rank entry is kept as its targets.
 * 11. Switch to normal mode to verify the pool map that should not be changed.
 * 12. Cleanup.
 */
static void
cr_dangling_pm_break_rf_keep(void **state)
{
	print_message("CR34: dangling pool map entries for dead rank, break pool RF, keep\n");

	cr_dangling_pm(state,
		       "POOL_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DISCARD,"
		       "ENGINE_HAS_NO_STORAGE:CIA_DEFAULT",
		       true, TCA_IGNORE);
}

/*
 * 1. Create pool.
 * 2. Fault injection to generate inconsistent pool label.
 * 3. Start checker with option
 *    "-p POOL_BAD_LABEL:CIA_INTERACT,ENGINE_HAS_NO_STORAGE:CIA_TRUST_TARGET".
 * 4. Query checker, it should show the interaction.
 * 5. Stop some rank in the system, it is before pool cleanup, then the rank will be removed from
 *    the check and its pool shard will not be offered to the PS leader.
 * 6. Set fail_loc to make single lost rank to break the pool RF.
 * 7. Check repair with trust MS to repair the pool label.
 * 8. Query checker, it should show the interactions for the dead rank's targets even if the
 *    policy for such inconsistency is CIA_TRUST_TARGET.
 * 9. Check repair with trust target for all these interactions.
 * 10. Query checker, instance should be completed.
 * 11. Switch to normal mode to verify the pool map, related targets should have been disabled.
 * 12. Cleanup.
 */
static void
cr_dangling_pm_break_rf_down(void **state)
{
	print_message("CR35: dangling pool map entries for dead rank, break pool RF, repair\n");

	cr_dangling_pm(state,
		       "POOL_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DISCARD,"
		       "ENGINE_HAS_NO_STORAGE:CIA_TRUST_TARGET",
		       true, TCA_TRUST_TARGET);
}

/*
 * Some rank is lost after the pool cleanup: the PS leader has handled the pool map and is waiting
 * for the interaction for the inconsistent container label. Then the pool map will not be adjusted
 * for the lost rank, and the lost rank is not removed from the check ranks. The check leader tells
 * the admin that the check for the pool will wait for the lost rank (CIA_WAIT).
 *
 * \param stop		The admin does not want to wait: stop the check, then restart checker after
 *			the lost rank being back. Otherwise, wait for the lost rank to be back and
 *			rejoin the check instance.
 */
static void
cr_lost_rank(void **state, bool stop)
{
	test_arg_t                    *arg  = *state;
	struct test_pool               pool = {0};
	struct test_cont               cont = {0};
	struct daos_check_info         dci  = {0};
	struct daos_check_report_info *dcri;
	const char                    *policies;
	char                          *label    = NULL;
	uint32_t                       cla      = TCC_CONT_BAD_LABEL;
	uint64_t                       wait_seq = 0;
	uint32_t                       action;
	int                            rank = -1;
	int                            cnt;
	int                            rc;
	int                            i;

	FAULT_INJECTION_REQUIRED();

	rc = cr_pool_create_with_svc(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	policies = stop ? "CONT_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DISCARD"
			: "CONT_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DEFAULT";
	rc       = cr_check_start(TCSF_RESET, 0, NULL, policies);
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	/* The PS leader has passed the pool cleanup, and is waiting for the interaction. */
	action = TCA_INTERACT;
	rc     = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &cla, &action, NULL);
	assert_rc_equal(rc, 0);

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
	if (rc > 0)
		cr_skip_rank_loss(arg, &pool, &dci);
	assert_rc_equal(rc, 0);

	/* The check leader tells the admin that the check for the pool waits for the lost rank. */
	cnt = cr_reports_wait(pool.pool_uuid, &dci, TCC_ENGINE_LOST, TCA_WAIT, 1);
	D_ASSERTF(cnt == 1, "Unexpected report count for lost rank %d: %d\n", rank, cnt);
	for (i = 0; i < dci.dci_report_nr; i++)
		if (dci.dci_reports[i].dcri_class == TCC_ENGINE_LOST)
			wait_seq = dci.dci_reports[i].dcri_seq;

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	/* The pool map is not changed for the lost rank. */
	cnt = cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_HAS_NO_STORAGE, TCA_TRUST_TARGET) +
	      cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_HAS_NO_STORAGE, TCA_INTERACT);
	D_ASSERTF(cnt == 0, "The lost rank %d is handled as dangling (%d) by wrong\n", rank, cnt);

	if (stop) {
		/* Do not want to wait for the lost rank. */
		rc = cr_check_stop(1, &pool.pool_uuid);
		assert_rc_equal(rc, 0);

		cr_ins_wait(1, &pool.pool_uuid, &dci);

		rc = cr_ins_verify(&dci, TCIS_STOPPED);
		assert_rc_equal(rc, 0);

		/* The lost rank is back before restarting the checker. */
		rc = cr_rank_reint(rank, true);
		assert_rc_equal(rc, 0);

		/*
		 * The lost rank is still in the check ranks, so the rank list is not changed. Then
		 * the checker resumes from former phase instead of being reset. Policy overrides
		 * apply only to one start, so request the same interaction again.
		 */
		rc = cr_check_start(TCSF_NONE, 0, NULL, policies);
		assert_rc_equal(rc, 0);

		cr_pool_wait(1, &pool.pool_uuid, &dci);
	} else {
		/* The lost rank is back and rejoins the check instance. */
		rc = cr_rank_reint(rank, true);
		assert_rc_equal(rc, 0);
	}

	/*
	 * Nobody waits for the lost rank any more, former report is overwritten as CIA_IGNORE. For
	 * the stop case, the control plane will discard former reports if the checker is reset.
	 */
	cnt = cr_reports_wait(pool.pool_uuid, &dci, TCC_ENGINE_LOST, TCA_IGNORE, 1);
	D_ASSERTF(cnt == 1, "Unexpected report count after lost rank %d back: %d\n", rank, cnt);
	for (i = 0; i < dci.dci_report_nr; i++)
		if (dci.dci_reports[i].dcri_class == TCC_ENGINE_LOST)
			assert_int_equal(dci.dci_reports[i].dcri_seq, wait_seq);

	cnt = cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_WAIT);
	D_ASSERTF(cnt == 0, "Still wait for the rank %d that is back: %d\n", rank, cnt);

	/* Still (or again for the stop case) wait for the interaction for the container label. */
	cnt = cr_reports_wait(pool.pool_uuid, &dci, cla, TCA_INTERACT, 1);
	D_ASSERTF(cnt == 1, "Unexpected interaction count for container label: %d\n", cnt);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	D_ASSERTF(dci.dci_pool_nr == 1 && cr_pool_status_pending(dci.dci_pools[0].dcpi_status),
		  "Unexpected pool status: nr %d, %s\n", dci.dci_pool_nr,
		  dci.dci_pool_nr > 0 ? dci.dci_pools[0].dcpi_status : "(null)");

	cnt = cr_count_reports(&dci, pool.pool_uuid, cla, TCA_INTERACT);
	D_ASSERTF(cnt == 1, "Unexpected interaction count for container label: %d\n", cnt);

	action = TCA_TRUST_PS;
	rc     = -DER_MISC;

	for (i = 0; i < dci.dci_report_nr && rc == -DER_MISC; i++) {
		dcri = &dci.dci_reports[i];
		if (uuid_compare(dcri->dcri_uuid, pool.pool_uuid) != 0 || dcri->dcri_class != cla ||
		    dcri->dcri_act != TCA_INTERACT)
			continue;

		rc = cr_check_repair(dcri->dcri_seq, action);
	}
	assert_rc_equal(rc, 0);

	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_COMPLETED);
	assert_rc_equal(rc, 0);

	D_ASSERTF(dci.dci_pool_nr == 1 && cr_pool_status_checked(dci.dci_pools[0].dcpi_status),
		  "Unexpected pool status: nr %d, %s\n", dci.dci_pool_nr,
		  dci.dci_pool_nr > 0 ? dci.dci_pools[0].dcpi_status : "(null)");

	for (i = 0, cnt = 0; i < dci.dci_report_nr; i++) {
		dcri = &dci.dci_reports[i];
		if (uuid_compare(dcri->dcri_uuid, pool.pool_uuid) != 0 || dcri->dcri_class != cla ||
		    dcri->dcri_act != action)
			continue;
		assert_rc_equal(dcri->dcri_result, 0);
		cnt++;
	}
	assert_int_equal(cnt, 1);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	/* Former connection for the pool has been evicted by checker. Let's re-connect the pool. */
	rc = cr_cont_get_label(state, &pool, &cont, true, &label);
	assert_rc_equal(rc, 0);

	D_ASSERTF(strcmp(label, cont.label) == 0,
		  "Cont (" DF_UUID ") label is not repaired: %s vs %s\n", DP_UUID(cont.uuid), label,
		  cont.label);

	D_FREE(label);
	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Start checker with option "-p CONT_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it should show the interaction, the pool cleanup has been done.
 * 5. Stop some rank (not the PS leader) in the system.
 * 6. Query checker, it should show the report (CIA_WAIT) for the lost rank, the lost rank is
 *    neither removed from the check nor handled as dangling in the pool map.
 * 7. Stop checker for the pool, do not wait for the lost rank.
 * 8. Query checker, the instance should be stopped.
 * 9. Start the rank that is stopped just now.
 * 10. Restart checker with the same policies but without reset, it should resume.
 * 11. Query checker, former report for the lost rank should have been overwritten (CIA_IGNORE),
 *     and it should show the interaction for the container label again.
 * 12. Check repair the container label with trust PS.
 * 13. Query checker, instance should be completed.
 * 14. Switch to normal mode to verify the container label.
 * 15. Cleanup.
 */
static void
cr_lost_rank_stop(void **state)
{
	print_message("CR36: rank lost after pool cleanup, stop then resume the check\n");

	cr_lost_rank(state, true);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Start checker with option "-p CONT_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it should show the interaction, the pool cleanup has been done.
 * 5. Stop some rank (not the PS leader) in the system.
 * 6. Query checker, it should show the report (CIA_WAIT) for the lost rank, the lost rank is
 *    neither removed from the check nor handled as dangling in the pool map.
 * 7. Start the rank that is stopped just now, it rejoins the check instance.
 * 8. Query checker, former report for the lost rank should have been overwritten (CIA_IGNORE),
 *    and it should still wait for the interaction for the container label.
 * 9. Check repair the container label with trust PS.
 * 10. Query checker, instance should be completed.
 * 11. Switch to normal mode to verify the container label.
 * 12. Cleanup.
 */
static void
cr_lost_rank_wait(void **state)
{
	print_message("CR37: rank lost after pool cleanup, wait for it to be back\n");

	cr_lost_rank(state, false);
}

/*
 * 1. Create pool and container.
 * 2. Fault injection to make container label inconsistent.
 * 3. Start checker with option "-p CONT_BAD_LABEL:CIA_INTERACT".
 * 4. Query checker, it should show the interaction that is raised by the PS leader.
 * 5. Stop the rank that is the PS leader. Nobody will drive the check for the pool any more.
 * 6. Query checker, it should show the report (CIA_ABORT) for the lost PS leader, the check for
 *    the pool should be stopped by the check leader instead of waiting for the lost rank.
 * 7. Start the rank that is stopped just now.
 * 8. Switch to normal mode and cleanup.
 */
static void
cr_abort_rank_loss(void **state, bool ps_leader)
{
	test_arg_t                    *arg  = *state;
	struct test_pool               pool = {0};
	struct test_cont               cont = {0};
	struct daos_check_info         dci  = {0};
	struct daos_check_report_info *dcri;
	uint32_t                       cla = TCC_CONT_BAD_LABEL;
	uint32_t                       action;
	int                            rank;
	int                            cnt;
	int                            rc;

	FAULT_INJECTION_REQUIRED();

	rc = cr_pool_create_with_svc(state, &pool, true, TCC_NONE);
	assert_rc_equal(rc, 0);

	rc = cr_cont_create(state, &pool, &cont, 1);
	assert_rc_equal(rc, 0);

	rc = cr_system_stop(false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(true);
	assert_rc_equal(rc, 0);

	rc = cr_check_start(TCSF_RESET, 0, NULL,
			    ps_leader ? "CONT_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_WAIT"
				      : "CONT_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_ABORT");
	assert_rc_equal(rc, 0);

	cr_pool_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_RUNNING);
	assert_rc_equal(rc, 0);

	action = TCA_INTERACT;
	rc     = cr_pool_verify(&dci, pool.pool_uuid, TCPS_PENDING, 1, &cla, &action, NULL);
	assert_rc_equal(rc, 0);

	if (ps_leader) {
		/* The interaction for the container label is raised by the PS leader. */
		dcri = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
		rank = dcri->dcri_rank;
		if (rank == dci.dci_leader) {
			print_message("The PS leader (%d) is also the check leader, skip\n", rank);
			cr_skip_rank_loss(arg, &pool, &dci);
		}
		rc = cr_rank_kill(arg, rank, true);
	} else {
		rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
		if (rc > 0)
			cr_skip_rank_loss(arg, &pool, &dci);
	}
	assert_rc_equal(rc, 0);

	/* The check leader stops the check for the pool, that is the unique one in the check. */
	cr_ins_wait(1, &pool.pool_uuid, &dci);

	rc = cr_ins_verify(&dci, TCIS_STOPPED);
	assert_rc_equal(rc, 0);

	D_ASSERTF(dci.dci_pool_nr == 1 && cr_pool_status_stopped(dci.dci_pools[0].dcpi_status),
		  "Unexpected pool status: nr %d, %s\n", dci.dci_pool_nr,
		  dci.dci_pool_nr > 0 ? dci.dci_pools[0].dcpi_status : "(null)");

	cnt = cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_ABORT);
	D_ASSERTF(cnt == 1, "Unexpected abort report count for rank %d: %d\n", rank, cnt);

	cnt = cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_WAIT);
	D_ASSERTF(cnt == 0, "Unexpected wait for rank %d: %d\n", rank, cnt);

	/* Reint the rank for subsequent test. */
	rc = cr_rank_reint(rank, false);
	assert_rc_equal(rc, 0);

	rc = cr_mode_switch(false);
	assert_rc_equal(rc, 0);

	rc = cr_system_start();
	assert_rc_equal(rc, 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

static void
cr_ps_leader_death(void **state)
{
	print_message("CR38: PS leader death during check\n");

	cr_abort_rank_loss(state, true);
}

static void
cr_engine_abort(void **state)
{
	print_message("CR39: abort on loss of a non-service rank\n");

	cr_abort_rank_loss(state, false);
}

static void
cr_wait_before_cleanup(void **state)
{
	test_arg_t                    *arg  = *state;
	struct test_pool               pool = {0};
	struct daos_check_info         dci  = {0};
	struct daos_check_report_info *label;
	uint64_t                       seq;
	int                            rank;
	int                            rc;

	FAULT_INJECTION_REQUIRED();

	print_message("CR40: wait for an engine before pool cleanup\n");

	rc = cr_pool_create_with_svc(state, &pool, true, TCC_POOL_BAD_LABEL);
	assert_rc_equal(rc, 0);
	assert_rc_equal(cr_system_stop(false), 0);
	assert_rc_equal(cr_mode_switch(true), 0);
	rc = cr_check_start(TCSF_RESET, 0, NULL,
			    "POOL_BAD_LABEL:CIA_INTERACT,ENGINE_LOST:CIA_DEFAULT");
	assert_rc_equal(rc, 0);
	cr_pool_wait(1, &pool.pool_uuid, &dci);
	label = cr_locate_dcri(&dci, NULL, pool.pool_uuid);
	assert_non_null(label);
	assert_int_equal(label->dcri_class, TCC_POOL_BAD_LABEL);
	seq = label->dcri_seq;

	rc = cr_rank_exclude(arg, &dci, &pool, &rank, true);
	if (rc > 0)
		cr_skip_rank_loss(arg, &pool, &dci);
	assert_rc_equal(rc, 0);
	assert_int_equal(cr_reports_wait(pool.pool_uuid, &dci, TCC_ENGINE_LOST, TCA_WAIT, 1), 1);

	/* Resolve the label. Pool start still needs the missing shard. */
	assert_rc_equal(cr_check_repair(seq, TCA_TRUST_MS), 0);
	assert_int_equal(cr_reports_wait(pool.pool_uuid, &dci, TCC_ENGINE_LOST, TCA_WAIT, 1), 1);
	assert_rc_equal(cr_ins_verify(&dci, TCIS_RUNNING), 0);
	assert_rc_equal(cr_rank_reint(rank, true), 0);
	cr_ins_wait(1, &pool.pool_uuid, &dci);
	assert_rc_equal(cr_ins_verify(&dci, TCIS_COMPLETED), 0);
	assert_int_equal(cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_IGNORE), 1);
	assert_int_equal(cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_LOST, TCA_WAIT), 0);
	assert_int_equal(
	    cr_count_reports(&dci, pool.pool_uuid, TCC_ENGINE_HAS_NO_STORAGE, TCA_TRUST_TARGET), 0);
	assert_rc_equal(cr_mode_switch(false), 0);
	assert_rc_equal(cr_system_start(), 0);

	cr_dci_fini(&dci);
	cr_cleanup(arg, &pool, 1);
}

/* clang-format off */
static const struct CMUnitTest cr_tests[] = {
	{ "CR1: start checker for specified pools",
	  cr_start_specified, async_disable, test_case_teardown},
	{ "CR2: check leader side interaction",
	  cr_leader_interaction, async_disable, test_case_teardown},
	{ "CR3: check engine side interaction",
	  cr_engine_interaction, async_disable, test_case_teardown},
	{ "CR4: check repair option - for-all, on leader",
	  cr_repair_forall_leader, async_disable, test_case_teardown},
	{ "CR5: check repair option - for-all, on engine",
	  cr_repair_forall_engine, async_disable, test_case_teardown},
	{ "CR6: stop checker with pending check leader interaction",
	  cr_stop_leader_interaction, async_disable, test_case_teardown},
	{ "CR7: stop checker with pending check engine interaction",
	  cr_stop_engine_interaction, async_disable, test_case_teardown},
	{ "CR8: stop checker for specified pools",
	  cr_stop_specified, async_disable, test_case_teardown},
	{ "CR9: reset checker automatically if former instance completed",
	  cr_auto_reset, async_disable, test_case_teardown},
	{ "CR10: checker shutdown",
	  cr_shutdown, async_disable, test_case_teardown},
	{ "CR11: checker crash",
	  cr_crash, async_disable, test_case_teardown},
	{ "CR12: check leader resume from former stop/paused phase",
	  cr_leader_resume, async_disable, test_case_teardown},
	{ "CR13: check engine resume from former stop/paused phase",
	  cr_engine_resume, async_disable, test_case_teardown},
	{ "CR14: reset checker for specified pools",
	  cr_reset_specified, async_disable, test_case_teardown},
	{ "CR15: check start option - failout",
	  cr_failout, async_disable, test_case_teardown},
	{ "CR16: check start option - auto repair",
	  cr_auto_repair, async_disable, test_case_teardown},
	{ "CR17: check start option - scan orphan pools by force",
	  cr_orphan_pool, async_disable, test_case_teardown},
	{ "CR18: PS leader fails to sync pool status with check leader",
	  cr_fail_sync_leader, async_disable, test_case_teardown},
	{ "CR19: PS leader fails to sync pool status with check engines",
	  cr_fail_sync_engine, async_disable, test_case_teardown},
	{ "CR20: check engine death during check",
	  cr_engine_death, async_disable, test_case_teardown},
	{ "CR21: check engine rejoins check instance successfully",
	  cr_engine_rejoin_succ, async_disable, test_case_teardown},
	{ "CR22: check engine fails to rejoin check instance",
	  cr_engine_rejoin_fail, async_disable, test_case_teardown},
	{ "CR23: control multiple pools check start/stop sequence",
	  cr_multiple_pools, async_disable, test_case_teardown},
	{ "CR24: check leader failed to notify check engine about orphan process",
	  cr_fail_sync_orphan, async_disable, test_case_teardown},
	{ "CR25: set policy after checker start",
	  cr_set_policy_after, async_disable, test_case_teardown},
	{ "CR26: skip the pool if some engine failed to report some pool shard",
	  cr_handle_fail_pool1, async_disable, test_case_teardown},
	{ "CR27: handle the pool if some engine failed to report some pool service",
	  cr_handle_fail_pool2, async_disable, test_case_teardown},
	{ "CR28: maintenance mode after dry-run check",
	  cr_maintenance_mode, async_disable, test_case_teardown},
	{ "CR29: CR with rank 0 excluded at the beginning",
	  cr_lost_rank0, async_disable, test_case_teardown},
	{ "CR30: Leader handle report failure",
	  cr_leader_report_fail, async_disable, test_case_teardown},
	{ "CR31: Engine handle report failure",
	  cr_engine_report_fail, async_disable, test_case_teardown},
	{ "CR32: scan multiple containers in parallel",
	  cr_scan_cont_parallel, async_disable, test_case_teardown},
	{ "CR33: dangling pool map entries for dead rank, within pool RF",
	  cr_dangling_pm_in_rf, async_disable, test_case_teardown},
	{ "CR34: dangling pool map entries for dead rank, break pool RF, keep",
	  cr_dangling_pm_break_rf_keep, async_disable, test_case_teardown},
	{ "CR35: dangling pool map entries for dead rank, break pool RF, repair",
	  cr_dangling_pm_break_rf_down, async_disable, test_case_teardown},
	{ "CR36: rank lost after pool cleanup, stop then resume the check",
	  cr_lost_rank_stop, async_disable, test_case_teardown},
	{ "CR37: rank lost after pool cleanup, wait for it to be back",
	  cr_lost_rank_wait, async_disable, test_case_teardown},
	{ "CR38: PS leader death during check",
	  cr_ps_leader_death, async_disable, test_case_teardown},
	{ "CR39: abort on loss of a non-service rank",
	  cr_engine_abort, async_disable, test_case_teardown},
	{ "CR40: wait for an engine before pool cleanup",
	  cr_wait_before_cleanup, async_disable, test_case_teardown},
};
/* clang-format on */

static int
cr_setup(void **state)
{
	return test_setup(state, SETUP_EQ, false, SMALL_POOL_SIZE, 0, NULL);
}

int
run_daos_cr_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int	rc = 0;

	if (rank == 0) {
		if (sub_tests_size == 0)
			rc = cmocka_run_group_tests_name("DAOS_CR", cr_tests, cr_setup,
							 test_teardown);
		else
			rc = run_daos_sub_tests("DAOS_CR", cr_tests, ARRAY_SIZE(cr_tests),
						sub_tests, sub_tests_size, cr_setup, test_teardown);
	}

	par_bcast(PAR_COMM_WORLD, &rc, 1, PAR_INT, 0);

	return rc;
}
