/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the decisions of the object migration which read nothing but their arguments
 * (include/daos_srv/obj_migrate_status.h).
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos_srv/obj_migrate_status.h>

#define SMALL   512
#define LARGE   OBJ_MIGRATE_INLINE_MAX
#define UNKNOWN ((uint64_t)-1)

/* An object which is not erasure coded goes by its size alone. */
static void
wr_route_not_ec(void **state)
{
	assert_int_equal(obj_migrate_wr_route(false, false, false, SMALL, 100, 100, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, false, false, SMALL, 100, 200, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, false, false, UNKNOWN, 100, 200, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, false, false, LARGE - 1, 100, 200, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, false, false, LARGE, 100, 100, 0),
			 OBJ_MIGRATE_WR_BULK);
	assert_int_equal(obj_migrate_wr_route(true, false, false, SMALL, 100, 200, 0),
			 OBJ_MIGRATE_WR_SINGLE);
}

/* Single values and the parity shard of an EC object have their own way, whatever else. */
static void
wr_route_ec_single_parity(void **state)
{
	assert_int_equal(obj_migrate_wr_route(true, true, false, SMALL, 100, 200, 0),
			 OBJ_MIGRATE_WR_SINGLE);
	assert_int_equal(obj_migrate_wr_route(true, true, true, LARGE, 100, 100, 1),
			 OBJ_MIGRATE_WR_SINGLE);
	assert_int_equal(obj_migrate_wr_route(false, true, true, SMALL, 100, 100, 0),
			 OBJ_MIGRATE_WR_PARITY);
	assert_int_equal(obj_migrate_wr_route(false, true, true, SMALL, 100, 200, 1),
			 OBJ_MIGRATE_WR_PARITY);
	assert_int_equal(obj_migrate_wr_route(false, true, true, LARGE, 100, 200, 0),
			 OBJ_MIGRATE_WR_PARITY);
}

/*
 * The small extents of a data shard of an EC object are written by one update only when they
 * have one epoch and none of them is rebuilt from the parity.
 */
static void
wr_route_ec_data(void **state)
{
	assert_int_equal(obj_migrate_wr_route(false, true, false, SMALL, 100, 100, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, true, false, UNKNOWN, 100, 100, 0),
			 OBJ_MIGRATE_WR_INLINE);
	/* more than one epoch */
	assert_int_equal(obj_migrate_wr_route(false, true, false, SMALL, 100, 101, 0),
			 OBJ_MIGRATE_WR_BULK);
	assert_int_equal(obj_migrate_wr_route(false, true, false, UNKNOWN, 100, 101, 0),
			 OBJ_MIGRATE_WR_BULK);
	/* some of them from the parity */
	assert_int_equal(obj_migrate_wr_route(false, true, false, SMALL, 100, 100, 1),
			 OBJ_MIGRATE_WR_BULK);
	/* a work without data epochs: as one epoch */
	assert_int_equal(obj_migrate_wr_route(false, true, false, SMALL, DAOS_EPOCH_MAX, 0, 0),
			 OBJ_MIGRATE_WR_INLINE);
	assert_int_equal(obj_migrate_wr_route(false, true, false, LARGE, 100, 100, 0),
			 OBJ_MIGRATE_WR_BULK);
}

/*
 * The size from which the extents of an EC data shard which have one epoch are not written
 * by one update any more is 2048 bytes; with more than one epoch the size does not count.
 */
static void
wr_route_ec_data_size(void **state)
{
	static const struct {
		uint64_t            size;
		daos_epoch_t        min;
		daos_epoch_t        max;
		enum obj_migrate_wr route;
	} cases[] = {
	    {2047, 100, 100, OBJ_MIGRATE_WR_INLINE},
	    {2048, 100, 100, OBJ_MIGRATE_WR_BULK},
	    {2049, 100, 100, OBJ_MIGRATE_WR_BULK},
	    {2047, 100, 101, OBJ_MIGRATE_WR_BULK},
	};
	int i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		assert_int_equal(obj_migrate_wr_route(false, true, false, cases[i].size,
						      cases[i].min, cases[i].max, 0),
				 cases[i].route);
}

/* More than one epoch: of an EC object, and both ends are epochs which were set. */
static void
eph_mixed(void **state)
{
	assert_true(obj_migrate_eph_mixed(true, 100, 101));
	assert_false(obj_migrate_eph_mixed(true, 100, 100));
	assert_false(obj_migrate_eph_mixed(false, 100, 101));
	assert_false(obj_migrate_eph_mixed(true, DAOS_EPOCH_MAX, 0));
	assert_false(obj_migrate_eph_mixed(true, 0, 101));
	assert_false(obj_migrate_eph_mixed(true, 100, DAOS_EPOCH_MAX));
}

/* The epoch a record is written at was set, and is within the range of its work. */
static void
eph_valid(void **state)
{
	assert_true(obj_migrate_eph_valid(100, 100));
	assert_true(obj_migrate_eph_valid(1, 100));
	assert_false(obj_migrate_eph_valid(0, 100));
	assert_false(obj_migrate_eph_valid(101, 100));
	assert_false(obj_migrate_eph_valid(DAOS_EPOCH_MAX, DAOS_EPOCH_MAX));
}

static const struct CMUnitTest migrate_status_tests[] = {
    {"MS01: the way a work of an object which is not EC is written", wr_route_not_ec, NULL, NULL},
    {"MS02: the way single values and a parity shard are written", wr_route_ec_single_parity, NULL,
     NULL},
    {"MS03: the way the extents of an EC data shard are written", wr_route_ec_data, NULL, NULL},
    {"MS04: the size of the extents of an EC data shard", wr_route_ec_data_size, NULL, NULL},
    {"MS05: records of more than one epoch", eph_mixed, NULL, NULL},
    {"MS06: the epoch a record is written at", eph_valid, NULL, NULL},
};

int
main(void)
{
	return cmocka_run_group_tests_name("migrate_status", migrate_status_tests, NULL, NULL);
}
