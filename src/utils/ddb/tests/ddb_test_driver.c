/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "ddb_test_driver.h"

#define DEFINE_IOV(str) {.iov_buf = str, .iov_buf_len = strlen(str), .iov_len = strlen(str)}
#ifndef DDB_FORCE_VALGRIND
#define DDB_FORCE_VALGRIND 0
#endif

bool g_verbose; /* Can be set to true while developing/debugging tests */

const char *g_uuids_str[] = {
	"12345678-1234-1234-1234-123456789001",
	"12345678-1234-1234-1234-123456789002",
	"12345678-1234-1234-1234-123456789003",
	"12345678-1234-1234-1234-123456789004",
	"12345678-1234-1234-1234-123456789005",
	"12345678-1234-1234-1234-123456789006",
	"12345678-1234-1234-1234-123456789007",
	"12345678-1234-1234-1234-123456789008",
	"12345678-1234-1234-1234-123456789009",
	"12345678-1234-1234-1234-123456789010",
};

const char *g_invalid_uuid_str = "99999999-9999-9999-9999-999999999999";
daos_unit_oid_t g_invalid_oid = {.id_pub = {.lo = 99999, .hi = 9999} };

char *g_dkeys_str[] = {
	"dkey-1",
	"dkey-2",
	"dkey-3",
	"dkey-4",
	"dkey-5",
	"dkey-6",
	"dkey-7",
	"dkey-8",
	"dkey-9",
	"dkey-10",
};

char *g_akeys_str[] = {
	"akey-1",
	"akey-2",
	"akey-3",
	"akey-4",
	"akey-5",
	"akey-6",
	"akey-7",
	"akey-8",
	"akey-9",
	"akey-10",
};

char *g_invalid_key_str = "invalid key";

daos_unit_oid_t g_oids[DVT_OID_COUNT];
uuid_t          g_uuids[10];
daos_key_t      g_dkeys[10];
daos_key_t      g_akeys[10];
daos_recx_t     g_recxs[10];
daos_key_t      g_invalid_key;
daos_recx_t     g_invalid_recx  = {.rx_nr = 9999, .rx_idx = 9999};
const char     *g_csum_uuid_str = "12345678-1234-1234-1234-123456789101";

daos_unit_oid_t
dvt_gen_uoid(uint32_t i)
{
	daos_unit_oid_t	uoid = {0};
	daos_obj_id_t	oid;

	oid.lo	= (1L << 32) + i;
	oid.hi = (1 << 16) + i;
	daos_obj_set_oid(&oid, DAOS_OT_MULTI_HASHED, OR_RP_1, 1, 0);

	uoid.id_shard	= 0;
	uoid.id_pub = oid;

	return uoid;
}

void
dvt_vos_insert_recx(daos_handle_t coh, daos_unit_oid_t uoid, char *dkey_str, char *akey_str,
		    daos_recx_t *recx, daos_epoch_t epoch)
{
	daos_key_t dkey = DEFINE_IOV(dkey_str);

	d_iov_t iov = DEFINE_IOV("This is a recx value");
	d_sg_list_t sgl = {.sg_iovs = &iov, .sg_nr = 1, .sg_nr_out = 1};

	daos_iod_t iod = {
		.iod_name = DEFINE_IOV(akey_str),
		.iod_type = DAOS_IOD_ARRAY,
		.iod_nr = 1,
		.iod_size = 1,
		.iod_recxs = recx
	};

	assert_success(vos_obj_update(coh, uoid, epoch, 0, 0, &dkey, 1, &iod, NULL, &sgl));
}

void
dvt_vos_insert_single(daos_handle_t coh, daos_unit_oid_t uoid, char *dkey_str, char *akey_str,
		      char *data_str, daos_epoch_t epoch)
{
	daos_key_t dkey = DEFINE_IOV(dkey_str);

	d_iov_t iov = DEFINE_IOV(data_str);
	d_sg_list_t sgl = {.sg_iovs = &iov, .sg_nr = 1, .sg_nr_out = 1};

	daos_iod_t iod = {
		.iod_name = DEFINE_IOV(akey_str),
		.iod_type = DAOS_IOD_SINGLE,
		.iod_nr = 1,
		.iod_size = strlen(data_str)
	};

	assert_success(vos_obj_update(coh, uoid, epoch, 0, 0, &dkey, 1, &iod, NULL, &sgl));
}

/*
 * These tests look at and verify how the ddb types are printed.
 */

uint32_t dvt_fake_print_called;
bool dvt_fake_print_just_count;
char dvt_fake_print_buffer[DVT_FAKE_PRINT_BUFFER_SIZE];

int
dvt_fake_print(const char *fmt, ...)
{
	va_list args;
	uint32_t buffer_offset;
	uint32_t buffer_left;

	dvt_fake_print_called++;
	if (dvt_fake_print_just_count)
		return 0;

	buffer_offset = strlen(dvt_fake_print_buffer);
	buffer_left = ARRAY_SIZE(dvt_fake_print_buffer) - buffer_offset;
	va_start(args, fmt);
	vsnprintf(dvt_fake_print_buffer + buffer_offset, buffer_left, fmt, args);
	va_end(args);
	if (g_verbose)
		printf("%s", dvt_fake_print_buffer + buffer_offset);

	return 0;
}

void dvt_fake_print_reset(void)
{
	memset(dvt_fake_print_buffer, 0, ARRAY_SIZE(dvt_fake_print_buffer));
}

size_t dvt_fake_get_file_size_result;

size_t
dvt_fake_get_file_size(const char *path)
{
	return dvt_fake_get_file_size_result;
}

bool dvt_fake_get_file_exists_result;

bool
dvt_fake_get_file_exists(const char *path)
{
	return dvt_fake_get_file_exists_result;
}

uint32_t dvt_fake_read_file_called;
size_t dvt_fake_read_file_result;
char dvt_fake_read_file_buf[64];

size_t
dvt_fake_read_file(const char *src_path, d_iov_t *contents)
{
	size_t to_copy = min(contents->iov_buf_len, ARRAY_SIZE(dvt_fake_read_file_buf));

	dvt_fake_read_file_called++;
	memcpy(contents->iov_buf, dvt_fake_read_file_buf, to_copy);
	contents->iov_len = to_copy;

	return dvt_fake_read_file_result;
}

/*
 * -----------------------------------------------
 * Test infrastructure
 * -----------------------------------------------
 */

int
ddb_test_pool_setup(struct dt_vos_pool_ctx *tctx)
{
	int			 rc;
	uint64_t                 size      = (1ULL << 30);
	char			*pool_uuid = "12345678-1234-1234-1234-123456789012";
	int                      mkdir_result;

	if (strlen(tctx->dvt_pmem_file) == 0) {
		char dir[64] = {0};

		sprintf(dir, "/mnt/daos/%s", pool_uuid);
		mkdir_result = mkdir(dir, 0700);
		if (mkdir_result == -1 && errno != EEXIST) {
			rc = daos_errno2der(errno);
			return rc;
		}

		snprintf(tctx->dvt_pmem_file, ARRAY_SIZE(tctx->dvt_pmem_file), "%s/vos-0", dir);
	}
	if (uuid_is_null(tctx->dvt_pool_uuid))
		uuid_parse(pool_uuid, tctx->dvt_pool_uuid);

	D_ASSERT(!daos_file_is_dax(tctx->dvt_pmem_file));
	rc = open(tctx->dvt_pmem_file, O_CREAT | O_TRUNC | O_RDWR, 0666);
	if (rc < 0) {
		rc = daos_errno2der(errno);
		return rc;
	}

	tctx->dvt_fd = rc;
	rc = fallocate(tctx->dvt_fd, 0, 0, size);
	if (rc) {
		rc = daos_errno2der(errno);
		close(tctx->dvt_fd);
		return rc;
	}

	rc = vos_pool_create(tctx->dvt_pmem_file, tctx->dvt_pool_uuid, 0 /* scm_sz */,
			     0 /* data_sz */, 0 /* meta_sz */, 0 /* flags */, 0 /* version */,
			     NULL);
	if (rc) {
		close(tctx->dvt_fd);
		return rc;
	}

	return rc;
}

static int
setup_global_arrays()
{
	int i;

	for (i = 0; i < ARRAY_SIZE(g_oids); i++)
		g_oids[i] = dvt_gen_uoid(i);

	for (i = 0; i < ARRAY_SIZE(g_uuids_str); i++)
		uuid_parse(g_uuids_str[i], g_uuids[i]);

	for (i = 0; i < ARRAY_SIZE(g_dkeys); i++)
		d_iov_set(&g_dkeys[i], g_dkeys_str[i], strlen(g_dkeys_str[i]));

	for (i = 0; i < ARRAY_SIZE(g_akeys); i++)
		d_iov_set(&g_akeys[i], g_akeys_str[i], strlen(g_akeys_str[i]));

	d_iov_set(&g_invalid_key, g_invalid_key_str, strlen(g_invalid_key_str));

	for (i = 0; i < ARRAY_SIZE(g_recxs); i++) {
		g_recxs[0].rx_idx = i;
		g_recxs[0].rx_nr = 10;
	}

	return 0;
}

int
ddb_test_setup_vos(void **state)
{
	struct dt_vos_pool_ctx *tctx = NULL;
	daos_handle_t poh;

	D_ASSERT(state);
	D_ALLOC_PTR(tctx);
	assert_non_null(tctx);
	vos_self_init("/mnt/daos", false, 0);

	assert_success(ddb_test_pool_setup(tctx));

	assert_success(
	    vos_pool_open(tctx->dvt_pmem_file, tctx->dvt_pool_uuid, VOS_POF_FOR_CHECK, &poh));

	if (DAOS_ON_VALGRIND || DDB_FORCE_VALGRIND)
		/* smaller test data for valgrind */
		dvt_insert_data(poh, 8, 4, 4, 4, tctx);
	else
		/* default test data */
		dvt_insert_data(poh, 0, 0, 0, 0, tctx);

	vos_pool_close(poh);
	vos_self_fini();

	*state = tctx;

	return 0;
}

int
ddb_teardown_vos(void **state)
{
	struct ddb_ctx                   ctx  = {0};
	struct dt_vos_pool_ctx          *tctx = *state;
	int                              rc   = 0;

	if (tctx == NULL) {
		fail_msg("Test context not setup correctly");
		return -DER_UNKNOWN;
	}

	if (tctx->dvt_special_pool_destroy) {
		rc = dv_pool_destroy(tctx->dvt_pmem_file, NULL, &ctx);
	} else {
		vos_self_init("/mnt/daos", false, 0);
		assert_success(vos_pool_destroy(tctx->dvt_pmem_file, tctx->dvt_pool_uuid));
		vos_self_fini();
	}

	close(tctx->dvt_fd);
	D_FREE(tctx);

	return rc;
}

void
dvt_iov_alloc(d_iov_t *iov, size_t len)
{
	D_ALLOC(iov->iov_buf, len);
	iov->iov_buf_len = iov->iov_len = len;
}

void
dvt_iov_alloc_str(d_iov_t *iov, const char *str)
{
	dvt_iov_alloc(iov, strlen(str) + 1);
	strcpy(iov->iov_buf, str);
}

static void
create_object_data(daos_handle_t *coh, uint32_t obj_to_create, uint32_t dkeys_to_create,
		   uint32_t akeys_to_create, uint32_t recx_to_create)
{
	int o, d, a, r; /* loop indexes */

	for (o = 0; o < obj_to_create; o++) {
		for (d = 0; d < dkeys_to_create; d++) {
			for (a = 0; a < akeys_to_create; a++) {
				if (a % 2 == 0) {
					for (r = 0; r < recx_to_create; r++)
						dvt_vos_insert_recx((*coh), g_oids[o],
								    g_dkeys_str[d],
								    g_akeys_str[a],
								    &g_recxs[r], 1);
				} else {
					dvt_vos_insert_single((*coh), g_oids[o],
							      g_dkeys_str[d],
							      g_akeys_str[a],
							      "This is a single value", 1);
				}
			}
		}
	}
}

void
dvt_insert_data(daos_handle_t poh, uint32_t conts, uint32_t objs, uint32_t dkeys, uint32_t akeys,
		struct dt_vos_pool_ctx *tctx)
{
	daos_handle_t		coh;
	uint32_t		cont_to_create = ARRAY_SIZE(g_uuids);
	uint32_t                obj_to_create   = DVT_TREE_OBJ_COUNT;
	uint32_t		dkeys_to_create = ARRAY_SIZE(g_dkeys);
	uint32_t		akeys_to_create = ARRAY_SIZE(g_akeys);
	uint32_t		recx_to_create = ARRAY_SIZE(g_recxs);
	int			c;

	if (conts > 0)
		cont_to_create = conts;
	if (objs > 0)
		obj_to_create = objs;
	if (dkeys > 0)
		dkeys_to_create = dkeys;
	if (akeys > 0)
		akeys_to_create = akeys;

	tctx->dvt_cont_count = cont_to_create;
	tctx->dvt_obj_count = obj_to_create;
	tctx->dvt_dkey_count = dkeys_to_create;
	tctx->dvt_akey_count = akeys_to_create;

	/* Setup by creating containers */
	for (c = 0; c < cont_to_create; c++) {
		assert_success(vos_cont_create(poh, g_uuids[c]));
		assert_success(vos_cont_open(poh, g_uuids[c], &coh));

		create_object_data(&coh, obj_to_create, dkeys_to_create, akeys_to_create,
				   recx_to_create);
		vos_cont_close(coh);
	}
}

static void
dvt_dtx_begin_helper(daos_handle_t coh, const daos_unit_oid_t *oid, daos_epoch_t epoch,
		     uint64_t dkey_hash, struct dtx_handle **dthp)
{
	struct dtx_handle	*dth;
	struct dtx_memberships	*mbs;
	size_t			 size;
	int			 rc;

	D_ALLOC_PTR(dth);
	assert_non_null(dth);

	memset(dth, 0, sizeof(*dth));

	size = sizeof(struct dtx_memberships) + sizeof(struct dtx_daos_target);

	D_ALLOC(mbs, size);
	assert_non_null(mbs);

	mbs->dm_tgt_cnt = 1;
	mbs->dm_grp_cnt = 1;
	mbs->dm_data_size = sizeof(struct dtx_daos_target);
	mbs->dm_tgts[0].ddt_id = 1;

	/** Use unique API so new UUID is generated even on same thread */
	daos_dti_gen_unique(&(&dth->dth_dte)->dte_xid);
	dth->dth_dte.dte_ver = 1;
	dth->dth_dte.dte_refs = 1;
	dth->dth_dte.dte_mbs = mbs;

	dth->dth_coh = coh;
	dth->dth_epoch = epoch;
	dth->dth_leader_oid = *oid;

	dth->dth_flags = DTE_LEADER;
	dth->dth_modification_cnt = 1;

	dth->dth_op_seq = 1;
	dth->dth_dkey_hash = dkey_hash;

	D_INIT_LIST_HEAD(&dth->dth_share_cmt_list);
	D_INIT_LIST_HEAD(&dth->dth_share_abt_list);
	D_INIT_LIST_HEAD(&dth->dth_share_act_list);
	D_INIT_LIST_HEAD(&dth->dth_share_tbd_list);
	dth->dth_shares_inited = 1;

	vos_dtx_rsrvd_init(dth);
	rc = vos_dtx_attach(dth, false, false);
	assert_rc_equal(rc, 0);

	*dthp = dth;
}

static void
dvt_dtx_end(struct dtx_handle *dth)
{
	vos_dtx_detach(dth);
	D_FREE(dth->dth_dte.dte_mbs);
	D_FREE(dth);
}

/* After called, there should be two dtx records. 1 in committed table and 1 in active table */
void
dvt_vos_insert_2_records_with_dtx(daos_handle_t coh)
{
	dvt_vos_insert_dtx_records(coh, 2, 1);
}

void
dvt_vos_insert_dtx_records(daos_handle_t coh, uint32_t nr, uint32_t committed_nr)
{
	struct dtx_handle	**dth;
	const uint32_t		 recxs_nr = 1;
	const uint32_t		 rec_size = 1;
	daos_recx_t		 recxs[recxs_nr];
	daos_iod_t		 iod = {0};
	d_sg_list_t		 sgl = {0};
	daos_epoch_t		 epoch = d_hlc_get();
	uint64_t		 dkey_hash = 0x123;
	int			 i;

	assert_true(committed_nr <= nr);
	assert_true(nr <= ARRAY_SIZE(g_oids) && nr <= ARRAY_SIZE(g_dkeys));

	D_ALLOC_ARRAY(dth, nr);
	assert_non_null(dth);
	memset(dth, 0, sizeof(*dth) * nr);

	/* use the same data for each update */
	d_sgl_init(&sgl, 1);

	recxs[0].rx_idx = 0;
	recxs[0].rx_nr = daos_sgl_buf_size(&sgl);

	iod.iod_recxs = recxs;
	iod.iod_nr = recxs_nr;
	iod.iod_size = rec_size;
	iod.iod_type = DAOS_IOD_ARRAY;
	dvt_iov_alloc_str(&iod.iod_name, "akey");

	for (i = 0; i < nr; i++) {
		dvt_dtx_begin_helper(coh, &g_oids[i], epoch++, dkey_hash++, &dth[i]);
		assert_success(vos_obj_update_ex(coh, g_oids[i], epoch, 0, 0, &g_dkeys[i], 1, &iod,
						 NULL, &sgl, dth[i]));
	}

	/* commit */
	for (i = 0; i < committed_nr; i++)
		assert_int_equal(1, vos_dtx_commit(coh, &dth[i]->dth_xid, 1, false, NULL));

	/* end each dtx */
	for (i = 0; i < nr; i++)
		dvt_dtx_end(dth[i]);

	/* clean up */
	daos_iov_free(&iod.iod_name);
	d_sgl_fini(&sgl, false);
	D_FREE(dth);
}

struct ddb_test_driver_arguments {
	bool	 dtda_create_vos_file;
	/* Test groups to run ('a'..'g', see main()); empty means all of them */
	char     dtda_suites[16];
};

static int
ddb_test_driver_arguments_parse(uint32_t argc, char **argv, struct ddb_test_driver_arguments *args)
{
	struct option   program_options[] = {{"create_vos", no_argument, NULL, 'c'},
					     {"filter", required_argument, NULL, 'f'},
					     {"suites", required_argument, NULL, 's'},
					     {NULL}};
	int		index = 0, opt;

	memset(args, 0, sizeof(*args));

	optind = 1;
	opterr = 0;
	while ((opt = getopt_long(argc, argv, "cf:s:", program_options, &index)) != -1) {
		switch (opt) {
		case 'c':
			args->dtda_create_vos_file = true;
			break;
		case 'f':
#if CMOCKA_FILTER_SUPPORTED == 1 /** requires cmocka 1.1.5 */
			cmocka_set_test_filter(optarg);
#else
			printf("Test filtering disabled at compile time.\n");
#endif
			break;
		case 's':
			if (strlen(optarg) >= sizeof(args->dtda_suites)) {
				printf("Too many test suites: '%s'\n", optarg);
				return -DER_INVAL;
			}
			strcpy(args->dtda_suites, optarg);
			break;
		case '?':
			printf("'%c' is unknown\n", optopt);
			return -DER_INVAL;
		default:
			return -DER_INVAL;
		}
	}

	return 0;
}

static int
create_test_vos_file()
{
	struct dt_vos_pool_ctx	tctx = {0};
	daos_handle_t		poh;
	daos_handle_t		coh;
	int			conts = 2;
	int			objs = 5;
	int			dkeys = 5;
	int			akeys = 5;
	int			rc;

	rc = vos_self_init("/mnt/daos", false, 0);
	if (rc != 0) {
		fprintf(stderr, "Unable to initialize VOS: "DF_RC"\n", DP_RC(rc));
		ddb_fini();
		return -rc;
	}

	rc = ddb_test_pool_setup(&tctx);
	if (!SUCCESS(rc)) {
		print_error("Unable to setup pool: "DF_RC"\n", DP_RC(rc));
		return rc;
	}
	assert_success(
	    vos_pool_open(tctx.dvt_pmem_file, tctx.dvt_pool_uuid, VOS_POF_FOR_CHECK, &poh));
	dvt_insert_data(poh, conts, objs, dkeys, akeys, &tctx);

	assert_success(vos_cont_open(poh, g_uuids[0], &coh));
	dvt_vos_insert_2_records_with_dtx(coh);
	vos_cont_close(coh);

	vos_pool_close(poh);

	close(tctx.dvt_fd);
	vos_self_fini();

	print_message("VOS file created at: %s\n", tctx.dvt_pmem_file);
	print_message("\t- pool uuid: "DF_UUIDF"\n", DP_UUID(tctx.dvt_pool_uuid));
	print_message("\t- containers: %d\n", conts);
	print_message("\t- objs: %d\n", objs);
	print_message("\t- dkeys: %d\n", dkeys);
	print_message("\t- akeys: %d\n", akeys);

	return 0;
}

static bool
char_in_tests(char a, char *str, uint32_t str_len)
{
	int i;

	if (strlen(str) == 0) /* if there is no filter, always return true */
		return true;
	for (i = 0; i < str_len; i++) {
		if (a == str[i])
			return true;
	}

	return false;
}

static void
csum_test_sv_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	struct dt_csum_ctx *csum_ctx;
	daos_iod_t          iod;
	char               *buf;
	char                filler;
	int                 sv_idx;
	daos_epoch_t        epoch;
	int                 rc;

	csum_ctx = tctx->dvt_extra;

	D_ALLOC(buf, csum_ctx->dct_sv_size);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_SV],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]));
	iod.iod_nr    = 1;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = csum_ctx->dct_sv_size;
	iod.iod_recxs = NULL;

	/* g_oids[DVT_FAKE_CSUM_OID_NONE]: single value written without checksum */
	memset(buf, DVT_FAKE_CSUM_OID_NONE_SV_FILLER, csum_ctx->dct_sv_size);
	d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_sv_size);
	rc = vos_obj_update(coh, g_oids[DVT_FAKE_CSUM_OID_NONE], 1, 0, 0, &g_dkeys[0], 1, &iod,
			    NULL, sgl);
	assert_success(rc);

	/*
	 * g_oids[DVT_FAKE_CSUM_OID_VALID]: DVT_FAKE_SV_COUNT successive overwrites with distinct
	 * content and checksum.
	 *   sv_idx 0: epoch 1, filler DVT_FAKE_CSUM_OID_VALID_SV_FILLER
	 *   sv_idx 1: epoch 2, filler DVT_FAKE_CSUM_OID_VALID_SV_FILLER + 1
	 * Fetching at epoch N returns dct_sv_ics[N-1]; DAOS_EPOCH_MAX returns the last entry.
	 */
	epoch  = 1;
	filler = DVT_FAKE_CSUM_OID_VALID_SV_FILLER;
	for (sv_idx = 0; sv_idx < DVT_FAKE_SV_COUNT; sv_idx++) {
		memset(buf, filler, csum_ctx->dct_sv_size);
		d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_sv_size);

		rc = daos_csummer_calc_iods(csum_ctx->dct_csummer, sgl, &iod, NULL, 1, false, NULL,
					    0, &csum_ctx->dct_sv_ics[sv_idx]);
		assert_success(rc);
		rc = vos_obj_update(coh, g_oids[DVT_FAKE_CSUM_OID_VALID], epoch, 0, 0, &g_dkeys[0],
				    1, &iod, csum_ctx->dct_sv_ics[sv_idx], sgl);
		assert_success(rc);

		epoch++;
		filler++;
	}

	D_FREE(buf);
}

static void
csum_test_recx_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	struct dt_csum_ctx *csum_ctx;
	daos_iod_t          iod;
	char               *buf;
	char                filler;
	daos_recx_t         recx;
	int                 recx_idx;
	daos_epoch_t        epoch;
	int                 rc;

	csum_ctx = tctx->dvt_extra;

	D_ALLOC(buf, csum_ctx->dct_recx_size);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]));
	iod.iod_nr   = 1;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = 1;

	recx.rx_nr = csum_ctx->dct_recx_size;

	/*
	 * Two recxs are written per object, with overlapping extents:
	 *   recx 0: rx_idx=0,              rx_nr=dct_recx_size  (epoch 1)
	 *   recx 1: rx_idx=dct_recx_size/2, rx_nr=dct_recx_size (epoch 2)
	 * The overlap means that a fetch covering [0, dct_recx_size) intersects recx 1 only
	 * partially, but VOS_OF_FETCH_CSUM records the full stored extent of recx 1.
	 */

	/* g_oids[DVT_FAKE_CSUM_OID_NONE]: recxs written without checksum */
	epoch  = 1;
	filler = DVT_FAKE_CSUM_OID_NONE_RECX_FILLER;
	for (recx_idx = 0; recx_idx < DVT_FAKE_RECX_COUNT; recx_idx++) {
		recx.rx_idx   = recx_idx * csum_ctx->dct_recx_size / DVT_FAKE_RECX_COUNT;
		iod.iod_recxs = &recx;

		memset(buf, filler, csum_ctx->dct_recx_size);
		d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_recx_size);

		rc = vos_obj_update(coh, g_oids[DVT_FAKE_CSUM_OID_NONE], epoch, 0, 0, &g_dkeys[0],
				    1, &iod, NULL, sgl);
		assert_success(rc);

		epoch++;
		filler++;
	}

	/* g_oids[DVT_FAKE_CSUM_OID_VALID]: recxs written with checksum */
	epoch  = 1;
	filler = DVT_FAKE_CSUM_OID_VALID_RECX_FILLER;
	for (recx_idx = 0; recx_idx < DVT_FAKE_RECX_COUNT; recx_idx++) {
		recx.rx_idx   = recx_idx * csum_ctx->dct_recx_size / DVT_FAKE_RECX_COUNT;
		iod.iod_recxs = &recx;

		memset(buf, filler, csum_ctx->dct_recx_size);
		d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_recx_size);

		rc = daos_csummer_calc_iods(csum_ctx->dct_csummer, sgl, &iod, NULL, 1, false, NULL,
					    0, &csum_ctx->dct_recx_ics[recx_idx]);
		assert_success(rc);
		rc = vos_obj_update(coh, g_oids[DVT_FAKE_CSUM_OID_VALID], epoch, 0, 0, &g_dkeys[0],
				    1, &iod, csum_ctx->dct_recx_ics[recx_idx], sgl);
		assert_success(rc);

		epoch++;
		filler++;
	}

	D_FREE(buf);
}

/*
 * Write one checksummed value/segment, optionally corrupting the stored checksum of one of its
 * chunks before writing it to VOS.
 */
static void
write_maybe_corrupt(struct daos_csummer *csummer, daos_handle_t coh, daos_unit_oid_t oid,
		    daos_epoch_t epoch, daos_iod_t *iod, d_sg_list_t *sgl, int corrupt_chunk_idx,
		    struct dcs_iod_csums **ic_out)
{
	uint8_t *csum_buf;
	int      rc;

	rc = daos_csummer_calc_iods(csummer, sgl, iod, NULL, 1, false, NULL, 0, ic_out);
	assert_success(rc);

	if (corrupt_chunk_idx >= 0) {
		D_ASSERT(corrupt_chunk_idx < (*ic_out)->ic_data->cs_nr);
		csum_buf = ci_idx2csum((*ic_out)->ic_data, corrupt_chunk_idx);
		csum_buf[0] ^= 0xff;
	}

	rc = vos_obj_update(coh, oid, epoch, 0, 0, &g_dkeys[0], 1, iod, *ic_out, sgl);
	assert_success(rc);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_BAD]: single value written with valid data but a deliberately
 * corrupted (flipped) stored checksum, to exercise csum_check's corruption-detection path.
 */
static void
csum_test_corrupt_sv_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	struct dt_csum_ctx *csum_ctx;
	daos_iod_t          iod;
	char               *buf;

	csum_ctx = tctx->dvt_extra;

	D_ALLOC(buf, csum_ctx->dct_sv_size);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_SV],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_SV]));
	iod.iod_nr    = 1;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = csum_ctx->dct_sv_size;
	iod.iod_recxs = NULL;

	memset(buf, DVT_FAKE_CSUM_OID_BAD_SV_FILLER, csum_ctx->dct_sv_size);
	d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_sv_size);

	write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[DVT_FAKE_CSUM_OID_BAD], 1, &iod, sgl,
			    0, &csum_ctx->dct_sv_ic_bad);

	D_FREE(buf);
}

/*
 * g_oids[DVT_FAKE_CSUM_OID_BAD]: recx written with valid data, DVT_FAKE_RECX_COUNT overlapping
 * segments (same layout as csum_test_recx_setup()'s g_oids[DVT_FAKE_CSUM_OID_VALID] fixture), but
 * only DVT_FAKE_RECX_BAD_IDX's stored checksum is deliberately corrupted -- the other segment(s)
 * keep a genuinely matching checksum, so csum_check's per-entry mismatch isolation can be
 * exercised (only the bad entry should ever be flagged, never the good one(s)).
 */
static void
csum_test_corrupt_recx_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	struct dt_csum_ctx *csum_ctx;
	daos_iod_t          iod;
	char               *buf;
	char                filler;
	daos_recx_t         recx;
	int                 recx_idx;
	daos_epoch_t        epoch;

	csum_ctx = tctx->dvt_extra;

	D_ALLOC(buf, csum_ctx->dct_recx_size);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]));
	iod.iod_nr   = 1;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = 1;
	recx.rx_nr   = csum_ctx->dct_recx_size;

	epoch  = 1;
	filler = DVT_FAKE_CSUM_OID_BAD_RECX_FILLER;
	for (recx_idx = 0; recx_idx < DVT_FAKE_RECX_COUNT; recx_idx++) {
		recx.rx_idx   = recx_idx * csum_ctx->dct_recx_size / DVT_FAKE_RECX_COUNT;
		iod.iod_recxs = &recx;

		memset(buf, filler, csum_ctx->dct_recx_size);
		d_iov_set(sgl->sg_iovs, &buf[0], csum_ctx->dct_recx_size);

		write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[DVT_FAKE_CSUM_OID_BAD],
				    epoch, &iod, sgl, recx_idx == DVT_FAKE_RECX_BAD_IDX ? 0 : -1,
				    &csum_ctx->dct_recx_ics_bad[recx_idx]);

		epoch++;
		filler++;
	}

	D_FREE(buf);
}

/*
 * g_oids[DVT_FAKE_PART_OID_*]: recx whose older extent is only partially visible.  With a record
 * size of 1 and S = dct_recx_size (two dct_chunk_size chunks), each object stores under
 * g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]:
 *   A = [0, S)   @ epoch 1 (two chunk checksums)
 *   B = [0, S/2) @ epoch 2 (one chunk checksum), overwriting A's first chunk
 * Fetching [0, S) at DAOS_EPOCH_MAX yields the recx list {B [0,S/2)@2, A [0,S)@1}: A is reported
 * with its whole physical extent and its whole checksum info (checksums for both chunks), although
 * only its second chunk is still visible.  csum_check must thus verify both of A's chunks against
 * the data stored at A's epoch, hidden chunk included.  The three objects differ only by which of
 * A's stored chunk checksums is corrupted (DVT_FAKE_PART_OID_VALID: none;
 * DVT_FAKE_PART_OID_BAD_VISIBLE: the 2nd one, still visible; DVT_FAKE_PART_OID_BAD_HIDDEN: the 1st
 * one, hidden by B; both must be flagged).  B's checksum is never corrupted.
 */
static void
csum_test_partial_recx_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	/* data byte of B, per row of dct_part_ics */
	static const char b_fillers[DVT_FAKE_PART_OID_COUNT] = {
	    DVT_FAKE_PART_OID_VALID_FILLER + 1,
	    DVT_FAKE_PART_OID_BAD_VISIBLE_FILLER + 1,
	    DVT_FAKE_PART_OID_BAD_HIDDEN_FILLER + 1,
	};
	struct dt_csum_ctx    *csum_ctx;
	struct dcs_iod_csums **part_ics;
	daos_iod_t             iod;
	char                  *buf;
	daos_recx_t            recx;
	int                    oid;

	csum_ctx = tctx->dvt_extra;

	D_ALLOC(buf, csum_ctx->dct_recx_size);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]));
	iod.iod_nr    = 1;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	iod.iod_recxs = &recx;
	recx.rx_idx   = 0;
	recx.rx_nr    = csum_ctx->dct_recx_size;

	/* A not corrupted */
	memset(buf, DVT_FAKE_PART_OID_VALID_FILLER, recx.rx_nr);
	d_iov_set(sgl->sg_iovs, &buf[0], recx.rx_nr);
	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_VALID)];
	write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[DVT_FAKE_PART_OID_VALID], 1, &iod,
			    sgl, -1, &part_ics[DVT_FAKE_PART_RECX_A]);

	/* chunk A=[S/2, S) corrupted */
	memset(buf, DVT_FAKE_PART_OID_BAD_VISIBLE_FILLER, recx.rx_nr);
	d_iov_set(sgl->sg_iovs, &buf[0], recx.rx_nr);
	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_BAD_VISIBLE)];
	write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[DVT_FAKE_PART_OID_BAD_VISIBLE], 1,
			    &iod, sgl, 1, &part_ics[DVT_FAKE_PART_RECX_A]);

	/* chunk A=[0, S/2) corrupted */
	memset(buf, DVT_FAKE_PART_OID_BAD_HIDDEN_FILLER, recx.rx_nr);
	d_iov_set(sgl->sg_iovs, &buf[0], recx.rx_nr);
	part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(DVT_FAKE_PART_OID_BAD_HIDDEN)];
	write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[DVT_FAKE_PART_OID_BAD_HIDDEN], 1,
			    &iod, sgl, 0, &part_ics[DVT_FAKE_PART_RECX_A]);

	/* B never corrupted */
	recx.rx_nr = csum_ctx->dct_recx_size / 2;
	for (oid = DVT_FAKE_PART_OID_VALID; oid <= DVT_FAKE_PART_OID_BAD_HIDDEN; oid++) {
		memset(buf, b_fillers[DVT_FAKE_PART_ICS_IDX(oid)], recx.rx_nr);
		d_iov_set(sgl->sg_iovs, &buf[0], recx.rx_nr);
		part_ics = csum_ctx->dct_part_ics[DVT_FAKE_PART_ICS_IDX(oid)];
		write_maybe_corrupt(csum_ctx->dct_csummer, coh, g_oids[oid], 2, &iod, sgl, -1,
				    &part_ics[DVT_FAKE_PART_RECX_B]);
	}

	D_FREE(buf);
}

/*
 * Write buf filled with filler at the shared major epoch DVT_FAKE_MAJOR_EPOCH.  VOS_OF_REBUILD in
 * flags makes it the later write (greater minor epoch).  The stored checksum of chunk
 * \a corrupt_chunk_idx is flipped when it is not negative.
 */
static void
write_minor(struct dt_csum_ctx *csum_ctx, daos_handle_t coh, daos_unit_oid_t oid, uint64_t flags,
	    daos_iod_t *iod, d_sg_list_t *sgl, char *buf, char filler, int corrupt_chunk_idx,
	    struct dcs_iod_csums **ic_out)
{
	int rc;

	memset(buf, filler, iod->iod_recxs->rx_nr);
	d_iov_set(sgl->sg_iovs, buf, iod->iod_recxs->rx_nr);

	rc = daos_csummer_calc_iods(csum_ctx->dct_csummer, sgl, iod, NULL, 1, false, NULL, 0,
				    ic_out);
	assert_success(rc);

	if (corrupt_chunk_idx >= 0) {
		D_ASSERT(corrupt_chunk_idx < (*ic_out)->ic_data->cs_nr);
		ci_idx2csum((*ic_out)->ic_data, corrupt_chunk_idx)[0] ^= 0xff;
	}

	rc = vos_obj_update(coh, oid, DVT_FAKE_MAJOR_EPOCH, 0, flags, &g_dkeys[0], 1, iod, *ic_out,
			    sgl);
	assert_success(rc);
}

/*
 * g_oids[DVT_FAKE_MINOR_OID_*]: overlapping extents with different minor epochs,
 * see ddb_test_driver.h.
 */
static void
csum_test_minor_recx_setup(struct dt_vos_pool_ctx *tctx, daos_handle_t coh, d_sg_list_t *sgl)
{
	struct dt_csum_ctx    *csum_ctx = tctx->dvt_extra;
	const uint64_t         size     = csum_ctx->dct_recx_size;
	const uint64_t         chunk    = csum_ctx->dct_chunk_size;
	struct dcs_iod_csums **minor_ics;
	struct dcs_iod_csums  *ic = NULL;
	daos_unit_oid_t        uoid;
	daos_iod_t             iod    = {0};
	char                   filler = DVT_FAKE_MINOR_OID_FILLER;
	daos_recx_t            recx;
	char                  *buf;

	/* Size of the allocated buffer equal to the largest extent: A of the MIDDLE test case */
	D_ALLOC(buf, 3 * chunk);
	assert_non_null(buf);

	d_iov_set(&iod.iod_name, g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX],
		  strlen(g_akeys_str[DVT_FAKE_CSUM_AKEY_RECX]));
	iod.iod_nr    = 1;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	iod.iod_recxs = &recx;

	/* HEAD: A=[0, S)@10.1, B=[0, S/2)@10.2 -> {B, A} */
	uoid      = g_oids[DVT_FAKE_MINOR_OID_HEAD];
	minor_ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HEAD)];
	recx      = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, -1, &minor_ics[0]);
	recx = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1,
		    &minor_ics[1]);

	/* MIDDLE: A=[0, 3C)@10.1, B=[C, 2C)@10.2 -> {A, B, A}: A once per visible piece */
	uoid      = g_oids[DVT_FAKE_MINOR_OID_MIDDLE];
	minor_ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_MIDDLE)];
	recx      = (daos_recx_t){.rx_idx = 0, .rx_nr = 3 * chunk};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, -1, &minor_ics[0]);
	recx = (daos_recx_t){.rx_idx = chunk, .rx_nr = chunk};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1,
		    &minor_ics[1]);

	/* CHUNK: A=[0, S)@10.1, B=[C/4, C/2)@10.2 -> {A, B, A} */
	uoid      = g_oids[DVT_FAKE_MINOR_OID_CHUNK];
	minor_ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_CHUNK)];
	recx      = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, -1, &minor_ics[0]);
	recx = (daos_recx_t){.rx_idx = chunk / 4, .rx_nr = chunk / 4};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1,
		    &minor_ics[1]);

	/* HIDDEN: B=[0, S/2)@10.1, A=[0, S)@10.2 -> {A}: B is entirely hidden by A */
	uoid      = g_oids[DVT_FAKE_MINOR_OID_HIDDEN];
	minor_ics = csum_ctx->dct_minor_ics[DVT_FAKE_MINOR_ICS_IDX(DVT_FAKE_MINOR_OID_HIDDEN)];
	recx      = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, -1, &minor_ics[0]);
	recx = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1,
		    &minor_ics[1]);

	/* BAD, HEAD with A's first chunk corrupted: checksum infos not kept */
	uoid         = g_oids[DVT_FAKE_MINOR_OID_BAD];
	iod.iod_name = g_akeys[DVT_FAKE_MINOR_AKEY_HEAD_A];
	recx         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, 0, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);
	recx = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);

	/* BAD, HEAD with B corrupted */
	iod.iod_name = g_akeys[DVT_FAKE_MINOR_AKEY_HEAD_B];
	recx         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, -1, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);
	recx = (daos_recx_t){.rx_idx = 0, .rx_nr = size / 2};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, 0, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);

	/* BAD, CHUNK with A's first chunk corrupted */
	iod.iod_name = g_akeys[DVT_FAKE_MINOR_AKEY_CHUNK_A];
	recx         = (daos_recx_t){.rx_idx = 0, .rx_nr = size};
	write_minor(csum_ctx, coh, uoid, 0, &iod, sgl, buf, filler++, 0, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);
	recx = (daos_recx_t){.rx_idx = chunk / 4, .rx_nr = chunk / 4};
	write_minor(csum_ctx, coh, uoid, VOS_OF_REBUILD, &iod, sgl, buf, filler++, -1, &ic);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &ic);

	D_FREE(buf);
}

/*
 * Populate the VOS pool with test data for checksum tests.
 *
 * Requires tctx->dvt_poh to be a valid open pool handle. The caller is responsible for opening and
 * closing that handle.
 */
void
ddb_test_csum_setup(void **state)
{
	struct dt_vos_pool_ctx *tctx;
	struct dt_csum_ctx     *csum_ctx;
	daos_handle_t           coh;
	d_sg_list_t             sgl;
	int                     rc;

	tctx            = *state;
	tctx->dvt_extra = NULL;

	D_ALLOC_PTR(csum_ctx);
	assert_non_null(csum_ctx);

	csum_ctx->dct_sv_size    = DVT_FAKE_SV_SIZE;
	csum_ctx->dct_recx_size  = DVT_FAKE_RECX_SIZE;
	csum_ctx->dct_chunk_size = DVT_FAKE_CHUNK_SIZE;
	csum_ctx->dct_csum_type  = DVT_FAKE_CSUM_TYPE;
	memset(&csum_ctx->dct_sv_ics[0], 0, sizeof(csum_ctx->dct_sv_ics));
	memset(&csum_ctx->dct_recx_ics[0], 0, sizeof(csum_ctx->dct_recx_ics));
	csum_ctx->dct_sv_ic_bad = NULL;
	memset(&csum_ctx->dct_recx_ics_bad[0], 0, sizeof(csum_ctx->dct_recx_ics_bad));
	memset(&csum_ctx->dct_part_ics[0][0], 0, sizeof(csum_ctx->dct_part_ics));
	memset(&csum_ctx->dct_minor_ics[0][0], 0, sizeof(csum_ctx->dct_minor_ics));
	rc = daos_csummer_init_with_type(&csum_ctx->dct_csummer, csum_ctx->dct_csum_type,
					 csum_ctx->dct_chunk_size, 0);
	assert_success(rc);
	tctx->dvt_extra = csum_ctx;

	rc = uuid_parse(g_csum_uuid_str, csum_ctx->dct_cont_uuid);
	assert_success(rc);
	rc = vos_cont_create(tctx->dvt_poh, csum_ctx->dct_cont_uuid);
	assert_success(rc);
	rc = vos_cont_open(tctx->dvt_poh, csum_ctx->dct_cont_uuid, &coh);
	assert_success(rc);

	rc = d_sgl_init(&sgl, 1);
	assert_success(rc);

	csum_test_sv_setup(tctx, coh, &sgl);
	csum_test_recx_setup(tctx, coh, &sgl);
	csum_test_corrupt_sv_setup(tctx, coh, &sgl);
	csum_test_corrupt_recx_setup(tctx, coh, &sgl);
	csum_test_partial_recx_setup(tctx, coh, &sgl);
	csum_test_minor_recx_setup(tctx, coh, &sgl);

	d_sgl_fini(&sgl, false);
	vos_cont_close(coh);
}

/*
 * Clean up the VOS pool state created by ddb_test_csum_setup().
 *
 * Requires tctx->dvt_poh to be the same valid open pool handle that was provided to
 * ddb_test_csum_setup(). The caller retains ownership of the handle.
 */
void
ddb_test_csum_teardown(void **state)
{
	struct dt_vos_pool_ctx *tctx;
	struct dt_csum_ctx     *csum_ctx;
	int                     ci_idx;
	int                     oid_idx;

	tctx     = *state;
	csum_ctx = tctx->dvt_extra;
	if (csum_ctx == NULL)
		return;

	for (ci_idx = 0; ci_idx < DVT_FAKE_SV_COUNT; ci_idx++)
		daos_csummer_free_ic(csum_ctx->dct_csummer, &csum_ctx->dct_sv_ics[ci_idx]);
	for (ci_idx = 0; ci_idx < DVT_FAKE_RECX_COUNT; ci_idx++)
		daos_csummer_free_ic(csum_ctx->dct_csummer, &csum_ctx->dct_recx_ics[ci_idx]);
	daos_csummer_free_ic(csum_ctx->dct_csummer, &csum_ctx->dct_sv_ic_bad);
	for (ci_idx = 0; ci_idx < DVT_FAKE_RECX_COUNT; ci_idx++)
		daos_csummer_free_ic(csum_ctx->dct_csummer, &csum_ctx->dct_recx_ics_bad[ci_idx]);
	for (oid_idx = 0; oid_idx < DVT_FAKE_PART_OID_COUNT; oid_idx++) {
		for (ci_idx = 0; ci_idx < DVT_FAKE_PART_RECX_COUNT; ci_idx++)
			daos_csummer_free_ic(csum_ctx->dct_csummer,
					     &csum_ctx->dct_part_ics[oid_idx][ci_idx]);
	}
	for (oid_idx = 0; oid_idx < DVT_FAKE_MINOR_OID_COUNT; oid_idx++) {
		for (ci_idx = 0; ci_idx < DVT_FAKE_MINOR_WRITE_COUNT; ci_idx++)
			daos_csummer_free_ic(csum_ctx->dct_csummer,
					     &csum_ctx->dct_minor_ics[oid_idx][ci_idx]);
	}
	daos_csummer_destroy(&csum_ctx->dct_csummer);

	vos_cont_destroy(tctx->dvt_poh, csum_ctx->dct_cont_uuid);

	D_FREE(csum_ctx);
}

/*
 * -----------------------------------------------
 * Execute
 * -----------------------------------------------
 */
int main(int argc, char *argv[])
{
	struct ddb_test_driver_arguments	args = {0};
	int					rc;

	rc = ddb_init();
	if (rc != 0)
		return -rc;

	rc = ddb_test_driver_arguments_parse(argc, argv, &args);
	if (rc != 0) {
		printf("Usage: ddb_tests [-c|--create_vos] [-f|--filter <test>] "
		       "[-s|--suites <a-g letters>]\n");
		ddb_fini();
		return 1;
	}

	setup_global_arrays();

	if (args.dtda_create_vos_file) {
		rc = create_test_vos_file();
		goto done;
	}

#define RUN_TEST_SUIT(c, func)                                                                     \
	do {                                                                                       \
		if (char_in_tests(c, args.dtda_suites, ARRAY_SIZE(args.dtda_suites)))              \
			rc += func();                                                              \
	} while (0)

	RUN_TEST_SUIT('a', ddb_parse_tests_run);
	RUN_TEST_SUIT('b', ddb_vos_tests_run);
	RUN_TEST_SUIT('c', ddb_commands_tests_run);
	RUN_TEST_SUIT('d', ddb_commands_print_tests_run);
	RUN_TEST_SUIT('e', ddb_path_tests_run);
	RUN_TEST_SUIT('f', ddb_wal_tests_run);
	RUN_TEST_SUIT('g', ddb_wal_bad_hdr_tests_run);

done:
	ddb_fini();
	if (rc > 0)
		printf("%d test(s) failed!\n", rc);
	else
		printf("All tests successful!\n");
	return rc;
}
