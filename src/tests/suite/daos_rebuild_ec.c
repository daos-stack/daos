/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is for simple tests of rebuild, which does not need to kill the
 * rank, and only used to verify the consistency after different data model
 * rebuild.
 *
 * tests/suite/daos_rebuild_simple.c
 *
 *
 */
#define D_LOGFAC	DD_FAC(tests)

#include "daos_iotest.h"
#include "dfs_test.h"
#include <daos/pool.h>
#include <daos/mgmt.h>
#include <daos/container.h>
#include <daos/event.h>
#include <daos/task.h>

static void
rebuild_ec_internal(void **state, daos_oclass_id_t oclass, int kill_data_nr, int kill_parity_nr)
{
	test_arg_t		*arg = *state;
	daos_obj_id_t		oid;
	struct ioreq		req;
	d_rank_t		kill_ranks[4] = { -1 };
	int			kill_ranks_num = 0;
	d_rank_t		extra_kill_ranks[4] = { -1 };
	int			rc;

	if (oclass == OC_EC_2P1G1)
		test_runnable_or_skip(arg, 4);
	if (oclass == OC_EC_4P2G1)
		test_runnable_or_skip(arg, 8);

	if (svc_nreplicas < 5)
		skip();

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	oid = daos_test_oid_gen(arg->coh, oclass, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/*
	 * Every update type on its own dkeys, all rebuilt by the same failures.
	 * The EC shards rotate with the dkey, so the failed shards hold data
	 * cells of some dkeys and parity cells of the others.
	 */
	write_ec_partial(&req, PARTIAL_UPDATE, 0);
	write_ec_full(&req, FULL_UPDATE, 0);
	write_ec_full_partial(&req, FULL_PARTIAL_UPDATE, 0);
	write_ec_partial_full(&req, PARTIAL_FULL_UPDATE, 0);

	get_killing_rank_by_oid(arg, oid, kill_data_nr, kill_parity_nr,
				kill_ranks, &kill_ranks_num);

	/*
	 * Kill the engines for the first failure, to cover the rebuild and the
	 * reintegration with in-flight IO after a real engine crash/restart.
	 */
	rebuild_pools_ranks(&arg, 1, kill_ranks, kill_ranks_num, true);

	arg->rebuild_cb = reintegrate_inflight_io;
	arg->rebuild_cb_arg = &oid;
	reintegrate_pools_ranks(&arg, 1, kill_ranks, kill_ranks_num, true);

	arg->rebuild_cb = NULL;
	arg->rebuild_cb_arg = NULL;
	ioreq_fini(&req);

	/*
	 * let's exclude extra data node to verify parity is correct. No crash
	 * is needed here, exclude/reintegrate is much faster than kill/restart.
	 */
	if (oclass == OC_EC_2P1G1) {
		get_killing_rank_by_oid(arg, oid, 1, 0, extra_kill_ranks, NULL);
		rebuild_pools_ranks(&arg, 1, &extra_kill_ranks[0], 1, false);
	} else { /* oclass OC_EC_4P2G1 */
		get_killing_rank_by_oid(arg, oid, 2, 0, extra_kill_ranks, NULL);
		rebuild_pools_ranks(&arg, 1, &extra_kill_ranks[0], 2, false);
	}

	if (oclass == OC_EC_2P1G1)
		reintegrate_pools_ranks(&arg, 1, &extra_kill_ranks[0], 1, false);
	else /* oclass OC_EC_4P2G1 */
		reintegrate_pools_ranks(&arg, 1, &extra_kill_ranks[0], 2, false);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	verify_ec_partial(&req, PARTIAL_UPDATE, 0);
	verify_ec_full(&req, FULL_UPDATE, 0);
	verify_ec_full_partial(&req, FULL_PARTIAL_UPDATE, 0);
	verify_ec_full(&req, PARTIAL_FULL_UPDATE, 0);

	ioreq_fini(&req);

	rc = daos_obj_verify(arg->coh, oid, DAOS_EPOCH_MAX);
	assert_success(rc);
}

#define CELL_SIZE	DAOS_EC_CELL_DEF

static void
rebuild_mixed_stripes(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*data;
	char		*verify_data;
	daos_recx_t	recxs[5];
	d_rank_t	rank = 0;
	int		size = 8 * CELL_SIZE + 10000;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 7);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	recxs[0].rx_idx = 0;		/* full stripe */
	recxs[0].rx_nr = 4 * CELL_SIZE;

	recxs[1].rx_idx = 5 * CELL_SIZE; /* partial stripe */
	recxs[1].rx_nr = 2000;

	recxs[2].rx_idx = 8 * CELL_SIZE;	/* full stripe */
	recxs[2].rx_nr = 4 * CELL_SIZE;

	recxs[3].rx_idx = 12 * CELL_SIZE;	/* partial stripe */
	recxs[3].rx_nr = 5000;

	recxs[4].rx_idx = 16 * CELL_SIZE - 3000;	/* partial stripe */
	recxs[4].rx_nr = 3000;

	data = (char *)malloc(size);
	verify_data = (char *)malloc(size);
	make_buffer(data, 'a', size);
	make_buffer(verify_data, 'a', size);

	req.iod_type = DAOS_IOD_ARRAY;
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, recxs, 5,
		     data, size, &req);

	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_pools_ranks(&arg, 1, &rank, 1, false);

	memset(data, 0, size);
	lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, recxs, 5,
		     data, size, &req);
	assert_memory_equal(data, verify_data, size);

	free(data);
	free(verify_data);
	ioreq_fini(&req);

	reintegrate_pools_ranks(&arg, 1, &rank, 1, false);
}

static void
rebuild_ec_multi_stripes(void **state)
{
#define TEST_STRIPE_NR	(2)
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*whole_data;
	char		*data[TEST_STRIPE_NR];
	char		*verify_data[TEST_STRIPE_NR];
	daos_recx_t	recxs[2 * TEST_STRIPE_NR];
	d_rank_t	rank = 0;
	uint64_t	start;
	uint16_t	fail_shards[2];
	int		i, size = 8 * CELL_SIZE;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 7);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	for (i = 0; i < TEST_STRIPE_NR; i++) {
		start = i * 4 * CELL_SIZE;
		recxs[0].rx_idx = start;
		recxs[0].rx_nr = 4 * CELL_SIZE;
		recxs[1].rx_idx = start + 80 * CELL_SIZE;
		recxs[1].rx_nr = 4 * CELL_SIZE;

		data[i] = (char *)malloc(size);
		verify_data[i] = (char *)malloc(size);
		make_buffer(data[i], 'a' + i, size);
		make_buffer(verify_data[i], 'a' + i, size);

		req.iod_type = DAOS_IOD_ARRAY;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, recxs, 2, data[i], size, &req);
		free(data[i]);
	}

	ioreq_fini(&req);

	/* test EC degraded fetch and verify data */
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	fail_shards[0] = 1;
	fail_shards[1] = 0;
	daos_fail_value_set(daos_shard_fail_value(fail_shards, 2));
	daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	for (i = 0; i < TEST_STRIPE_NR; i++) {
		start = i * 4 * CELL_SIZE;
		recxs[i * 2].rx_idx = start;
		recxs[i * 2].rx_nr = 4 * CELL_SIZE;
		recxs[i * 2 + 1].rx_idx = start + 80 * CELL_SIZE;
		recxs[i * 2 + 1].rx_nr = 4 * CELL_SIZE;
	}

	whole_data  = (char *)malloc(size * TEST_STRIPE_NR);
	memset(whole_data, 0, size * TEST_STRIPE_NR);
	lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, recxs, 2 * TEST_STRIPE_NR,
		     whole_data, size * TEST_STRIPE_NR, &req);

	for (i = 0; i < TEST_STRIPE_NR; i++) {
		data[i] = whole_data + size * i;
		assert_memory_equal(data[i], verify_data[i], size);
	}
	free(whole_data);
	daos_fail_value_set(0);
	daos_fail_loc_set(0);
	ioreq_fini(&req);

	/* test fetch after EC rebuild and verify data */
	rank = get_rank_by_oid_shard(arg, oid, 0);
	rebuild_pools_ranks(&arg, 1, &rank, 1, false);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < TEST_STRIPE_NR; i++) {
		start = i * 4 * CELL_SIZE;
		recxs[0].rx_idx = start;
		recxs[0].rx_nr = 4 * CELL_SIZE;
		recxs[1].rx_idx = start + 80 * CELL_SIZE;
		recxs[1].rx_nr = 4 * CELL_SIZE;

		data[i] = (char *)malloc(size);
		memset(data[i], 0, size);
		lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, recxs, 2, data[i], size, &req);
		assert_memory_equal(data[i], verify_data[i], size);
		free(data[i]);
		free(verify_data[i]);
	}

	ioreq_fini(&req);
	reintegrate_pools_ranks(&arg, 1, &rank, 1, false);
}

int
rebuild_ec_setup_cell(void **state, int number, uint32_t rf, uint32_t cell_sz)
{
	test_arg_t	*arg;
	daos_prop_t	*props = NULL;
	int		rc;

	save_group_state(state);
	rc = test_setup(state, SETUP_POOL_CONNECT, true,
			REBUILD_POOL_SIZE, number, NULL);
	if (rc) {
		print_message("It can not create the pool with %d ranks"
			      " probably due to not enough ranks %d\n",
			      number, rc);
		return rc;
	}

	arg = *state;
	/* sustain 2 failure here */
	props                          = daos_prop_alloc(cell_sz ? 4 : 3);
	props->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	props->dpp_entries[0].dpe_val = rf;
	props->dpp_entries[1].dpe_type = DAOS_PROP_CO_CSUM;
	props->dpp_entries[1].dpe_val = DAOS_PROP_CO_CSUM_CRC32;
	props->dpp_entries[2].dpe_type = DAOS_PROP_CO_CSUM_SERVER_VERIFY;
	props->dpp_entries[2].dpe_val = DAOS_PROP_CO_CSUM_SV_ON;
	if (cell_sz) {
		props->dpp_entries[3].dpe_type = DAOS_PROP_CO_EC_CELL_SZ;
		props->dpp_entries[3].dpe_val  = cell_sz;
	}

	while (!rc && arg->setup_state != SETUP_CONT_CONNECT)
		rc = test_setup_next_step((void **)&arg, NULL, NULL, props);
	assert_success(rc);
	daos_prop_free(props);

	if (dt_obj_class != DAOS_OC_UNKNOWN)
		arg->obj_class = dt_obj_class;
	else
		arg->obj_class = DAOS_OC_R3S_SPEC_RANK;

	return rc;
}

static int
rebuild_ec_setup(void **state, int number, uint32_t rf)
{
	return rebuild_ec_setup_cell(state, number, rf, 0);
}

static int
rebuild_ec_8nodes_rf1_setup(void **state)
{
	return rebuild_ec_setup(state, 8, DAOS_PROP_CO_REDUN_RF1);
}

static int
rebuild_ec_8nodes_setup(void **state)
{
	return rebuild_ec_setup(state, 8, DAOS_PROP_CO_REDUN_RF2);
}

static int
rebuild_ec_6nodes_setup(void **state)
{
	return rebuild_ec_setup(state, 6, DAOS_PROP_CO_REDUN_RF2);
}

static void
rebuild_fail_data(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_internal(state, OC_EC_2P1G1, 1, 0);
	print_message("END %s\n", __FUNCTION__);
}

static void
rebuild_fail_parity(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_internal(state, OC_EC_2P1G1, 0, 1);
	print_message("END %s\n", __FUNCTION__);
}

static void
rebuild2p_fail_data(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_internal(state, OC_EC_4P2G1, 1, 0);
	print_message("END %s\n", __FUNCTION__);
}

static void
rebuild2p_fail_2parity(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_internal(state, OC_EC_4P2G1, 0, 2);
	print_message("END %s\n", __FUNCTION__);
}

/*
 * dfs io with EC shards failing: several combinations of failed shards are
 * covered by one rebuild (two for the sequential failures). Small files are
 * created until, for some rank(s), every combination has a file with exactly
 * those shards on the rank(s); the other files are rebuilt along with them.
 */
#define RDF_SHARD_NR  6 /* OC_EC_4P2G1 */
#define RDF_FILE_STEP 32
#define RDF_FILE_MAX  512
#define RDF_RANK_MAX  64
#define RDF_PART_MAX  60

struct rdf_combo {
	int rc_shards[2]; /* failed shards of the layout, the second is -1 if only one fails */
};

struct rdf_file {
	dfs_obj_t *rf_obj;
	d_rank_t   rf_ranks[RDF_SHARD_NR];
};

struct rdf_io {
	uint32_t    ri_cell_size; /* 0: default */
	daos_size_t ri_chunk_size;
	daos_size_t ri_full_size; /* full stripe write at offset 0 */
	daos_size_t ri_part_size; /* partial stripe writes */
	int         ri_part_nr;
	daos_off_t  ri_part_offs[RDF_PART_MAX];
};

/* the io of dfs_ec_rebuild_io() */
static void
rdf_io_init(struct rdf_io *io)
{
	int i;

	io->ri_cell_size  = 1 << 15;
	io->ri_chunk_size = 32 * 1024 * 4;
	io->ri_full_size  = 32 * 1024 * 32;
	io->ri_part_size  = 32 * 1024 * 2;
	io->ri_part_nr    = 10;
	for (i = 0; i < io->ri_part_nr; i++)
		io->ri_part_offs[i] = io->ri_full_size + i * 100 * 1024;
}

/* full stripes, then small updates at the start and across the end of a cell */
static void
rdf_io_init_seq(struct rdf_io *io)
{
	int i;

	io->ri_cell_size  = 0;
	io->ri_chunk_size = 16 * CELL_SIZE;
	io->ri_full_size  = 16 * CELL_SIZE;
	io->ri_part_size  = 32;
	io->ri_part_nr    = 60;
	for (i = 0; i < io->ri_part_nr / 2; i++) {
		io->ri_part_offs[2 * i]     = (i + 20) * 4 * CELL_SIZE;
		io->ri_part_offs[2 * i + 1] = io->ri_part_offs[2 * i] + CELL_SIZE - 10;
	}
}

/* every file has its own data */
static void
rdf_file_data(const char *base, char *buf, daos_size_t size, int f)
{
	daos_size_t off = ((daos_size_t)f * 4099) % size;

	memcpy(buf, base + off, size - off);
	memcpy(buf + size - off, base, off);
}

/* does file @file have the shards of @combo on @ranks, in this order if @ordered */
static bool
rdf_file_match(struct rdf_file *file, struct rdf_combo *combo, d_rank_t *ranks, bool ordered)
{
	d_rank_t r0 = file->rf_ranks[combo->rc_shards[0]];
	d_rank_t r1;

	if (combo->rc_shards[1] < 0)
		return r0 == ranks[0];

	r1 = file->rf_ranks[combo->rc_shards[1]];
	if (r0 == ranks[0] && r1 == ranks[1])
		return true;
	return !ordered && r0 == ranks[1] && r1 == ranks[0];
}

/* the first file matching @combo, -1 if none */
static int
rdf_combo_file(struct rdf_file *files, int file_nr, struct rdf_combo *combo, d_rank_t *ranks,
	       bool ordered)
{
	int f;

	for (f = 0; f < file_nr; f++)
		if (rdf_file_match(&files[f], combo, ranks, ordered))
			return f;
	return -1;
}

/* find rank(s) such that every combination has a matching file */
static bool
rdf_pick_ranks(struct rdf_file *files, int file_nr, struct rdf_combo *combos, int combo_nr,
	       bool ordered, d_rank_t *ranks)
{
	d_rank_t all[RDF_RANK_MAX];
	int      all_nr  = 0;
	int      rank_nr = combos[0].rc_shards[1] < 0 ? 1 : 2;
	int      f, s, i, j, c;

	for (f = 0; f < file_nr; f++) {
		for (s = 0; s < RDF_SHARD_NR; s++) {
			for (i = 0; i < all_nr; i++)
				if (all[i] == files[f].rf_ranks[s])
					break;
			if (i == all_nr && all_nr < RDF_RANK_MAX)
				all[all_nr++] = files[f].rf_ranks[s];
		}
	}

	for (i = 0; i < all_nr; i++) {
		ranks[0] = all[i];
		for (j = 0; j < (rank_nr == 1 ? 1 : all_nr); j++) {
			if (rank_nr == 2 && j == i)
				continue;
			ranks[1] = all[j];
			for (c = 0; c < combo_nr; c++)
				if (rdf_combo_file(files, file_nr, &combos[c], ranks, ordered) < 0)
					break;
			if (c == combo_nr)
				return true;
		}
	}
	return false;
}

static void
rdf_file_create(test_arg_t *arg, dfs_t *dfs_mt, struct rdf_io *io, const char *base, char *buf,
		int f, struct rdf_file *file)
{
	struct daos_obj_layout *layout;
	char                    filename[32];
	daos_obj_id_t           oid;
	d_sg_list_t             sgl;
	d_iov_t                 iov;
	int                     i;
	int                     rc;

	snprintf(filename, sizeof(filename), "rebuild_file_%d", f);
	rc = dfs_open(dfs_mt, NULL, filename, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT,
		      OC_EC_4P2G1, io->ri_chunk_size, NULL, &file->rf_obj);
	assert_int_equal(rc, 0);

	rdf_file_data(base, buf, io->ri_full_size, f);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	d_iov_set(&iov, buf, io->ri_full_size);
	rc = dfs_write(dfs_mt, file->rf_obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	d_iov_set(&iov, buf, io->ri_part_size);
	for (i = 0; i < io->ri_part_nr; i++) {
		rc = dfs_write(dfs_mt, file->rf_obj, &sgl, io->ri_part_offs[i], NULL);
		assert_int_equal(rc, 0);
	}

	rc = dfs_obj2id(file->rf_obj, &oid);
	assert_int_equal(rc, 0);
	rc = daos_obj_layout_get(arg->coh, oid, &layout);
	assert_rc_equal(rc, 0);
	assert_int_equal(layout->ol_nr, 1);
	assert_int_equal(layout->ol_shards[0]->os_replica_nr, RDF_SHARD_NR);
	for (i = 0; i < RDF_SHARD_NR; i++)
		file->rf_ranks[i] = layout->ol_shards[0]->os_shard_loc[i].sd_rank;
	daos_obj_layout_free(layout);
}

/* returns the number of files with wrong data */
static int
rdf_verify(dfs_t *dfs_mt, struct rdf_io *io, struct rdf_file *files, int file_nr, const char *base,
	   char *buf, char *vbuf, const char *stage)
{
	d_sg_list_t sgl;
	d_iov_t     iov;
	daos_size_t fetch_size;
	bool        file_bad;
	int         bad = 0;
	int         f, i;
	int         rc;

	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	for (f = 0; f < file_nr; f++) {
		file_bad = false;
		rdf_file_data(base, vbuf, io->ri_full_size, f);

		d_iov_set(&iov, buf, io->ri_full_size);
		memset(buf, 0, io->ri_full_size);
		fetch_size = 0;
		rc         = dfs_read(dfs_mt, files[f].rf_obj, &sgl, 0, &fetch_size, NULL);
		if (rc != 0 || fetch_size != io->ri_full_size ||
		    memcmp(buf, vbuf, io->ri_full_size) != 0) {
			print_message("%s: file %d full stripes: rc %d, size " DF_U64 "%s\n", stage,
				      f, rc, fetch_size, rc == 0 ? ", wrong data" : "");
			file_bad = true;
		}

		d_iov_set(&iov, buf, io->ri_part_size);
		for (i = 0; i < io->ri_part_nr; i++) {
			memset(buf, 0, io->ri_part_size);
			fetch_size = 0;
			rc         = dfs_read(dfs_mt, files[f].rf_obj, &sgl, io->ri_part_offs[i],
					      &fetch_size, NULL);
			if (rc != 0 || fetch_size != io->ri_part_size ||
			    memcmp(buf, vbuf, io->ri_part_size) != 0) {
				print_message(
				    "%s: file %d partial update %d: rc %d, size " DF_U64 "%s\n",
				    stage, f, i, rc, fetch_size, rc == 0 ? ", wrong data" : "");
				file_bad = true;
			}
		}

		if (file_bad) {
			print_message("%s: file %d is on ranks %u %u %u %u %u %u\n", stage, f,
				      files[f].rf_ranks[0], files[f].rf_ranks[1],
				      files[f].rf_ranks[2], files[f].rf_ranks[3],
				      files[f].rf_ranks[4], files[f].rf_ranks[5]);
			bad++;
		}
	}
	print_message("%s: %d of %d files are wrong\n", stage, bad, file_nr);
	return bad;
}

/*
 * Fail the shards of every combination of @combos by excluding one or two
 * ranks, together or one after the other if @seq, and verify all the files.
 */
static void
dfs_ec_rebuild_combos(void **state, struct rdf_combo *combos, int combo_nr, bool seq)
{
	test_arg_t      *arg  = *state;
	dfs_attr_t       attr = {};
	struct rdf_io    io   = {};
	struct rdf_file *files;
	dfs_t           *dfs_mt;
	daos_handle_t    co_hdl;
	uuid_t           co_uuid;
	char             str[37];
	d_rank_t         ranks[2] = {-1, -1};
	int              rank_nr  = combos[0].rc_shards[1] < 0 ? 1 : 2;
	int              file_nr  = 0;
	int              prop_nr  = 0;
	int              bad      = 0;
	char            *base;
	char            *buf;
	char            *vbuf;
	int              c, f, i;
	int              rc;

	if (seq)
		rdf_io_init_seq(&io);
	else
		rdf_io_init(&io);

	attr.da_props = daos_prop_alloc(3);
	assert_non_null(attr.da_props);
	attr.da_props->dpp_entries[prop_nr].dpe_type  = DAOS_PROP_CO_REDUN_LVL;
	attr.da_props->dpp_entries[prop_nr++].dpe_val = DAOS_PROP_CO_REDUN_RANK;
	attr.da_props->dpp_entries[prop_nr].dpe_type  = DAOS_PROP_CO_REDUN_FAC;
	attr.da_props->dpp_entries[prop_nr++].dpe_val = DAOS_PROP_CO_REDUN_RF2;
	if (io.ri_cell_size != 0) {
		attr.da_props->dpp_entries[prop_nr].dpe_type  = DAOS_PROP_CO_EC_CELL_SZ;
		attr.da_props->dpp_entries[prop_nr++].dpe_val = io.ri_cell_size;
	}
	attr.da_props->dpp_nr = prop_nr;

	rc = dfs_cont_create(arg->pool.poh, &co_uuid, &attr, &co_hdl, &dfs_mt);
	daos_prop_free(attr.da_props);
	assert_int_equal(rc, 0);
	print_message("Created DFS Container " DF_UUIDF "\n", DP_UUID(co_uuid));

	D_ALLOC_ARRAY(files, RDF_FILE_MAX);
	D_ALLOC(base, io.ri_full_size);
	D_ALLOC(buf, io.ri_full_size);
	D_ALLOC(vbuf, io.ri_full_size);
	assert_non_null(files);
	assert_non_null(base);
	assert_non_null(buf);
	assert_non_null(vbuf);
	dts_buf_render(base, io.ri_full_size);

	do {
		assert_true(file_nr + RDF_FILE_STEP <= RDF_FILE_MAX);
		for (i = 0; i < RDF_FILE_STEP; i++, file_nr++)
			rdf_file_create(arg, dfs_mt, &io, base, buf, file_nr, &files[file_nr]);
	} while (!rdf_pick_ranks(files, file_nr, combos, combo_nr, seq, ranks));

	for (c = 0; c < combo_nr; c++) {
		f = rdf_combo_file(files, file_nr, &combos[c], ranks, seq);
		if (rank_nr == 1)
			print_message("shard %d fails: file %d of %d, rank %u\n",
				      combos[c].rc_shards[0], f, file_nr, ranks[0]);
		else
			print_message("shards %d, %d fail: file %d of %d, ranks %u, %u\n",
				      combos[c].rc_shards[0], combos[c].rc_shards[1], f, file_nr,
				      files[f].rf_ranks[combos[c].rc_shards[0]],
				      files[f].rf_ranks[combos[c].rc_shards[1]]);
	}

	if (seq) {
		for (i = 0; i < rank_nr; i++) {
			rebuild_pools_ranks(&arg, 1, &ranks[i], 1, false);
			daos_cont_status_clear(co_hdl, NULL);
			snprintf(str, sizeof(str), "after exclude rank %u", ranks[i]);
			bad += rdf_verify(dfs_mt, &io, files, file_nr, base, buf, vbuf, str);
		}
	} else {
		rebuild_pools_ranks(&arg, 1, ranks, rank_nr, false);
		daos_cont_status_clear(co_hdl, NULL);
		bad = rdf_verify(dfs_mt, &io, files, file_nr, base, buf, vbuf, "after exclude");
	}

	for (f = 0; f < file_nr; f++) {
		rc = dfs_release(files[f].rf_obj);
		assert_int_equal(rc, 0);
	}
	D_FREE(files);
	D_FREE(base);
	D_FREE(buf);
	D_FREE(vbuf);

	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(co_hdl, NULL);
	assert_rc_equal(rc, 0);
	uuid_unparse(co_uuid, str);
	rc = daos_cont_destroy(arg->pool.poh, str, 1, NULL);
	assert_rc_equal(rc, 0);

	assert_int_equal(bad, 0);
}

static void
rebuild_dfs_fail_data(void **state)
{
	struct rdf_combo combos[] = {{{0, -1}}, {{1, -1}}, {{3, -1}}};

	print_message("BEGIN %s\n", __FUNCTION__);
	dfs_ec_rebuild_combos(state, combos, ARRAY_SIZE(combos), false);
}

static void
rebuild_dfs_fail_2data(void **state)
{
	struct rdf_combo combos[] = {{{0, 1}}, {{0, 2}}, {{0, 3}}, {{1, 2}}, {{1, 3}}, {{2, 3}}};

	print_message("BEGIN %s\n", __FUNCTION__);
	dfs_ec_rebuild_combos(state, combos, ARRAY_SIZE(combos), false);
}

static void
rebuild_dfs_fail_data_parity(void **state)
{
	struct rdf_combo combos[] = {{{0, 5}}, {{3, 5}}, {{2, 5}}, {{0, 4}}, {{2, 4}}, {{3, 4}}};

	print_message("BEGIN %s\n", __FUNCTION__);
	dfs_ec_rebuild_combos(state, combos, ARRAY_SIZE(combos), false);
}

/* the first shard of a combination fails first */
static void
rebuild_dfs_fail_seq(void **state)
{
	struct rdf_combo combos[] = {{{0, 1}}, {{1, 2}}, {{2, 3}}, {{0, 3}},
				     {{0, 4}}, {{3, 5}}, {{4, 5}}};

	print_message("BEGIN %s\n", __FUNCTION__);
	dfs_ec_rebuild_combos(state, combos, ARRAY_SIZE(combos), true);
}

static void
rebuild_multiple_group_ec_object(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*data;
	char		*verify_data;
	int		i;
	char		dkey[32];
	daos_recx_t	recx;
	d_rank_t	rank = 0;
	uint32_t	tgt_idx;
	daos_iod_t	iod;
	d_iov_t		sg_iov;
	d_sg_list_t	sgl;
	int		size = 4 * CELL_SIZE;
	int		rc;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 8);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P1G8, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data = (char *)malloc(size);
	verify_data = (char *)malloc(size);
	make_buffer(data, 'a', size);
	make_buffer(verify_data, 'a', size);

	d_iov_set(&sg_iov, data, size);
	sgl.sg_nr	= 1;
	sgl.sg_nr_out	= 0;
	sgl.sg_iovs	= &sg_iov;
	d_iov_set(&iod.iod_name, "a_key_single", strlen("a_key_single"));
	iod.iod_nr	= 1;
	iod.iod_size	= size;
	iod.iod_recxs	= NULL;
	iod.iod_type	= DAOS_IOD_SINGLE;

	for (i = 0; i < 30; i++) {
		daos_key_t	dkey_iov;

		sprintf(dkey, "d_key_%d", i);

		recx.rx_idx = 0;	/* full stripe */
		recx.rx_nr = size;
		insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, size, &req);

		d_iov_set(&dkey_iov, dkey, strlen(dkey));
		rc = daos_obj_update(req.oh, DAOS_TX_NONE, 0, &dkey_iov, 1, &iod, &sgl, NULL);
		assert_rc_equal(rc, 0);
	}

	rank = get_rank_by_oid_shard(arg, oid, 17);
	tgt_idx = get_tgt_idx_by_oid_shard(arg, oid, 17);
	rebuild_single_pool_target(arg, rank, tgt_idx, false);

	for (i = 0; i < 30; i++) {
		daos_key_t	dkey_iov;

		sprintf(dkey, "d_key_%d", i);

		recx.rx_idx = 0;	/* full stripe */
		recx.rx_nr = size;
		memset(data, 0, size);
		lookup_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, size, &req);
		assert_memory_equal(data, verify_data, size);

		d_iov_set(&dkey_iov, dkey, strlen(dkey));
		d_iov_set(&sg_iov, data, size);
		sgl.sg_nr	= 1;
		sgl.sg_nr_out	= 0;
		sgl.sg_iovs	= &sg_iov;
		d_iov_set(&iod.iod_name, "a_key_single", strlen("a_key_single"));
		iod.iod_nr	= 1;
		iod.iod_size	= size;
		iod.iod_recxs	= NULL;
		iod.iod_type	= DAOS_IOD_SINGLE;

		rc = daos_obj_fetch(req.oh, DAOS_TX_NONE, 0, &dkey_iov, 1, &iod, &sgl, NULL, NULL);
		assert_rc_equal(rc, 0);
		assert_memory_equal(data, verify_data, size);
	}

	ioreq_fini(&req);

	free(data);
	free(verify_data);
}

static int
enumerate_cb(void *data)
{
	test_arg_t	*arg = data;
	struct ioreq	*req = arg->rebuild_cb_arg;
	daos_anchor_t	anchor = { 0 };
	int		total = 0;
	char		buf[512];
	daos_size_t	buf_len = 512;
	int		rc;

	while (!daos_anchor_is_eof(&anchor)) {
		daos_key_desc_t kds[10];
		uint32_t number = 10;

		memset(buf, 0, buf_len);
		rc = enumerate_dkey(DAOS_TX_NONE, &number, kds, &anchor, buf,
				    buf_len, req);
		assert_rc_equal(rc, 0);
		total += number;
		print_message("total %d  number %d\n", total, number);
	}

	assert_int_equal(total, 100);
	return 0;
}

static void
rebuild_ec_dkey_enumeration(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	d_rank_t	rank;
	int		i;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 8);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P1G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 100; i++) {
		char dkey[32];

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		sprintf(dkey, "dkey_%d", i);
		insert_single(dkey, "a_key", 0, "data", strlen("data") + 1,
			      DAOS_TX_NONE, &req);
	}

	rank = get_rank_by_oid_shard(arg, oid, 4);
	arg->rebuild_cb = enumerate_cb;
	arg->rebuild_cb_arg = &req;
	rebuild_single_pool_rank(arg, rank, false);
	ioreq_fini(&req);
}

static void
rebuild_ec_parity_multi_group(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	d_rank_t	rank;
	int		i;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 8);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P1G8, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 100; i++) {
		char dkey[32];

		/* Make dkey on different shards */
		req.iod_type = DAOS_IOD_ARRAY;
		sprintf(dkey, "dkey_%d", i);
		insert_single(dkey, "a_key", 0, "data", strlen("data") + 1,
			      DAOS_TX_NONE, &req);
	}

	rank = get_rank_by_oid_shard(arg, oid, 9);
	rebuild_single_pool_rank(arg, rank, false);

	reintegrate_single_pool_rank(arg, rank, false);
	ioreq_fini(&req);
}

#define SNAP_CNT	20

/*
 * With fault injection, the EC snapshot cases also punch a second akey of the dkey after the
 * epoch of the rebuild: the scans of the rebuild are held, "p_key" is punched, and the scans
 * are released. Only a punch which is committed is reported by the enumeration: the punch
 * asks for its transaction to be committed synchronously, see rebuild_ec_snapshot_punch_cb().
 * The enumeration of each snapshot then gives the akey with its extents, which are alive
 * there, and with its next punch. The extents are those of the shard which was asked, of a
 * parity shard maybe: they have to be converted to extents of the object and filtered for the
 * shard which is rebuilt, as those of an akey without a punch are. They were handed on as they
 * came, and the engine which migrated them left on an assertion
 * (mrone_recx_daos_vos_internal(), an extent longer than a cell), as did the engines which
 * took over (DAOS-20285).
 */
#if FAULT_INJECTION
static const bool res_punch = true;
#else
static const bool res_punch = false;
#endif

static struct ioreq *res_req;
static int           res_clear_rc;

/*
 * The rebuild is in progress with its scans held: nothing is enumerated before the punch.
 *
 * The punch has to be after the epoch of the rebuild. The leader takes that epoch from the
 * reply of the scan request which it sends to the engines (rebuild_scan_broadcast()), and only
 * then starts to check the status of the rebuild (rebuild_leader_status_check()), which is
 * the only place where the seconds of the rebuild are counted: a pool query which reports the
 * rebuild in progress with seconds says that the rebuild has its epoch. The scans cannot go
 * on meanwhile, they are held. This holds for what the case does: a pool which it created,
 * one exclusion, no change of the leader and no retry of the rebuild. Without a tracker of
 * the rebuild a query can report the state of an earlier rebuild of the pool, or the seconds
 * can be those of a cleanup. The poll is bounded: 150 times, 2 seconds apart.
 *
 * The punch asks for its transaction to be committed synchronously (DAOS_DTX_COMMIT_SYNC).
 * That is a request: if a shard could not commit then, the transaction is committed later
 * and the punch returns success all the same. The source of the enumeration may then not
 * report the punch, and the case passes without the extents having come with a punch: it
 * cannot fail wrongly.
 *
 * Whatever fails, the fail_loc of the client and the one of the engines are cleared first:
 * with the scans held the rebuild does not end, and the caller waits for it. An error is
 * asserted here for the same reason.
 */
static int
rebuild_ec_snapshot_punch_cb(void *data)
{
	test_arg_t *arg      = data;
	int         punch_rc = -DER_TIMEDOUT;
	int         clear_rc;
	d_iov_t     dkey;
	d_iov_t     akey;
	int         i;
	int         rc;

	for (i = 0; i <= 150; i++) {
		daos_pool_info_t pinfo = {.pi_bits = DPI_REBUILD_STATUS};

		rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
		if (rc == 0 && pinfo.pi_rebuild_st.rs_state == DRS_IN_PROGRESS &&
		    pinfo.pi_rebuild_st.rs_errno == 0 && pinfo.pi_rebuild_st.rs_seconds > 0) {
			print_message("the rebuild has its epoch: version %u, %u seconds\n",
				      pinfo.pi_rebuild_st.rs_version,
				      pinfo.pi_rebuild_st.rs_seconds);
			punch_rc = 0;
			break;
		}
		if (i == 150)
			print_message("the rebuild did not get its epoch: " DF_RC
				      ", state %d, " DF_RC "\n",
				      DP_RC(rc), pinfo.pi_rebuild_st.rs_state,
				      DP_RC(pinfo.pi_rebuild_st.rs_errno));
		else
			sleep(2);
	}

	if (punch_rc == 0) {
		print_message("punch p_key while the scans of the rebuild are held\n");
		d_iov_set(&dkey, "d_key", strlen("d_key"));
		d_iov_set(&akey, "p_key", strlen("p_key"));
		daos_fail_loc_set(DAOS_DTX_COMMIT_SYNC | DAOS_FAIL_ALWAYS);
		punch_rc =
		    daos_obj_punch_akeys(res_req->oh, DAOS_TX_NONE, 0, &dkey, 1, &akey, NULL);
		daos_fail_loc_set(0);
	}
	clear_rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	print_message("the punch: " DF_RC ", the scans are released: " DF_RC "\n", DP_RC(punch_rc),
		      DP_RC(clear_rc));
	res_clear_rc = punch_rc != 0 ? punch_rc : clear_rc;
	assert_rc_equal(punch_rc, 0);
	assert_rc_equal(clear_rc, 0);
	return 0;
}

static void
rebuild_ec_snapshot(void **state, daos_oclass_id_t oclass, int shard)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	daos_epoch_t	snap_epoch[SNAP_CNT];
	daos_size_t	data_size;
	daos_size_t      p_size;
	d_rank_t	rank;
	char		*data;
	char		*verify_data;
	char            *p_data;
	int              shard_nr;
	int		rc;
	int		i;

	test_runnable_or_skip(arg, 6);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	oid = daos_test_oid_gen(arg->coh, oclass, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data_size = ec_data_nr_get(oid) * (uint64_t)CELL_SIZE + 1000;
	data = (char *)malloc(data_size);
	assert_true(data != NULL);
	verify_data = (char *)malloc(data_size);
	assert_true(verify_data != NULL);
	/* Several stripes in one extent: on a shard, cells which follow each other. */
	p_size = 3 * ec_data_nr_get(oid) * (uint64_t)CELL_SIZE + 1000;
	p_data = (char *)malloc(p_size);
	assert_true(p_data != NULL);

	for (i = 0; i < SNAP_CNT; i++) {
		daos_recx_t recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = data_size;
		recx.rx_idx = 0;
		memset(data, 'a' + i, data_size);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, data_size, &req);
		recx.rx_nr = p_size;
		memset(p_data, 'A' + i, p_size);
		insert_recxs("d_key", "p_key", 1, DAOS_TX_NONE, &recx, 1, p_data, p_size, &req);
		daos_cont_create_snap(arg->coh, &snap_epoch[i], NULL, NULL);
	}

	rank = get_rank_by_oid_shard(arg, oid, shard);
	if (res_punch) {
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
					   DAOS_REBUILD_TGT_SCAN_HANG | DAOS_FAIL_ALWAYS, 0, NULL);
		assert_rc_equal(rc, 0);
		res_req         = &req;
		res_clear_rc    = -DER_UNINIT;
		arg->rebuild_cb = rebuild_ec_snapshot_punch_cb;
	}
	rebuild_single_pool_rank(arg, rank, false);
	if (res_punch) {
		arg->rebuild_cb = NULL;
		res_req         = NULL;
		assert_rc_equal(res_clear_rc, 0);
	}

	/*
	 * p_key at each snapshot, below its punch: as it is, and twice without two other
	 * shards, so that the shard which was rebuilt is among those which are read.
	 */
	shard_nr = ec_data_nr_get(oid) + ec_parity_nr_get(oid);
	for (i = 0; i < SNAP_CNT; i++) {
		daos_handle_t		th_open;
		daos_epoch_range_t	epr;

		daos_tx_open_snap(arg->coh, snap_epoch[i], &th_open, NULL);
		memset(verify_data, 'a' + i, data_size);
		ec_verify_parity_data(&req, "d_key", "a_key", 0, data_size,
				      verify_data, th_open, false);
		memset(p_data, 'A' + i, p_size);
		ec_verify_parity_data(&req, "d_key", "p_key", 0, p_size, p_data, th_open, false);
		ec_verify_parity_data_fail2shards(&req, "d_key", "p_key", 0, p_size, p_data,
						  th_open, (shard + 1) % shard_nr,
						  (shard + 2) % shard_nr);
		ec_verify_parity_data_fail2shards(&req, "d_key", "p_key", 0, p_size, p_data,
						  th_open, (shard + 3) % shard_nr,
						  (shard + 4) % shard_nr);
		daos_tx_close(th_open, NULL);

		epr.epr_hi = epr.epr_lo = snap_epoch[i];
		rc = daos_cont_destroy_snap(arg->coh, epr, NULL);
		assert_success(rc);
	}

	/* Now: a_key is as it was written last; p_key is punched, if it was. */
	memset(verify_data, 'a' + SNAP_CNT - 1, data_size);
	ec_verify_parity_data(&req, "d_key", "a_key", 0, data_size, verify_data, DAOS_TX_NONE,
			      false);
	memset(p_data, res_punch ? 0 : 'A' + SNAP_CNT - 1, p_size);
	ec_verify_parity_data(&req, "d_key", "p_key", 0, p_size, p_data, DAOS_TX_NONE, false);

	reintegrate_single_pool_rank(arg, rank, false);
	free(data);
	free(verify_data);
	free(p_data);
	ioreq_fini(&req);
}

static void
rebuild_ec_snapshot_data_shard(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_snapshot(state, OC_EC_4P2G1, 0);
}

static void
rebuild_ec_snapshot_parity_shard(void **state)
{
	print_message("BEGIN %s\n", __FUNCTION__);
	rebuild_ec_snapshot(state, OC_EC_4P2G1, 5);
}

static void
rebuild_ec_parity_overwrite(void **state)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*data;
	daos_recx_t	recx;
	d_rank_t	rank = 0;
	int		i;
	int		stripe_size = 2 * CELL_SIZE;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 8);

	oid = daos_test_oid_gen(arg->coh, OC_EC_2P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data = (char *)malloc(stripe_size);
	make_buffer(data, 'a', stripe_size);

	for (i = 0; i < 5; i++) {
		recx.rx_idx = i * stripe_size;	/* full stripe */
		recx.rx_nr = stripe_size;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, stripe_size, &req);

		recx.rx_idx = i * stripe_size + 1000;
		recx.rx_nr = 1000;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 1000, &req);

		recx.rx_idx = i * stripe_size + CELL_SIZE + 1000;
		recx.rx_nr = 1000;
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 1000, &req);
	}

	rank = get_rank_by_oid_shard(arg, oid, 2);
	rebuild_single_pool_rank(arg, rank, false);

	ioreq_fini(&req);

	free(data);
}

static void
rebuild_ec_then_aggregation(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	d_rank_t	rank;
	int		i;
	char		*data;
	char		*verify_data;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 8);

	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	data = (char *)malloc(CELL_SIZE);
	assert_true(data != NULL);
	verify_data = (char *)malloc(CELL_SIZE);
	assert_true(verify_data != NULL);
	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 11; i++) {
		daos_recx_t recx;

		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = CELL_SIZE;
		recx.rx_idx = i * CELL_SIZE;
		memset(data, 'a' + i, CELL_SIZE);
		insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, CELL_SIZE, &req);
	}

	/* rebuild one data shard */
	rank = get_rank_by_oid_shard(arg, oid, 2);
	rebuild_pools_ranks(&arg, 1, &rank, 1, false);
	print_message("sleep 30 seconds");
	sleep(30);

	/* Trigger EC aggregation */
	daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	trigger_and_wait_ec_aggreation(arg, &oid, 1, NULL, NULL, 0, 0,
				       DAOS_FORCE_EC_AGG);

	for (i = 0; i < 11; i++) {
		daos_off_t offset = i * CELL_SIZE;

		memset(verify_data, 'a' + i, CELL_SIZE);
		ec_verify_parity_data(&req, "d_key", "a_key", offset,
				      (daos_size_t)CELL_SIZE, verify_data,
				      DAOS_TX_NONE, true);
	}
	free(data);
	free(verify_data);
}

static void
rebuild_ec_multiple_shards(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oids[20];
	d_rank_t	rank = 2;
	int		i, j, k;
	char		*data;
	char		*verify_data;
	uint64_t	stripe_size = 4 * CELL_SIZE;
	daos_recx_t	recx;

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 6);

	data = (char *)malloc(stripe_size);
	verify_data = (char *)malloc(stripe_size);
	assert_true(data != NULL);
	assert_true(verify_data != NULL);
	for (i = 0; i < 20; i++)
		oids[i] = daos_test_oid_gen(arg->coh, OC_EC_4P2GX, 0, 0, arg->myrank);

	for (k = 0; k < 3; k++) {
		for (i = 0; i < 20; i++) {
			ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
			memset(data, 'a' + i, stripe_size);
			for (j = 5 * k; j < 5 * (k + 1); j++) {
				req.iod_type = DAOS_IOD_ARRAY;
				recx.rx_nr = stripe_size;
				recx.rx_idx = j * stripe_size;
				insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
					     data, stripe_size, &req);
			}
			ioreq_fini(&req);
		}

		rebuild_pools_ranks(&arg, 1, &rank, 1, false);
		daos_cont_status_clear(arg->coh, NULL);
		print_message("exclude rank %u\n", rank);
		rank++;

		for (i = 0; i < 20; i++) {
			ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
			memset(verify_data, 'a' + i, stripe_size);
			for (j = 5 * k; j < 5 * (k + 1); j++) {
				req.iod_type = DAOS_IOD_ARRAY;
				recx.rx_nr = stripe_size;
				recx.rx_idx = j * stripe_size;
				memset(data, 0, stripe_size);
				lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
					     data, stripe_size, &req);
				assert_memory_equal(verify_data, data, stripe_size);
			}
			ioreq_fini(&req);
		}
	}

	rank = 2;
	for (k = 0; k < 3; k++) {
		reintegrate_pools_ranks(&arg, 1, &rank, 1, false);
		rank++;

		for (i = 0; i < 20; i++) {
			ioreq_init(&req, arg->coh, oids[i], DAOS_IOD_ARRAY, arg);
			memset(verify_data, 'a' + i, stripe_size);
			for (j = 5 * k; j < 5 * (k + 1); j++) {
				req.iod_type = DAOS_IOD_ARRAY;
				recx.rx_nr = stripe_size;
				recx.rx_idx = j * stripe_size;
				memset(data, 0, stripe_size);
				lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
					     data, stripe_size, &req);
				assert_memory_equal(verify_data, data, stripe_size);
			}
			ioreq_fini(&req);
		}
	}

	free(verify_data);
	free(data);
}

static void
rebuild_ec_multiple_failure_tgts(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	d_rank_t	rank;
	int		i;
	daos_recx_t	recx;
	char		dkey[32];
	char		data[20];
	char		v_data[20];

	print_message("BEGIN %s\n", __FUNCTION__);

	test_runnable_or_skip(arg, 6);

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2GX, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 20; i++) {
		sprintf(dkey, "d_key_%d", i);
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = 20;
		recx.rx_idx = 0;
		memset(data, 'a', 20);
		insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 20, &req);
	}
	ioreq_fini(&req);

	arg->no_rebuild = 1;
	rebuild_single_pool_target(arg, 3, 3, false);
	arg->no_rebuild = 0;
	rank = 7;
	rebuild_pools_ranks(&arg, 1, &rank, 1, true);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 20; i++) {
		sprintf(dkey, "d_key_%d", i);
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = 20;
		recx.rx_idx = 0;
		memset(data, 0, 20);
		memset(v_data, 'a', 20);
		lookup_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 20, &req);
		assert_memory_equal(data, v_data, 20);
	}
	ioreq_fini(&req);

	rank = 7;
	reintegrate_pools_ranks(&arg, 1, &rank, 1, true);
	reintegrate_single_pool_target(arg, 3, 3);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	for (i = 0; i < 20; i++) {
		sprintf(dkey, "d_key_%d", i);
		req.iod_type = DAOS_IOD_ARRAY;
		recx.rx_nr = 20;
		recx.rx_idx = 0;
		memset(data, 0, 20);
		memset(v_data, 'a', 20);
		lookup_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1,
			     data, 20, &req);
		assert_memory_equal(data, v_data, 20);
	}
	ioreq_fini(&req);
}

static void
rebuild_ec_parity_overwrite_fail_parity_internal(void **state, int *kill_shards, int nr,
						 bool aggregation)
{
	test_arg_t	*arg = *state;
	daos_obj_id_t	oid;
	struct ioreq	req;
	char		*data;
	char		*verify_data;
	daos_recx_t	recx;
	d_rank_t	data_ranks[4];
	d_rank_t	parity_rank;
	uint64_t	dkey_hash;
	int		shard_idx;
	int		stripe_size = 4 * CELL_SIZE;
	int		i;

	test_runnable_or_skip(arg, 8);

	if (svc_nreplicas < 5)
		skip();

	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	data = (char *)malloc(stripe_size);
	verify_data = (char *)malloc(stripe_size);
	make_buffer(data, 'a', stripe_size);

	recx.rx_idx = 0;	/* full stripe */
	recx.rx_nr = stripe_size;
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	if (aggregation)
		trigger_and_wait_ec_aggreation(arg, &oid, 1, "d_key", "a_key", 0,
					       0, DAOS_FORCE_EC_AGG);
	make_buffer(data, 'b', 1000);
	memcpy(verify_data, data, stripe_size);
	recx.rx_idx = 0;
	recx.rx_nr = 1000;
	insert_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, 1000, &req);

	dkey_hash = d_hash_murmur64((const unsigned char *)"d_key", strlen("d_key"), 5731);

	/* fail parity epoch */
	shard_idx = (dkey_hash % 6 + 5) % 6;
	parity_rank = get_rank_by_oid_shard(arg, oid, shard_idx);
	rebuild_single_pool_rank(arg, parity_rank, true);

	print_message("sleep 60 seconds for aggregation\n");
	sleep(60);

	/* fail data shard */
	for (i = 0; i < nr; i++) {
		shard_idx = (dkey_hash % 6 + kill_shards[i]) % 6;
		data_ranks[i] = get_rank_by_oid_shard(arg, oid, shard_idx);
	}

	rebuild_pools_ranks(&arg, 1, data_ranks, nr, true);
	recx.rx_idx = 0;	/* full stripe */
	recx.rx_nr = stripe_size;
	lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	assert_memory_equal(data, verify_data, stripe_size);

	reintegrate_pools_ranks(&arg, 1, data_ranks, nr, true);
	reintegrate_pools_ranks(&arg, 1, &parity_rank, 1, true);

	lookup_recxs("d_key", "a_key", 1, DAOS_TX_NONE, &recx, 1,
		     data, stripe_size, &req);

	assert_memory_equal(data, verify_data, stripe_size);


	ioreq_fini(&req);
	free(data);
	free(verify_data);
}

static void
rebuild_ec_overwrite_fail_parity_data(void **state)
{
	int kill_shards[2];

	print_message("BEGIN %s\n", __FUNCTION__);
	kill_shards[0] = 0;
	kill_shards[1] = 1;
	rebuild_ec_parity_overwrite_fail_parity_internal(state, kill_shards, 2, false);
}

static void
rebuild_ec_overwrite_fail_parity_data_with_parity(void **state)
{
	int kill_shards[2];

	print_message("BEGIN %s\n", __FUNCTION__);
	kill_shards[0] = 1;
	kill_shards[1] = 2;
	rebuild_ec_parity_overwrite_fail_parity_internal(state, kill_shards, 2, true);
}

static void
rebuild_ec_combined_ops(void **state)
{
	test_arg_t	*arg = *state;
	struct ioreq	req;
	daos_obj_id_t	oid;
	int		rc;

	print_message("BEGIN %s\n", __FUNCTION__);
	test_runnable_or_skip(arg, 6);

	rc = daos_pool_set_prop(arg->pool.pool_uuid, "self_heal", "exclude;delay_rebuild");
	assert_int_equal(rc, 0);
	oid = daos_test_oid_gen(arg->coh, OC_EC_4P2GX, 0, 0, arg->myrank);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	write_ec_full(&req, arg->index, 0);
	ioreq_fini(&req);

	arg->no_rebuild = 1;
	rebuild_single_pool_rank(arg, 5, true);
	print_message("sleep 30 seconds for rebuild to be scheduled/delay \n");
	sleep(30);
	extend_single_pool_rank(arg, 6);
	print_message("sleep 5 seconds for extend be scheduled/combined \n");
	sleep(5);

	arg->no_rebuild = 0;
	if (arg->myrank == 0)
		test_rebuild_wait(&arg, 1);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	verify_ec_full(&req, arg->index, 0);
	ioreq_fini(&req);

	reintegrate_single_pool_rank(arg, 5, true);

	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	verify_ec_full(&req, arg->index, 0);
	ioreq_fini(&req);
	print_message("END %s\n", __FUNCTION__);
}

/*
 * REBUILD22: EC reintegration data loss through parity replica epoch
 * inflation (DAOS-19632).
 *
 * The chain, with E_w the epoch of the original writes:
 *   1. the rank hosting P0 (the first parity shard, obj_ec_parity_start(),
 *      the one obj_ec_parity_alive() returns as enumeration source of every
 *      later rebuild) is excluded. migrate_fetch_update_parity() rebuilds the
 *      replicas of the partial stripes at the rebuild epoch mo_0 > E_w;
 *   2. the rank hosting a data cell of those dkeys is excluded. The cell is
 *      rebuilt from P0's rebuilt copy, i.e. at mo_0, onto a spare;
 *   3. EC aggregation runs, led by the original P1 (min fseq). It encodes
 *      parity at E_w from its own replicas and removes the replicas up to
 *      E_w: P1 keeps only parity@E_w, P0's copy keeps parity@E_w plus the
 *      inflated replicas@mo_0, the spare only has the cell@mo_0;
 *   4. the rank hosting P0's rebuilt copy is excluded too, so that P0 is
 *      rebuilt once more from the clean P1 and carries nothing but
 *      parity@E_w (without this step the inflated replicas on P0's copy still
 *      rescue the cells during the reint, DER_DATA_LOSS is logged but the
 *      data is fine);
 *   5. the first two ranks are reintegrated. The puller enumerates P0, gets
 *      parity recxs only and fetches the cell from the spare at the parity
 *      epoch E_w (the EC boundary is frozen at 0, as in the field where it
 *      stayed ~30 min behind). The spare's record is at mo_0 -> empty fetch
 *      -> DER_DATA_LOSS, swallowed by migrate_one_ult() -> the cell is a
 *      hole on the reintegrated target and reads as zeros.
 */
#define RCL_OBJ_NR        32
#define RCL_DKEY_NR       4
#define RCL_STRIPE_NR     4
#define RCL_DATA_NR       4 /* OC_EC_4P2G1 */
#define RCL_TGT_NR        6
#define RCL_P0            RCL_DATA_NR /* cell index of the first parity shard */
#define RCL_STRIPE_SIZE   (RCL_DATA_NR * CELL_SIZE)
#define RCL_BLK_SIZE      (CELL_SIZE / 2) /* partial cell write, like fio bs=64K */
#define RCL_BLKS_PER_CELL (CELL_SIZE / RCL_BLK_SIZE)
#define RCL_AGG_WAIT_SEC  300 /* > aggregation gap, time for EC aggregation to pass */
#define RCL_RANK_MAX      64

struct rcl_layout {
	d_rank_t rank[RCL_TGT_NR];
	uint32_t tgt[RCL_TGT_NR];
};

struct rcl_ctx {
	test_arg_t       *arg;
	daos_obj_id_t     oids[RCL_OBJ_NR];
	struct rcl_layout orig[RCL_OBJ_NR]; /* before any exclude */
	struct rcl_layout cur[RCL_OBJ_NR];
	int               chain_o; /* first (obj, dkey) following the chain */
	int               chain_d;
	int               gen;       /* generation of the data pattern */
	int               only_cell; /* generation > 0 only rewrote this data cell, -1: all */
	daos_obj_id_t     ctl_oid;   /* control object, see rpr_ctl_write() */
	int               hot_nr;    /* the first @hot_nr objects were overwritten ... */
	int               hot_gen;   /* ... with this generation, see rpr_hot_stripes() */
};

static inline void
rcl_dkey(int d, char *buf, size_t len)
{
	snprintf(buf, len, "d_key_%d", d);
}

/* data cell @cell of a stripe is EC shard (grp_start + cell) % grp_size */
static uint32_t
rcl_cell2shard(const char *dkey, int cell)
{
	uint64_t hash = d_hash_murmur64((const unsigned char *)dkey, strlen(dkey), 5731);

	return (hash % RCL_TGT_NR + cell) % RCL_TGT_NR;
}

static inline char
rcl_pattern(int o, int gen)
{
	/* three different generations for every object */
	return 'a' + (o + gen * 7) % 26;
}

/* expected pattern of data cell @cell */
static inline char
rcl_cell_pattern(struct rcl_ctx *ctx, int o, int cell)
{
	if (ctx->gen > 0 && ctx->only_cell >= 0 && cell != ctx->only_cell)
		return rcl_pattern(o, 0);
	if (o < ctx->hot_nr)
		return rcl_pattern(o, ctx->hot_gen);
	return rcl_pattern(o, ctx->gen);
}

static void
rcl_layout_get(struct rcl_ctx *ctx, struct rcl_layout *lo)
{
	int o, s, rc;

	for (o = 0; o < RCL_OBJ_NR; o++) {
		struct daos_obj_layout *layout;

		rc = daos_obj_layout_get(ctx->arg->coh, ctx->oids[o], &layout);
		assert_rc_equal(rc, 0);
		assert_int_equal(layout->ol_shards[0]->os_replica_nr, RCL_TGT_NR);
		for (s = 0; s < RCL_TGT_NR; s++) {
			lo[o].rank[s] = layout->ol_shards[0]->os_shard_loc[s].sd_rank;
			lo[o].tgt[s]  = layout->ol_shards[0]->os_shard_loc[s].sd_tgt_idx;
		}
		daos_obj_layout_free(layout);
	}
}

/* every 64K block as one update (sequential fio): replica-only, fully covered stripes */
static void
rcl_write_blocks(struct rcl_ctx *ctx)
{
	struct ioreq req;
	daos_recx_t  recx;
	char         dkey[32];
	char        *buf;
	int          o, d, s, cell, b;

	buf = malloc(RCL_BLK_SIZE);
	assert_non_null(buf);
	print_message("write every 64K block separately\n");
	for (o = 0; o < RCL_OBJ_NR; o++) {
		memset(buf, rcl_pattern(o, ctx->gen), RCL_BLK_SIZE);
		ioreq_init(&req, ctx->arg->coh, ctx->oids[o], DAOS_IOD_ARRAY, ctx->arg);
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (s = 0; s < RCL_STRIPE_NR; s++)
				for (cell = 0; cell < RCL_DATA_NR; cell++)
					for (b = 0; b < RCL_BLKS_PER_CELL; b++) {
						if (ctx->gen > 0 && ctx->only_cell >= 0 &&
						    cell != ctx->only_cell)
							continue;
						recx.rx_idx = (uint64_t)s * RCL_STRIPE_SIZE +
							      (uint64_t)cell * CELL_SIZE +
							      (uint64_t)b * RCL_BLK_SIZE;
						recx.rx_nr = RCL_BLK_SIZE;
						insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx,
							     1, buf, RCL_BLK_SIZE, &req);
					}
		}
		ioreq_fini(&req);
	}
	free(buf);
}

/*
 * excl[0]: the rank hosting P0 of most dkeys; excl[1]: the rank hosting the
 * most data cells of exactly those dkeys. Returns the number of (obj, dkey,
 * cell) following the chain.
 */
static int
rcl_pick_chain_ranks(struct rcl_ctx *ctx, d_rank_t *excl)
{
	test_arg_t *arg               = ctx->arg;
	int         cnt[RCL_RANK_MAX] = {0};
	int         o, d, c, best, hits = 0;
	char        dkey[32];
	d_rank_t    r;

	D_ASSERT(arg->srv_nnodes <= RCL_RANK_MAX);
	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			cnt[ctx->orig[o].rank[rcl_cell2shard(dkey, RCL_P0)]]++;
		}
	for (r = 0, best = -1; r < arg->srv_nnodes; r++)
		if (cnt[r] > best) {
			best    = cnt[r];
			excl[0] = r;
		}
	print_message("chain: rank %u hosts the first parity (P0) of %d/%d dkeys\n", excl[0], best,
		      RCL_OBJ_NR * RCL_DKEY_NR);

	memset(cnt, 0, sizeof(cnt));
	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			if (ctx->orig[o].rank[rcl_cell2shard(dkey, RCL_P0)] != excl[0])
				continue;
			for (c = 0; c < RCL_DATA_NR; c++)
				cnt[ctx->orig[o].rank[rcl_cell2shard(dkey, c)]]++;
		}
	for (r = 0, best = -1; r < arg->srv_nnodes; r++)
		if (r != excl[0] && cnt[r] > best) {
			best    = cnt[r];
			excl[1] = r;
		}
	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			if (ctx->orig[o].rank[rcl_cell2shard(dkey, RCL_P0)] != excl[0])
				continue;
			for (c = 0; c < RCL_DATA_NR; c++)
				if (ctx->orig[o].rank[rcl_cell2shard(dkey, c)] == excl[1]) {
					print_message("chain: obj[%d] %s cell %d (shard %u) P0 "
						      "shard %u on rank %u, data on rank %u\n",
						      o, dkey, c, rcl_cell2shard(dkey, c),
						      rcl_cell2shard(dkey, RCL_P0), excl[0],
						      excl[1]);
					if (hits == 0) {
						ctx->chain_o = o;
						ctx->chain_d = d;
					}
					hits++;
				}
		}
	print_message("chain: rank %u hosts %d data cells of those dkeys -> %d (obj, dkey, cell) "
		      "follow the chain\n",
		      excl[1], best, hits);
	return hits;
}

/* the rank that received the rebuilt P0 of most chain dkeys in the current layout */
static d_rank_t
rcl_pick_chain_p0_host(struct rcl_ctx *ctx, d_rank_t *excl)
{
	test_arg_t *arg               = ctx->arg;
	int         cnt[RCL_RANK_MAX] = {0};
	int         o, d, c, best;
	char        dkey[32];
	d_rank_t    r, host = excl[0];

	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			if (ctx->orig[o].rank[rcl_cell2shard(dkey, RCL_P0)] != excl[0])
				continue;
			for (c = 0; c < RCL_DATA_NR; c++)
				if (ctx->orig[o].rank[rcl_cell2shard(dkey, c)] == excl[1])
					break;
			if (c == RCL_DATA_NR)
				continue;
			cnt[ctx->cur[o].rank[rcl_cell2shard(dkey, RCL_P0)]]++;
		}
	for (r = 0, best = -1; r < arg->srv_nnodes; r++)
		if (r != excl[0] && r != excl[1] && cnt[r] > best) {
			best = cnt[r];
			host = r;
		}
	print_message("chain: rank %u hosts the rebuilt P0 of %d chain dkeys\n", host, best);
	return host;
}

static bool
rcl_is_zero(const char *buf, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (buf[i] != 0)
			return false;
	return true;
}

static bool
rcl_cell_ok(const char *buf, char pat)
{
	size_t i;

	for (i = 0; i < CELL_SIZE; i++)
		if (buf[i] != pat)
			return false;
	return true;
}

/*
 * Read one cell directly from its data shard, bypassing EC recovery. The shard
 * is given with DIOF_TO_SPEC_SHARD rather than with the fail_loc
 * DAOS_OBJ_SPECIAL_SHARD, which does nothing in a build without fault injection.
 */
static void
rcl_read_cell_direct(struct ioreq *req, const char *dkey, int s, uint32_t shard, char *buf)
{
	d_sg_list_t sgl;
	d_iov_t     sg_iov;
	d_iov_t     dkey_iov;
	daos_iod_t  iod = {0};
	daos_recx_t recx;
	tse_task_t *task;
	int         retry, rc;

	/* vos idx on the data shard: stripe * cell_size + offset in cell */
	recx.rx_idx = (uint64_t)s * CELL_SIZE;
	recx.rx_nr  = CELL_SIZE;
	memset(buf, 0, CELL_SIZE);
	d_iov_set(&dkey_iov, (void *)dkey, strlen(dkey));
	d_iov_set(&sg_iov, buf, CELL_SIZE);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	d_iov_set(&iod.iod_name, "a_key", strlen("a_key"));
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;

	/* a fetch from a specific shard does not wait for an uncommitted update */
	for (retry = 0; retry < 60; retry++) {
		task         = NULL;
		iod.iod_size = 1;
		rc           = dc_obj_fetch_task_create(req->oh, DAOS_TX_NONE, 0, &dkey_iov, 1,
							DIOF_TO_SPEC_SHARD, &iod, &sgl, NULL, &shard, NULL,
							NULL, NULL, &task);
		assert_rc_equal(rc, 0);
		rc = dc_task_schedule(task, true);
		if (rc != -DER_INPROGRESS)
			break;
		sleep(1);
	}
	assert_rc_equal(rc, 0);
}

/*
 * Verify all data through the normal fetch path and every data cell directly
 * from its shard. Returns the number of bad cells.
 */
static int
rcl_verify(struct rcl_ctx *ctx, const char *stage)
{
	struct ioreq req;
	daos_recx_t  recx;
	char         dkey[32];
	char        *buf, *cbuf;
	int          o, d, s, c;
	int          bad = 0;

	buf  = malloc(RCL_STRIPE_SIZE);
	cbuf = malloc(CELL_SIZE);
	assert_non_null(buf);
	assert_non_null(cbuf);
	print_message("verify [%s]\n", stage);
	rcl_layout_get(ctx, ctx->cur);
	for (o = 0; o < RCL_OBJ_NR; o++) {
		ioreq_init(&req, ctx->arg->coh, ctx->oids[o], DAOS_IOD_ARRAY, ctx->arg);
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (s = 0; s < RCL_STRIPE_NR; s++) {
				recx.rx_idx = (uint64_t)s * RCL_STRIPE_SIZE;
				recx.rx_nr  = RCL_STRIPE_SIZE;
				memset(buf, 0, RCL_STRIPE_SIZE);
				lookup_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf,
					     RCL_STRIPE_SIZE, &req);
				for (c = 0; c < RCL_DATA_NR; c++) {
					char     pat   = rcl_cell_pattern(ctx, o, c);
					char    *got   = buf + c * CELL_SIZE;
					uint32_t shard = rcl_cell2shard(dkey, c);
					bool     nbad, dbad;

					nbad = !rcl_cell_ok(got, pat);
					rcl_read_cell_direct(&req, dkey, s, shard, cbuf);
					dbad = !rcl_cell_ok(cbuf, pat);
					if (!nbad && !dbad)
						continue;
					bad++;
					print_message("[%s] BAD obj[%d] " DF_OID " %s stripe %d "
						      "cell %d shard %u (rank %u tgt %u): "
						      "normal=%s direct=%s\n",
						      stage, o, DP_OID(ctx->oids[o]), dkey, s, c,
						      shard, ctx->cur[o].rank[shard],
						      ctx->cur[o].tgt[shard],
						      !nbad                         ? "ok"
						      : rcl_is_zero(got, CELL_SIZE) ? "HOLE(zeros)"
										    : "garbage",
						      !dbad                          ? "ok"
						      : rcl_is_zero(cbuf, CELL_SIZE) ? "HOLE(zeros)"
										     : "garbage");
				}
			}
		}
		ioreq_fini(&req);
	}
	print_message("verify [%s] done: %d bad cells\n", stage, bad);
	free(cbuf);
	free(buf);
	return bad;
}

static void
rcl_exclude_rank(struct rcl_ctx *ctx, d_rank_t rank, const char *stage)
{
	test_arg_t *arg = ctx->arg;

	rebuild_pools_ranks(&arg, 1, &rank, 1, false);
	if (arg->myrank == 0)
		assert_int_equal(rcl_verify(ctx, stage), 0);
	par_barrier(PAR_COMM_WORLD);
}

/* reintegrate @nr ranks in one rebuild and verify */
static int
rcl_reint_ranks(struct rcl_ctx *ctx, d_rank_t *ranks, int nr, const char *stage)
{
	test_arg_t *arg = ctx->arg;
	int         bad = 0, i, retry, rc;

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		for (i = 0; i < nr; i++) {
			for (retry = 0; retry < 30; retry++) {
				rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid,
							  arg->group, ranks[i], -1);
				print_message("dmg pool reintegrate rank %u rc=%d\n", ranks[i], rc);
				if (rc == 0)
					break;
				sleep(2);
			}
			assert_success(rc);
		}
		test_rebuild_wait_to_start_next(&arg, 1);
		test_rebuild_wait(&arg, 1);
		bad = rcl_verify(ctx, stage);
	}
	par_barrier(PAR_COMM_WORLD);
	return bad;
}

/*
 * REBUILD23: EC aggregation must not generate parity below a newer update of
 * the stripe once a data shard was rebuilt.
 *
 * Rebuild only migrates visible extents, so a data shard rebuilt after an
 * overwrite at T no longer holds the older versions. If EC aggregation then
 * runs with an upper bound below T (it resumes within the aggregation gap
 * after a short rebuild; the test caps the upper bound by fail_loc) and
 * generates parity at an epoch E < T from the old replicas, that parity cannot
 * be used: the rebuilt shard has nothing at E.
 *
 * Two sets of objects with different histories go through the same sequence:
 *
 *   set A: every stripe filled by partial updates (replicas R@<=E on the parity
 *          shards), then, above the cap, one data cell overwritten (R@T);
 *   set B: every stripe written as one update (parity P@E0), one data cell
 *          overwritten (R@E1), then, above the cap, every stripe written as one
 *          update again (P@T; a full stripe update leaves no replica extent).
 *
 *   1. the rank hosting the overwritten cell of most dkeys of set A is
 *      excluded: the cells rebuilt onto the spares only exist at T;
 *   2. EC aggregation runs below the cap. A control object, filled below the
 *      cap and never updated again, tells that the round really ran. The
 *      stripes of both sets must be skipped:
 *      - set A: otherwise parity is encoded at E from the old content of the
 *        cell and daos_obj_verify() reports DER_MISMATCH;
 *      - set B: otherwise parity is recalculated at E1. It is hidden by P@T
 *        for any fetch, so the parity shards are probed: R@E1 must still be
 *        there;
 *   3. a rank hosting another data cell of the dkeys of step 1 is excluded.
 *      With parity below the overwrite, the lost cell would be recovered at the
 *      parity epoch with zeros in place of the cell rebuilt in step 1 and wrong
 *      content written, without any error;
 *   4. both ranks are reintegrated. With parity below the overwrite, the fetch
 *      at the parity epoch from the copy on the spare would return no data and
 *      the migration fail with DER_DATA_LOSS (logged by
 *      __migrate_fetch_update_bulk(), not reported by the rebuild);
 *   5. some stripes of set A are overwritten in a loop, more often than the
 *      aggregation gap, and the cap is removed: they must be aggregated
 *      although they always have an update newer than the aggregation round;
 *   6. without the cap the skipped stripes of set B must be aggregated as well.
 *
 * The data is verified by fetch and by daos_obj_verify() after every step.
 */
#define RPR_GAP_SEC      10 /* distance between the two generations and the cap */
#define RPR_AGG_WAIT_SEC 120
#define RPR_POLL_SEC     5
#define RPR_CTL_DKEY     "d_key_ctl"
#define RPR_HOT_OBJ_NR   4 /* objects overwritten in a loop by rpr_hot_stripes() */
#define RPR_HOT_GAP_SEC  2 /* much shorter than the aggregation gap */
#define RPR_CELL         1 /* the data cell overwritten by the second generation */

/*
 * The cap of the EC aggregation is a fail_loc. In a build without fault
 * injection the aggregation is not capped: the data is still verified after
 * every step, but nothing can be said about the replicas on the parity shards
 * while the aggregation should be capped.
 */
#if FAULT_INJECTION
static const bool rpr_capped = true;
#else
static const bool rpr_capped = false;
#endif

/*
 * ranks[0]: the rank hosting data cell @cell of most dkeys; ranks[1]: the rank
 * hosting most other data cells of those dkeys. Returns the number of cells
 * on ranks[1] following the scenario.
 */
static int
rpr_pick_ranks(struct rcl_ctx *ctx, d_rank_t *ranks, int cell)
{
	int  n                 = ctx->arg->srv_nnodes;
	int  cnt[RCL_RANK_MAX] = {0};
	char dkey[32];
	int  o, d, c, r, best;

	D_ASSERT(n <= RCL_RANK_MAX);
	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			cnt[ctx->orig[o].rank[rcl_cell2shard(dkey, cell)]]++;
		}
	for (r = 0, best = -1; r < n; r++)
		if (cnt[r] > best) {
			best     = cnt[r];
			ranks[0] = r;
		}
	print_message("rank %u hosts cell %d of %d dkeys\n", ranks[0], cell, best);

	memset(cnt, 0, sizeof(cnt));
	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			if (ctx->orig[o].rank[rcl_cell2shard(dkey, cell)] != ranks[0])
				continue;
			for (c = 0; c < RCL_DATA_NR; c++)
				if (c != cell)
					cnt[ctx->orig[o].rank[rcl_cell2shard(dkey, c)]]++;
		}
	for (r = 0, best = -1; r < n; r++)
		if (r != ranks[0] && cnt[r] > best) {
			best     = cnt[r];
			ranks[1] = r;
		}
	print_message("rank %u hosts %d other data cells of those dkeys\n", ranks[1], best);
	return best;
}

/* number of parity shards of @dkey holding a replica extent in [offset, offset + size) */
static int
rpr_parity_replica_nr(test_arg_t *arg, daos_obj_id_t oid, const char *dkey, daos_off_t offset,
		      daos_size_t size)
{
	d_sg_list_t   sgl;
	d_iov_t       sg_iov;
	d_iov_t       dkey_iov;
	daos_iod_t    iod = {0};
	daos_recx_t   recx;
	daos_handle_t oh;
	char         *buf;
	int           i, rc, nr = 0;

	rc = daos_obj_open(arg->coh, oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	buf = malloc(size);
	assert_non_null(buf);
	d_iov_set(&dkey_iov, (void *)dkey, strlen(dkey));
	d_iov_set(&sg_iov, buf, size);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	d_iov_set(&iod.iod_name, "a_key", strlen("a_key"));
	iod.iod_nr    = 1;
	recx.rx_idx   = offset;
	recx.rx_nr    = size;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;

	for (i = 0; i < RCL_TGT_NR - RCL_DATA_NR; i++) {
		uint32_t    shard = rcl_cell2shard(dkey, RCL_DATA_NR + i);
		tse_task_t *task;
		int         retry;

		/* a fetch from a specific shard does not wait for an uncommitted update */
		for (retry = 0; retry < 60; retry++) {
			task         = NULL;
			iod.iod_size = 1;
			rc           = dc_obj_fetch_task_create(oh, DAOS_TX_NONE, 0, &dkey_iov, 1,
								DIOF_TO_SPEC_SHARD, &iod, &sgl, NULL, &shard,
								NULL, NULL, NULL, &task);
			assert_rc_equal(rc, 0);
			rc = dc_task_schedule(task, true);
			if (rc != -DER_INPROGRESS)
				break;
			sleep(1);
		}
		assert_rc_equal(rc, 0);
		if (iod.iod_size != 0)
			nr++;
	}
	free(buf);
	daos_obj_close(oh, NULL);
	return nr;
}

/*
 * Control object: one stripe filled by partial updates before the cap of the EC
 * aggregation and never updated again. Its replicas disappear from the parity
 * shards once a round of EC aggregation below the cap processed it, which tells
 * that the capped aggregation really ran.
 */
static void
rpr_ctl_write(struct rcl_ctx *ctx)
{
	struct ioreq req;
	daos_recx_t  recx;
	char         buf[RCL_BLK_SIZE];
	int          i;

	ctx->ctl_oid = daos_test_oid_gen(ctx->arg->coh, OC_EC_4P2G1, 0, 0, ctx->arg->myrank);
	memset(buf, 'z', RCL_BLK_SIZE);
	ioreq_init(&req, ctx->arg->coh, ctx->ctl_oid, DAOS_IOD_ARRAY, ctx->arg);
	for (i = 0; i < RCL_DATA_NR * RCL_BLKS_PER_CELL; i++) {
		recx.rx_idx = (uint64_t)i * RCL_BLK_SIZE;
		recx.rx_nr  = RCL_BLK_SIZE;
		insert_recxs(RPR_CTL_DKEY, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf, RCL_BLK_SIZE,
			     &req);
	}
	ioreq_fini(&req);
	assert_int_equal(
	    rpr_parity_replica_nr(ctx->arg, ctx->ctl_oid, RPR_CTL_DKEY, 0, RCL_STRIPE_SIZE),
	    RCL_TGT_NR - RCL_DATA_NR);
}

/* cap EC aggregation at @cap on all ranks, enable aggregation and wait for a round below the cap */
static void
rpr_agg_run(struct rcl_ctx *ctx, uint64_t cap)
{
	test_arg_t *arg = ctx->arg;
	int         sec, rc;

	/* no EC aggregation so far */
	assert_int_equal(rpr_parity_replica_nr(arg, ctx->ctl_oid, RPR_CTL_DKEY, 0, RCL_STRIPE_SIZE),
			 RCL_TGT_NR - RCL_DATA_NR);
	if (rpr_capped) {
		print_message("cap EC aggregation at " DF_X64 ", enable aggregation and wait "
			      "%d s\n",
			      cap, RPR_AGG_WAIT_SEC);
		/* the fail value is set together with the fail_loc */
		rc =
		    daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
					  DAOS_CONT_EC_AGG_EPOCH_MAX | DAOS_FAIL_ALWAYS, cap, NULL);
		assert_rc_equal(rc, 0);
	} else {
		print_message("no fault injection, EC aggregation is not capped: enable "
			      "aggregation and wait %d s\n",
			      RPR_AGG_WAIT_SEC);
	}
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
	assert_rc_equal(rc, 0);

	for (sec = 0; sec < 2 * RPR_AGG_WAIT_SEC; sec += RPR_POLL_SEC) {
		if (rpr_parity_replica_nr(arg, ctx->ctl_oid, RPR_CTL_DKEY, 0, RCL_STRIPE_SIZE) == 0)
			break;
		sleep(RPR_POLL_SEC);
	}
	print_message("control object aggregated after %d s\n", sec);
	assert_true(sec < 2 * RPR_AGG_WAIT_SEC);
	/* let the round go through the other objects */
	if (sec < RPR_AGG_WAIT_SEC)
		sleep(RPR_AGG_WAIT_SEC - sec);
}

/*
 * Number of (dkey, stripe, parity shard) without the replica of data cell
 * @cell, for the dkeys of the first @obj_nr objects whose parity cells are not
 * on @skip (rebuilt).
 */
static int
rpr_cell_replica_missing(struct rcl_ctx *ctx, d_rank_t skip, int cell, int obj_nr, int *total)
{
	char dkey[32];
	int  o, d, s, c, nr, missing = 0;

	*total = 0;
	for (o = 0; o < obj_nr; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (c = RCL_DATA_NR; c < RCL_TGT_NR; c++)
				if (ctx->orig[o].rank[rcl_cell2shard(dkey, c)] == skip)
					break;
			if (c < RCL_TGT_NR)
				continue;
			for (s = 0; s < RCL_STRIPE_NR; s++) {
				nr = rpr_parity_replica_nr(
				    ctx->arg, ctx->oids[o], dkey,
				    (uint64_t)s * RCL_STRIPE_SIZE + cell * CELL_SIZE, CELL_SIZE);
				*total += RCL_TGT_NR - RCL_DATA_NR;
				missing += RCL_TGT_NR - RCL_DATA_NR - nr;
			}
		}
	return missing;
}

/* overwrite data cell RPR_CELL of every stripe of the first RPR_HOT_OBJ_NR objects */
static void
rpr_hot_write(struct rcl_ctx *ctx)
{
	struct ioreq req;
	daos_recx_t  recx;
	char         dkey[32];
	char         buf[RCL_BLK_SIZE];
	int          o, d, s, b;

	ctx->hot_nr = RPR_HOT_OBJ_NR;
	ctx->hot_gen++;
	for (o = 0; o < RPR_HOT_OBJ_NR; o++) {
		memset(buf, rcl_pattern(o, ctx->hot_gen), RCL_BLK_SIZE);
		ioreq_init(&req, ctx->arg->coh, ctx->oids[o], DAOS_IOD_ARRAY, ctx->arg);
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (s = 0; s < RCL_STRIPE_NR; s++)
				for (b = 0; b < RCL_BLKS_PER_CELL; b++) {
					recx.rx_idx = (uint64_t)s * RCL_STRIPE_SIZE +
						      (uint64_t)RPR_CELL * CELL_SIZE +
						      (uint64_t)b * RCL_BLK_SIZE;
					recx.rx_nr = RCL_BLK_SIZE;
					insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf,
						     RCL_BLK_SIZE, &req);
				}
		}
		ioreq_fini(&req);
	}
}

/*
 * Stripes overwritten more often than the aggregation gap always have an update
 * newer than the EC aggregation round. They must still be aggregated once the
 * round is beyond the last rebuild, otherwise they hold back the EC aggregation
 * boundary (and VOS aggregation of the whole container) forever.
 *
 * Called with the EC aggregation still capped: the replicas of data cell 0,
 * never overwritten, are on the parity shards. Keep overwriting data cell
 * RPR_CELL of the hot stripes, remove the cap and wait for the replicas of
 * cell 0 to be aggregated. Returns the number of replicas left.
 */
static int
rpr_hot_stripes(struct rcl_ctx *ctx)
{
	test_arg_t *arg = ctx->arg;
	int         sec, rc, total, missing;

	ctx->hot_gen = ctx->gen;
	rpr_hot_write(ctx);
	missing = rpr_cell_replica_missing(ctx, -1, 0, RPR_HOT_OBJ_NR, &total);
	print_message("hot stripes: %d of %d replicas of cell 0 missing before removing the cap\n",
		      missing, total);
	assert_int_equal(missing, 0);

	print_message("clear fail_loc on all ranks\n");
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	assert_rc_equal(rc, 0);

	for (sec = 0; sec < 2 * RPR_AGG_WAIT_SEC; sec += RPR_HOT_GAP_SEC) {
		rpr_hot_write(ctx);
		missing = rpr_cell_replica_missing(ctx, -1, 0, RPR_HOT_OBJ_NR, &total);
		if (missing == total)
			break;
		sleep(RPR_HOT_GAP_SEC);
	}
	print_message("hot stripes: %d of %d replicas of cell 0 aggregated after %d s of "
		      "overwrite (generation %d)\n",
		      missing, total, sec, ctx->hot_gen);
	return total - missing;
}

/* compare the normal and the degraded fetch of every object, returns the number of mismatches */
static int
rpr_obj_verify(struct rcl_ctx *ctx, const char *stage)
{
	int o, rc, bad = 0;

	for (o = 0; o < RCL_OBJ_NR; o++) {
		rc = daos_obj_verify(ctx->arg->coh, ctx->oids[o], DAOS_EPOCH_MAX);
		if (rc == 0)
			continue;
		bad++;
		print_message("[%s] obj[%d] " DF_OID " daos_obj_verify: " DF_RC "\n", stage, o,
			      DP_OID(ctx->oids[o]), DP_RC(rc));
	}
	print_message("obj verify [%s] done: %d bad objects\n", stage, bad);
	return bad;
}

/* every stripe as one update: parity extent on the parity shards, no replica */
static void
rpr_write_stripes(struct rcl_ctx *ctx)
{
	struct ioreq req;
	daos_recx_t  recx;
	char         dkey[32];
	char        *buf;
	int          o, d, s;

	buf = malloc(RCL_STRIPE_SIZE);
	assert_non_null(buf);
	print_message("write every stripe as one update, generation %d\n", ctx->gen);
	for (o = 0; o < RCL_OBJ_NR; o++) {
		memset(buf, rcl_pattern(o, ctx->gen), RCL_STRIPE_SIZE);
		ioreq_init(&req, ctx->arg->coh, ctx->oids[o], DAOS_IOD_ARRAY, ctx->arg);
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (s = 0; s < RCL_STRIPE_NR; s++) {
				recx.rx_idx = (uint64_t)s * RCL_STRIPE_SIZE;
				recx.rx_nr  = RCL_STRIPE_SIZE;
				insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf,
					     RCL_STRIPE_SIZE, &req);
			}
		}
		ioreq_fini(&req);
	}
	free(buf);
}

/* verify both sets by fetch and by daos_obj_verify(), returns the number of problems */
static int
rpr_verify(struct rcl_ctx *ctxa, struct rcl_ctx *ctxb, const char *stage)
{
	char label[80];
	int  bad;

	snprintf(label, sizeof(label), "set A %s", stage);
	bad = rcl_verify(ctxa, label);
	bad += rpr_obj_verify(ctxa, label);
	snprintf(label, sizeof(label), "set B %s", stage);
	bad += rcl_verify(ctxb, label);
	bad += rpr_obj_verify(ctxb, label);
	return bad;
}

/* the replicas of the overwritten cell of set B which are missing on the parity shards */
static int
rpr_replica_missing(struct rcl_ctx *ctxb, d_rank_t skip, const char *stage, int *total)
{
	int missing;

	missing = rpr_cell_replica_missing(ctxb, skip, RPR_CELL, RCL_OBJ_NR, total);
	print_message("set B %s: %d of %d cell replicas missing on the parity shards\n", stage,
		      missing, *total);
	return missing;
}

static void
rebuild_ec_parity_below_newer(void **state)
{
	test_arg_t     *arg = *state;
	struct rcl_ctx *ctxa;
	struct rcl_ctx *ctxb;
	d_rank_t        ranks[2];
	uint64_t        cap = 0;
	int             bad = 0, pred = 0, o, rc, sec, total, missing;
	char            stage[64];

	print_message("BEGIN %s\n", __FUNCTION__);
	test_runnable_or_skip(arg, 8);
	if (svc_nreplicas < 5) {
		print_message("need at least 5 svcs, -s5\n");
		skip();
	}

	D_ALLOC_PTR(ctxa);
	D_ALLOC_PTR(ctxb);
	assert_non_null(ctxa);
	assert_non_null(ctxb);
	ctxa->arg       = arg;
	ctxa->only_cell = RPR_CELL;
	ctxb->arg       = arg;
	ctxb->only_cell = RPR_CELL;
	for (o = 0; o < RCL_OBJ_NR; o++) {
		ctxa->oids[o] = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
		ctxb->oids[o] = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	}

	if (arg->myrank == 0) {
		print_message("disable aggregation\n");
		rc = daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
		assert_rc_equal(rc, 0);

		/* below the cap */
		rcl_write_blocks(ctxa);
		rpr_write_stripes(ctxb);
		ctxb->gen = 1;
		print_message("set B: overwrite data cell %d of every stripe\n", RPR_CELL);
		rcl_write_blocks(ctxb);
		rpr_ctl_write(ctxa);

		sleep(RPR_GAP_SEC);
		cap = d_hlc_get();
		sleep(RPR_GAP_SEC);

		/* above the cap */
		ctxa->gen = 1;
		print_message("set A: overwrite data cell %d of every stripe\n", RPR_CELL);
		rcl_write_blocks(ctxa);
		ctxb->gen = 2;
		rpr_write_stripes(ctxb);

		rcl_layout_get(ctxa, ctxa->orig);
		rcl_layout_get(ctxb, ctxb->orig);
		pred = rpr_pick_ranks(ctxa, ranks, RPR_CELL);
	}
	/* the last generation of set B covers every cell */
	ctxa->gen       = 1;
	ctxb->gen       = 2;
	ctxb->only_cell = -1;
	par_bcast(PAR_COMM_WORLD, ranks, 2, PAR_INT, 0);
	par_bcast(PAR_COMM_WORLD, &pred, 1, PAR_INT, 0);

	/* step 1 */
	rebuild_pools_ranks(&arg, 1, &ranks[0], 1, false);
	if (arg->myrank == 0) {
		snprintf(stage, sizeof(stage), "after exclude rank %u", ranks[0]);
		assert_int_equal(rpr_verify(ctxa, ctxb, stage), 0);
		/* the probe must see the replicas before aggregation */
		assert_int_equal(rpr_replica_missing(ctxb, ranks[0], stage, &total), 0);

		/* step 2 */
		rpr_agg_run(ctxa, cap);
		bad += rpr_verify(ctxa, ctxb, "after EC aggregation");
		if (rpr_capped)
			bad += rpr_replica_missing(ctxb, ranks[0], "after EC aggregation", &total);
	}
	par_barrier(PAR_COMM_WORLD);

	/* step 3 */
	rebuild_pools_ranks(&arg, 1, &ranks[1], 1, false);
	if (arg->myrank == 0) {
		snprintf(stage, sizeof(stage), "after exclude rank %u", ranks[1]);
		bad += rpr_verify(ctxa, ctxb, stage);
	}
	par_barrier(PAR_COMM_WORLD);

	/* step 4, rcl_reint_ranks() verifies set A by fetch */
	bad += rcl_reint_ranks(ctxa, ranks, 2, "set A after reint both ranks");
	if (arg->myrank == 0) {
		bad += rpr_obj_verify(ctxa, "set A after reint both ranks");
		bad += rcl_verify(ctxb, "set B after reint both ranks");
		bad += rpr_obj_verify(ctxb, "set B after reint both ranks");
		if (rpr_capped) {
			bad +=
			    rpr_replica_missing(ctxb, ranks[0], "after reint both ranks", &total);

			/* step 5, removes the cap */
			bad += rpr_hot_stripes(ctxa);
		}

		/* step 6 */
		for (sec = 0; sec < 2 * RPR_AGG_WAIT_SEC; sec += RPR_POLL_SEC) {
			missing =
			    rpr_cell_replica_missing(ctxb, ranks[0], RPR_CELL, RCL_OBJ_NR, &total);
			if (missing == total)
				break;
			sleep(RPR_POLL_SEC);
		}
		print_message("set B after %d s without cap: %d of %d cell replicas aggregated\n",
			      sec, missing, total);
		bad += total - missing;
		bad += rpr_verify(ctxa, ctxb, "after uncapped EC aggregation");
		print_message("SUMMARY %s: %d cells of set A follow the scenario, %d problems\n",
			      __FUNCTION__, pred, bad);
	}
	par_barrier(PAR_COMM_WORLD);
	arg->srv_disabled_ntgts = 0;
	D_FREE(ctxa);
	D_FREE(ctxb);
	assert_int_equal(bad, 0);
	print_message("END %s\n", __FUNCTION__);
}

/* number of (obj, dkey, stripe, parity shard) still holding replicas */
static int
rcl_parity_replica_nr(struct rcl_ctx *ctx)
{
	char dkey[32];
	int  o, d, s, nr = 0;

	for (o = 0; o < RCL_OBJ_NR; o++)
		for (d = 0; d < RCL_DKEY_NR; d++) {
			rcl_dkey(d, dkey, sizeof(dkey));
			for (s = 0; s < RCL_STRIPE_NR; s++)
				nr += rpr_parity_replica_nr(ctx->arg, ctx->oids[o], dkey,
							    (uint64_t)s * RCL_STRIPE_SIZE,
							    RCL_STRIPE_SIZE);
		}
	return nr;
}

static void
rebuild_ec_reint_parity_epoch_inflation(void **state)
{
	test_arg_t     *arg = *state;
	struct rcl_ctx *ctx;
	d_rank_t        excl[3];
	int             pred = 0, bad = 0, o, i, sec;
	char            stage[64];

	print_message("BEGIN %s\n", __FUNCTION__);
	test_runnable_or_skip(arg, 8);
	if (svc_nreplicas < 5)
		skip();

	D_ALLOC_PTR(ctx);
	assert_non_null(ctx);
	ctx->arg       = arg;
	ctx->only_cell = -1;
	for (o = 0; o < RCL_OBJ_NR; o++)
		ctx->oids[o] = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);

	if (arg->myrank == 0) {
		/* no aggregation until the two excludes are done */
		print_message("disable aggregation\n");
		daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
		rcl_write_blocks(ctx);
		rcl_layout_get(ctx, ctx->orig);
		pred = rcl_pick_chain_ranks(ctx, excl);
	}
	par_bcast(PAR_COMM_WORLD, excl, 2, PAR_INT, 0);
	par_bcast(PAR_COMM_WORLD, &pred, 1, PAR_INT, 0);

	for (i = 0; i < 2; i++) {
		snprintf(stage, sizeof(stage), "after exclude #%d rank %u", i, excl[i]);
		rcl_exclude_rank(ctx, excl[i], stage);
	}

	if (arg->myrank == 0) {
		/*
		 * Let EC aggregation run naturally with the EC boundary frozen on
		 * every rank (as in the field, where it stayed ~30 min behind the
		 * parity epochs): the from-parity fetch of the reint then uses the
		 * parity epoch instead of the boundary.
		 */
		print_message("freeze the EC boundary on all ranks, enable aggregation and wait "
			      "up to %d s for the replicas to be aggregated\n",
			      RCL_AGG_WAIT_SEC);
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				      DAOS_CONT_EC_BOUNDARY_FREEZE | DAOS_FAIL_ALWAYS, 0, NULL);
		daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "time");
		for (sec = 0; sec < RCL_AGG_WAIT_SEC; sec += RPR_POLL_SEC) {
			if (rcl_parity_replica_nr(ctx) == 0)
				break;
			sleep(RPR_POLL_SEC);
		}
		print_message("replicas aggregated after %d s\n", sec);
		assert_int_equal(rcl_verify(ctx, "after EC aggregation"), 0);
		excl[2] = rcl_pick_chain_p0_host(ctx, excl);
	}
	par_bcast(PAR_COMM_WORLD, &excl[2], 1, PAR_INT, 0);
	snprintf(stage, sizeof(stage), "after exclude #2 rank %u (P0 host)", excl[2]);
	rcl_exclude_rank(ctx, excl[2], stage);

	bad += rcl_reint_ranks(ctx, excl, 2, "after reint both");
	bad += rcl_reint_ranks(ctx, &excl[2], 1, "after reint the P0 host");

	if (arg->myrank == 0) {
		print_message("clear fail_loc on all ranks\n");
		daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		print_message("SUMMARY %s: %d (obj, dkey, cell) on the chain, %d bad cells\n",
			      __FUNCTION__, pred, bad);
	}
	par_barrier(PAR_COMM_WORLD);
	arg->srv_disabled_ntgts = 0;
	D_FREE(ctx);
	assert_int_equal(bad, 0);
	print_message("END %s\n", __FUNCTION__);
}

#define EC_PAUSE_OBJ_NR 10

/*
 * Hold EC aggregation pause report on one engine, no engine should start scanning before the
 * global EC aggregation pause barrier is reached.
 */
static void
rebuild_ec_global_agg_pause(void **state)
{
	test_arg_t      *arg = *state;
	daos_obj_id_t    oids[EC_PAUSE_OBJ_NR];
	daos_pool_info_t pinfo = {0};
	d_rank_t         excl_rank;
	d_rank_t         fault_rank;
	int              i;
	int              rc;

	FAULT_INJECTION_REQUIRED();
	test_runnable_or_skip(arg, 8);

	for (i = 0; i < EC_PAUSE_OBJ_NR; i++)
		oids[i] = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rebuild_io(arg, oids, EC_PAUSE_OBJ_NR);

	excl_rank  = get_rank_by_oid_shard(arg, oids[0], 0);
	fault_rank = get_rank_by_oid_shard(arg, oids[0], 1);

	print_message("hold EC pause on rank %u, exclude rank %u\n", fault_rank, excl_rank);
	test_set_engine_fail_loc(arg, fault_rank, DAOS_REBUILD_EC_PAUSE_HANG | DAOS_FAIL_ALWAYS);
	rc = ctl_pool_exclude(arg->dmg_config, arg->pool.pool_uuid, arg->group, excl_rank, -1);
	assert_success(rc);
	test_rebuild_wait_to_start(&arg, 1);

	/* other engines would have scanned and reported objects by now without the barrier */
	sleep(30);
	pinfo.pi_bits = DPI_REBUILD_STATUS;
	rc            = test_pool_get_info(arg, &pinfo, NULL);
	assert_rc_equal(rc, 0);
	print_message("rebuild state %d toberb_obj " DF_U64 " obj " DF_U64 "\n",
		      pinfo.pi_rebuild_st.rs_state, pinfo.pi_rebuild_st.rs_toberb_obj_nr,
		      pinfo.pi_rebuild_st.rs_obj_nr);
	assert_int_equal(pinfo.pi_rebuild_st.rs_state, DRS_IN_PROGRESS);
	assert_int_equal(pinfo.pi_rebuild_st.rs_toberb_obj_nr, 0);
	assert_int_equal(pinfo.pi_rebuild_st.rs_obj_nr, 0);

	test_set_engine_fail_loc(arg, fault_rank, 0);
	test_rebuild_wait(&arg, 1);
	rebuild_io_validate(arg, oids, EC_PAUSE_OBJ_NR);
}

/* A failed assertion can leave a fail_loc armed: the one of the client, or one of the engines,
 * which can hang rebuild during pool destroy. */
static int
rebuild_ec_fi_teardown(void **state)
{
	test_arg_t *arg = *state;
	int         rc;

	daos_fail_loc_set(0);
	if (arg != NULL && arg->myrank == 0) {
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		if (rc != 0)
			print_message("teardown: clearing engine fail_loc failed: " DF_RC "\n",
				      DP_RC(rc));
	}

	return test_teardown(state);
}

/*
 * REBUILD25: reclaim leaves nothing of a shard which is out of the layout.
 *
 * While a rank is reintegrated, the spare of its shard still gets the updates. They are
 * newer than the epoch taken when the rebuild was scheduled, and reclaim has to discard
 * them as well. Otherwise a punch does not reach them, and they are valid records when
 * the spare is the shard again: here the parity of a punched dkey, from which the rebuild
 * of a data shard generates data that the application then reads.
 *
 * The same for an update which the spare accepted with the old pool map before the rebuild
 * was done, and which is stored only later. It is the first update of its object, so the
 * reclaim scan cannot see the object before. The test runs twice, for an update which is
 * held on the spare:
 * - after it is stored, before its DTX is committed: reclaim has to wait for it;
 * - before its DTX starts: it has to be rejected after the reclaim scan.
 *
 * Only the timing is controlled: DAOS_REBUILD_TGT_REBUILD_HANG holds the rebuild back while
 * the dkeys are written, DAOS_OBJ_UPDATE_HANG or DAOS_OBJ_ATTACH_HANG holds one update back
 * on the spare, DAOS_FORCE_EC_AGG lets the aggregation drop the punched dkeys.
 *
 * How to read a run when checking a change of the reclaim:
 * - "none" for a stale copy is also reported if the punch was not aggregated within
 *   RSB_AGG_WAIT: the punch is migrated then and hides the copy. So a run without the fix
 *   must report "VISIBLE" on the same cluster and configuration, and even then "none"
 *   alone does not prove that the reclaim removed the copy in that run.
 * - The second part passes only if the held update is rejected for its pool map version
 *   (-DER_NOTREPLICA). When it fails because the update succeeded, check the spare's engine
 *   log for "the update which was held is done": only DER_SUCCESS there, for the DTX ID of
 *   "held before the DTX starts", means the held update was accepted. An error means it
 *   was retried later, and the run did not get the timing.
 */
/*
 * seconds for the aggregation to drop the punched dkeys: the EC aggregation, and then the
 * VOS aggregation up to its boundary. Longer than the 30 s of the helper for the EC aggregation:
 * with the punch still there the test does not fail, it passes without testing anything,
 * as the punch is migrated to the spare and hides the stale parity.
 */
#define RSB_AGG_WAIT     60
/* seconds for the scan of a rebuild to be done, with its migration held back */
#define RSB_SCAN_WAIT    60
/* seconds for a rebuild whose migration is released to be done (4 seconds seen) */
#define RSB_REBUILD_WAIT 15
/*
 * seconds for the reclaim after a rebuild to scan the objects, if it does not wait for the
 * update which is held back: it is scheduled 5 seconds after the rebuild, and starts after
 * the DTX resync (9 to 10 seconds seen). Together with the time before, the update must be
 * held for less than an RPC timeout.
 */
#define RSB_RECLAIM_WAIT 25
/* seconds for a held update to complete, at most an RPC timeout for DAOS_OBJ_ATTACH_HANG */
#define RSB_HELD_WAIT    70

/* the update which is held back, with all it refers to */
struct rsb_held {
	daos_event_t ev;
	d_iov_t      dkey_iov;
	d_iov_t      sg_iov;
	d_sg_list_t  sgl;
	daos_iod_t   iod;
	daos_recx_t  recx;
	char         dkey[32];
	char        *buf;
};

/* whether the parity of the stripe is visible on the shard */
static bool
rsb_parity_visible(struct ioreq *req, const char *dkey, int s, uint32_t shard)
{
	d_sg_list_t sgl;
	d_iov_t     sg_iov;
	d_iov_t     dkey_iov;
	daos_iod_t  iod = {0};
	daos_recx_t recx;
	tse_task_t *task;
	char       *buf;
	int         retry, rc;

	buf = malloc(CELL_SIZE);
	assert_non_null(buf);
	recx.rx_idx = DAOS_EC_PARITY_BIT | ((uint64_t)s * CELL_SIZE);
	recx.rx_nr  = CELL_SIZE;
	d_iov_set(&dkey_iov, (void *)dkey, strlen(dkey));
	d_iov_set(&sg_iov, buf, CELL_SIZE);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	d_iov_set(&iod.iod_name, "a_key", strlen("a_key"));
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	for (retry = 0; retry < 60; retry++) {
		task         = NULL;
		iod.iod_size = 1;
		rc           = dc_obj_fetch_task_create(req->oh, DAOS_TX_NONE, 0, &dkey_iov, 1,
							DIOF_TO_SPEC_SHARD, &iod, &sgl, NULL, &shard, NULL,
							NULL, NULL, &task);
		assert_rc_equal(rc, 0);
		rc = dc_task_schedule(task, true);
		if (rc != -DER_INPROGRESS)
			break;
		sleep(1);
	}
	free(buf);
	assert_rc_equal(rc, 0);
	return iod.iod_size != 0;
}

/* whether an application reads nothing from the stripe */
static bool
rsb_stripe_empty(struct ioreq *req, const char *dkey, int s, char *buf)
{
	d_sg_list_t sgl;
	d_iov_t     sg_iov;
	d_iov_t     dkey_iov;
	daos_iod_t  iod = {0};
	daos_recx_t recx;
	int         rc;

	memset(buf, 0, RCL_STRIPE_SIZE);
	d_iov_set(&dkey_iov, (void *)dkey, strlen(dkey));
	d_iov_set(&sg_iov, buf, RCL_STRIPE_SIZE);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	d_iov_set(&iod.iod_name, "a_key", strlen("a_key"));
	iod.iod_nr    = 1;
	iod.iod_size  = 1;
	recx.rx_idx   = (uint64_t)s * RCL_STRIPE_SIZE;
	recx.rx_nr    = RCL_STRIPE_SIZE;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	rc = daos_obj_fetch(req->oh, DAOS_TX_NONE, 0, &dkey_iov, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	return rcl_is_zero(buf, RCL_STRIPE_SIZE);
}

static void
rsb_stale_copy(test_arg_t *arg, bool before_dtx)
{
	struct ioreq     req;
	struct ioreq     req3;
	daos_obj_id_t    oid;
	daos_obj_id_t    oid3;
	daos_recx_t      recx;
	d_rank_t         rank_p;
	d_rank_t         rank_s;
	d_rank_t         rank_s3;
	struct rsb_held *held;
	daos_pool_info_t pinfo = {0};
	uint32_t         map_ver;
	char             dkey[32];
	char             dkey2[32];
	char            *buf;
	uint32_t         dshard = 0;
	uint32_t         pshard;
	int              d, c, i, rc;
	bool             done = false;
	bool             in_time;
	uint32_t         tgt_s;
	uint32_t         tgt_s3;
	bool             stale;
	bool             stale3;
	bool             accepted = false;

	/* two dkeys with the cells on the same shards, a data cell on shard 0 */
	for (d = 0;; d++) {
		rcl_dkey(d, dkey, sizeof(dkey));
		for (c = 0; c < RCL_DATA_NR; c++)
			if (rcl_cell2shard(dkey, c) == dshard)
				break;
		if (c < RCL_DATA_NR)
			break;
	}
	for (d++;; d++) {
		rcl_dkey(d, dkey2, sizeof(dkey2));
		if (rcl_cell2shard(dkey2, 0) == rcl_cell2shard(dkey, 0))
			break;
	}
	/* On the heap, and not freed if the test fails while the update is on its way. */
	D_ALLOC_PTR(held);
	assert_non_null(held);
	held->buf = malloc(RCL_STRIPE_SIZE);
	assert_non_null(held->buf);
	for (d++;; d++) {
		rcl_dkey(d, held->dkey, sizeof(held->dkey));
		if (rcl_cell2shard(held->dkey, 0) == rcl_cell2shard(dkey, 0))
			break;
	}
	pshard = rcl_cell2shard(dkey, RCL_P0);
	oid    = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	rank_p = get_rank_by_oid_shard(arg, oid, pshard);
	print_message("%s/%s: parity shard %u on rank %u\n", dkey, dkey2, pshard, rank_p);
	/* another object with that shard on the same rank, it is not written for now */
	for (i = 0; i < 1000; i++) {
		oid3 = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
		if (get_rank_by_oid_shard(arg, oid3, pshard) == rank_p)
			break;
	}
	assert_true(i < 1000);

	buf = malloc(RCL_STRIPE_SIZE);
	assert_non_null(buf);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);
	ioreq_init(&req3, arg->coh, oid3, DAOS_IOD_ARRAY, arg);
	/* the object is there before, and stays */
	memset(buf, 'a', RCL_STRIPE_SIZE);
	recx.rx_idx = 0;
	recx.rx_nr  = RCL_STRIPE_SIZE;
	insert_recxs(dkey, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf, RCL_STRIPE_SIZE, &req);

	print_message("exclude rank %u: the parity shard goes to its spare\n", rank_p);
	rebuild_pools_ranks(&arg, 1, &rank_p, 1, false);

	rank_s  = get_rank_by_oid_shard(arg, oid, pshard);
	tgt_s   = get_tgt_idx_by_oid_shard(arg, oid, pshard);
	rank_s3 = get_rank_by_oid_shard(arg, oid3, pshard);
	tgt_s3  = get_tgt_idx_by_oid_shard(arg, oid3, pshard);

	/*
	 * The migration is held back on the rank which comes back, so the spares stay in the
	 * layout and get the updates:
	 * - dkey2 is written while the rebuild is running, after the epoch of its reclaim was
	 *   taken;
	 * - dkey3, the first update of the other object, is accepted by its spare before the
	 *   rebuild is done, but is held back there, and is stored only when the reclaim would
	 *   have scanned: an object which is not there, or not committed, is not scanned.
	 */
	print_message("reintegrate rank %u, its migration is held back\n", rank_p);
	rc = daos_debug_set_params(arg->group, rank_p, DMG_KEY_FAIL_LOC,
				   DAOS_REBUILD_TGT_REBUILD_HANG | DAOS_FAIL_ALWAYS, 0, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 60; i++) {
		rc = ctl_pool_reintegrate(arg->dmg_config, arg->pool.pool_uuid, arg->group, rank_p,
					  -1);
		if (rc == 0)
			break;
		sleep(2);
	}
	assert_rc_equal(rc, 0);
	sleep(RSB_SCAN_WAIT);

	print_message("write %s\n", dkey2);
	memset(buf, 'b', RCL_STRIPE_SIZE);
	insert_recxs(dkey2, "a_key", 1, DAOS_TX_NONE, &recx, 1, buf, RCL_STRIPE_SIZE, &req);

	print_message("write %s of the other object, held back on its spare (rank %u)\n",
		      held->dkey, rank_s3);
	if (before_dtx) {
		/*
		 * Hold one update of this object only, not its retry or other updates. The
		 * fail value must be passed with the fail_loc, which always sets it.
		 */
		rc = daos_debug_set_params(arg->group, rank_s3, DMG_KEY_FAIL_LOC,
					   DAOS_OBJ_ATTACH_HANG | DAOS_FAIL_ONCE, oid3.lo, NULL);
	} else {
		rc = daos_debug_set_params(arg->group, rank_s3, DMG_KEY_FAIL_LOC,
					   DAOS_OBJ_UPDATE_HANG | DAOS_FAIL_ALWAYS, 0, NULL);
	}
	assert_rc_equal(rc, 0);
	memset(held->buf, 'c', RCL_STRIPE_SIZE);
	held->recx = recx;
	d_iov_set(&held->dkey_iov, held->dkey, strlen(held->dkey));
	d_iov_set(&held->sg_iov, held->buf, RCL_STRIPE_SIZE);
	held->sgl.sg_nr     = 1;
	held->sgl.sg_nr_out = 0;
	held->sgl.sg_iovs   = &held->sg_iov;
	d_iov_set(&held->iod.iod_name, "a_key", strlen("a_key"));
	held->iod.iod_nr    = 1;
	held->iod.iod_size  = 1;
	held->iod.iod_recxs = &held->recx;
	held->iod.iod_type  = DAOS_IOD_ARRAY;
	rc                  = daos_event_init(&held->ev, DAOS_HDL_INVAL, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_update(req3.oh, DAOS_TX_NONE, 0, &held->dkey_iov, 1, &held->iod, &held->sgl,
			     &held->ev);
	assert_rc_equal(rc, 0);
	/*
	 * From here until the update is done, a failed assertion leaves it on its way: the
	 * teardown lets it go on, and what it uses is not on the stack.
	 */
	sleep(3);
	rc = daos_event_test(&held->ev, DAOS_EQ_NOWAIT, &done);
	assert_rc_equal(rc, 0);
	/* otherwise the spare does not get the update, and this part tests nothing */
	assert_false(done);

	/*
	 * The update must not be held for longer than an RPC timeout: wait for the pool map
	 * of the end of the rebuild, and then only for the reclaim to scan.
	 */
	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	map_ver = pinfo.pi_map_ver;
	print_message("the rebuild goes on\n");
	rc = daos_debug_set_params(arg->group, rank_p, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < RSB_REBUILD_WAIT; i++) {
		rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
		assert_rc_equal(rc, 0);
		if (pinfo.pi_map_ver > map_ver)
			break;
		sleep(1);
	}
	in_time = (i < RSB_REBUILD_WAIT);
	if (before_dtx) {
		/* the spare releases the update itself, after its reclaim scan */
		print_message("the rebuild is %s after %d s, wait for the update of %s\n",
			      in_time ? "done" : "NOT done", i, held->dkey);
	} else {
		if (in_time) {
			print_message("the rebuild is done after %d s, %d s for its reclaim\n", i,
				      RSB_RECLAIM_WAIT);
			sleep(RSB_RECLAIM_WAIT);
		}

		print_message("the update of %s goes on\n", held->dkey);
		rc = daos_debug_set_params(arg->group, rank_s3, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		assert_rc_equal(rc, 0);
	}
	for (i = 0; i < RSB_HELD_WAIT && !done; i++) {
		rc = daos_event_test(&held->ev, 1000 * 1000 /* 1 s */, &done);
		assert_rc_equal(rc, 0);
	}
	assert_true(done);
	rc = held->ev.ev_error;
	if (before_dtx) {
		int rc2;

		print_message("the update of %s is done after %d s: " DF_RC "\n", held->dkey, i,
			      DP_RC(rc));
		/* this also resets the fail value */
		rc2 = daos_debug_set_params(arg->group, rank_s3, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		assert_rc_equal(rc2, 0);
		/* see DAOS_OBJ_ATTACH_HANG for the errors */
		if (rc == -DER_NOTAPPLICABLE)
			fail_msg("no reclaim scanned on the spare while the update was held");
		if (rc == 0) {
			/*
			 * Not rejected for its pool map version: a failure. Go on, to see
			 * whether a stale copy is left on the spare.
			 */
			accepted = true;
		} else {
			assert_rc_equal(rc, -DER_NOTREPLICA);
			rc2 = daos_event_fini(&held->ev);
			assert_rc_equal(rc2, 0);
			/* retry, as the client does itself for -DER_STALE */
			rc = daos_obj_update(req3.oh, DAOS_TX_NONE, 0, &held->dkey_iov, 1,
					     &held->iod, &held->sgl, NULL);
			assert_rc_equal(rc, 0);
			rc = daos_event_init(&held->ev, DAOS_HDL_INVAL, NULL);
		}
	}
	assert_rc_equal(rc, 0);
	rc = daos_event_fini(&held->ev);
	assert_rc_equal(rc, 0);
	/* otherwise the update was stored before the reclaim, and that part tests nothing */
	if (!in_time)
		fail_msg("the rebuild is not done %d seconds after its migration went on",
			 RSB_REBUILD_WAIT);
	/* pool query reports the rebuild in progress until its reclaim is done */
	test_rebuild_wait(&arg, 1);

	print_message("punch %s and %s, %d s for the aggregation to drop them\n", dkey2, held->dkey,
		      RSB_AGG_WAIT);
	punch_dkey(dkey2, DAOS_TX_NONE, &req);
	punch_dkey(held->dkey, DAOS_TX_NONE, &req3);
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
				   DAOS_FORCE_EC_AGG | DAOS_FAIL_ALWAYS, 0, NULL);
	assert_rc_equal(rc, 0);
	sleep(RSB_AGG_WAIT);
	rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_true(rsb_stripe_empty(&req, dkey2, 0, buf));
	assert_true(rsb_stripe_empty(&req3, held->dkey, 0, buf));

	print_message("exclude rank %u again: the spare is the parity shard again\n", rank_p);
	rebuild_pools_ranks(&arg, 1, &rank_p, 1, false);
	/* the same spares as before, where the stale copies would be */
	assert_int_equal(get_rank_by_oid_shard(arg, oid, pshard), rank_s);
	assert_int_equal(get_tgt_idx_by_oid_shard(arg, oid, pshard), tgt_s);
	assert_int_equal(get_rank_by_oid_shard(arg, oid3, pshard), rank_s3);
	assert_int_equal(get_tgt_idx_by_oid_shard(arg, oid3, pshard), tgt_s3);
	stale = rsb_parity_visible(&req, dkey2, 0, pshard);
	print_message("parity of the punched %s on the spare: %s\n", dkey2,
		      stale ? "VISIBLE" : "none");
	stale3 = rsb_parity_visible(&req3, held->dkey, 0, pshard);
	print_message("parity of the punched %s (held back) on the spare: %s\n", held->dkey,
		      stale3 ? "VISIBLE" : "none");
	if (before_dtx)
		print_message("the update of %s which was held back: %s\n", held->dkey,
			      accepted ? "NOT REJECTED for its pool map" : "rejected");

	reintegrate_pools_ranks(&arg, 1, &rank_p, 1, false);
	ioreq_fini(&req3);
	ioreq_fini(&req);
	free(held->buf);
	D_FREE(held);
	free(buf);
	assert_false(stale);
	assert_false(stale3);
	assert_false(accepted);
}

static void
rebuild_ec_reclaim_stale_copy(void **state)
{
	test_arg_t *arg = *state;

	FAULT_INJECTION_REQUIRED();
	print_message("BEGIN %s\n", __FUNCTION__);
	/* the rebuild helpers are collective, and the test is for one process */
	test_runnable_or_skip(arg, 8);
	if (arg->rank_size > 1)
		skip();

	print_message("part 1: an update is held on the spare before its DTX is committed\n");
	rsb_stale_copy(arg, false);
	print_message("part 2: an update is held on the spare before its DTX starts\n");
	rsb_stale_copy(arg, true);
	print_message("END %s\n", __FUNCTION__);
}

/*
 * Read an akey with \a th and compare: an array of \a size bytes at \a off, or (\a single) a
 * single value of \a size bytes; \a expect is what must be there, NULL if nothing must be.
 * \a away: two shards which are taken away for the read, NULL for a read as it is. A read
 * which is wrong is printed with the key, the view and the shards, and counted: returns 1.
 */
static int
ec_read_check(daos_handle_t oh, daos_handle_t th, const char *view, const char *dkey_str,
	      const char *akey_str, bool single, daos_off_t off, daos_size_t size,
	      const char *expect, uint16_t *away, int rebuilt)
{
	d_iov_t     dkey;
	d_iov_t     sg_iov;
	d_sg_list_t sgl = {0};
	daos_iod_t  iod = {0};
	daos_recx_t recx;
	daos_size_t i;
	daos_size_t first = 0;
	daos_size_t bad   = 0;
	char       *buf;
	int         rc;

	buf = calloc(1, size);
	assert_non_null(buf);
	d_iov_set(&dkey, (void *)dkey_str, strlen(dkey_str));
	d_iov_set(&iod.iod_name, (void *)akey_str, strlen(akey_str));
	iod.iod_nr = 1;
	if (single) {
		iod.iod_type = DAOS_IOD_SINGLE;
		iod.iod_size = DAOS_REC_ANY;
	} else {
		/* The record size is given: the read is of several cells, some of them decoded. */
		iod.iod_type  = DAOS_IOD_ARRAY;
		iod.iod_size  = 1;
		recx.rx_idx   = off;
		recx.rx_nr    = size;
		iod.iod_recxs = &recx;
	}
	d_iov_set(&sg_iov, buf, size);
	sgl.sg_nr   = 1;
	sgl.sg_iovs = &sg_iov;

	if (away != NULL) {
		daos_fail_value_set(daos_shard_fail_value(away, 2));
		daos_fail_loc_set(DAOS_FAIL_SHARD_OPEN | DAOS_FAIL_ALWAYS);
	}
	rc = daos_obj_fetch(oh, th, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	daos_fail_loc_set(0);
	daos_fail_value_set(0);

	for (i = 0; rc == 0 && i < size; i++) {
		if (buf[i] == (expect != NULL ? expect[i] : 0))
			continue;
		if (bad++ == 0)
			first = i;
	}
	/* A single value which is not there reads as size 0, one which is there has its size. */
	if (rc == 0 && bad == 0 && single && iod.iod_size != (expect != NULL ? size : 0))
		bad = 1;
	free(buf);
	if (rc == 0 && bad == 0)
		return 0;

	print_message("WRONG: dkey %s akey %s (%s) at %s, expected %s; shards taken away: %d, %d "
		      "(the shard which was rebuilt is %d): " DF_RC ", size " DF_U64 ", " DF_U64
		      " wrong bytes of " DF_U64 ", the first at " DF_U64 "\n",
		      dkey_str, akey_str, single ? "single value" : "array", view,
		      expect != NULL ? "as written" : "nothing", away != NULL ? away[0] : -1,
		      away != NULL ? away[1] : -1, rebuilt, DP_RC(rc), iod.iod_size, bad, size,
		      first);
	return 1;
}

/*
 * ec_read_check() as it is, and, with fault injection, twice without two other shards than
 * the one rebuilt: without it no shard can be taken away, and those would be the same read.
 */
static int
ec_read_check3(daos_handle_t oh, daos_handle_t th, const char *view, const char *dkey_str,
	       const char *akey_str, bool single, daos_off_t off, daos_size_t size,
	       const char *expect, int rebuilt, int shard_nr)
{
	uint16_t away[2];
	int      bad;
	int      pass;

	bad = ec_read_check(oh, th, view, dkey_str, akey_str, single, off, size, expect, NULL,
			    rebuilt);
	for (pass = 1; res_punch && pass < 3; pass++) {
		away[0] = (rebuilt + 2 * pass - 1) % shard_nr;
		away[1] = (rebuilt + 2 * pass) % shard_nr;
		bad += ec_read_check(oh, th, view, dkey_str, akey_str, single, off, size, expect,
				     away, rebuilt);
	}
	return bad;
}

/*
 * REBUILD26: the punch of an akey is replayed for that akey (DAOS-20285).
 *
 * A work item of the migration kept the punch epochs of its akeys by their place in the batch
 * which was enumerated, and replayed them by the place of the akey in its own list of records.
 * The two differ when an akey before has no record left for the shard which is rebuilt: its
 * records are of another cell and were filtered out. The punch of an akey was then not
 * replayed, or replayed for the akey after it.
 *
 * One object, dkeys whose first data cell is on the same shard; the shard of their second
 * data cell is rebuilt. Each dkey has two array akeys with one small extent each, one in the
 * first cell, which is filtered out, and one in the second: partial stripes, of which the
 * parity shards keep replicas while they are not aggregated (the aggregation is disabled),
 * so that both come from a parity shard in one batch. Which of the two akeys is in the cell
 * which is rebuilt, and which of the two is punched, makes the four cases: which akey comes
 * first in the enumeration is not known here, and with either order two of them are wrong
 * without the fix. A snapshot before the punches, one after them; nothing needs fault
 * injection.
 *
 * Five more dkeys, for the punch epoch of an akey whose records take more than one iod when
 * the enumeration is unpacked, or none (see akp_more[]):
 * - one akey with an extent in the cell which is rebuilt and a punched extent in the cell after
 *   it, which comes first and is filtered out: the punch epoch came with that one only;
 * - an array akey and a single value akey which is punched, with either name first: the
 *   single value which comes after the array starts another IO, which had the name of its
 *   akey without the punch epoch;
 * - an akey which is written before a first snapshot and punched after the next one, and one
 *   which is written between the two, with either name first: for the range between the
 *   snapshots the first has its punch epoch and no record, and the second took its place, and
 *   its punch epoch.
 *
 * And dkeys for the epochs of small records (see akp_epoch_write()): akey "a" is written, and
 * after the snapshot akey "b" is written, "a" is punched and written again. What is alive at
 * the second snapshot and was not at the first is "b" and the new "a". When they come in one
 * work of the migration, it wrote both with one update at the lowest of their epochs: the new
 * "a" at the epoch of "b", before the punch of "a", which is replayed for the first snapshot
 * and hid it.
 * - One dkey with extents of 512 bytes in the cell which is rebuilt, a work which is small
 *   enough to be written inline.
 * - AKP_SV_NR dkeys with single values of 512 bytes, which are small enough to be on the
 *   shard of the first data cell only (and on the parity shards): those dkeys have their
 *   first data cell on the shard which is rebuilt.
 * - AKP_PAR_NR dkeys with such single values which have their first parity on the shard
 *   which is rebuilt.
 * Several of each, as the two values of a dkey only come in one work when the reply of the
 * enumeration is not cut between them.
 *
 * With fault injection the engines repeat the first end of the update of each extent which
 * they write by itself, and take the extents of an akey named "fi_empty" as fetched empty
 * (DAOS_REBUILD_EC_EXTENT). AKP_FE_NR dkeys have that akey and two more, all three written
 * at their own epochs after the first snapshot, with small extents in the cell which is
 * rebuilt: the two others have to be there whatever their place in the work is, before or
 * after the one which is fetched empty: half of the dkeys have two which are enumerated
 * before "fi_empty", half two which are enumerated after it, see akp_fe_akeys[]. "fi_empty"
 * itself is not read then: it is missing on the shard which was rebuilt.
 */
#define AKP_SIZE     4096
#define AKP_MORE     5
#define AKP_SV_NR    6
#define AKP_PAR_NR   6
#define AKP_EPOCH    (1 + AKP_SV_NR + AKP_PAR_NR)
#define AKP_FE_NR    6
#define AKP_EXT_SIZE 512
#define AKP_SV_SIZE  512
#define AKP_FE_AKEY  "fi_empty"

/*
 * The two akeys which a dkey of AKP_FE_AKEY has besides it: by turns two which are
 * enumerated before it and two which are enumerated after it. VOS has the keys of up to 15
 * bytes in the order of their first seven bytes read from the last one, see
 * hkey_common_gen().
 */
static const char *akp_fe_akeys[2][2] = {
    {"y0", "y1"},
    {"zzzzzzz0", "zzzzzzz1"},
};

/* What is read of an akey of the further dkeys: at the two snapshots and at the head. */
struct akp_read {
	/* which of the further dkeys */
	int         ar_dkey;
	const char *ar_akey;
	bool        ar_single;
	/* the data cell of the extent: 1 is the one which is rebuilt */
	int         ar_cell;
	bool        ar_there[3];
};

static const struct akp_read akp_more[] = {
    /* dkey 0: "a" has an extent in cell 1 and a punched extent in cell 2, and is punched */
    {0, "a", false, 1, {true, false, false}},
    {0, "a", false, 2, {false, false, false}},
    {0, "keep", false, 1, {true, true, true}},
    /* dkey 1 and 2: an array akey, and a single value akey which is punched */
    {1, "a", false, 1, {true, true, true}},
    {1, "b", true, 0, {true, false, false}},
    {2, "b", false, 1, {true, true, true}},
    {2, "a", true, 0, {true, false, false}},
    /* dkey 3 and 4: the first akey is written before the first snapshot and is punched, the
     * second is written after that snapshot */
    {3, "a", false, 1, {true, false, false}},
    {3, "b", false, 1, {true, true, true}},
    {4, "b", false, 1, {true, false, false}},
    {4, "a", false, 1, {true, true, true}},
};

/* A record of a dkey for the epochs: a small extent in the second cell, or a single value. */
static void
akp_epoch_write(struct ioreq *req, const char *dkey, bool single, const char *akey, char fill)
{
	daos_recx_t recx;
	char        buf[AKP_SV_SIZE];

	memset(buf, fill, sizeof(buf));
	if (single) {
		req->iod_type = DAOS_IOD_SINGLE;
		insert_single(dkey, akey, 0, buf, AKP_SV_SIZE, DAOS_TX_NONE, req);
		req->iod_type = DAOS_IOD_ARRAY;
		return;
	}
	recx.rx_idx = CELL_SIZE;
	recx.rx_nr  = AKP_EXT_SIZE;
	insert_recxs(dkey, akey, 1, DAOS_TX_NONE, &recx, 1, buf, AKP_EXT_SIZE, req);
}

/* Read akey \a akey of a dkey for the epochs: \a fill is what was written, 0 for nothing. */
static int
akp_epoch_check(daos_handle_t oh, daos_handle_t th, const char *view, const char *dkey, bool single,
		const char *akey, char fill, int rebuilt, int shard_nr)
{
	char buf[AKP_SV_SIZE];

	memset(buf, fill, sizeof(buf));
	return ec_read_check3(oh, th, view, dkey, akey, single, single ? 0 : CELL_SIZE,
			      single ? AKP_SV_SIZE : AKP_EXT_SIZE, fill != 0 ? buf : NULL, rebuilt,
			      shard_nr);
}

/* The data of read \a r of akp_more[]. */
static void
akp_more_fill(int r, char *buf)
{
	memset(buf, 'a' + r, AKP_SIZE);
}

/* Write the akeys of dkey \a d of the further dkeys: all of them, or the second one of dkey 3
 * and 4 only (\a second). */
static void
akp_more_write(struct ioreq *req, char (*dkeys)[16], int d, bool second)
{
	daos_recx_t recx;
	char        buf[AKP_SIZE];
	int         r;

	for (r = 0; r < ARRAY_SIZE(akp_more); r++) {
		const struct akp_read *ar = &akp_more[r];

		if (ar->ar_dkey != d)
			continue;
		/* the second akey of dkey 3 and 4 is the one which stays */
		if (d >= 3 && second != ar->ar_there[2])
			continue;

		akp_more_fill(r, buf);
		if (ar->ar_single) {
			req->iod_type = DAOS_IOD_SINGLE;
			insert_single(dkeys[d], ar->ar_akey, 0, buf, AKP_SIZE, DAOS_TX_NONE, req);
			req->iod_type = DAOS_IOD_ARRAY;
			continue;
		}
		recx.rx_idx = ar->ar_cell * (daos_off_t)CELL_SIZE;
		recx.rx_nr  = AKP_SIZE;
		insert_recxs(dkeys[d], ar->ar_akey, 1, DAOS_TX_NONE, &recx, 1, buf, AKP_SIZE, req);
		/* the extent which is never read: it is punched at once */
		if (!ar->ar_there[0])
			punch_recxs(dkeys[d], ar->ar_akey, &recx, 1, DAOS_TX_NONE, req);
	}
}

struct akp_case {
	/* akey "a" is in the cell which is rebuilt, else akey "b" */
	bool ac_a_rebuilt;
	/* the akey which is punched is the one in the cell which is rebuilt */
	bool ac_punch_rebuilt;
	/* the dkey is punched after the second snapshot */
	bool ac_punch_dkey;
};

static const struct akp_case akp_cases[] = {
    {true, true, false},
    {true, false, false},
    {false, true, false},
    {false, false, false},
};

/* The first of the dkeys for the epochs. */
#define AKP_E0 (ARRAY_SIZE(akp_cases) + AKP_MORE)

static void
rebuild_ec_akey_punch_name(void **state)
{
	test_arg_t        *arg   = *state;
	daos_pool_info_t   pinfo = {.pi_bits = DPI_REBUILD_STATUS};
	daos_epoch_range_t epr;
	daos_handle_t      th[2];
	daos_epoch_t       snap[2];
	daos_epoch_t       snap_first;
	daos_obj_id_t      oid;
	struct ioreq       req;
	daos_recx_t        recx;
	d_rank_t           rank;
	char               dkeys[ARRAY_SIZE(akp_cases) + AKP_MORE + AKP_EPOCH + AKP_FE_NR][16];
	char               akey[16];
	char               name[16];
	char               buf[2][AKP_SIZE];
	const char        *views[3] = {"the snapshot before the punch",
				       "the snapshot after the akey punch", "the head"};
	uint64_t           hash;
	int                start = -1;
	int                shard_nr;
	int                rebuilt;
	int                bad = 0;
	int                nr  = 0;
	int                c;
	int                d;
	int                r;
	int                v;
	int                i;
	int                rc;

	test_runnable_or_skip(arg, 6);
	if (arg->rank_size > 1)
		skip();

	/* The replicas of the partial stripes stay on the parity shards. */
	rc = daos_pool_set_prop(arg->pool.pool_uuid, "reclaim", "disabled");
	assert_rc_equal(rc, 0);

	oid      = daos_test_oid_gen(arg->coh, OC_EC_4P2G1, 0, 0, arg->myrank);
	shard_nr = ec_data_nr_get(oid) + ec_parity_nr_get(oid);
	ioreq_init(&req, arg->coh, oid, DAOS_IOD_ARRAY, arg);

	/* The shard of the first data cell of a dkey is given by its hash, as in
	 * obj_ec_shard_off(). The dkeys of the small single values have their first data
	 * cell, which is where such a value is, or their first parity on the shard which is
	 * rebuilt. */
	for (i = 0; nr < ARRAY_SIZE(dkeys); i++) {
		int e    = nr - (int)AKP_E0;
		int want = 0;

		assert_true(i < 4096);
		sprintf(name, "akp_%d", i);
		hash = d_hash_murmur64((const unsigned char *)name, strlen(name), 5731);
		if (start < 0)
			start = hash % shard_nr;
		if (e >= 1 && e < 1 + AKP_SV_NR)
			want = 1;
		else if (e >= 1 + AKP_SV_NR && e < AKP_EPOCH)
			want = 1 + shard_nr - ec_data_nr_get(oid);
		if (hash % shard_nr != (start + want) % shard_nr)
			continue;
		strcpy(dkeys[nr++], name);
	}
	nr      = ARRAY_SIZE(akp_cases);
	rebuilt = (start + 1) % shard_nr;
	rank    = get_rank_by_oid_shard(arg, oid, rebuilt);
	print_message("the first data cell of %d dkeys is on shard %d; shard %d, on rank %u, is "
		      "rebuilt: their second data cell, the first one of %d more, and the first "
		      "parity of %d more\n",
		      (int)ARRAY_SIZE(dkeys) - AKP_SV_NR - AKP_PAR_NR, start, rebuilt, rank,
		      AKP_SV_NR, AKP_PAR_NR);

	for (c = 0; c < nr; c++) {
		for (i = 0; i < 2; i++) {
			/* i == 0: akey "a". The cell which is rebuilt is the second one. */
			bool in_rebuilt = (i == 0) == akp_cases[c].ac_a_rebuilt;

			recx.rx_idx = in_rebuilt ? CELL_SIZE : 0;
			recx.rx_nr  = AKP_SIZE;
			memset(buf[i], 'A' + 2 * c + i, AKP_SIZE);
			insert_recxs(dkeys[c], i == 0 ? "a" : "b", 1, DAOS_TX_NONE, &recx, 1,
				     buf[i], AKP_SIZE, &req);
		}
	}
	for (d = 0; d < AKP_MORE; d++)
		akp_more_write(&req, &dkeys[ARRAY_SIZE(akp_cases)], d, false);
	for (d = 0; d < AKP_EPOCH; d++)
		akp_epoch_write(&req, dkeys[AKP_E0 + d], d >= 1, "a", 'o');
	rc = daos_cont_create_snap(arg->coh, &snap_first, NULL, NULL);
	assert_rc_equal(rc, 0);
	for (d = 3; d < AKP_MORE; d++)
		akp_more_write(&req, &dkeys[ARRAY_SIZE(akp_cases)], d, true);
	rc = daos_cont_create_snap(arg->coh, &snap[0], NULL, NULL);
	assert_rc_equal(rc, 0);
	for (c = 0; c < nr; c++) {
		bool punch_a = akp_cases[c].ac_a_rebuilt == akp_cases[c].ac_punch_rebuilt;

		punch_akey(dkeys[c], punch_a ? "a" : "b", DAOS_TX_NONE, &req);
	}
	/* of the further dkeys: the akey which is read before the punches and not after them */
	for (r = 0; r < ARRAY_SIZE(akp_more); r++) {
		if (akp_more[r].ar_there[0] && !akp_more[r].ar_there[1])
			punch_akey(dkeys[ARRAY_SIZE(akp_cases) + akp_more[r].ar_dkey],
				   akp_more[r].ar_akey, DAOS_TX_NONE, &req);
	}
	/* the dkeys for the epochs: "b", the punch of "a", "a" again */
	for (d = 0; d < AKP_EPOCH; d++) {
		akp_epoch_write(&req, dkeys[AKP_E0 + d], d >= 1, "b", 'b');
		punch_akey(dkeys[AKP_E0 + d], "a", DAOS_TX_NONE, &req);
		akp_epoch_write(&req, dkeys[AKP_E0 + d], d >= 1, "a", 'n');
	}
	/* the dkeys of the akey which is fetched empty: three akeys, each at its own epoch */
	for (d = 0; d < AKP_FE_NR; d++) {
		akp_epoch_write(&req, dkeys[AKP_E0 + AKP_EPOCH + d], false, AKP_FE_AKEY, 'e');
		for (i = 0; i < 2; i++) {
			strcpy(akey, akp_fe_akeys[d % 2][i]);
			akp_epoch_write(&req, dkeys[AKP_E0 + AKP_EPOCH + d], false, akey, '0' + i);
		}
	}
	rc = daos_cont_create_snap(arg->coh, &snap[1], NULL, NULL);
	assert_rc_equal(rc, 0);
	for (c = 0; c < nr; c++) {
		if (akp_cases[c].ac_punch_dkey)
			punch_dkey(dkeys[c], DAOS_TX_NONE, &req);
	}

	if (res_punch) {
		/* the fail value, 1 | 2, is set with the fail_loc, as its extra value */
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC,
					   DAOS_REBUILD_EC_EXTENT | DAOS_FAIL_ALWAYS, 3, NULL);
		assert_rc_equal(rc, 0);
	}
	rebuild_single_pool_rank(arg, rank, false);
	if (res_punch) {
		rc = daos_debug_set_params(arg->group, -1, DMG_KEY_FAIL_LOC, 0, 0, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = daos_pool_query(arg->pool.poh, NULL, &pinfo, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(pinfo.pi_rebuild_st.rs_state, DRS_COMPLETED);
	assert_rc_equal(pinfo.pi_rebuild_st.rs_errno, 0);

	for (v = 0; v < 2; v++) {
		rc = daos_tx_open_snap(arg->coh, snap[v], &th[v], NULL);
		assert_rc_equal(rc, 0);
	}
	for (c = 0; c < nr; c++) {
		bool punch_a = akp_cases[c].ac_a_rebuilt == akp_cases[c].ac_punch_rebuilt;

		for (v = 0; v < 3; v++) {
			for (i = 0; i < 2; i++) {
				bool in_rebuilt = (i == 0) == akp_cases[c].ac_a_rebuilt;
				bool there;

				memset(buf[i], 'A' + 2 * c + i, AKP_SIZE);
				there = v == 0 || ((i == 0) != punch_a &&
						   !(v == 2 && akp_cases[c].ac_punch_dkey));
				bad += ec_read_check3(req.oh, v < 2 ? th[v] : DAOS_TX_NONE,
						      views[v], dkeys[c], i == 0 ? "a" : "b", false,
						      in_rebuilt ? CELL_SIZE : 0, AKP_SIZE,
						      there ? buf[i] : NULL, rebuilt, shard_nr);
			}
		}
	}
	for (r = 0; r < ARRAY_SIZE(akp_more); r++) {
		const struct akp_read *ar = &akp_more[r];

		akp_more_fill(r, buf[0]);
		for (v = 0; v < 3; v++)
			bad += ec_read_check3(req.oh, v < 2 ? th[v] : DAOS_TX_NONE, views[v],
					      dkeys[ARRAY_SIZE(akp_cases) + ar->ar_dkey],
					      ar->ar_akey, ar->ar_single,
					      ar->ar_cell * (daos_off_t)CELL_SIZE, AKP_SIZE,
					      ar->ar_there[v] ? buf[0] : NULL, rebuilt, shard_nr);
	}
	for (d = 0; d < AKP_EPOCH; d++) {
		for (v = 0; v < 3; v++) {
			daos_handle_t view = v < 2 ? th[v] : DAOS_TX_NONE;

			bad += akp_epoch_check(req.oh, view, views[v], dkeys[AKP_E0 + d], d >= 1,
					       "a", v == 0 ? 'o' : 'n', rebuilt, shard_nr);
			bad += akp_epoch_check(req.oh, view, views[v], dkeys[AKP_E0 + d], d >= 1,
					       "b", v == 0 ? 0 : 'b', rebuilt, shard_nr);
		}
	}
	for (d = 0; d < AKP_FE_NR; d++) {
		for (v = 0; v < 3; v++) {
			daos_handle_t view = v < 2 ? th[v] : DAOS_TX_NONE;

			for (i = 0; i < 2; i++) {
				strcpy(akey, akp_fe_akeys[d % 2][i]);
				bad += akp_epoch_check(req.oh, view, views[v],
						       dkeys[AKP_E0 + AKP_EPOCH + d], false, akey,
						       v == 0 ? 0 : '0' + i, rebuilt, shard_nr);
			}
			if (!res_punch)
				bad += akp_epoch_check(
				    req.oh, view, views[v], dkeys[AKP_E0 + AKP_EPOCH + d], false,
				    AKP_FE_AKEY, v == 0 ? 0 : 'e', rebuilt, shard_nr);
		}
	}
	for (v = 0; v < 2; v++) {
		rc = daos_tx_close(th[v], NULL);
		assert_rc_equal(rc, 0);
		epr.epr_lo = epr.epr_hi = snap[v];
		rc                      = daos_cont_destroy_snap(arg->coh, epr, NULL);
		assert_rc_equal(rc, 0);
	}
	epr.epr_lo = epr.epr_hi = snap_first;
	rc                      = daos_cont_destroy_snap(arg->coh, epr, NULL);
	assert_rc_equal(rc, 0);
	ioreq_fini(&req);
	assert_int_equal(bad, 0);
}

static const struct CMUnitTest rebuild_tests[] = {
    {"REBUILD0: rebuild all update types with data tgt fail", rebuild_fail_data,
     rebuild_ec_8nodes_rf1_setup, test_teardown},
    {"REBUILD1: rebuild all update types with parity tgt fail", rebuild_fail_parity,
     rebuild_ec_8nodes_rf1_setup, test_teardown},
    {"REBUILD2: rebuild2p all update types with data tgt fail", rebuild2p_fail_data,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD3: rebuild2p all update types with 2 parity tgts fail", rebuild2p_fail_2parity,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD4: rebuild with mixed partial/full stripe", rebuild_mixed_stripes,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD5: rebuild dfs io with data(s0 / s1 / s3) tgt fail", rebuild_dfs_fail_data,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD6: rebuild dfs io with 2 data tgts fail", rebuild_dfs_fail_2data,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD7: rebuild dfs io with 1 data 1 parity tgts fail", rebuild_dfs_fail_data_parity,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD8: rebuild dfs io with sequential tgts fail", rebuild_dfs_fail_seq,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD9: rebuild multiple group EC object", rebuild_multiple_group_ec_object,
     rebuild_ec_8nodes_rf1_setup, test_teardown},
    {"REBUILD10: rebuild EC dkey enumeration", rebuild_ec_dkey_enumeration,
     rebuild_ec_8nodes_rf1_setup, test_teardown},
    {"REBUILD11: rebuild EC multi-stripes @ different epochs", rebuild_ec_multi_stripes,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD12: rebuild EC parity with multiple group", rebuild_ec_parity_multi_group,
     rebuild_ec_8nodes_rf1_setup, test_teardown},
    {"REBUILD13: rebuild EC snapshot with data shard", rebuild_ec_snapshot_data_shard,
     rebuild_ec_8nodes_setup, rebuild_ec_fi_teardown},
    {"REBUILD14: rebuild EC snapshot with parity shard", rebuild_ec_snapshot_parity_shard,
     rebuild_ec_8nodes_setup, rebuild_ec_fi_teardown},
    {"REBUILD15: rebuild parity over write", rebuild_ec_parity_overwrite, rebuild_ec_8nodes_setup,
     test_teardown},
    {"REBUILD16: EC rebuild then aggregation", rebuild_ec_then_aggregation, rebuild_ec_8nodes_setup,
     test_teardown},
    {"REBUILD17: multiple shards in the same target after rebuild", rebuild_ec_multiple_shards,
     rebuild_ec_6nodes_setup, test_teardown},
    {"REBUILD18: multiple shards fail tgts", rebuild_ec_multiple_failure_tgts,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD19: fail parity shard and data shards after overwrite",
     rebuild_ec_overwrite_fail_parity_data, rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD20: fail parity shard and data shards after overwrite with aggregation",
     rebuild_ec_overwrite_fail_parity_data_with_parity, rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD21: combine multiple rebuild operation for EC", rebuild_ec_combined_ops,
     rebuild_ec_6nodes_setup, test_teardown},
    {"REBUILD22: EC reint data loss through parity replica epoch inflation",
     rebuild_ec_reint_parity_epoch_inflation, rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD23: EC parity below a newer update after rebuild", rebuild_ec_parity_below_newer,
     rebuild_ec_8nodes_setup, test_teardown},
    {"REBUILD24: EC rebuild waits for global EC aggregation pause", rebuild_ec_global_agg_pause,
     rebuild_ec_8nodes_setup, rebuild_ec_fi_teardown},
    {"REBUILD25: reclaim leaves no stale copy on the spare", rebuild_ec_reclaim_stale_copy,
     rebuild_ec_8nodes_setup, rebuild_ec_fi_teardown},
    {"REBUILD26: the punch of an akey is replayed for that akey", rebuild_ec_akey_punch_name,
     rebuild_ec_8nodes_setup, rebuild_ec_fi_teardown},
};

int
run_daos_rebuild_simple_ec_test(int rank, int size, int *sub_tests,
				int sub_tests_size)
{
	int rc = 0;

	par_barrier(PAR_COMM_WORLD);
	if (sub_tests_size == 0) {
		sub_tests_size = ARRAY_SIZE(rebuild_tests);
		sub_tests = NULL;
	}

	rc = run_daos_sub_tests_only("DAOS_Rebuild_EC", rebuild_tests, ARRAY_SIZE(rebuild_tests),
				     sub_tests, sub_tests_size);

	par_barrier(PAR_COMM_WORLD);

	return rc;
}
