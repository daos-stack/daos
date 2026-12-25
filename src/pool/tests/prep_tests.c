/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the preparation protocol state (../srv_prep.c).
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>
#include <daos/tests_lib.h>
#include <daos_prop.h>
#include <daos_srv/pool_mod_reg.h>
#include <daos_srv/pool_agg_rule.h>
#include "../srv_prep.h"

#define PT_TERM 7

static const struct pool_prep_cfg pt_cfg     = {.ppc_map_ver    = 20,
						.ppc_reint_mode = DAOS_REINT_MODE_INCREMENTAL,
						.ppc_global_ver = 5,
						.ppc_enabled    = true};
static const d_rank_t             pt_ranks[] = {1, 2};

/* Start an attempt for ranks 1 and 2 with the configuration the slot has now. */
static struct pool_prep_id
pt_start(struct pool_prep_slot *slot)
{
	struct pool_prep_id id = {0};
	int                 rc;

	rc = pool_prep_attempt_start(slot, pool_prep_cfg_gen(slot), POOL_PREP_REINT, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &id);
	assert_rc_equal(rc, 0);
	assert_int_equal(id.ppi_term, PT_TERM);
	assert_true(id.ppi_seq != 0);

	return id;
}

static int
pt_grant(struct pool_prep_slot *slot, struct pool_prep_id *id, d_rank_t rank, uint64_t instance)
{
	return pool_prep_attempt_grant(slot, id, rank, instance, &pt_cfg, NULL);
}

/* The three states of the slot and what moves it from one to the other. */
static void
pt_slot(void **state)
{
	struct pool_prep_slot slot;
	struct pool_prep_id   x;
	struct pool_prep_id   y;
	struct pool_prep_id   z = {0};
	int                   rc;

	pool_prep_slot_init(&slot, PT_TERM);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);

	/* X is alive, and prepared on rank 1. */
	x = pt_start(&slot);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_ALIVE);
	assert_rc_equal(pt_grant(&slot, &x, 1, 100), 0);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), 0);

	/* Y starts: X is given up. It gets no grant, its reply is not used, it cannot commit. */
	y = pt_start(&slot);
	assert_true(pool_prep_id_cmp(&x, &y) < 0);
	assert_rc_equal(pt_grant(&slot, &x, 2, 101), -DER_NO_PERM);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), -DER_NO_PERM);
	assert_rc_equal(pool_prep_commit_begin(&slot, &x), -DER_AGAIN);
	/* An attempt which is refused leaves the one which is alive as it is. */
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot) + 1, POOL_PREP_EXTEND, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &z);
	assert_rc_equal(rc, -DER_STALE);
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_DISCARD, &pt_cfg,
				     pt_ranks, 0, &z);
	assert_rc_equal(rc, -DER_INVAL);
	assert_int_equal(pool_prep_id_cmp(&slot.pps_id, &y), 0);
	/* X returns: it only empties the slot if it is its own. */
	pool_prep_attempt_end(&slot, &x);
	pool_prep_commit_end(&slot, &x);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_ALIVE);
	assert_int_equal(pool_prep_id_cmp(&slot.pps_id, &y), 0);
	/* The grant of X on rank 1 is not one of Y. */
	assert_rc_equal(pool_prep_attempt_ready(&slot, &y, 1, 100), -DER_NO_PERM);

	/* Y is prepared on both ranks and commits. */
	assert_rc_equal(pt_grant(&slot, &y, 1, 200), 0);
	assert_rc_equal(pt_grant(&slot, &y, 2, 201), 0);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &y, 1, 200), 0);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &y, 2, 201), 0);
	assert_rc_equal(pool_prep_commit_begin(&slot, &y), 0);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_COMMITTING);
	assert_rc_equal(pool_prep_commit_begin(&slot, &y), -DER_AGAIN);

	/* While Y is committing nothing else starts to work, and no rank is granted. */
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_REINT, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &z);
	assert_rc_equal(rc, -DER_AGAIN);
	assert_int_equal(z.ppi_seq, 0);
	assert_rc_equal(pt_grant(&slot, &y, 1, 200), -DER_NO_PERM);
	assert_rc_equal(pt_grant(&slot, &y, 1, 202), -DER_NO_PERM);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_COMMITTING);
	/* An attempt which returns without commit does not end the commit of another one. */
	pool_prep_attempt_end(&slot, &y);
	pool_prep_attempt_end(&slot, &x);
	pool_prep_commit_end(&slot, &x);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_COMMITTING);

	/* The commit has its result. */
	pool_prep_commit_end(&slot, &y);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);
	assert_rc_equal(pt_grant(&slot, &y, 1, 200), -DER_NO_PERM);

	/* Z, and it returns without commit, e.g. a rank is still preparing. */
	z = pt_start(&slot);
	assert_true(pool_prep_id_cmp(&y, &z) < 0);
	pool_prep_attempt_end(&slot, &z);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);
	assert_rc_equal(pool_prep_commit_begin(&slot, &z), -DER_AGAIN);

	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_REINT, &pt_cfg,
				     pt_ranks, 0, &z);
	assert_rc_equal(rc, -DER_INVAL);
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_REINT, &pt_cfg,
				     (const d_rank_t[]){1, 2, 1}, 3, &z);
	assert_rc_equal(rc, -DER_INVAL);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);

	/* The other operations take the slot the same way. */
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_DISCARD, &pt_cfg,
				     pt_ranks, 1, &x);
	assert_rc_equal(rc, 0);
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_EXTEND, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &y);
	assert_rc_equal(rc, 0);
	assert_rc_equal(pt_grant(&slot, &x, 1, 100), -DER_NO_PERM);
	assert_int_equal(slot.pps_op, POOL_PREP_EXTEND);

	/* An attempt ID is not issued twice in a term, nor a generation. */
	slot.pps_seq = UINT64_MAX;
	rc = pool_prep_attempt_start(&slot, pool_prep_cfg_gen(&slot), POOL_PREP_REINT, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &z);
	assert_rc_equal(rc, -DER_OVERFLOW);
	assert_int_equal(pool_prep_id_cmp(&slot.pps_id, &y), 0);
	slot.pps_cfg_gen = UINT64_MAX;
	assert_rc_equal(pool_prep_cfg_change(&slot), -DER_OVERFLOW);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_ALIVE);

	pool_prep_slot_fini(&slot);
}

/* A rank is granted once per attempt. */
static void
pt_grant_once(void **state)
{
	struct pool_prep_slot slot;
	struct pool_prep_slot slot2;
	struct pool_prep_id   x;
	struct pool_prep_id   old;
	bool                  dropped;
	int                   rc;

	pool_prep_slot_init(&slot, PT_TERM);

	x = pt_start(&slot);
	/* A rank which the attempt did not ask is not granted; the attempt goes on. */
	rc = pool_prep_attempt_grant(&slot, &x, 3, 300, &pt_cfg, &dropped);
	assert_rc_equal(rc, -DER_NO_PERM);
	assert_false(dropped);
	/* "Prepared" without a grant is not used. */
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), -DER_NO_PERM);

	assert_rc_equal(pt_grant(&slot, &x, 1, 100), 0);
	/* The same request for the grant again: the same answer. */
	assert_rc_equal(pt_grant(&slot, &x, 1, 100), 0);
	/* "Prepared" only counts from the instance which was granted. */
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 101), -DER_NO_PERM);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 2, 100), -DER_NO_PERM);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 3, 100), -DER_NO_PERM);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), 0);
	/* Instances are per rank: another rank may have the same number. */
	assert_rc_equal(pt_grant(&slot, &x, 2, 100), 0);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 2, 100), 0);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), 0);

	/*
	 * Rank 1 asks again with another instance: it restarted and lost the job which was
	 * granted. That one may have replied already: the attempt is given up, the new
	 * instance does not work, and the first reply cannot be used to commit.
	 */
	rc = pool_prep_attempt_grant(&slot, &x, 1, 102, &pt_cfg, &dropped);
	assert_rc_equal(rc, -DER_NO_PERM);
	assert_true(dropped);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);
	assert_rc_equal(pool_prep_attempt_ready(&slot, &x, 1, 100), -DER_NO_PERM);
	assert_rc_equal(pool_prep_commit_begin(&slot, &x), -DER_AGAIN);
	/* The grant is not given again when asked once more. */
	assert_rc_equal(pt_grant(&slot, &x, 1, 102), -DER_NO_PERM);
	assert_rc_equal(pt_grant(&slot, &x, 2, 103), -DER_NO_PERM);

	/* The attempt of an earlier term, and one which was never started. */
	x            = pt_start(&slot);
	old          = x;
	old.ppi_term = PT_TERM - 1;
	assert_rc_equal(pt_grant(&slot, &old, 1, 100), -DER_NO_PERM);
	old = x;
	old.ppi_seq++;
	assert_rc_equal(pt_grant(&slot, &old, 1, 100), -DER_NO_PERM);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_ALIVE);

	/*
	 * After a leader change the slot is new: what the old leader started gets nothing,
	 * also not from an attempt of the new leader which has the same sequence.
	 */
	pool_prep_slot_init(&slot2, PT_TERM + 1);
	assert_rc_equal(pt_grant(&slot2, &x, 1, 100), -DER_NO_PERM);
	rc = pool_prep_attempt_start(&slot2, pool_prep_cfg_gen(&slot2), POOL_PREP_REINT, &pt_cfg,
				     pt_ranks, ARRAY_SIZE(pt_ranks), &old);
	assert_rc_equal(rc, 0);
	slot2.pps_id.ppi_seq = x.ppi_seq;
	assert_rc_equal(pt_grant(&slot2, &x, 1, 100), -DER_NO_PERM);
	assert_int_equal(slot2.pps_state, POOL_PREP_SLOT_ALIVE);
	pool_prep_slot_fini(&slot2);

	pool_prep_slot_fini(&slot);
}

/* What is checked again in the transaction of the commit. */
static void
pt_commit_check(void **state)
{
	const struct pool_prep_commit prep = {
	    .ppm_cfg = pt_cfg, .ppm_dir_ver = 9, .ppm_incr = true};
	struct pool_prep_commit    now;
	enum pool_prep_commit_diff diff;

	now = prep;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), 0);
	assert_int_equal(diff, POOL_PREP_SAME);
	assert_rc_equal(pool_prep_commit_check(&prep, &now, NULL), 0);

	now = prep;
	now.ppm_cfg.ppc_map_ver++;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_MAP_VER);

	now                        = prep;
	now.ppm_cfg.ppc_reint_mode = DAOS_REINT_MODE_NO_DATA_SYNC;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_REINT_MODE);

	/* A container was created or destroyed; or, without the counter, the flag is reset. */
	now = prep;
	now.ppm_dir_ver++;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_CONT_DIR);
	now.ppm_dir_ver = 0;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, NULL), -DER_AGAIN);

	now = prep;
	now.ppm_cfg.ppc_global_ver++;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_GLOBAL_VER);

	/* It was prepared as incremental, and is not anymore; and the other way round. */
	now          = prep;
	now.ppm_incr = false;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_INCR);
	assert_rc_equal(pool_prep_commit_check(&now, &prep, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_INCR);

	/*
	 * A target owes a full preparation now, and the ranks were not asked to reply after
	 * their discard; and the other way round.
	 */
	now          = prep;
	now.ppm_owes = true;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_OWES);
	assert_rc_equal(pool_prep_commit_check(&now, &prep, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_OWES);

	/*
	 * A debt was made since the screening, and who owes among the targets of the request
	 * is as before: e.g. a target which owed owes once more, for what an old
	 * modification did after its first preparation. Not committed.
	 */
	now = prep;
	now.ppm_cfg.ppc_debt_seq++;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_DEBT);
}

/* The rank side. */
#define PT_MAP_VER 20
/* the generation of the storage the containers of the tests are cleaned on */
#define PT_CGEN    0x5000

static struct pool_prep_tgt pt_tgts[] = {{.ppt_idx = 0, .ppt_fseq = 9},
					 {.ppt_idx = 1, .ppt_fseq = 9}};

static struct pool_prep_params
pt_params(enum pool_prep_op op, uint32_t mode)
{
	struct pool_prep_params params = {.ppp_op         = op,
					  .ppp_reint_mode = mode,
					  .ppp_map_ver    = PT_MAP_VER,
					  .ppp_tgt_nr     = ARRAY_SIZE(pt_tgts),
					  .ppp_tgts       = pt_tgts};

	return params;
}

static struct pool_prep_id
pt_id(uint64_t seq)
{
	struct pool_prep_id id = {.ppi_term = PT_TERM, .ppi_seq = seq};

	return id;
}

/* A request of attempt \a seq is to register a job, which is then granted. */
static struct pool_prep_job *
pt_job(struct pool_prep_rank *rank, uint64_t seq, struct pool_prep_params *params,
       enum pool_prep_act act, uint64_t instance)
{
	struct pool_prep_id   id  = pt_id(seq);
	struct pool_prep_job *job = NULL;

	assert_int_equal(pool_prep_rank_request(rank, &id, params, NULL), act);
	assert_true(act == POOL_PREP_ACT_NEW || act == POOL_PREP_ACT_NEW_INHERIT);
	assert_rc_equal(pool_prep_job_register(rank, &id, params, instance,
					       act == POOL_PREP_ACT_NEW_INHERIT, &job),
			0);
	assert_int_equal(job->ppj_phase, POOL_PREP_JOB_WAIT_GRANT);
	assert_rc_equal(pool_prep_job_granted(rank, instance, true), 0);
	assert_int_equal(job->ppj_phase, POOL_PREP_JOB_WORKING);

	return job;
}

static void
pt_reply(struct pool_prep_rank *rank, uint64_t seq, int exp_rc, enum pool_prep_reply exp,
	 uint64_t exp_instance)
{
	struct pool_prep_id  id       = pt_id(seq);
	enum pool_prep_reply reply    = 0;
	uint64_t             instance = 0;
	bool                 pending  = pool_prep_reply_pending(rank, &id);

	assert_rc_equal(pool_prep_job_reply(rank, &id, &reply, &instance), exp_rc);
	/* What a request waits for is what it would be replied "still preparing" for. */
	assert_int_equal(pending, exp_rc == 0 && exp == POOL_PREP_REPLY_PREPARING);
	if (exp_rc == 0) {
		assert_int_equal(reply, exp);
		assert_int_equal(instance, exp_instance);
	}
}

static enum pool_prep_act
pt_request(struct pool_prep_rank *rank, uint64_t seq, struct pool_prep_params *params)
{
	struct pool_prep_id id = pt_id(seq);

	return pool_prep_rank_request(rank, &id, params, NULL);
}

/* What a request does with the job of an earlier attempt. */
static void
pt_rank_takeover(void **state)
{
	struct pool_prep_rank   rank = {0};
	struct pool_prep_params incr = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_INCREMENTAL);
	struct pool_prep_params sync = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_DATA_SYNC);
	struct pool_prep_params ext  = pt_params(POOL_PREP_EXTEND, DAOS_REINT_MODE_DATA_SYNC);
	struct pool_prep_params other;
	struct pool_prep_tgt    one_tgt[] = {{.ppt_idx = 0, .ppt_fseq = 9}};
	struct pool_prep_tgt    fseq[]    = {{.ppt_idx = 0, .ppt_fseq = 9},
					     {.ppt_idx = 1, .ppt_fseq = 13}};
	struct pool_prep_job   *job;
	int                     i;

	/* The same parameters, still running: it is not canceled, and not replied for. */
	job = pt_job(&rank, 1, &incr, POOL_PREP_ACT_NEW, 10);
	assert_int_equal(pt_request(&rank, 2, &incr), POOL_PREP_ACT_WAIT_OLD);
	assert_false(pool_prep_job_canceled(job));
	pt_reply(&rank, 2, -DER_STALE, 0, 0);
	pool_prep_job_discarding(job);
	assert_int_equal(pt_request(&rank, 2, &incr), POOL_PREP_ACT_WAIT_OLD);
	/* An incremental reintegration is not prepared before its discard is done. */
	pt_reply(&rank, 1, 0, POOL_PREP_REPLY_PREPARING, 10);
	/* A third attempt while the second one waits: decided anew, the same. */
	assert_int_equal(pt_request(&rank, 3, &incr), POOL_PREP_ACT_WAIT_OLD);

	/* It succeeded: the next attempt has its own job and instance. */
	pool_prep_job_exit(job, 0);
	pt_reply(&rank, 1, 0, POOL_PREP_REPLY_READY, 10);
	job = pt_job(&rank, 3, &incr, POOL_PREP_ACT_NEW_INHERIT, 30);
	pt_reply(&rank, 1, -DER_STALE, 0, 0);
	pt_reply(&rank, 3, 0, POOL_PREP_REPLY_PREPARING, 30);
	/* The request which waited is of an older attempt now. */
	assert_int_equal(pt_request(&rank, 2, &incr), POOL_PREP_ACT_STALE);

	/* Other parameters, each of them: canceled, also while it discards. */
	for (i = 0; i < 6; i++) {
		other = incr;
		switch (i) {
		case 0:
			other.ppp_reset_all = true;
			break;
		case 1:
			other.ppp_map_ver++;
			break;
		case 2:
			other.ppp_reint_mode = DAOS_REINT_MODE_NO_DATA_SYNC;
			break;
		case 3:
			other.ppp_op = POOL_PREP_EXTEND;
			break;
		case 4:
			other.ppp_tgt_nr = ARRAY_SIZE(one_tgt);
			other.ppp_tgts   = one_tgt;
			break;
		case 5:
			/* the same targets, one of them excluded again since */
			other.ppp_tgts = fseq;
			break;
		}
		assert_false(pool_prep_params_same(&incr, &other));
		if (i == 3)
			pool_prep_job_discarding(job);
		assert_int_equal(pt_request(&rank, 10 + i, &other), POOL_PREP_ACT_CANCEL_WAIT);
		assert_true(pool_prep_job_canceled(job));
		/* Canceled, also while it discards: it does not become "prepared". */
		pt_reply(&rank, i == 0 ? 3 : 9 + i, 0, POOL_PREP_REPLY_PREPARING,
			 i == 0 ? 30 : 99 + i);
		/* A request with its parameters does not wait for a job which is canceled. */
		assert_int_equal(pt_request(&rank, 10 + i, &incr), POOL_PREP_ACT_CANCEL_WAIT);
		pool_prep_job_exit(job, 0);
		job = pt_job(&rank, 10 + i, &incr, POOL_PREP_ACT_NEW, 100 + i);
	}

	/* It failed: nothing of it is kept. */
	pool_prep_job_exit(job, -DER_IO);
	pt_reply(&rank, 15, -DER_IO, 0, 0);
	job = pt_job(&rank, 20, &incr, POOL_PREP_ACT_NEW, 200);
	pool_prep_job_exit(job, 0);

	/*
	 * data_sync and an extension reply "prepared" once the discard is with the discard
	 * ULT. From then on the targets may be UP: the job is not canceled by anything.
	 */
	for (i = 0; i < 2; i++) {
		struct pool_prep_params *bg = i == 0 ? &sync : &ext;

		job = pt_job(&rank, 30 + 10 * i, bg, POOL_PREP_ACT_NEW, 300 + i);
		pt_reply(&rank, 30 + 10 * i, 0, POOL_PREP_REPLY_PREPARING, 300 + i);
		pool_prep_job_discarding(job);
		/* Not replied yet: it can still be canceled, here it is waited for. */
		assert_int_equal(pt_request(&rank, 31 + 10 * i, bg), POOL_PREP_ACT_WAIT_OLD);
		pt_reply(&rank, 30 + 10 * i, 0, POOL_PREP_REPLY_READY, 300 + i);
		assert_int_equal(pt_request(&rank, 32 + 10 * i, bg), POOL_PREP_ACT_PREPARING);
		assert_int_equal(pt_request(&rank, 33 + 10 * i, &incr), POOL_PREP_ACT_PREPARING);
		assert_false(pool_prep_job_canceled(job));
		pool_prep_job_exit(job, 0);
		/* Done with the same parameters: the pool map was not changed, taken over. */
		job = pt_job(&rank, 34 + 10 * i, bg, POOL_PREP_ACT_NEW_INHERIT, 310 + i);
		pool_prep_job_exit(job, 0);
	}

	/* The same when it is canceled before it replied: not "prepared" afterwards. */
	job = pt_job(&rank, 50, &ext, POOL_PREP_ACT_NEW_INHERIT, 500);
	pool_prep_job_discarding(job);
	assert_int_equal(pt_request(&rank, 51, &incr), POOL_PREP_ACT_CANCEL_WAIT);
	pt_reply(&rank, 50, 0, POOL_PREP_REPLY_PREPARING, 500);
	assert_int_equal(pt_request(&rank, 52, &ext), POOL_PREP_ACT_CANCEL_WAIT);
	pool_prep_job_exit(job, 0);

	/* The targets of a request in any order are the same; a target twice is refused. */
	{
		struct pool_prep_tgt    rev[] = {{.ppt_idx = 1, .ppt_fseq = 9},
						 {.ppt_idx = 0, .ppt_fseq = 9}};
		struct pool_prep_tgt    dup[] = {{.ppt_idx = 1, .ppt_fseq = 9},
						 {.ppt_idx = 1, .ppt_fseq = 9}};
		struct pool_prep_tgt    idx[] = {{.ppt_idx = 0, .ppt_fseq = 9},
						 {.ppt_idx = 2, .ppt_fseq = 9}};
		struct pool_prep_params copy;

		other          = incr;
		other.ppp_tgts = rev;
		assert_rc_equal(pool_prep_params_copy(&copy, &other), 0);
		assert_true(pool_prep_params_same(&copy, &incr));
		pool_prep_params_fini(&copy);
		other.ppp_tgts = dup;
		assert_rc_equal(pool_prep_params_copy(&copy, &other), -DER_INVAL);
		other.ppp_tgts = idx;
		assert_false(pool_prep_params_same(&other, &incr));
	}

	/* no_data_sync: no discard, the earlier job has exited by the time it replies. */
	other = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_NO_DATA_SYNC);
	job   = pt_job(&rank, 60, &other, POOL_PREP_ACT_NEW, 600);
	pool_prep_job_exit(job, 0);
	pt_reply(&rank, 60, 0, POOL_PREP_REPLY_READY, 600);

	pool_prep_rank_fini(&rank);
}

/* What was cleaned is kept by target, container and the round it was cleaned for. */
static void
pt_rank_cleaned(void **state)
{
	struct pool_prep_rank   rank = {0};
	struct pool_prep_params incr = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_INCREMENTAL);
	struct pool_prep_params other;
	struct pool_prep_tgt    fseq[] = {{.ppt_idx = 0, .ppt_fseq = 9},
					  {.ppt_idx = 1, .ppt_fseq = 13}};
	struct pool_prep_job   *job;
	uuid_t                  c1;
	uuid_t                  c2;
	int                     i;

	uuid_generate(c1);
	uuid_generate(c2);

	/*
	 * What is discarded at all: everything by a manual discard, an extension and a
	 * reintegration with data_sync, nothing with no_data_sync. In incremental mode what
	 * has no stable epoch, or everything if nothing of the targets can be kept.
	 */
	other = pt_params(POOL_PREP_DISCARD, DAOS_REINT_MODE_DATA_SYNC);
	assert_true(pool_prep_discards(&other, 100));
	other = pt_params(POOL_PREP_EXTEND, DAOS_REINT_MODE_INCREMENTAL);
	assert_true(pool_prep_discards(&other, 100));
	other = pt_params(POOL_PREP_EXTEND, DAOS_REINT_MODE_NO_DATA_SYNC);
	assert_true(pool_prep_discards(&other, 100));
	other = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_DATA_SYNC);
	assert_true(pool_prep_discards(&other, 100));
	other = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_NO_DATA_SYNC);
	assert_false(pool_prep_discards(&other, 0));
	assert_false(pool_prep_discards(&other, 100));
	other = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_INCREMENTAL);
	assert_true(pool_prep_discards(&other, 0));
	assert_false(pool_prep_discards(&other, 1));
	assert_false(pool_prep_discards(&other, 100));
	other.ppp_reset_all = true;
	assert_true(pool_prep_discards(&other, 0));
	assert_true(pool_prep_discards(&other, 100));

	for (i = 0; i < 5; i++) {
		pool_prep_rank_fini(&rank);
		memset(&rank, 0, sizeof(rank));

		/* The same container on two targets: one cleaned is not the other cleaned. */
		job = pt_job(&rank, 1, &incr, POOL_PREP_ACT_NEW, 10);
		assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
		assert_rc_equal(pool_prep_cleaned_add(job, 0, c1, PT_CGEN), 0);
		assert_rc_equal(pool_prep_cleaned_add(job, 0, c1, PT_CGEN), 0);
		assert_rc_equal(pool_prep_cleaned_add(job, 1, c2, PT_CGEN), 0);
		assert_true(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
		/* A record added twice is one record, once they are looked up. */
		assert_int_equal(job->ppj_cleaned_nr, 2);
		assert_false(pool_prep_cleaned_has(job, 1, c1, PT_CGEN));
		assert_false(pool_prep_cleaned_has(job, 0, c2, PT_CGEN));
		assert_true(pool_prep_cleaned_has(job, 1, c2, PT_CGEN));
		/* A target which is not one of the job. */
		assert_rc_equal(pool_prep_cleaned_add(job, 2, c1, PT_CGEN), -DER_INVAL);
		assert_false(pool_prep_cleaned_has(job, 2, c1, PT_CGEN));
		/* The record says which round it is of. */
		assert_int_equal(job->ppj_cleaned[0].pcl_tgt, 0);
		assert_int_equal(job->ppj_cleaned[0].pcl_map_ver, PT_MAP_VER);
		assert_int_equal(job->ppj_cleaned[0].pcl_fseq, 9);
		assert_int_equal(uuid_compare(job->ppj_cleaned[0].pcl_cont, c1), 0);
		/* A record of another exclusion of the target, or of another pool map. */
		job->ppj_cleaned[0].pcl_fseq++;
		assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
		job->ppj_cleaned[0].pcl_fseq--;
		job->ppj_cleaned[0].pcl_map_ver--;
		assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
		job->ppj_cleaned[0].pcl_map_ver++;
		assert_true(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));

		switch (i) {
		case 0:
			/* Done, the same request again: taken over, and nothing more. */
			pool_prep_job_exit(job, 0);
			job = pt_job(&rank, 2, &incr, POOL_PREP_ACT_NEW_INHERIT, 20);
			assert_int_equal(job->ppj_instance, 20);
			assert_true(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
			assert_true(pool_prep_cleaned_has(job, 1, c2, PT_CGEN));
			assert_false(pool_prep_cleaned_has(job, 1, c1, PT_CGEN));
			/*
			 * The same parameters, the same exclusion, the same container: but
			 * the job which took the list over is bound to another storage (the
			 * pool child was restarted, or the storage replaced, in between), or
			 * to none yet. Nothing was cleaned there: it is discarded again.
			 */
			assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN + 1));
			assert_false(pool_prep_cleaned_has(job, 1, c2, PT_CGEN + 1));
			assert_false(pool_prep_cleaned_has(job, 0, c1, 0));
			/* Nothing is recorded as cleaned on no storage. */
			assert_rc_equal(pool_prep_cleaned_add(job, 0, c1, 0), -DER_INVAL);
			/* What the new job cleans there is found there, and only there. */
			assert_rc_equal(pool_prep_cleaned_add(job, 0, c1, PT_CGEN + 1), 0);
			assert_true(pool_prep_cleaned_has(job, 0, c1, PT_CGEN + 1));
			assert_true(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
			assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN + 2));
			continue;
		case 1:
			/* Done, then another pool map version: another round. */
			pool_prep_job_exit(job, 0);
			other = incr;
			other.ppp_map_ver++;
			break;
		case 2:
			/* Done, then target 1 was excluded again: another round of it. */
			pool_prep_job_exit(job, 0);
			other          = incr;
			other.ppp_tgts = fseq;
			break;
		case 3:
			/* Failed: its error is told, what it recorded is not relied upon. */
			pool_prep_job_exit(job, -DER_IO);
			other = incr;
			assert_int_equal(pt_request(&rank, 3, &incr), POOL_PREP_ACT_FAILED);
			break;
		case 4:
			/* Canceled, also if its last step succeeded. */
			assert_int_equal(pt_request(&rank, 2, &incr), POOL_PREP_ACT_WAIT_OLD);
			other               = incr;
			other.ppp_reset_all = true;
			assert_int_equal(pt_request(&rank, 3, &other), POOL_PREP_ACT_CANCEL_WAIT);
			pool_prep_job_exit(job, 0);
			other = incr;
			break;
		}
		job = pt_job(&rank, 4, &other, POOL_PREP_ACT_NEW, 40);
		assert_int_equal(job->ppj_cleaned_nr, 0);
		assert_false(pool_prep_cleaned_has(job, 0, c1, PT_CGEN));
		assert_false(pool_prep_cleaned_has(job, 1, c2, PT_CGEN));
	}

	pool_prep_rank_fini(&rank);
}

/*
 * A target for pool_prep_settle_pass(): what its containers are, how many calls of resolve
 * each still needs, and whether something modifies it.
 */
#define PT_CONTS 40

struct pt_tgt {
	uint32_t                   pt_nr;
	enum pool_prep_settle_kind pt_kind[PT_CONTS];
	/* calls of resolve the container needs: all but the last return -DER_AGAIN */
	int                        pt_calls[PT_CONTS];
	/* checks which still find the container modified */
	int                        pt_modified[PT_CONTS];
	/* what the last call of resolve returns instead of 0 */
	int                        pt_last_rc[PT_CONTS];
	uint32_t                   pt_pos;
	/* calls of resolve in this pass, and in all */
	int                        pt_pass_calls;
	int                        pt_all_calls;
};

static enum pool_prep_settle_kind
pt_kind(void *arg, uint32_t i)
{
	return ((struct pt_tgt *)arg)->pt_kind[i];
}

static int
pt_modifying(void *arg, uint32_t i)
{
	struct pt_tgt *tgt = arg;

	if (tgt->pt_modified[i] == 0)
		return 0;
	tgt->pt_modified[i]--;
	return 1;
}

static int
pt_resolve(void *arg, uint32_t i)
{
	struct pt_tgt *tgt = arg;

	tgt->pt_pass_calls++;
	tgt->pt_all_calls++;
	if (tgt->pt_calls[i] > 1) {
		tgt->pt_calls[i]--;
		return -DER_AGAIN;
	}
	tgt->pt_calls[i] = 1;
	return tgt->pt_last_rc[i];
}

static const struct pool_prep_settle_ops pt_settle_ops = {
    .so_kind      = pt_kind,
    .so_modifying = pt_modifying,
    .so_resolve   = pt_resolve,
};

/* \a nr containers which are deleted, one call of resolve each. */
static void
pt_tgt_init(struct pt_tgt *tgt, uint32_t nr)
{
	uint32_t i;

	memset(tgt, 0, sizeof(*tgt));
	assert_true(nr <= PT_CONTS);
	tgt->pt_nr = nr;
	for (i = 0; i < nr; i++) {
		tgt->pt_kind[i]  = POOL_PREP_SETTLE_DELETE;
		tgt->pt_calls[i] = 1;
	}
}

#define PT_BATCHES 16

static int
pt_pass(struct pt_tgt *tgt)
{
	bool done = tgt->pt_pos == tgt->pt_nr;
	int  rc;

	tgt->pt_pass_calls = 0;
	rc = pool_prep_settle_pass(&pt_settle_ops, tgt, tgt->pt_nr, &tgt->pt_pos, PT_BATCHES);
	assert_true(tgt->pt_pass_calls <= PT_BATCHES);
	/* A target which was done stays done, and is not gone through again. */
	if (done) {
		assert_int_equal(rc, 0);
		assert_int_equal(tgt->pt_pass_calls, 0);
	}
	return rc;
}

/* One pass of step c over the containers of a target. */
static void
pt_settle_pass(void **state)
{
	struct pt_tgt tgt;

	/* As many containers as calls: done in one pass. */
	pt_tgt_init(&tgt, PT_BATCHES);
	assert_int_equal(pt_pass(&tgt), 0);
	assert_int_equal(tgt.pt_pass_calls, PT_BATCHES);
	assert_int_equal(tgt.pt_pos, PT_BATCHES);

	/* One more: the pass stops at it, the next one goes on there. */
	pt_tgt_init(&tgt, PT_BATCHES + 1);
	assert_int_equal(pt_pass(&tgt), PREP_STEP_MORE);
	assert_int_equal(tgt.pt_pos, PT_BATCHES);
	assert_int_equal(pt_pass(&tgt), 0);
	assert_int_equal(tgt.pt_pass_calls, 1);
	assert_int_equal(tgt.pt_pos, PT_BATCHES + 1);
	assert_int_equal(pt_pass(&tgt), 0);

	/* A container with more to resolve than a pass does: the passes stay at it. */
	pt_tgt_init(&tgt, 3);
	tgt.pt_calls[1] = 2 * PT_BATCHES + 2;
	assert_int_equal(pt_pass(&tgt), PREP_STEP_MORE);
	assert_int_equal(tgt.pt_pos, 1);
	assert_int_equal(pt_pass(&tgt), PREP_STEP_MORE);
	assert_int_equal(tgt.pt_pos, 1);
	assert_int_equal(pt_pass(&tgt), 0);
	assert_int_equal(tgt.pt_pass_calls, 3 + 1);
	assert_int_equal(tgt.pt_all_calls, 1 + 2 * PT_BATCHES + 2 + 1);

	/* Containers which are not on the target are skipped, kept ones are not resolved. */
	pt_tgt_init(&tgt, 4);
	tgt.pt_kind[0] = POOL_PREP_SETTLE_NONE;
	tgt.pt_kind[2] = POOL_PREP_SETTLE_KEEP;
	assert_int_equal(pt_pass(&tgt), 0);
	assert_int_equal(tgt.pt_pass_calls, 2);

	/* A kept container which is modified: blocked at it, nothing after it is resolved. */
	pt_tgt_init(&tgt, 4);
	tgt.pt_kind[1]     = POOL_PREP_SETTLE_KEEP;
	tgt.pt_modified[1] = 2;
	assert_int_equal(pt_pass(&tgt), PREP_STEP_BLOCKED);
	assert_int_equal(tgt.pt_pass_calls, 1);
	assert_int_equal(tgt.pt_pos, 1);
	assert_int_equal(pt_pass(&tgt), PREP_STEP_BLOCKED);
	assert_int_equal(tgt.pt_pass_calls, 0);
	assert_int_equal(pt_pass(&tgt), 0);
	assert_int_equal(tgt.pt_pass_calls, 2);

	/* A deleted container which is modified is not resolved meanwhile. */
	pt_tgt_init(&tgt, 2);
	tgt.pt_modified[0] = 1;
	assert_int_equal(pt_pass(&tgt), PREP_STEP_BLOCKED);
	assert_int_equal(tgt.pt_pass_calls, 0);
	assert_int_equal(pt_pass(&tgt), 0);

	/* A DTX to wait for: blocked. An error is the error of the pass, the position stays. */
	pt_tgt_init(&tgt, 3);
	tgt.pt_last_rc[1] = -DER_BUSY;
	assert_int_equal(pt_pass(&tgt), PREP_STEP_BLOCKED);
	assert_int_equal(tgt.pt_pos, 1);
	tgt.pt_last_rc[1] = -DER_DATA_LOSS;
	assert_rc_equal(pt_pass(&tgt), -DER_DATA_LOSS);
	assert_int_equal(tgt.pt_pos, 1);
	tgt.pt_last_rc[1] = -DER_STALE;
	assert_rc_equal(pt_pass(&tgt), -DER_STALE);
}

/* b to d of a job, with the containers of its targets changing under its plan. */
struct pt_plan {
	int pp_plans;
	int pp_settles;
	int pp_recovers;
	/* times d finds the containers changed, and does nothing */
	int pp_changes;
	/* times d recovered by the plan */
	int pp_done;
	int pp_settle_rc;
};

/*
 * What became of the preparation of a target in a round, for the migration: by target and
 * round, not "the last job of the rank"; a job which failed and exited before anyone asked
 * is still a failure; nothing known is not a success.
 */
#define PT_GEN 0x7000

/*
 * When the aggregation of a target may run, see daos_srv/pool_agg_rule.h. The rule only: that
 * it is asked where it has to be is not tested here.
 */
static bool
pt_agg(bool known, uint32_t mode, bool confirmed, bool found, uint32_t status, bool closed,
       bool gate_incr, bool after)
{
	struct ds_pool_agg_view v = {.av_mode_known     = known,
				     .av_mode           = mode,
				     .av_open_confirmed = confirmed,
				     .av_found          = found,
				     .av_status         = status,
				     .av_gate_closed    = closed,
				     .av_gate_incr      = gate_incr,
				     .av_upin_after     = after};

	return ds_pool_agg_rule(&v);
}

static void
pt_agg_rule(void **state)
{
	static const uint32_t modes[]  = {DAOS_REINT_MODE_DATA_SYNC, DAOS_REINT_MODE_NO_DATA_SYNC,
					  DAOS_REINT_MODE_INCREMENTAL};
	static const uint32_t status[] = {PO_COMP_ST_UPIN,    PO_COMP_ST_UP,    PO_COMP_ST_DOWN,
					  PO_COMP_ST_DOWNOUT, PO_COMP_ST_DRAIN, PO_COMP_ST_NEW};
	const uint32_t        incr     = DAOS_REINT_MODE_INCREMENTAL;
	const uint32_t        sync     = DAOS_REINT_MODE_DATA_SYNC;
	int                   m;
	int                   s;
	int                   bits;

	/* Every combination against the rule in words. */
	for (m = 0; m < ARRAY_SIZE(modes); m++) {
		for (s = 0; s < ARRAY_SIZE(status); s++) {
			for (bits = 0; bits < 64; bits++) {
				bool known     = bits & 1;
				bool confirmed = bits & 2;
				bool found     = bits & 4;
				bool closed    = bits & 8;
				bool gate_incr = bits & 16;
				bool after     = bits & 32;
				bool as_incr;
				bool exp;

				/* by its own mode, or by the one granted to who closed the gate */
				as_incr = (known && modes[m] == incr) || (closed && gate_incr);
				if (!as_incr)
					exp = known;
				else
					exp = confirmed && found && status[s] == PO_COMP_ST_UPIN &&
					      (!closed || after);
				assert_int_equal(pt_agg(known, modes[m], confirmed, found,
							status[s], closed, gate_incr, after),
						 exp);
			}
		}
	}

	/* The cases by name. UPIN in the pool map of the engine, no preparation: runs. */
	assert_true(pt_agg(true, incr, true, true, PO_COMP_ST_UPIN, false, false, false));
	/* Excluded, and the engine does not know yet: its gate is closed, it does not run. */
	assert_false(pt_agg(true, incr, true, true, PO_COMP_ST_UPIN, true, true, false));
	/* Being reintegrated, or drained, or reverted. */
	assert_false(pt_agg(true, incr, true, true, PO_COMP_ST_UP, true, true, false));
	assert_false(pt_agg(true, incr, true, true, PO_COMP_ST_DRAIN, false, false, false));
	assert_false(pt_agg(true, incr, true, true, PO_COMP_ST_DOWNOUT, true, true, false));
	/* Reintegrated: UPIN in a pool map newer than the one of the preparation. */
	assert_true(pt_agg(true, incr, true, true, PO_COMP_ST_UPIN, true, true, true));
	/* Another mode, properties known: as before, whatever the target is. */
	assert_true(pt_agg(true, sync, true, true, PO_COMP_ST_DOWN, false, false, false));
	assert_true(pt_agg(true, sync, false, false, PO_COMP_ST_DOWN, true, false, false));
}

/* What pool_alive_batch() did: the ranks it passed on, in order, and the distributions. */
struct pt_alive {
	d_rank_t pa_ranks[4];
	int      pa_nr;
	int      pa_dist;
	/* the rank which is not up in the pool map, -1: none */
	d_rank_t pa_not_up;
};

/*
 * What the leader tells by container has a sequence: with another one it is another
 * preparation, on the leader (the grant, the commit) and on the rank (no old job is taken
 * over). An entry of the list which says what is not known is not valid.
 */
static void
pt_policy_seq(void **state)
{
	const struct pool_prep_commit prep = {
	    .ppm_cfg = pt_cfg, .ppm_dir_ver = 9, .ppm_incr = true};
	struct pool_prep_rank      rank = {0};
	struct pool_prep_params    incr = pt_params(POOL_PREP_REINT, DAOS_REINT_MODE_INCREMENTAL);
	struct pool_prep_params    other;
	struct pool_prep_cont_in   cont = {0};
	struct pool_prep_commit    now;
	enum pool_prep_commit_diff diff;
	struct pool_prep_slot      slot;
	struct pool_prep_id        x;
	struct pool_prep_cfg       cur;
	struct pool_prep_job      *job;
	bool                       dropped;

	/* The leader: an attempt which was screened with another sequence is given up. */
	pool_prep_slot_init(&slot, PT_TERM);
	x   = pt_start(&slot);
	cur = pt_cfg;
	cur.ppc_policy_seq++;
	assert_rc_equal(pool_prep_attempt_grant(&slot, &x, 1, 100, &cur, &dropped), -DER_NO_PERM);
	assert_true(dropped);
	assert_int_equal(slot.pps_state, POOL_PREP_SLOT_EMPTY);

	now = prep;
	now.ppm_cfg.ppc_policy_seq++;
	assert_rc_equal(pool_prep_commit_check(&prep, &now, &diff), -DER_AGAIN);
	assert_int_equal(diff, POOL_PREP_DIFF_POLICY);

	/* The rank: the job which is done is taken over by the same request only. */
	job = pt_job(&rank, 1, &incr, POOL_PREP_ACT_NEW, 10);
	pool_prep_job_exit(job, 0);
	pt_reply(&rank, 1, 0, POOL_PREP_REPLY_READY, 10);
	other = incr;
	other.ppp_policy_seq++;
	assert_false(pool_prep_params_same(&incr, &other));
	job = pt_job(&rank, 2, &other, POOL_PREP_ACT_NEW, 20);
	pool_prep_job_exit(job, 0);
	job = pt_job(&rank, 3, &other, POOL_PREP_ACT_NEW_INHERIT, 30);
	pool_prep_job_exit(job, 0);
	pool_prep_rank_fini(&rank);

	assert_true(pool_prep_cont_in_valid(&cont));
	cont.pci_flags = POOL_PREP_CONT_F_FULL;
	assert_true(pool_prep_cont_in_valid(&cont));
	cont.pci_flags |= 1ULL << 1;
	assert_false(pool_prep_cont_in_valid(&cont));
	cont.pci_flags    = 0;
	cont.pci_reserved = 1;
	assert_false(pool_prep_cont_in_valid(&cont));
	assert_int_equal(sizeof(cont), 32);
}

int
main(void)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test(pt_slot),         cmocka_unit_test(pt_grant_once),
	    cmocka_unit_test(pt_commit_check), cmocka_unit_test(pt_rank_takeover),
	    cmocka_unit_test(pt_rank_cleaned), cmocka_unit_test(pt_settle_pass),
	    cmocka_unit_test(pt_agg_rule),     cmocka_unit_test(pt_policy_seq),
	};
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;
	rc = cmocka_run_group_tests_name("pool_prep", tests, NULL, NULL);
	daos_debug_fini();

	return rc;
}
