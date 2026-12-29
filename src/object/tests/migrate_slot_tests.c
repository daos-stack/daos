/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the slot of an object in a migration, see daos_srv/obj_migrate_slot.h
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <setjmp.h>
#include <cmocka.h>
#include <daos_srv/obj_migrate_slot.h>

#define REPORT(eph, punched, shard)                                                                \
	(struct obj_migrate_report)                                                                \
	{                                                                                          \
		.omr_eph = (eph), .omr_punched_eph = (punched), .omr_shard = (shard)               \
	}

/* A slot goes one way; nothing is dispatched from a slot which was dispatched. */
static void
ms_states(void **state)
{
	static const enum obj_migrate_slot_state all[] = {OMS_QUEUED, OMS_DISPATCHING, OMS_ACCEPTED,
							  OMS_FAILED};
	int                                      i;
	int                                      j;

	for (i = 0; i < 4; i++) {
		for (j = 0; j < 4; j++) {
			bool ok = (all[i] == OMS_QUEUED && all[j] == OMS_DISPATCHING) ||
				  (all[i] == OMS_DISPATCHING &&
				   (all[j] == OMS_ACCEPTED || all[j] == OMS_FAILED));

			assert_int_equal(obj_migrate_slot_next(all[i], all[j]), ok);
		}
	}
}

/* Which reports of the same object ask for the same work. */
static void
ms_equiv(void **state)
{
	struct obj_migrate_report a;
	struct obj_migrate_report b;

	/* Visible, seen at different epochs: both are migrated at the epoch of the rebuild. */
	a = REPORT(100, 0, 1);
	b = REPORT(200, 0, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_SAME);
	assert_int_equal(obj_migrate_report_equiv(&b, &a), OME_SAME);
	b = REPORT(DAOS_EPOCH_MAX, 0, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_SAME);
	assert_int_equal(obj_migrate_report_equiv(&a, &a), OME_SAME);

	/* Visible for one, covered by a punch for the other. */
	b = REPORT(0, 150, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_CONFLICT);
	assert_int_equal(obj_migrate_report_equiv(&b, &a), OME_CONFLICT);
	/* Covered, the punch is not known to one of them. */
	a = REPORT(0, 0, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_CONFLICT);
	/* Covered by punches at different epochs, and by the same one. */
	a = REPORT(0, 140, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_CONFLICT);
	a = REPORT(0, 150, 1);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_SAME);

	/* Another shard is other work, whatever the epochs. */
	b = REPORT(0, 150, 2);
	assert_int_equal(obj_migrate_report_equiv(&a, &b), OME_CONFLICT);
}

/*
 * A report which is sent again while the first one is anywhere on its way is never queued a
 * second time: the reply to the first was lost, the migration of the object is being
 * started and has yielded, or it was started.
 */
static void
ms_arrive(void **state)
{
	static const enum obj_migrate_slot_state live[] = {OMS_QUEUED, OMS_DISPATCHING,
							   OMS_ACCEPTED};
	struct obj_migrate_report                first  = REPORT(100, 0, 1);
	struct obj_migrate_report                same   = REPORT(120, 0, 1);
	struct obj_migrate_report                other  = REPORT(0, 110, 1);
	int                                      i;

	assert_int_equal(obj_migrate_arrive(false, OMS_QUEUED, NULL, &same), OMA_QUEUE);

	for (i = 0; i < 3; i++) {
		assert_int_equal(obj_migrate_arrive(true, live[i], &first, &same), OMA_DUP);
		/* Not merged by the ID alone, and not queued either. */
		assert_int_equal(obj_migrate_arrive(true, live[i], &first, &other),
				 OMA_DUP_CONFLICT);
	}

	/* The start failed: the task failed, nothing brings the object back. */
	assert_int_equal(obj_migrate_arrive(true, OMS_FAILED, &first, &same), OMA_FAILED);
	assert_int_equal(obj_migrate_arrive(true, OMS_FAILED, &first, &other), OMA_FAILED);
}

static const struct CMUnitTest ms_tests[] = {
    {"a slot goes one way", ms_states, NULL, NULL},
    {"reports which ask for the same work", ms_equiv, NULL, NULL},
    {"a report which arrives again", ms_arrive, NULL, NULL},
};

int
main(void)
{
	return cmocka_run_group_tests_name("obj_migrate_slot", ms_tests, NULL, NULL);
}
