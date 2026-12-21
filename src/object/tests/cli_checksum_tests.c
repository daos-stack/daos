/*
 * (C) Copyright 2019-2022 Intel Corporation.
 * (C) Copyright 2025 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stddef.h>
#include <stdarg.h>
#include <setjmp.h>
#include <cmocka.h>
#include <daos/checksum.h>
#include <daos/tests_lib.h>
#include <daos/test_perf.h>
#include <daos/object.h>
#include "../cli_csum.h"

struct cli_checksum_test_state {
	struct daos_csummer *csummer;
	struct test_data     td;
};

static void
timing_obj_csum_update(void **state)
{
	struct cli_checksum_test_state	*st = *state;
	struct dcs_csum_info		*dkey_csum = NULL;
	struct dcs_iod_csums		*iod_csums = NULL;
	daos_obj_id_t			 oid = {0};
	struct cont_props		 props = {.dcp_csum_enabled = true};

	MEASURE_TIME(dc_obj_csum_update(st->csummer, props, oid, &st->td.dkey, st->td.td_iods,
					st->td.td_sgls, 1, NULL, &dkey_csum,
					&iod_csums),
		     noop(),
		     daos_csummer_free_ci(st->csummer, &dkey_csum);
		     daos_csummer_free_ic(st->csummer, &iod_csums););
	MEASURE_TIME(dc_obj_csum_update(st->csummer, props, oid, &st->td.dkey, st->td.td_iods,
					st->td.td_sgls, st->td.td_iods_nr, NULL, &dkey_csum,
					&iod_csums),
		     noop(),
		     daos_csummer_free_ci(st->csummer, &dkey_csum);
		     daos_csummer_free_ic(st->csummer, &iod_csums););
}

static void
timing_obj_csum_fetch(void **state)
{
	struct cli_checksum_test_state	*st = *state;
	struct dcs_csum_info		*dkey_csum = NULL;
	struct dcs_iod_csums		*iod_csums = NULL;

	MEASURE_TIME(dc_obj_csum_fetch(st->csummer, &st->td.dkey, st->td.td_iods, st->td.td_sgls,
				       1, NULL, &dkey_csum, &iod_csums),
		     noop(),
		     daos_csummer_free_ci(st->csummer, &dkey_csum);
		     daos_csummer_free_ic(st->csummer, &iod_csums);
	);
	MEASURE_TIME(dc_obj_csum_fetch(st->csummer, &st->td.dkey, st->td.td_iods, st->td.td_sgls,
				       st->td.td_iods_nr, NULL, &dkey_csum, &iod_csums),
		     noop(),
		     daos_csummer_free_ci(st->csummer, &dkey_csum);
		     daos_csummer_free_ic(st->csummer, &iod_csums);
	);
}

static void
timiing_obj_csums_verify(void **state)
{
	struct cli_checksum_test_state	*st = *state;
	struct dc_csum_veriry_args       args = {
		  .csummer      = st->csummer,
		  .iods         = st->td.td_iods,
		  .iod_nr       = 1,
		  .sgls         = st->td.td_sgls,
		  .dkey         = &st->td.dkey,
		  .maps         = st->td.td_maps,
		  .maps_nr      = 1,
		  .iods_csums   = NULL,
		  .dkey_hash    = 1,
		  .sizes        = st->td.td_sizes,
		  .ec_deg_fetch = false,
        };

	/* Calculate the checksums that will be verified. In production, these would
	 * come from the server
	 */
	assert_success(
	    daos_csummer_calc_iods(st->csummer, st->td.td_sgls, st->td.td_iods, NULL,
				   st->td.td_iods_nr,
				   false, NULL, 0, &args.iods_csums));

	/* Time it */
	MEASURE_TIME(dc_rw_cb_csum_verify(&args), noop(), noop());

	args.maps_nr = args.iod_nr = st->td.td_iods_nr;
	MEASURE_TIME(dc_rw_cb_csum_verify(&args), noop(), noop());

	daos_csummer_free_ic(st->csummer, &args.iods_csums);
}

static int
cct_setup(void **state)
{
	struct cli_checksum_test_state *st;

	D_ALLOC_PTR(st);
	assert_non_null(st);

	/* Using the noop algorithm so measurements are all overhead */
	daos_csummer_init_with_type(&st->csummer, HASH_TYPE_NOOP, 1024, false);

	td_init(&st->td, 10,
		(struct td_init_args){.ca_iod_types = {DAOS_IOD_ARRAY, DAOS_IOD_SINGLE,
						       DAOS_IOD_ARRAY, DAOS_IOD_SINGLE,
						       DAOS_IOD_ARRAY, DAOS_IOD_SINGLE,
						       DAOS_IOD_ARRAY, DAOS_IOD_SINGLE,
						       DAOS_IOD_ARRAY, DAOS_IOD_SINGLE},
				      .ca_recx_nr   = {10, 1, 10, 1, 10, 1, 10, 1, 10, 1} });

	*state = st;
	return 0;
}

struct enum_unpack_punch_test {
	unsigned int callbacks;
};

static int
enum_unpack_punch_callback(struct dc_obj_enum_unpack_io *io, void *arg)
{
	struct enum_unpack_punch_test *test = arg;
	char dkey[] = "dkey_0_1";

	assert_int_equal(io->ui_iods_top, -1);
	assert_int_equal(io->ui_dkey.iov_len, sizeof(dkey) - 1);
	assert_memory_equal(io->ui_dkey.iov_buf, dkey, sizeof(dkey) - 1);
	assert_int_equal(io->ui_dkey_punch_eph, 10);
	test->callbacks++;
	return 0;
}

static void
unit_enum_unpack_punch_only_dkey(void **state)
{
	char buffer[256] = {0};
	char dkey[] = "dkey_0_1";
	daos_epoch_t punch_epoch = 10;
	daos_unit_oid_t oid = {0};
	daos_key_desc_t kds[3] = {0};
	d_iov_t iov;
	d_sg_list_t sgl = {.sg_nr = 1, .sg_nr_out = 1, .sg_iovs = &iov};
	struct enum_unpack_punch_test test = {0};
	char *ptr = buffer;

	(void)state;
	oid.id_pub.lo = 1;

	kds[0].kd_key_len = sizeof(oid);
	kds[0].kd_val_type = OBJ_ITER_OBJ;
	memcpy(ptr, &oid, sizeof(oid));
	ptr += sizeof(oid);

	kds[1].kd_key_len = sizeof(dkey) - 1;
	kds[1].kd_val_type = OBJ_ITER_DKEY;
	memcpy(ptr, dkey, sizeof(dkey) - 1);
	ptr += sizeof(dkey) - 1;

	kds[2].kd_key_len = sizeof(punch_epoch);
	kds[2].kd_val_type = OBJ_ITER_DKEY_EPOCH;
	memcpy(ptr, &punch_epoch, sizeof(punch_epoch));
	ptr += sizeof(punch_epoch);

	d_iov_set(&iov, buffer, sizeof(buffer));
	iov.iov_len = ptr - buffer;
	assert_success(dc_obj_enum_unpack(oid, kds, ARRAY_SIZE(kds), &sgl, NULL,
				  enum_unpack_punch_callback, &test));
	assert_int_equal(test.callbacks, 1);
}

static int
cct_teardown(void **state)
{
	struct cli_checksum_test_state *st = *state;

	td_destroy(&st->td);
	daos_csummer_destroy(&st->csummer);
	D_FREE(st);

	return 0;
}

/* Convenience macro for unit tests */
#define	TA(fn) \
	{ #fn, fn, cct_setup, cct_teardown }

static const struct CMUnitTest srv_csum_tests[] = {
	TA(timing_obj_csum_update),
	TA(timing_obj_csum_fetch),
	TA(timiing_obj_csums_verify),
	cmocka_unit_test(unit_enum_unpack_punch_only_dkey),
};

int
main(int argc, char **argv)
{
	int	rc = 0;
#if CMOCKA_FILTER_SUPPORTED == 1 /** for cmocka filter(requires cmocka 1.1.5) */
	char	 filter[1024];

	if (argc > 1) {
		snprintf(filter, 1024, "*%s*", argv[1]);
		cmocka_set_test_filter(filter);
	}
#endif

	rc += cmocka_run_group_tests_name(
		"Storage and retrieval of checksums for Array Type",
		srv_csum_tests, NULL, NULL);

	return rc;
}
