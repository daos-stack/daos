/*
 * (C) Copyright 2019-2022 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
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
#include "../cli_csum.h"

struct cli_checksum_test_state {
	struct daos_csummer *csummer;
	struct test_data     td;
};

static void
ec_fetch_mixed_errors(void **state)
{
	int errors[] = {-DER_NVME_IO, -DER_CSUM};
	int first;
	int shard;
	int verify;

	/* TSE completion order and shard list traversal order are independent. */
	for (first = 0; first < 2; first++) {
		for (shard = 0; shard < 2; shard++) {
			for (verify = 0; verify < 2; verify++) {
				tse_task_t           task = {.dt_result = errors[first]};
				struct obj_auxi_args auxi = {
				    .obj_task  = &task,
				    .opc       = DAOS_OBJ_RPC_FETCH,
				    .is_ec_obj = 1,
				    .io_retry  = 1,
				    .flags     = verify ? ORF_SERVER_VERIFY_CSUM : 0,
				};

				obj_record_retry_error(&auxi, errors[shard]);
				obj_record_retry_error(&auxi, errors[1 - shard]);
				assert_int_equal(obj_abort_verified_fetch(&auxi), verify);
				assert_int_equal(auxi.io_retry, !verify);
				assert_int_equal(task.dt_result,
						 verify ? -DER_CSUM : errors[first]);
				assert_int_equal(auxi.result, verify ? -DER_CSUM : errors[shard]);
			}
		}
	}
}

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
    cmocka_unit_test(ec_fetch_mixed_errors),
    TA(timing_obj_csum_update),
    TA(timing_obj_csum_fetch),
    TA(timiing_obj_csums_verify),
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
