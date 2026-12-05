/*
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/**
 * How EC aggregation goes over the epoch ranges of a round, see src/object/srv_ec_agg_range.h.
 */
#include <stddef.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <cmocka.h>
#include <daos_types.h>

#include "../srv_ec_agg_range.h"

/** What cont_ec_aggregate_cb() works on: a container shard, and the scan of one range. */
struct shard {
	daos_epoch_t sh_agg_eph;   /* sc_ec_agg_eph */
	daos_epoch_t sh_report;    /* *sc_query_ec_agg_eph */
	daos_epoch_t sh_update_ts; /* sc_ec_update_timestamp */
	uint32_t     sh_map_ver;   /* spc_map_version */
	bool         sh_valid;     /* sc_ec_agg_eph_valid */
	/* the scan */
	int          sh_scans;     /* ranges which were iterated */
	daos_epoch_t sh_min_unagg; /* lowest epoch the scan has to visit again */
	int          sh_busy;      /* attempts which hit a conflict, the scan yields and retries */
	/* a pool map update while the scan yields */
	bool         sh_map_update;
	daos_epoch_t sh_boundary; /* sc_ec_agg_eph_boundary */
	daos_epoch_t sh_filter;   /* filter of the last range which was iterated */
};

/** update_child_map(): reset to the boundary, new map version */
static void
map_update(struct shard *sh)
{
	sh->sh_agg_eph = sh->sh_boundary;
	sh->sh_map_ver++;
}

/** One call of cont_ec_aggregate_cb(), with the same order of the steps. */
static int
range_cb(struct shard *sh, daos_epoch_t lo, daos_epoch_t hi, bool force_scan, daos_epoch_t now)
{
	struct ec_agg_range ar;
	daos_epoch_range_t  epr       = {.epr_lo = lo, .epr_hi = hi};
	daos_epoch_t        min_unagg = DAOS_EPOCH_MAX;
	daos_epoch_t        report;
	int                 attempt;
	int                 rc;

	if (!sh->sh_valid)
		return ec_agg_range_no_boundary(force_scan);

	switch (ec_agg_range_begin(&ar, &epr, force_scan, sh->sh_agg_eph, sh->sh_map_ver, now, 0,
				   &sh->sh_update_ts)) {
	case EC_AGG_RANGE_SKIP:
		return 0;
	case EC_AGG_RANGE_IDLE:
		break;
	default:
		sh->sh_scans++;
		sh->sh_filter = ar.ar_filter_eph;
		/* retry: the range is not started again */
		for (attempt = 0; attempt <= sh->sh_busy; attempt++) {
			if (sh->sh_map_update && attempt == 0)
				map_update(sh);
		}
		min_unagg = sh->sh_min_unagg;
		break;
	}

	rc = ec_agg_range_end(&ar, sh->sh_map_ver, min_unagg, &sh->sh_agg_eph, &report);
	if (rc != EC_AGG_RANGE_VOID)
		sh->sh_report = report;
	return rc;
}

static void
shard_init(struct shard *sh, daos_epoch_t agg_eph, daos_epoch_t update_ts)
{
	memset(sh, 0, sizeof(*sh));
	sh->sh_agg_eph   = agg_eph;
	sh->sh_boundary  = agg_eph;
	sh->sh_report    = agg_eph;
	sh->sh_update_ts = update_ts;
	sh->sh_map_ver   = 5;
	sh->sh_valid     = true;
	sh->sh_min_unagg = DAOS_EPOCH_MAX;
}

/* After a restart nothing is known about the last update: what was written before the first round
 * must be scanned, whatever the upper bound of the first range is.
 */
static void
restart_scans_until_epoch_passes(void **state)
{
	struct shard sh;

	shard_init(&sh, 100, 0);

	/* first round at 500: a write at 490 is above the upper bound of the range */
	assert_int_equal(range_cb(&sh, 0, 480, false, 500), 0);
	assert_int_equal(sh.sh_scans, 1);
	assert_int_equal(sh.sh_update_ts, 500);
	assert_int_equal(sh.sh_agg_eph, 480);

	/* so the next round is not idle */
	assert_int_equal(range_cb(&sh, 0, 520, false, 540), 0);
	assert_int_equal(sh.sh_scans, 2);
	assert_int_equal(sh.sh_agg_eph, 520);

	/* the epoch passed the restart, idle from now on */
	assert_int_equal(range_cb(&sh, 0, 560, false, 580), 0);
	assert_int_equal(sh.sh_scans, 2);
	assert_int_equal(sh.sh_agg_eph, 560);
	assert_int_equal(sh.sh_report, 560);
}

/* Neither range is iterated and both return 0, but only the one which continues the aggregation
 * epoch is done.
 */
static void
idle_range_vs_tail_range(void **state)
{
	struct shard sh;

	shard_init(&sh, 100, 90);
	assert_int_equal(range_cb(&sh, 101, 150, false, 200), 0);
	assert_int_equal(sh.sh_scans, 0);
	assert_int_equal(sh.sh_agg_eph, 150);
	assert_int_equal(sh.sh_report, 150);

	shard_init(&sh, 100, 90);
	assert_int_equal(range_cb(&sh, 102, 150, false, 200), 0);
	assert_int_equal(sh.sh_scans, 0);
	assert_int_equal(sh.sh_agg_eph, 100);
	assert_int_equal(sh.sh_report, 100);
}

/* Snapshot at 200. The first range leaves a replica of epoch 150 for the leader, the range after
 * the snapshot must not move the epoch over it. It is not an error, and a later round goes on.
 */
static void
tail_range_after_incomplete_range(void **state)
{
	struct shard sh;

	shard_init(&sh, 100, 300);
	sh.sh_min_unagg = 150;
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), 0);
	assert_int_equal(sh.sh_scans, 1);
	assert_int_equal(sh.sh_agg_eph, 149);
	assert_int_equal(sh.sh_report, 149);

	assert_int_equal(range_cb(&sh, 201, 400, false, 420), 0);
	assert_int_equal(sh.sh_scans, 1);
	assert_int_equal(sh.sh_agg_eph, 149);
	assert_int_equal(sh.sh_report, 149);

	/* the leader aggregated the replica */
	sh.sh_min_unagg = DAOS_EPOCH_MAX;
	assert_int_equal(range_cb(&sh, 0, 200, false, 460), 0);
	assert_int_equal(sh.sh_agg_eph, 200);
	assert_int_equal(range_cb(&sh, 201, 440, false, 460), 0);
	assert_int_equal(sh.sh_scans, 3);
	assert_int_equal(sh.sh_agg_eph, 440);
	assert_int_equal(sh.sh_report, 440);
}

/* Snapshot at 200, the aggregation epoch is at 300 already. A scan forced from zero, after another
 * snapshot was deleted, finds a replica of epoch 150 which is left for the leader. The epoch is not
 * moved back, but 149 is reported and the round ends: the range after the snapshot would report
 * 400. The forced scan is not done, so the next round visits the replica again.
 */
static void
forced_scan_finds_older_replica(void **state)
{
	struct shard sh;

	shard_init(&sh, 300, 350);
	sh.sh_min_unagg = 150;
	assert_int_equal(range_cb(&sh, 0, 200, true, 420), EC_AGG_RANGE_HELD);
	assert_int_equal(sh.sh_scans, 1);
	assert_int_equal(sh.sh_agg_eph, 300);
	assert_int_equal(sh.sh_report, 149);

	/* next round, the same */
	assert_int_equal(range_cb(&sh, 0, 200, true, 460), EC_AGG_RANGE_HELD);
	assert_int_equal(sh.sh_scans, 2);
	assert_int_equal(sh.sh_report, 149);

	/* the leader aggregated the replica: the forced scan goes over both ranges */
	sh.sh_min_unagg = DAOS_EPOCH_MAX;
	assert_int_equal(range_cb(&sh, 0, 200, true, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_agg_eph, 300);
	assert_int_equal(sh.sh_report, 200);
	assert_int_equal(range_cb(&sh, 201, 480, true, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_agg_eph, 480);
	assert_int_equal(sh.sh_report, 480);

	/* the same if the replica is right at the aggregation epoch */
	shard_init(&sh, 150, 350);
	sh.sh_min_unagg = 150;
	assert_int_equal(range_cb(&sh, 0, 200, true, 420), EC_AGG_RANGE_HELD);
	assert_int_equal(sh.sh_agg_eph, 150);
	assert_int_equal(sh.sh_report, 149);
	/* and for an incremental scan */
	shard_init(&sh, 150, 350);
	sh.sh_min_unagg = 150;
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), EC_AGG_RANGE_HELD);
	assert_int_equal(sh.sh_report, 149);

	/* a replica above the aggregation epoch holds it back as before, the range is done */
	shard_init(&sh, 100, 350);
	sh.sh_min_unagg = 150;
	assert_int_equal(range_cb(&sh, 0, 200, true, 420), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_agg_eph, 149);
	assert_int_equal(sh.sh_report, 149);
}

/* Snapshots at 100 and 200, the aggregation epoch is at 300, a replica of epoch 150 is left for the
 * leader. The forced scan is retried from zero by every round: its first range has nothing to be
 * visited again, but it must not report the aggregation epoch, over the replica which the second
 * range is going to find again.
 */
static void
forced_scan_retried(void **state)
{
	struct shard sh;
	int          round;

	shard_init(&sh, 300, 350);
	for (round = 0; round < 2; round++) {
		sh.sh_min_unagg = DAOS_EPOCH_MAX;
		assert_int_equal(range_cb(&sh, 0, 100, true, 420), EC_AGG_RANGE_DONE);
		assert_int_equal(sh.sh_agg_eph, 300);
		assert_int_equal(sh.sh_report, 100);

		sh.sh_min_unagg = 150;
		assert_int_equal(range_cb(&sh, 101, 200, true, 420), EC_AGG_RANGE_HELD);
		assert_int_equal(sh.sh_agg_eph, 300);
		assert_int_equal(sh.sh_report, 149);
	}

	/* the leader aggregated the replica */
	sh.sh_min_unagg = DAOS_EPOCH_MAX;
	assert_int_equal(range_cb(&sh, 0, 100, true, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_report, 100);
	assert_int_equal(range_cb(&sh, 101, 200, true, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_report, 200);
	assert_int_equal(range_cb(&sh, 201, 480, true, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_agg_eph, 480);
	assert_int_equal(sh.sh_report, 480);

	/* an incremental scan reports the aggregation epoch as before */
	shard_init(&sh, 300, 350);
	assert_int_equal(range_cb(&sh, 201, 480, false, 500), EC_AGG_RANGE_DONE);
	assert_int_equal(sh.sh_agg_eph, 480);
	assert_int_equal(sh.sh_report, 480);
}

/* A pool map update during the scan, the aggregation epoch was at the boundary already so its
 * value is the same after the reset. The range is void, the round ends without error.
 */
static void
map_update_same_epoch(void **state)
{
	struct shard sh;
	int          force;

	for (force = 0; force < 2; force++) {
		shard_init(&sh, 100, 300);
		sh.sh_map_update = true;
		assert_int_equal(range_cb(&sh, 0, 200, force, 420), 1);
		assert_int_equal(sh.sh_scans, 1);
		assert_int_equal(sh.sh_map_ver, 6);
		assert_int_equal(sh.sh_agg_eph, 100);
		assert_int_equal(sh.sh_report, 100);
	}

	/* the reset changed the value */
	shard_init(&sh, 100, 300);
	sh.sh_boundary   = 50;
	sh.sh_map_update = true;
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), 1);
	assert_int_equal(sh.sh_agg_eph, 50);
	assert_int_equal(sh.sh_report, 100);
}

/* The first attempt of the scan hits a conflict and yields, the pool map is updated meanwhile, the
 * retry goes on from where the scan was and succeeds: still void.
 */
static void
map_update_during_busy_retry(void **state)
{
	struct shard sh;

	shard_init(&sh, 100, 300);
	sh.sh_busy       = 1;
	sh.sh_map_update = true;
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), 1);
	assert_int_equal(sh.sh_agg_eph, 100);
	assert_int_equal(sh.sh_report, 100);

	/* a retry alone is fine */
	shard_init(&sh, 100, 300);
	sh.sh_busy = 1;
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), 0);
	assert_int_equal(sh.sh_agg_eph, 200);
	assert_int_equal(sh.sh_report, 200);
}

/* Nothing can be scanned before the boundary is known. A forced scan is not done then. */
static void
no_boundary(void **state)
{
	struct shard sh;

	shard_init(&sh, 100, 300);
	sh.sh_valid = false;
	assert_int_equal(range_cb(&sh, 0, 200, true, 420), 1);
	assert_int_equal(range_cb(&sh, 0, 200, false, 420), 0);
	assert_int_equal(sh.sh_scans, 0);
	assert_int_equal(sh.sh_agg_eph, 100);
	assert_int_equal(sh.sh_report, 100);
	assert_int_equal(sh.sh_update_ts, 300);
}

/* Which objects a range leaves out, by the epoch of their latest write. */
static void
object_filter(void **state)
{
	struct ec_agg_range ar;
	daos_epoch_range_t  epr = {.epr_lo = 0, .epr_hi = 150};
	daos_epoch_t        ts  = 300;

	/* incremental scan: everything at or below the aggregation epoch was processed */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 0, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_obj(&ar, 100));
	assert_false(ec_agg_range_skip_obj(&ar, 101));
	/* not known */
	assert_false(ec_agg_range_skip_obj(&ar, 0));
	assert_false(ec_agg_range_skip_obj(&ar, DAOS_EPOCH_MAX));

	/* same if the range starts right above the aggregation epoch, i.e. after a snapshot */
	epr.epr_lo = 101;
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 0, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_obj(&ar, 100));
	assert_false(ec_agg_range_skip_obj(&ar, 101));

	/* forced scan: the aggregation epoch does not count, the lower bound is inclusive */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, true, 200, 5, 420, 0, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_obj(&ar, 100));
	assert_false(ec_agg_range_skip_obj(&ar, 101));
	assert_false(ec_agg_range_skip_obj(&ar, 150));

	epr.epr_lo = 0;
	assert_int_equal(ec_agg_range_begin(&ar, &epr, true, 200, 5, 420, 0, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_false(ec_agg_range_skip_obj(&ar, 1));
}

/* Which keys of an object which passed a range leaves out, by the write timestamp cache. */
static void
key_filter(void **state)
{
	struct ec_agg_range ar;
	daos_epoch_range_t  epr = {.epr_lo = 0, .epr_hi = 150};
	daos_epoch_t        ts  = 300;

	/* no write without DTX since the container child was created at 50, which the aggregation
	 * epoch passed: as for an object, but for a miss of the cache
	 */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 50, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_key(&ar, 100));
	assert_false(ec_agg_range_skip_key(&ar, 101));
	assert_false(ec_agg_range_skip_key(&ar, DAOS_EPOCH_MAX));

	/* The container child was created at 110, the aggregation epoch did not reach it. The cache
	 * is of the xstream and can be older than the child: an entry for a write before a
	 * migration which the child does not know about.
	 */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 110, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_false(ec_agg_range_skip_key(&ar, 90));
	/* not known at all */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 0, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_false(ec_agg_range_skip_key(&ar, 90));

	/* a migration wrote at 110, above the aggregation epoch: the cache may have an older write
	 * for the key of what was migrated
	 */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 110, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_false(ec_agg_range_skip_key(&ar, 90));
	assert_false(ec_agg_range_skip_key(&ar, 100));
	/* the object filter does not depend on it */
	assert_true(ec_agg_range_skip_obj(&ar, 100));

	/* the aggregation epoch reached it: everything written by then was visited */
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 110, 5, 420, 110, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_key(&ar, 90));
	assert_true(ec_agg_range_skip_key(&ar, 110));
	assert_false(ec_agg_range_skip_key(&ar, 111));

	/* forced scan: by the lower bound of the range, which is inclusive */
	epr.epr_lo = 101;
	assert_int_equal(ec_agg_range_begin(&ar, &epr, true, 200, 5, 420, 50, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_true(ec_agg_range_skip_key(&ar, 100));
	assert_false(ec_agg_range_skip_key(&ar, 101));
	assert_int_equal(ec_agg_range_begin(&ar, &epr, true, 200, 5, 420, 110, &ts),
			 EC_AGG_RANGE_SCAN);
	assert_false(ec_agg_range_skip_key(&ar, 100));

	/* a range which is left to a later round */
	epr.epr_lo = 102;
	assert_int_equal(ec_agg_range_begin(&ar, &epr, false, 100, 5, 420, 50, &ts),
			 EC_AGG_RANGE_SKIP);
	assert_false(ec_agg_range_skip_key(&ar, 90));
}

/* A forced scan of a range in which nothing was written is idle, and is done. It does not move
 * the aggregation epoch back.
 */
static void
forced_scan_idle(void **state)
{
	struct shard sh;

	shard_init(&sh, 300, 90);
	assert_int_equal(range_cb(&sh, 101, 150, true, 420), 0);
	assert_int_equal(sh.sh_scans, 0);
	assert_int_equal(sh.sh_agg_eph, 300);

	/* written at the lower bound: not idle */
	shard_init(&sh, 300, 101);
	assert_int_equal(range_cb(&sh, 101, 150, true, 420), 0);
	assert_int_equal(sh.sh_scans, 1);
	assert_int_equal(sh.sh_filter, 100);
	assert_int_equal(sh.sh_agg_eph, 300);
}

int
main(int argc, char **argv)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test(restart_scans_until_epoch_passes),
	    cmocka_unit_test(idle_range_vs_tail_range),
	    cmocka_unit_test(tail_range_after_incomplete_range),
	    cmocka_unit_test(forced_scan_finds_older_replica),
	    cmocka_unit_test(forced_scan_retried),
	    cmocka_unit_test(map_update_same_epoch),
	    cmocka_unit_test(map_update_during_busy_retry),
	    cmocka_unit_test(no_boundary),
	    cmocka_unit_test(object_filter),
	    cmocka_unit_test(key_filter),
	    cmocka_unit_test(forced_scan_idle),
	};

	return cmocka_run_group_tests_name("EC aggregation epoch ranges", tests, NULL, NULL);
}
