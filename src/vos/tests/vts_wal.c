/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2026 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of vos/tests/
 *
 * vos/tests/vts_wal.c
 */
#define D_LOGFAC	DD_FAC(tests)

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <vos_internal.h>
#include "vts_io.h"

#define WAL_IO_KEYS		31
#define WAL_POOL_REFILLS	3
#define WAL_IO_MULTI_KEYS	10000
#define WAL_OBJ_KEYS		31

/** Build a single-bucket allocation request for the given bucket id. */
#define BKT_REQ(id)                                                                                \
	(&(umem_bucket_req_t){.ubr_bkt_ids = &(uint32_t){id}, .ubr_bkt_cnt = 1, .ubr_bkt_max = 1})

/* Define WAL_IO_EXTRA_CHK to one for comprehensive type checking */
#define WAL_IO_EXTRA_CHK	0

static int type_list[] = {
	0,
	DAOS_OT_AKEY_UINT64,
#if WAL_IO_EXTRA_CHK == 1
	DAOS_OT_AKEY_LEXICAL,
	DAOS_OT_DKEY_UINT64,
	DAOS_OT_DKEY_LEXICAL,
	DAOS_OT_MULTI_LEXICAL,
#endif
	DAOS_OT_MULTI_UINT64,
};

static int num_keys;
static enum daos_otype_t otype;

struct io_test_flag {
	char		*tf_str;
	unsigned int	 tf_bits;
};

static struct io_test_flag io_test_flags[] = {
	{ .tf_str = "default", .tf_bits = 0, },
	{ .tf_str = "ZC", .tf_bits = TF_ZERO_COPY, }, /* atomic_copy */
	{ .tf_str = "extent", .tf_bits = TF_REC_EXT, },
	{ .tf_str = "ZC + extent", .tf_bits = TF_ZERO_COPY | TF_REC_EXT, },
	{ .tf_str = NULL, },
};

/* mirror of enum in vos/tests/vts_common.c */
enum {
	TCX_NONE,
	TCX_PO_CREATE_OPEN,
	TCX_CO_CREATE,
	TCX_CO_OPEN,
	TCX_READY,
};

struct wal_test_args {
	char	*wta_clone;
	void	*wta_buf;
	int	 wta_buf_sz;
	bool	 wta_no_replay;
	bool	 wta_checkpoint;
};

static int
teardown_wal_test(void **state)
{
	struct wal_test_args	*arg = *state;

	if (arg == NULL) {
		print_message("state not set, likely due to group-setup issue\n");
		return 0;
	}

	unlink(arg->wta_clone);
	D_FREE(arg->wta_clone);
	D_FREE(arg->wta_buf);
	D_FREE(arg);
	return 0;
}

static int
setup_wal_test(void **state)
{
	struct wal_test_args	*arg = NULL;
	char			*pool_name;
	int			 rc;

	D_ALLOC(arg, sizeof(struct wal_test_args));
	if (arg == NULL)
		return -1;

	arg->wta_buf_sz = (32UL << 20);	/* 32MB */
	D_ALLOC(arg->wta_buf, arg->wta_buf_sz);
	if (arg->wta_buf == NULL)
		goto error;

	D_ASPRINTF(arg->wta_clone, "%s/pool_clone", vos_path);
	if (arg->wta_clone == NULL)
		goto error;

	rc = vts_pool_fallocate(&pool_name);
	if (rc)
		goto error;

	rc = rename(pool_name, arg->wta_clone);
	if (rc) {
		unlink(pool_name);
		free(pool_name);
		goto error;
	}
	free(pool_name);

	*state = arg;
	return 0;
error:
	D_FREE(arg->wta_clone);
	D_FREE(arg->wta_buf);
	D_FREE(arg);
	return -1;
}

static int
copy_pool_file(struct wal_test_args *arg, const char *src_pool, const char *dst_pool)
{
	struct stat	lstat;
	uint64_t	copy_sz, left;
	int		src_fd, dst_fd, rc;

	rc = stat(src_pool, &lstat);
	if (rc != 0) {
		D_ERROR("Stat source pool:%s failed. %s\n", src_pool, strerror(errno));
		return -1;
	}

	src_fd = open(src_pool, O_RDONLY);
	if (src_fd < 0) {
		D_ERROR("Open source pool:%s failed. %s\n", src_pool, strerror(errno));
		return -1;
	}

	dst_fd = open(dst_pool, O_WRONLY);
	if (dst_fd < 0) {
		D_ERROR("Open dest pool:%s failed. %s\n", dst_pool, strerror(errno));
		close(src_fd);
		return -1;
	}

	left = lstat.st_size;
	while (left > 0) {
		ssize_t	read_sz;

		copy_sz = min(left, arg->wta_buf_sz);

		read_sz = read(src_fd, arg->wta_buf, copy_sz);
		if (read_sz < copy_sz) {
			D_ERROR("Failed to read "DF_U64" bytes from source pool:%s. %s\n",
				copy_sz, src_pool, strerror(errno));
			rc = -1;
			break;
		}

		read_sz = write(dst_fd, arg->wta_buf, copy_sz);
		if (read_sz < copy_sz) {
			D_ERROR("Failed to write "DF_U64" bytes to dest pool:%s. %s\n",
				copy_sz, dst_pool, strerror(errno));
			rc = -1;
			break;
		}
		left -= copy_sz;
	}

	close(src_fd);
	close(dst_fd);
	return rc;
}

static inline int
save_pool(struct wal_test_args *arg, const char *pool_name)
{
	return copy_pool_file(arg, pool_name, arg->wta_clone);
}

static inline int
restore_pool(struct wal_test_args *arg, const char *pool_name)
{
	return copy_pool_file(arg, arg->wta_clone, pool_name);
}

static inline char *
media2str(unsigned int media)
{
	switch (media) {
	case DAOS_MEDIA_SCM:
		return "SCM";
	case DAOS_MEDIA_NVME:
		return "NVMe";
	default:
		return "Unknown";
	}
}

static int
compare_pool_info(vos_pool_info_t *info1, vos_pool_info_t *info2)
{
	struct vos_pool_space	*vps1 = &info1->pif_space;
	struct vos_pool_space	*vps2 = &info2->pif_space;
	struct vea_attr		*attr1 = &vps1->vps_vea_attr;
	struct vea_attr		*attr2 = &vps2->vps_vea_attr;
	unsigned int		 media;

	if (info1->pif_cont_nr != info2->pif_cont_nr) {
		print_error("cont nr is different, %lu != %lu\n",
			    info1->pif_cont_nr, info2->pif_cont_nr);
		return 1;
	}

	for (media = DAOS_MEDIA_SCM; media < DAOS_MEDIA_MAX; media++) {
		if (vps1->vps_space.s_total[media] != vps2->vps_space.s_total[media]) {
			print_error("Total space for %s is different, %lu != %lu\n",
				    media2str(media), vps1->vps_space.s_total[media],
				    vps2->vps_space.s_total[media]);
			return 1;
		}
		if (vps1->vps_space.s_free[media] != vps2->vps_space.s_free[media]) {
			print_error("Free space for %s is different, %lu != %lu\n",
				    media2str(media), vps1->vps_space.s_free[media],
				    vps2->vps_space.s_free[media]);
			return 1;
		}
	}

	if (memcmp(&vps1->vps_vea_attr, &vps2->vps_vea_attr, sizeof(struct vea_attr))) {
		print_error("VEA attr is different:\n");
		print_error("compat:%u/%u, blk_sz:%u/%u, hdr_blks:%u/%u, large_thresh:%u/%u, "
			    "tot_blks:%lu/%lu, free_blks:%lu/%lu\n",
			    attr1->va_compat, attr2->va_compat, attr1->va_blk_sz, attr2->va_blk_sz,
			    attr1->va_hdr_blks, attr2->va_hdr_blks, attr1->va_large_thresh,
			    attr2->va_large_thresh, attr1->va_tot_blks, attr2->va_tot_blks,
			    attr1->va_free_blks, attr2->va_free_blks);
		return 1;
	}

	return 0;
}

static void
wait_cb(void *arg, uint64_t chkpt_tx, uint64_t *committed_tx)
{
	uint64_t *committed_id = arg;

	*committed_tx = *committed_id;
	return;
}

static void
update_cb(void *arg, uint64_t id, uint32_t used_blocks, uint32_t total_blocks)
{
	uint64_t *committed_id = arg;

	*committed_id = id;
	return;
}

/* Create pool & cont, clear content in tmpfs, open pool by meta blob loading & WAL replay */
static void
wal_tst_pool_cont(void **state)
{
	struct wal_test_args	*arg = *state;
	char			*pool_name;
	uuid_t			 pool_id, cont_id;
	daos_handle_t		 poh, coh;
	vos_pool_info_t		 pool_info1 = { 0 }, pool_info2 = { 0 };
	int			 rc;

	if (arg->wta_no_replay)
		FAULT_INJECTION_REQUIRED();

	uuid_generate(pool_id);
	uuid_generate(cont_id);

	/* Create VOS pool file */
	rc = vts_pool_fallocate(&pool_name);
	assert_int_equal(rc, 0);

	/* Save the empty pool file */
	rc = save_pool(arg, pool_name);
	assert_int_equal(rc, 0);

	/* Create pool: Create meta & WAL blobs, write meta & WAL header */
	rc = vos_pool_create(pool_name, pool_id, 0 /* scm_sz */, VPOOL_1G, 0 /* meta_sz */,
			     VOS_POF_EXTERNAL_CHKPT, 0 /* version */, NULL);
	assert_int_equal(rc, 0);

	/* Create cont: write WAL */
	rc = vos_pool_open(pool_name, pool_id, VOS_POF_EXTERNAL_CHKPT, &poh);
	assert_int_equal(rc, 0);

	rc = vos_cont_create(poh, cont_id);
	assert_int_equal(rc, 0);

	/* Query the pool info before restart */
	rc = vos_pool_query(poh, &pool_info1);
	assert_rc_equal(rc, 0);

	/* checkpoint pool */
	if (arg->wta_checkpoint) {
		struct umem_store	*store;
		uint64_t		 committed_id;

		vos_pool_checkpoint_init(poh, update_cb, wait_cb, &committed_id, &store);
		rc = vos_pool_checkpoint(poh);
		assert_rc_equal(rc, 0);
		vos_pool_checkpoint_fini(poh);
	}

	rc = vos_pool_close(poh);
	assert_int_equal(rc, 0);

	/* Restore pool content from the empty clone */
	rc = restore_pool(arg, pool_name);
	assert_int_equal(rc, 0);

	/* disable WAL replay to verify checkpoint works as expected */
	if (arg->wta_no_replay)
		daos_fail_loc_set(DAOS_WAL_NO_REPLAY | DAOS_FAIL_ALWAYS);

	/* Open pool: Open meta & WAL blobs, load meta & WAL header, replay WAL */
	rc = vos_pool_open(pool_name, pool_id, VOS_POF_EXTERNAL_CHKPT, &poh);
	assert_int_equal(rc, 0);

	/* Open cont */
	rc = vos_cont_open(poh, cont_id, &coh);
	assert_int_equal(rc, 0);

	/* Close cont */
	rc = vos_cont_close(coh);
	assert_rc_equal(rc, 0);

	/* Query pool info */
	rc = vos_pool_query(poh, &pool_info2);
	assert_rc_equal(rc, 0);

	/* Compare pool info */
	rc = compare_pool_info(&pool_info1, &pool_info2);
	assert_rc_equal(rc, 0);

	/* Destroy cont */
	rc = vos_cont_destroy(poh, cont_id);
	assert_rc_equal(rc, 0);

	/* Close pool: Flush meta & WAL header, close meta & WAL blobs */
	rc = vos_pool_close(poh);
	assert_int_equal(rc, 0);

	/* Destroy pool: Destroy meta & WAL blobs */
	rc = vos_pool_destroy(pool_name, pool_id);
	assert_int_equal(rc, 0);

	free(pool_name);
}

/* Re-open pool */
static void
wal_pool_refill(struct io_test_args *arg)
{
	daos_handle_t		poh, coh;
	vos_pool_info_t		pool_info1 = { 0 }, pool_info2 = { 0 };
	int			rc;
	struct vos_test_ctx	*tcx = &arg->ctx;

	rc = vos_cont_close(tcx->tc_co_hdl);
	assert_rc_equal(rc, 0);
	tcx->tc_step = TCX_CO_CREATE;
	poh = tcx->tc_po_hdl;

	/* Query pool usage */
	rc = vos_pool_query(poh, &pool_info1);
	assert_rc_equal(rc, 0);

	/* checkpoint pool if needed */
	if (arg->checkpoint || arg->fail_checkpoint) {
		struct umem_store	*store;
		uint64_t		 committed_id;

		vos_pool_checkpoint_init(poh, update_cb, wait_cb, &committed_id, &store);
		if (arg->fail_checkpoint) {
			daos_fail_loc_set(DAOS_MEM_FAIL_CHECKPOINT | DAOS_FAIL_ALWAYS);
			rc = vos_pool_checkpoint(poh);
			assert_rc_equal(rc, -DER_AGAIN);
		} else {
			rc = vos_pool_checkpoint(poh);
			assert_rc_equal(rc, 0);
		}
		vos_pool_checkpoint_fini(poh);
	}

	/* Close pool: Flush meta & WAL header, close meta & WAL blobs */
	rc = vos_pool_close(poh);
	assert_rc_equal(rc, 0);
	tcx->tc_step = TCX_NONE;

	if (arg->no_replay) {
		D_ASSERT(arg->fail_checkpoint == false);
		D_ASSERT(arg->checkpoint == true);
		daos_fail_loc_set(DAOS_WAL_NO_REPLAY | DAOS_FAIL_ALWAYS);
	}

	if (arg->fail_replay) {
		daos_fail_loc_set(DAOS_WAL_FAIL_REPLAY | DAOS_FAIL_ALWAYS);
		daos_fail_value_set(1000);
		poh = DAOS_HDL_INVAL;
		rc  = vos_pool_open(tcx->tc_po_name, tcx->tc_po_uuid, VOS_POF_EXTERNAL_CHKPT, &poh);
		assert_rc_equal(rc, -DER_AGAIN);
		daos_fail_loc_set(0);
	}

	/* Open pool: Open meta & WAL blobs, load meta & WAL header, replay WAL */
	poh = DAOS_HDL_INVAL;
	rc  = vos_pool_open(tcx->tc_po_name, tcx->tc_po_uuid, VOS_POF_EXTERNAL_CHKPT, &poh);
	assert_rc_equal(rc, 0);
	tcx->tc_po_hdl = poh;
	tcx->tc_step = TCX_CO_CREATE;

	/* Query pool info */
	rc = vos_pool_query(poh, &pool_info2);
	assert_rc_equal(rc, 0);

	/* Compare pool info */
	rc = compare_pool_info(&pool_info1, &pool_info2);
	assert_rc_equal(rc, 0);

	rc = vos_cont_open(poh, tcx->tc_co_uuid, &coh);
	assert_rc_equal(rc, 0);
	tcx->tc_co_hdl = coh;
	tcx->tc_step = TCX_READY;
}

/* Basic I/O test */
static void
wal_kv_basic(void **state)
{
	struct io_test_args	*arg = *state;
	daos_unit_oid_t		 oid;
	char			 dkey[UPDATE_DKEY_SIZE] = { 0 };
	char			 akey_sv_s[UPDATE_AKEY_SIZE] = { 0 };
	char			 akey_ev_s[UPDATE_AKEY_SIZE] = { 0 };
	char			 akey_sv_l[UPDATE_AKEY_SIZE] = { 0 };
	char			 akey_ev_l[UPDATE_AKEY_SIZE] = { 0 };
	daos_epoch_t		 epc_lo = 100, epoch;
	daos_recx_t		 recx = {.rx_idx = 0, .rx_nr = 1};
	char			*buf_s[2], *buf_l[2];
	char			*buf_v;
	unsigned int		 small_sz = 16, large_sz = 8192;
	int			 i;

	if (arg->no_replay)
		FAULT_INJECTION_REQUIRED();

	oid = dts_unit_oid_gen(0, 0);

	dts_key_gen(dkey, UPDATE_DKEY_SIZE, UPDATE_DKEY);
	dts_key_gen(akey_sv_s, UPDATE_AKEY_SIZE, UPDATE_AKEY);
	dts_key_gen(akey_sv_l, UPDATE_AKEY_SIZE, UPDATE_AKEY);
	dts_key_gen(akey_ev_s, UPDATE_AKEY_SIZE, UPDATE_AKEY);
	dts_key_gen(akey_ev_l, UPDATE_AKEY_SIZE, UPDATE_AKEY);

	for (i = 0; i < 2; i++) {
		D_ALLOC(buf_s[i], small_sz);
		assert_non_null(buf_s[i]);

		D_ALLOC(buf_l[i], large_sz);
		assert_non_null(buf_l[i]);
	}
	D_ALLOC(buf_v, large_sz);
	assert_non_null(buf_v);

	/* Update small EV/SV, large EV/SV (located on data blob) */
	epoch = epc_lo;
	update_value(arg, oid, epoch++, 0, dkey, akey_ev_s, DAOS_IOD_ARRAY, small_sz,
		     &recx, buf_s[0]);
	update_value(arg, oid, epoch++, 0, dkey, akey_sv_s, DAOS_IOD_SINGLE, small_sz,
		     &recx, buf_s[1]);
	update_value(arg, oid, epoch++, 0, dkey, akey_ev_l, DAOS_IOD_ARRAY, large_sz,
		     &recx, buf_l[0]);
	update_value(arg, oid, epoch++, 0, dkey, akey_sv_l, DAOS_IOD_SINGLE, large_sz,
		     &recx, buf_l[1]);

	/* Re-open pool and repaly WAL */
	wal_pool_refill(arg);

	/* Verify all values */
	epoch = epc_lo;
	fetch_value(arg, oid, epoch++, 0, dkey, akey_ev_s, DAOS_IOD_ARRAY, small_sz,
		    &recx, buf_v);
	assert_memory_equal(buf_v, buf_s[0], small_sz);

	fetch_value(arg, oid, epoch++, 0, dkey, akey_sv_s, DAOS_IOD_SINGLE, small_sz,
		    &recx, buf_v);
	assert_memory_equal(buf_v, buf_s[1], small_sz);

	fetch_value(arg, oid, epoch++, 0, dkey, akey_ev_l, DAOS_IOD_ARRAY, large_sz,
		    &recx, buf_v);
	assert_memory_equal(buf_v, buf_l[0], large_sz);

	fetch_value(arg, oid, epoch++, 0, dkey, akey_sv_l, DAOS_IOD_SINGLE, large_sz,
		    &recx, buf_v);
	assert_memory_equal(buf_v, buf_l[1], large_sz);

	for (i = 0; i < 2; i++) {
		D_FREE(buf_s[i]);
		D_FREE(buf_l[i]);
	}
	D_FREE(buf_v);
}

static void
wal_kv_large(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_test_ctx	*tcx = &arg->ctx;
	struct umem_instance	*umm;
	daos_unit_oid_t		 oid;
	char			 dkey[UPDATE_DKEY_SIZE] = { 0 };
	char			 akey_sv[4][UPDATE_AKEY_SIZE] = { 0 };
	char			 akey_ev[4][UPDATE_AKEY_SIZE] = { 0 };
	daos_epoch_t		 epc_lo = 100, epoch;
	daos_recx_t		 recx = {.rx_idx = 0, .rx_nr = 1};
	char			*bufs[4][2];
	char			*buf_v;
	unsigned int		 sizes[4] = { 1024, 2048, 4096, 8192 };
	unsigned int		 large_sz = 8192;
	int			 i, j, rc;

	dts_key_gen(dkey, UPDATE_DKEY_SIZE, UPDATE_DKEY);

	for (i = 0; i < 4; i++) {
		dts_key_gen(akey_sv[i], UPDATE_AKEY_SIZE, UPDATE_AKEY);
		dts_key_gen(akey_ev[i], UPDATE_AKEY_SIZE, UPDATE_AKEY);

		for (j = 0; j < 2; j++) {
			D_ALLOC(bufs[i][j], sizes[i]);
			assert_non_null(bufs[i][j]);
		}
	}
	D_ALLOC(buf_v, large_sz);
	assert_non_null(buf_v);

	/* Update small EV/SV, large EV/SV (located on data blob) */
	umm = &vos_hdl2cont(tcx->tc_co_hdl)->vc_pool->vp_umm;
	rc = umem_tx_begin(umm, vos_txd_get(true));
	assert_rc_equal(rc, 0);

	epoch = epc_lo;
	oid = arg->oid;
	for (i = 0; i < 4; i++) {
		update_value(arg, oid, epoch++, 0, dkey, akey_ev[i], DAOS_IOD_ARRAY,
			     sizes[i], &recx, bufs[i][0]);
		update_value(arg, oid, epoch++, 0, dkey, akey_sv[i], DAOS_IOD_SINGLE,
			     sizes[i], &recx, bufs[i][1]);
	}

	rc = umem_tx_end(umm, 0);
	assert_rc_equal(rc, 0);

	/* Re-open pool and repaly WAL */
	wal_pool_refill(arg);

	/* Verify all values */
	umm = &vos_hdl2cont(tcx->tc_co_hdl)->vc_pool->vp_umm;
	rc = umem_tx_begin(umm, vos_txd_get(true));
	assert_rc_equal(rc, 0);

	epoch = epc_lo;
	for (i = 0; i < 4; i++) {
		fetch_value(arg, oid, epoch++, 0, dkey, akey_ev[i], DAOS_IOD_ARRAY,
			    sizes[i], &recx, buf_v);
		assert_memory_equal(buf_v, bufs[i][0], sizes[i]);

		fetch_value(arg, oid, epoch++, 0, dkey, akey_sv[i], DAOS_IOD_SINGLE,
			    sizes[i], &recx, buf_v);
		assert_memory_equal(buf_v, bufs[i][1], sizes[i]);
	}

	rc = umem_tx_end(umm, 0);
	assert_rc_equal(rc, 0);

	for (i = 0; i < 4; i++)
		for (j = 0; j < 2; j++)
			D_FREE(bufs[i][j]);
	D_FREE(buf_v);
}

static void
wal_args_reset(struct io_test_args *args)
{
	args->oid = gen_oid(otype);
	args->otype = otype;
	if (is_daos_obj_type_set(otype, DAOS_OT_AKEY_UINT64)) {
		args->akey = NULL;
		args->akey_size = sizeof(uint64_t);
	}
	if (is_daos_obj_type_set(otype, DAOS_OT_DKEY_UINT64)) {
		args->dkey = NULL;
		args->dkey_size = sizeof(uint64_t);
	}
}

static int
setup_wal_io(void **state)
{
	int rc;

	rc = setup_io(state);
	if (rc == -1)
		return rc;

	test_args_reset((struct io_test_args *)*state, VPOOL_2G, 0, VPOOL_2G,
			VOS_POF_EXTERNAL_CHKPT);
	wal_args_reset((struct io_test_args *)*state);
	return 0;
}

static struct io_test_args test_args;

/** The test needs 8 usable evictable buckets to exercise the various utilization ranges. */
#define MDTEST_USABLE_EMB_CNT 8
#define MDTEST_SOE_RSRV_CNT   3
/** Total number of evictable buckets (usable + SOE reserved). */
#define MDTEST_MAX_EMB_CNT    (MDTEST_USABLE_EMB_CNT + MDTEST_SOE_RSRV_CNT)
/** Total number of non-evictable buckets. */
#define MDTEST_MAX_NEMB_CNT   3
#define MDTEST_MB_SIZE        (16 * 1024 * 1024UL)

/** The heap needs to accommodate both evictable and non-evictable buckets. */
#define MDTEST_META_BLOB_SIZE ((MDTEST_MAX_NEMB_CNT + MDTEST_MAX_EMB_CNT) * MDTEST_MB_SIZE)
/**
 * The umem cache must back the non-evictable budget: the nembs plus the SOEMBs
 * (reserved + 1 replacement), inflated by 10/8 to invert the default 80%
 * non-evictable split. The trailing +1 bucket absorbs the truncation of the
 * integer divisions (here and in the 80% split), which would otherwise leave
 * the non-evictable budget one bucket short.
 */
#define MDTEST_VOS_SIZE                                                                            \
	(((MDTEST_MAX_NEMB_CNT + MDTEST_SOE_RSRV_CNT + 1) * 10 / 8 + 1) * MDTEST_MB_SIZE)
#define MDTEST_DATA_BLOB_SIZE MDTEST_VOS_SIZE
#define MDTEST_MB_VOS_CNT     ((int)(MDTEST_VOS_SIZE / MDTEST_MB_SIZE))
#define MDTEST_MB_CNT         ((int)(MDTEST_META_BLOB_SIZE / MDTEST_MB_SIZE))

static int
setup_mb_io(void **state)
{
	int rc;

	d_setenv("DAOS_NEMB_EMPTY_RECYCLE_THRESHOLD", "1", true);
	memset(&test_args, 0, sizeof(test_args));
	rc     = vts_ctx_init(&test_args.ctx, MDTEST_VOS_SIZE, MDTEST_META_BLOB_SIZE,
			      MDTEST_DATA_BLOB_SIZE, VOS_POF_EXTERNAL_CHKPT);
	*state = (void *)&test_args;
	return rc;
}

#define MDTEST_VOS_SIZE_V2       (1ul * 1024 * 1024 * 1024)
#define MDTEST_META_BLOB_SIZE_V2 (2ul * 1024 * 1024 * 1024)
#define MDTEST_DATA_BLOB_SIZE_V2 MDTEST_META_BLOB_SIZE_V2
static int
setup_mb_io_v2(void **state)
{
	int rc;

	d_setenv("DAOS_NEMB_EMPTY_RECYCLE_THRESHOLD", "1", true);
	memset(&test_args, 0, sizeof(test_args));
	rc     = vts_ctx_init(&test_args.ctx, MDTEST_VOS_SIZE_V2, MDTEST_META_BLOB_SIZE_V2,
			      MDTEST_DATA_BLOB_SIZE_V2, VOS_POF_EXTERNAL_CHKPT);
	*state = (void *)&test_args;
	return rc;
}

static int
teardown_mb_io(void **state)
{
	struct io_test_args *args = (struct io_test_args *)*state;

	vts_ctx_fini(&args->ctx);
	d_unsetenv("DAOS_NEMB_EMPTY_RECYCLE_THRESHOLD");
	return 0;
}

static int
setup_mb_io_nembpct(void **state)
{
	d_setenv("DAOS_MD_ON_SSD_NEMB_PCT", "40", true);
	return setup_mb_io(state);
}

static int
teardown_mb_io_nembpct(void **state)
{
	d_unsetenv("DAOS_MD_ON_SSD_NEMB_PCT");
	return teardown_mb_io(state);
}

/* refill:true - perform the pool re-load and refill after every key update/punch */
static int
wal_update_and_fetch_dkey(struct io_test_args *arg, daos_epoch_t update_epoch,
			  daos_epoch_t fetch_epoch, char *update_buf, char *fetch_buf,
			  char *akey_buf, char *dkey_buf, bool refill)
{	int			rc = 0;
	d_iov_t			val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	char			verify_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	unsigned int		recx_size;
	unsigned int		recx_nr;
	bool			update, fetch;

	/* Setup */
	update = refill || (fetch_buf == NULL);
	fetch = (fetch_buf != NULL);

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));

	if (arg->ta_flags & TF_REC_EXT) {
		iod.iod_type = DAOS_IOD_ARRAY;
		recx_size = UPDATE_REC_SIZE;
		recx_nr   = UPDATE_BUF_SIZE / UPDATE_REC_SIZE;
	} else {
		iod.iod_type = DAOS_IOD_SINGLE;
		recx_size = UPDATE_BUF_SIZE;
		recx_nr   = 1;
	}
	iod.iod_size	= recx_size;
	rex.rx_nr	= recx_nr;

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	/* Generate a new A/D keys and data */
	if (update) {
		if (arg->ta_flags & TF_OVERWRITE) {
			memcpy(dkey_buf, last_dkey, arg->dkey_size);
			memcpy(akey_buf, last_akey, arg->akey_size);
		} else {
			vts_key_gen(dkey_buf, arg->dkey_size, true, arg);
			memcpy(last_dkey, dkey_buf, arg->dkey_size);

			vts_key_gen(akey_buf, arg->akey_size, false, arg);
			memcpy(last_akey, akey_buf, arg->akey_size);
		}

		dts_buf_render(update_buf, UPDATE_BUF_SIZE);
		d_iov_set(&val_iov, update_buf, UPDATE_BUF_SIZE);
	}

	set_iov(&dkey, dkey_buf,
		is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, akey_buf,
		is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	rex.rx_idx	= hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;

	if (update) {
		/* Act */
		rc = io_test_obj_update(arg, update_epoch, 0, &dkey, &iod, &sgl,
					NULL, true);
		if (rc)
			goto exit;

		/* Count */
		inc_cntr(arg->ta_flags);

		memset(verify_buf, 0, UPDATE_BUF_SIZE);
		d_iov_set(&val_iov, verify_buf, UPDATE_BUF_SIZE);
		iod.iod_size = DAOS_REC_ANY;

		/* Act again */
		rc = io_test_obj_fetch(arg, fetch_epoch, 0, &dkey, &iod, &sgl, true);
		if (rc)
			goto exit;

		/* Verify initialized data */
		if (arg->ta_flags & TF_REC_EXT)
			assert_int_equal(iod.iod_size, UPDATE_REC_SIZE);
		else
			assert_int_equal(iod.iod_size, UPDATE_BUF_SIZE);
		assert_memory_equal(update_buf, verify_buf, UPDATE_BUF_SIZE);
	}

	/* Refill VOS file from WAL: reopen pool & container */
	if (refill)
		wal_pool_refill(arg);

	/* Verify reconstructed data */
	if (fetch) {
		d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);
		set_iov(&iod.iod_name, akey_buf,
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
		set_iov(&dkey, dkey_buf,
			is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		rex.rx_idx = hash_key(&dkey,
				      is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		iod.iod_size = DAOS_REC_ANY;

		rc = io_test_obj_fetch(arg, fetch_epoch, 0, &dkey, &iod, &sgl, true);
		if (rc) {
			print_error("Failed to fetch reconstructed data: "DF_RC"\n", DP_RC(rc));
			goto exit;
		}

		if (arg->ta_flags & TF_REC_EXT)
			assert_int_equal(iod.iod_size, UPDATE_REC_SIZE);
		else
			assert_int_equal(iod.iod_size, UPDATE_BUF_SIZE);
		assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
	}
exit:
	return rc;
}

static void
wal_io_multiple_refills(void **state)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		 epoch;
	char			*update_buf = NULL;
	char			*fetch_buf = NULL;
	char			*akey_buf = NULL;
	char			*dkey_buf = NULL;
	int			 i, j, rc = 0;

	num_keys = WAL_POOL_REFILLS;

	D_ALLOC_NZ(update_buf, UPDATE_BUF_SIZE);
	assert_rc_equal(!!update_buf, true);
	D_ALLOC(fetch_buf, UPDATE_BUF_SIZE);
	assert_rc_equal(!!fetch_buf, true);
	D_ALLOC_NZ(akey_buf, UPDATE_AKEY_SIZE);
	assert_rc_equal(!!akey_buf, true);
	D_ALLOC_NZ(dkey_buf, UPDATE_DKEY_SIZE);
	assert_rc_equal(!!dkey_buf, true);

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) update/fetch/verify (%s) test, multiple pool refills\n",
			      i, io_test_flags[i].tf_str);

		/* Update/fetch/verify, refill and fetch/verify again */
		epoch = gen_rand_epoch();
		arg->ta_flags = io_test_flags[i].tf_bits;
		for (j = 0; j < num_keys; j++) {
			rc = wal_update_and_fetch_dkey(arg, epoch, epoch,
						       update_buf, fetch_buf, akey_buf, dkey_buf,
						       true); /* refill after each update */
			assert_rc_equal(rc, 0);
		}
	}
	D_FREE(update_buf);
	D_FREE(fetch_buf);
	D_FREE(akey_buf);
	D_FREE(dkey_buf);
}

static void
wal_io_multiple_updates(void **state)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		 epoch;
	char			*update_buf = NULL;
	char			*fetch_buf = NULL;
	char			*akey_buf = NULL;
	char			*dkey_buf = NULL;
	char			*up, *f, *ak, *dk;
	int			 i, j, rc = 0;

	if (arg->fail_checkpoint || arg->no_replay || arg->fail_replay)
		FAULT_INJECTION_REQUIRED();

	num_keys = WAL_IO_MULTI_KEYS;
	if (arg->fail_checkpoint)
		num_keys = WAL_IO_MULTI_KEYS * 4;

	D_ALLOC_NZ(update_buf, UPDATE_BUF_SIZE * num_keys);
	assert_rc_equal(!!update_buf, true);
	D_ALLOC(fetch_buf, UPDATE_BUF_SIZE * num_keys);
	assert_rc_equal(!!fetch_buf, true);
	D_ALLOC_NZ(akey_buf, UPDATE_AKEY_SIZE * num_keys);
	assert_rc_equal(!!akey_buf, true);
	D_ALLOC_NZ(dkey_buf, UPDATE_DKEY_SIZE * num_keys);
	assert_rc_equal(!!dkey_buf, true);

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) %dK update/fetch/verify (%s), verify after pool refill\n",
			      i, num_keys/1000, io_test_flags[i].tf_str);

		/* Update/fetch/verify */
		up = update_buf;
		ak = akey_buf;
		dk = dkey_buf;
		epoch = gen_rand_epoch();
		arg->ta_flags = io_test_flags[i].tf_bits;
		for (j = 0; j < num_keys; j++) {
			rc = wal_update_and_fetch_dkey(arg, epoch, epoch,
						       up, NULL, ak, dk,
						       false); /* don't refill */
			assert_rc_equal(rc, 0);

			up += UPDATE_BUF_SIZE;
			ak += UPDATE_AKEY_SIZE;
			dk += UPDATE_DKEY_SIZE;
		}

		/* Refill VOS file from WAL: reopen pool & container */
		wal_pool_refill(arg);

		/* Fetch/verify */
		up = update_buf;
		f = fetch_buf;
		ak = akey_buf;
		dk = dkey_buf;
		for (j = 0; j < num_keys; j++) {
			rc = wal_update_and_fetch_dkey(arg, epoch, epoch,
						       up, f, ak, dk,
						       false);
			assert_rc_equal(rc, 0);

			up += UPDATE_BUF_SIZE;
			f += UPDATE_BUF_SIZE;
			ak += UPDATE_AKEY_SIZE;
			dk += UPDATE_DKEY_SIZE;
		}

		if (arg->fail_replay || arg->fail_checkpoint)
			break;
	}
	D_FREE(update_buf);
	D_FREE(fetch_buf);
	D_FREE(akey_buf);
	D_FREE(dkey_buf);
}

static void
update_dkey(void **state, daos_unit_oid_t oid, daos_epoch_t epoch,
	    uint64_t dkey_value, const char *val)
{
	struct io_test_args	*arg = *state;
	daos_iod_t		iod = {0};
	d_sg_list_t		sgl = {0};
	daos_key_t		dkey;
	daos_key_t		akey;
	d_iov_t			val_iov;
	daos_recx_t		recx;
	uint64_t		akey_value = 0;
	int			rc = 0;

	d_iov_set(&dkey, &dkey_value, sizeof(dkey_value));
	d_iov_set(&akey, &akey_value, sizeof(akey_value));

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_name = akey;
	iod.iod_recxs = &recx;
	iod.iod_nr = 1;

	/* Attach buffer to sgl */
	d_iov_set(&val_iov, &val, strnlen(val, 32) + 1);
	sgl.sg_iovs = &val_iov;
	sgl.sg_nr = 1;

	iod.iod_size = 1;
	/* Set up rexs */
	recx.rx_idx = 0;
	recx.rx_nr = val_iov.iov_len;

	rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	assert_rc_equal(rc, 0);
}

static void
wal_io_query_key_punch_update(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	daos_epoch_t		epoch = 1;
	daos_key_t		dkey = { 0 };
	daos_key_t		akey;
	daos_recx_t		recx_read;
	daos_unit_oid_t		oid;
	uint64_t		dkey_value;
	uint64_t		akey_value = 0;

	d_iov_set(&akey, &akey_value, sizeof(akey_value));

	oid = gen_oid(arg->otype);

	update_dkey(state, oid, epoch++, 0, "World");
	update_dkey(state, oid, epoch++, 12, "Goodbye");

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_MAX | DAOS_GET_DKEY | DAOS_GET_RECX,
			       epoch++, &dkey, &akey, &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(recx_read.rx_idx, 0);
	assert_int_equal(recx_read.rx_nr, sizeof("Goodbye"));
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 12);

	/* Now punch the last dkey */
	dkey_value = 12;
	d_iov_set(&dkey, &dkey_value, sizeof(dkey_value));
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 0,
			   NULL, NULL);
	assert_rc_equal(rc, 0);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_MAX | DAOS_GET_DKEY | DAOS_GET_RECX,
			       epoch++, &dkey, &akey, &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(recx_read.rx_idx, 0);
	assert_int_equal(recx_read.rx_nr, sizeof("World"));
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 0);

	/* Ok, now update the last one again */
	update_dkey(state, oid, epoch++, 12, "Hello!");

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_MAX | DAOS_GET_DKEY | DAOS_GET_RECX,
			       epoch++, &dkey, &akey, &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(recx_read.rx_nr, sizeof("Hello!"));
	assert_int_equal(recx_read.rx_idx, 0);
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 12);

	/* Refill VOS file from WAL: reopen pool & container */
	wal_pool_refill(arg);

	/* Verify */
	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_MAX | DAOS_GET_DKEY | DAOS_GET_RECX,
			       epoch++, &dkey, &akey, &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(recx_read.rx_nr, sizeof("Hello!"));
	assert_int_equal(recx_read.rx_idx, 0);
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 12);
}

#define WAL_UPDATE_BUF_NR_SIZE 4
static uint64_t wal_key;

static inline void
wal_print_buf(char *buf, int val)
{
	char b[12];

	sprintf(b, "%0*d", WAL_UPDATE_BUF_NR_SIZE, val);
	memcpy(buf, b, WAL_UPDATE_BUF_NR_SIZE);
}

static inline void
wal_akey_gen(daos_key_t *akey, struct io_test_args *arg)
{
	char *buf = akey->iov_buf;

	if (is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64)) {
		memcpy(buf, &wal_key, sizeof(wal_key));
		akey->iov_len = akey->iov_buf_len = sizeof(wal_key);
	} else {
		akey->iov_len = akey->iov_buf_len =
			snprintf(buf, arg->akey_size,
				 "akey=%0*lu", WAL_UPDATE_BUF_NR_SIZE, wal_key);
	}
	wal_key++;
}

static inline void
wal_dkey_gen(d_iov_t *dkey, struct io_test_args *arg)
{
	char *buf = dkey->iov_buf;

	if (is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64)) {
		memcpy(buf, &wal_key, sizeof(wal_key));
		dkey->iov_len = dkey->iov_buf_len = sizeof(wal_key);
	} else {
		dkey->iov_len = dkey->iov_buf_len =
			snprintf(buf, arg->dkey_size,
				 "dkey=%0*lu", WAL_UPDATE_BUF_NR_SIZE, wal_key);
	}
	wal_key++;
}

static void
wal_objs_update_and_fetch(struct io_test_args *arg, daos_epoch_t epoch)
{
	daos_epoch_t	ep = epoch;
	int		obj_nr, dkey_nr, v_nr;
	int		oidx, didx, aidx, rc;
	d_iov_t		val_iov;
	daos_key_t	dkey;
	daos_recx_t	rex;
	daos_unit_oid_t	oids[num_keys];
	char		dkey_buf[UPDATE_DKEY_SIZE];
	char		akey_buf[UPDATE_AKEY_SIZE];
	char		update_buf[UPDATE_BUF_SIZE];
	char		fetch_buf[UPDATE_BUF_SIZE];
	daos_iod_t	iod;
	d_sg_list_t	sgl;
	bool		overwrite;

	wal_key = 1;
	obj_nr = dkey_nr = v_nr = num_keys;

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));

	dts_buf_render(update_buf, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, update_buf, UPDATE_BUF_SIZE);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs = &val_iov;
	if (arg->ta_flags & TF_REC_EXT) {
		iod.iod_type	= DAOS_IOD_ARRAY;
		iod.iod_size	= UPDATE_REC_SIZE;
		rex.rx_nr	= UPDATE_BUF_SIZE / UPDATE_REC_SIZE;
	} else {
		iod.iod_type	= DAOS_IOD_SINGLE;
		iod.iod_size	= UPDATE_BUF_SIZE;
		rex.rx_nr	= 1;
	}

	iod.iod_recxs		= &rex;
	iod.iod_nr		= 1;
	iod.iod_name.iov_buf	= akey_buf;
	dkey.iov_buf		= dkey_buf;

	overwrite = (arg->ta_flags & TF_OVERWRITE);
	if (overwrite) {
		wal_dkey_gen(&dkey, arg);
		rex.rx_idx = hash_key(&dkey,
				      is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		wal_akey_gen(&iod.iod_name, arg);
	}

	/* Update KVs */
	for (oidx = 0; oidx < obj_nr; oidx++) {
		arg->oid = oids[oidx] = gen_oid(arg->otype);

		for (didx = 0; didx < dkey_nr; didx++) {
			if (!overwrite) {
				wal_dkey_gen(&dkey, arg);
				rex.rx_idx = hash_key(&dkey,
					is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
			}

			for (aidx = 0; aidx < v_nr; aidx++) {
				wal_print_buf(update_buf, aidx + v_nr * (didx + dkey_nr * oidx));
				if (!overwrite)
					wal_akey_gen(&iod.iod_name, arg);

				rc = io_test_obj_update(arg, ep++, 0, &dkey, &iod, &sgl,
							NULL, true);
				assert_rc_equal(rc, 0);

				/* Count */
				inc_cntr(arg->ta_flags);
			}
		}
		/* Refill VOS file from WAL: reopen pool & container */
		if (oidx == 0)
			wal_pool_refill(arg);
	}

	wal_key = 1;
	if (overwrite) {
		wal_dkey_gen(&dkey, arg);
		rex.rx_idx = hash_key(&dkey,
				      is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		wal_akey_gen(&iod.iod_name, arg);
		ep = epoch;
	}

	d_iov_set(&val_iov, fetch_buf, UPDATE_BUF_SIZE);

	/* Fetch/verify KVs */
	for (oidx = 0; oidx < obj_nr; oidx++) {
		arg->oid = oids[oidx];

		for (didx = 0; didx < dkey_nr; didx++) {
			if (!overwrite) {
				wal_dkey_gen(&dkey, arg);
				rex.rx_idx = hash_key(&dkey,
					is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
			}

			for (aidx = 0; aidx < v_nr; aidx++) {
				wal_print_buf(update_buf, aidx + v_nr * (didx + dkey_nr * oidx));
				if (!overwrite)
					wal_akey_gen(&iod.iod_name, arg);

				iod.iod_size = DAOS_REC_ANY;

				rc = io_test_obj_fetch(arg, ep++, 0, &dkey, &iod, &sgl, true);
				assert_rc_equal(rc, 0);

				if (arg->ta_flags & TF_REC_EXT)
					assert_int_equal(iod.iod_size, UPDATE_REC_SIZE);
				else
					assert_int_equal(iod.iod_size, UPDATE_BUF_SIZE);
				assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);
			}
		}
	}
}

static void
wal_io_multiple_objects(void **state)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		 epoch;
	int i;

	num_keys = WAL_OBJ_KEYS;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) multiple objects update (%s) test\n",
			      i, io_test_flags[i].tf_str);

		epoch = gen_rand_epoch();
		arg->ta_flags = io_test_flags[i].tf_bits;

		/* Update KVs in num_keys objects, refill pool and fetch/verify all values */
		wal_objs_update_and_fetch(arg, epoch);
	}
}

static void
wal_io_multiple_objects_ovwr(void **state)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		 epoch;
	int i;

	num_keys = WAL_OBJ_KEYS;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) multiple objects overwrite (%s) test\n",
			      i, io_test_flags[i].tf_str);

		epoch = gen_rand_epoch();
		arg->ta_flags = io_test_flags[i].tf_bits;
		arg->ta_flags |= TF_OVERWRITE;

		/*
		 * Update same key value in num_keys objects,
		 * refill pool and fetch/verify the values
		 **/
		wal_objs_update_and_fetch(arg, epoch);
	}
}

static int
wal02_setup(void **state)
{
	struct wal_test_args	*arg = *state;

	arg->wta_no_replay = true;
	arg->wta_checkpoint = true;

	return 0;
}

static int
wal02_teardown(void **state)
{
	struct wal_test_args	*arg = *state;

	arg->wta_no_replay = false;
	arg->wta_checkpoint = false;
	daos_fail_loc_set(0);

	return 0;
}

static int
wal12_setup(void **state)
{
	struct io_test_args	*arg = *state;

	arg->no_replay = true;
	arg->checkpoint = true;

	return 0;
}

static int
wal_kv_teardown(void **state)
{
	struct io_test_args	*arg = *state;

	arg->no_replay = false;
	arg->checkpoint = false;
	arg->fail_replay = false;
	arg->fail_checkpoint = false;
	daos_fail_value_set(0);
	daos_fail_loc_set(0);

	return 0;
}

static int
wal13_setup(void **state)
{
	struct io_test_args	*arg = *state;

	arg->fail_replay = true;

	return 0;
}

static int
wal14_setup(void **state)
{
	struct io_test_args	*arg = *state;

	arg->fail_checkpoint = true;
	arg->checkpoint = true;

	return 0;
}

static void
wal_mb_tests(void **state)
{
	struct io_test_args  *arg = *state;
	struct vos_container *cont;
	struct umem_instance *umm;
	uint32_t              mb_id;
	uint64_t             *ptr;
	umem_off_t            umoff;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	mb_id = umem_allot_mb_evictable(umm, 0);
	assert_true(mb_id != 0);
	umem_tx_begin(umm, NULL);
	umoff = umem_alloc_from_bucket(umm, 1024, BKT_REQ(mb_id));
	assert_false(UMOFF_IS_NULL(umoff));
	assert_true(umem_get_mb_from_offset(umm, umoff) == mb_id);
	ptr  = umem_off2ptr(umm, umoff);
	*ptr = 0xdeadcab;
	umem_tx_commit(umm);

	wal_pool_refill(arg);

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	ptr = umem_off2ptr(umm, umoff);
	assert_true(*ptr == 0xdeadcab);

	umem_atomic_free(umm, umoff);
}

struct bucket_alloc_info {
	umem_off_t start_umoff;
	uint32_t   num_allocs;
	uint32_t   mb_id;
	uint32_t   alloc_size;
	bool       allow_spill;
};

#define CHECKPOINT_FREQ 10000
static void
checkpoint_fn(void *arg)
{
	struct umem_store *store;
	uint64_t           committed_id;
	daos_handle_t      phdl = *(daos_handle_t *)arg;
	int                rc;

	vos_pool_checkpoint_init(phdl, update_cb, wait_cb, &committed_id, &store);
	rc = vos_pool_checkpoint(phdl);
	assert_rc_equal(rc, 0);
	vos_pool_checkpoint_fini(phdl);
}

static void
alloc_bucket_to_full(struct umem_instance *umm, struct bucket_alloc_info *ainfo,
		     void (*chkpt_fn)(void *arg), void                   *arg)
{
	umem_off_t              umoff, prev_umoff;
	size_t                  alloc_size = 2048;
	umem_off_t             *ptr;
	struct umem_cache_range rg = {0};
	struct umem_pin_handle *p_hdl;
	uint32_t                id = ainfo->mb_id;

	if (ainfo->alloc_size)
		alloc_size = ainfo->alloc_size;
	else
		ainfo->alloc_size = alloc_size;

	rg.cr_off  = umem_get_mb_base_offset(umm, id);
	rg.cr_size = 1;
	assert_true(umem_cache_ne_reserve(&umm->umm_pool->up_store) == 0);
	assert_true(umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl) == 0);

	if (UMOFF_IS_NULL(ainfo->start_umoff)) {
		umem_tx_begin(umm, NULL);
		ainfo->start_umoff = umem_alloc_from_bucket(umm, alloc_size, BKT_REQ(id));
		assert_false(UMOFF_IS_NULL(ainfo->start_umoff));
		ainfo->num_allocs++;
		if (!ainfo->allow_spill)
			assert_true(umem_get_mb_from_offset(umm, ainfo->start_umoff) == id);
		prev_umoff = ainfo->start_umoff;
		ptr        = (umem_off_t *)umem_off2ptr(umm, prev_umoff);
		*ptr       = UMOFF_NULL;
		umem_tx_commit(umm);
	} else
		prev_umoff = ainfo->start_umoff;

	while (true) {
		ptr   = (umem_off_t *)umem_off2ptr(umm, prev_umoff);
		umoff = *ptr;
		if (UMOFF_IS_NULL(umoff))
			break;
		prev_umoff = umoff;
	}

	while (1) {
		umem_tx_begin(umm, NULL);
		umoff = umem_alloc_from_bucket(umm, alloc_size, BKT_REQ(id));

		if (UMOFF_IS_NULL(umoff) ||
		    (!ainfo->allow_spill && (umem_get_mb_from_offset(umm, umoff) != id))) {
			umem_tx_abort(umm, 1);
			break;
		}
		umem_tx_add(umm, prev_umoff, sizeof(umem_off_t));
		ptr  = (umem_off_t *)umem_off2ptr(umm, prev_umoff);
		*ptr = umoff;
		ptr  = (umem_off_t *)umem_off2ptr(umm, umoff);
		*ptr = UMOFF_NULL;
		umem_tx_commit(umm);
		prev_umoff = umoff;
		if (((ainfo->num_allocs++ % CHECKPOINT_FREQ) == 0) && (chkpt_fn != NULL))
			chkpt_fn(arg);
	}
	if (chkpt_fn != NULL)
		chkpt_fn(arg);
	umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	print_message("Bulk Alloc: Bucket %d, start off %lu num_allocation %d\n", ainfo->mb_id,
		      ainfo->start_umoff, ainfo->num_allocs);
}

static void
free_bucket_by_pct(struct umem_instance *umm, struct bucket_alloc_info *ainfo, int pct,
		   void (*chkpt_fn)(void *arg), void *arg)
{
	int                     num_free = (ainfo->num_allocs * pct) / 100;
	umem_off_t              umoff, *ptr, next_umoff;
	struct umem_pin_handle *p_hdl;
	struct umem_cache_range rg = {0};
	int                     i, rc;

	assert_true((pct >= 0) && (pct <= 100));

	if (UMOFF_IS_NULL(ainfo->start_umoff))
		return;
	print_message("Bulk Free BEFORE: Bucket %d, start off %lu num_allocation %d\n",
		      ainfo->mb_id, ainfo->start_umoff, ainfo->num_allocs);

	rg.cr_off  = umem_get_mb_base_offset(umm, ainfo->mb_id);
	rg.cr_size = 1;
	rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
	assert_true(rc == 0);

	umoff = ainfo->start_umoff;
	for (i = 0; i < num_free; i++) {
		if (!ainfo->allow_spill)
			assert_true(umem_get_mb_from_offset(umm, umoff) == ainfo->mb_id);
		ptr        = (umem_off_t *)umem_off2ptr(umm, umoff);
		next_umoff = *ptr;
		umem_atomic_free(umm, umoff);
		umoff = next_umoff;
		if (((ainfo->num_allocs-- % CHECKPOINT_FREQ) == 0) && (chkpt_fn != NULL))
			chkpt_fn(arg);
		if (UMOFF_IS_NULL(umoff))
			break;
	}
	ainfo->start_umoff = umoff;
	if (chkpt_fn != NULL)
		chkpt_fn(arg);
	umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	print_message("Bulk Free AFTER: Bucket %d, start off %lu num_allocation %d\n", ainfo->mb_id,
		      ainfo->start_umoff, ainfo->num_allocs);
}

static void
traverse_bucket(struct umem_instance *umm, struct bucket_alloc_info *ainfo)
{
	int                     num_elems = ainfo->num_allocs;
	umem_off_t              umoff, *ptr;
	struct umem_pin_handle *p_hdl;
	struct umem_cache_range rg = {0};
	int                     i, rc;

	if (UMOFF_IS_NULL(ainfo->start_umoff))
		return;
	rg.cr_off  = umem_get_mb_base_offset(umm, ainfo->mb_id);
	rg.cr_size = 1;
	rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
	assert_true(rc == 0);

	umoff = ainfo->start_umoff;
	for (i = 1; i < num_elems * 2; i++) {
		ptr   = (umem_off_t *)umem_off2ptr(umm, umoff);
		umoff = *ptr;
		if (UMOFF_IS_NULL(umoff))
			break;
	}
	umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	print_message("Traverse: Bucket %d, start off %lu num_allocation %d actual_found %d\n",
		      ainfo->mb_id, ainfo->start_umoff, ainfo->num_allocs, i);
	assert_true(i == num_elems);
}

static bool
id_in_list(uint32_t id, const uint32_t *list, int cnt)
{
	int i;

	for (i = 0; i < cnt; i++) {
		if (list[i] == id)
			return true;
	}
	return false;
}

/* Find the bucket in list[] whose bucket id matches, else NULL. */
static struct bucket_alloc_info *
ainfo_find(struct bucket_alloc_info **list, int cnt, uint32_t id)
{
	int i;

	for (i = 0; i < cnt; i++) {
		if (list[i]->mb_id == id)
			return list[i];
	}
	return NULL;
}

/* Drop from list[] the buckets whose id is in excl[]; return the new count. */
static int
ainfo_exclude_ids(struct bucket_alloc_info **list, int cnt, const uint32_t *excl, int excl_cnt)
{
	int i, n = 0;

	for (i = 0; i < cnt; i++) {
		if (!id_in_list(list[i]->mb_id, excl, excl_cnt))
			list[n++] = list[i];
	}
	return n;
}

static void
wal_mb_utilization_tests(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	struct bucket_alloc_info  ainfo[MDTEST_MB_CNT + 1];
	struct bucket_alloc_info *bkt;
	struct bucket_alloc_info *range_30_75[MDTEST_MB_CNT];
	struct bucket_alloc_info *range_0_30[MDTEST_MB_CNT];
	struct bucket_alloc_info *range_75_90[MDTEST_MB_CNT];
	struct bucket_alloc_info *range_90[MDTEST_MB_CNT];
	uint32_t                  soemb_ids[MDTEST_SOE_RSRV_CNT];
	uint32_t                  nemb_max, emb_max, soe_rsrv, soemb_cnt = 0;
	int                       n_30_75 = 0, n_0_30 = 0, n_75_90 = 0, n_90 = 0;
	uint32_t                  id;
	uint32_t                  i, n_init;
	int                       rc;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/*
	 * Query the memory bucket limits of the pool. SOEMBs are carved out of
	 * the non-evictable budget, so nemb_max == MDTEST_MAX_NEMB_CNT. emb_max
	 * reports the usable evictable buckets (the reserved SOEMBs excluded), so
	 * the total number of evictable zones is emb_max + soe_rsrv, which equals
	 * MDTEST_MAX_EMB_CNT.
	 */
	rc = umempobj_get_mb_limits(umm->umm_pool, &nemb_max, &emb_max, &soe_rsrv);
	assert_rc_equal(rc, 0);
	print_message("MB limits: nemb_max=%u emb_max=%u soe_rsrv=%u\n", nemb_max, emb_max,
		      soe_rsrv);
	assert_int_equal(nemb_max, MDTEST_MAX_NEMB_CNT);
	assert_int_equal(soe_rsrv, MDTEST_SOE_RSRV_CNT);
	assert_int_equal(emb_max + soe_rsrv, MDTEST_MAX_EMB_CNT);
	assert_int_equal(emb_max, MDTEST_USABLE_EMB_CNT);

	/*
	 * ainfo[] layout: [0, n_init) are the buckets created here,
	 * [n_init, n_init + soe_rsrv) are the initial SOEMBs populated below and
	 * ainfo[n_init + soe_rsrv] is the new bucket created later. One usable
	 * bucket is left uncreated here so the test can verify that the allocator
	 * creates a new bucket once the 30%-75% and 0%-30% ranges are exhausted.
	 */
	n_init = emb_max - 1;
	for (i = 0; i < n_init; i++) {
		/* Create an MB and fill it with allocs */
		ainfo[i].mb_id       = umem_allot_mb_evictable(umm, 0);
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 0;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}

	/* Free 5% of space for MB 2 */
	free_bucket_by_pct(umm, &ainfo[0], 5, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 90+ */
	/* Free 30% of space for MB 3 */
	free_bucket_by_pct(umm, &ainfo[1], 30, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 30-75 */
	/* Free 80% of space for MB 4 */
	free_bucket_by_pct(umm, &ainfo[2], 80, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 0-30 */
	/* Free 20% of space for MB 5 */
	free_bucket_by_pct(umm, &ainfo[3], 20, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 75-90 */
	/* Free 18% of space for MB 6 */
	free_bucket_by_pct(umm, &ainfo[4], 18, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 75-90 */
	/* Free 50% of space for MB 7 */
	free_bucket_by_pct(umm, &ainfo[5], 50, checkpoint_fn, &arg->ctx.tc_po_hdl); /* 30-75 */
	/* Free 90% of space for MB 8 */
	free_bucket_by_pct(umm, &ainfo[6], 90, NULL, NULL); /* 0-30 */

	/* Record the evictable buckets belonging to each utilization range. */
	range_90[n_90++]       = &ainfo[0];
	range_30_75[n_30_75++] = &ainfo[1];
	range_30_75[n_30_75++] = &ainfo[5];
	range_0_30[n_0_30++]   = &ainfo[2];
	range_0_30[n_0_30++]   = &ainfo[6];
	range_75_90[n_75_90++] = &ainfo[3];
	range_75_90[n_75_90++] = &ainfo[4];

	/*
	 * The allocator prefers evictable buckets in the 30%-75% utilization
	 * range when selecting SOEMBs. The soe_rsrv buckets currently reserved
	 * as SOEMBs are still empty, so populate each to ~40% utilization. That
	 * way they too belong to the 30%-75% range after the pool is reopened
	 * and the SOEMBs are re-selected from the same range.
	 */
	rc = umempobj_get_soemb_ids(umm->umm_pool, soemb_ids, MDTEST_SOE_RSRV_CNT, &soemb_cnt);
	assert_rc_equal(rc, 0);
	assert_int_equal(soemb_cnt, soe_rsrv);
	for (i = 0; i < soemb_cnt; i++) {
		/* The SOEMBs follow the n_init buckets created above in ainfo[]. */
		bkt              = &ainfo[n_init + i];
		bkt->mb_id       = soemb_ids[i];
		bkt->num_allocs  = 0;
		bkt->start_umoff = UMOFF_NULL;
		bkt->alloc_size  = 0;
		bkt->allow_spill = 0;
		alloc_bucket_to_full(umm, bkt, checkpoint_fn, &arg->ctx.tc_po_hdl);
		/* Free 60% to bring the utilization into the 30%-75% range */
		free_bucket_by_pct(umm, bkt, 60, checkpoint_fn, &arg->ctx.tc_po_hdl);
		range_30_75[n_30_75++] = bkt;
	}

	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/*
	 * After reopen the SOEMBs are re-selected from the 30%-75% range and may
	 * no longer be the same buckets chosen before, so fetch the active SOEMBs.
	 * umem_allot_mb_evictable() never returns a currently active SOEMB, so
	 * exclude them from the
	 * expected ranges. Of the five buckets in the 30%-75% range (ainfo[1],
	 * ainfo[5] and the soe_rsrv populated buckets), soe_rsrv are consumed as
	 * SOEMBs, leaving the remaining two to be handed out to the test.
	 */
	rc = umempobj_get_soemb_ids(umm->umm_pool, soemb_ids, MDTEST_SOE_RSRV_CNT, &soemb_cnt);
	assert_rc_equal(rc, 0);
	assert_int_equal(soemb_cnt, soe_rsrv);

	n_30_75 = ainfo_exclude_ids(range_30_75, n_30_75, soemb_ids, soemb_cnt);
	n_0_30  = ainfo_exclude_ids(range_0_30, n_0_30, soemb_ids, soemb_cnt);
	n_75_90 = ainfo_exclude_ids(range_75_90, n_75_90, soemb_ids, soemb_cnt);
	assert_int_equal(n_30_75, 2);

	/* Verify that the bucket returned by the allocator belongs to the
	 * expected utilization range rather than being a specific bucket id.
	 * Reuse the stored bucket_alloc_info to fill it; once full it moves to
	 * the 90%-and-above range, so remove it from its current range list and
	 * add it to range_90.
	 */

	/* Allocator should first return buckets with utilization 30%-75% */
	while (n_30_75 > 0) {
		id = umem_allot_mb_evictable(umm, 0);
		print_message("obtained id %d, expect 30%%-75%% range\n", id);
		bkt = ainfo_find(range_30_75, n_30_75, id);
		assert_non_null(bkt);
		alloc_bucket_to_full(umm, bkt, checkpoint_fn, &arg->ctx.tc_po_hdl);
		n_30_75          = ainfo_exclude_ids(range_30_75, n_30_75, &id, 1);
		range_90[n_90++] = bkt;
	}

	/* Next preference should be 0%-30% */
	while (n_0_30 > 0) {
		id = umem_allot_mb_evictable(umm, 0);
		print_message("obtained id %d, expect 0%%-30%% range\n", id);
		bkt = ainfo_find(range_0_30, n_0_30, id);
		assert_non_null(bkt);
		alloc_bucket_to_full(umm, bkt, checkpoint_fn, &arg->ctx.tc_po_hdl);
		n_0_30           = ainfo_exclude_ids(range_0_30, n_0_30, &id, 1);
		range_90[n_90++] = bkt;
	}

	/* Next is to create a new memory bucket. */
	id = umem_allot_mb_evictable(umm, 0);
	print_message("obtained id %d, expect a new bucket\n", id);
	assert_int_not_equal(id, UMEM_DEFAULT_MBKT_ID);
	assert_null(ainfo_find(range_30_75, n_30_75, id));
	assert_null(ainfo_find(range_0_30, n_0_30, id));
	assert_null(ainfo_find(range_75_90, n_75_90, id));
	assert_null(ainfo_find(range_90, n_90, id));
	bkt  = &ainfo[n_init + soemb_cnt];
	*bkt = (struct bucket_alloc_info){.mb_id = id};
	alloc_bucket_to_full(umm, bkt, checkpoint_fn, &arg->ctx.tc_po_hdl);
	range_90[n_90++] = bkt;

	/* Next preference should be 75%-90% */
	while (n_75_90 > 0) {
		id = umem_allot_mb_evictable(umm, 0);
		print_message("obtained id %d, expect 75%%-90%% range\n", id);
		bkt = ainfo_find(range_75_90, n_75_90, id);
		assert_non_null(bkt);
		alloc_bucket_to_full(umm, bkt, checkpoint_fn, &arg->ctx.tc_po_hdl);
		n_75_90          = ainfo_exclude_ids(range_75_90, n_75_90, &id, 1);
		range_90[n_90++] = bkt;
	}

	/* If there are no more new evictable mb available it should return
	 * one with 90% or more utilization.
	 */
	id = umem_allot_mb_evictable(umm, 0);
	print_message("obtained id %d, expect reuse of a 90%%+ bucket\n", id);
	assert_non_null(ainfo_find(range_90, n_90, id));
}

#define ZONE_MAX_SIZE (16 * 1024 * 1024)

static void
wal_mb_emb_evicts_emb(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	int                      i, j, po;
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	uint32_t                 id;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* Fill non-evictable buckets. */
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 0;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	/*
	 * validate whether non-evictable mbs have actually consumed MDTEST_MAX_NEMB_CNT
	 */
	print_message("allocations in non-evictable mbs = %u\n", ainfo[0].num_allocs);
	print_message("space used in non-evictable mbs = %u\n",
		      ainfo[0].num_allocs * ainfo[0].alloc_size);
	po = (ainfo[0].num_allocs * ainfo[0].alloc_size + ZONE_MAX_SIZE - 1) / ZONE_MAX_SIZE;
	assert_true(po == MDTEST_MAX_NEMB_CNT);

	/* Now free few allocation to support spill */
	free_bucket_by_pct(umm, &ainfo[0], 20, checkpoint_fn, &arg->ctx.tc_po_hdl);

	/* Create and fill MDTEST_MB_CNT evictable memory buckets. */
	for (i = 1; i < MDTEST_MB_CNT + 1; i++) {
		/* Create an MB and fill it with allocs */
		id = umem_allot_mb_evictable(umm, 0);
		for (j = 0; j < i; j++) {
			if (id == ainfo[j].mb_id) {
				print_message("evictable mb reused at iteration %d\n", id);
				goto out;
			}
		}
		ainfo[i].mb_id       = id;
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 0;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}
out:
	assert_int_equal(i, MDTEST_USABLE_EMB_CNT + 1);

	/* Validate and free all allocations in evictable MBs */
	for (j = 0; j < i; j++)
		free_bucket_by_pct(umm, &ainfo[j], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
}

static void
wal_mb_nemb_evicts_emb(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	int                      i, j, po;
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	uint32_t                 id;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* Create and fill evictable memory buckets. */
	for (i = 1; i < MDTEST_MB_CNT + 1; i++) {
		/* Create an MB and fill it with allocs */
		id = umem_allot_mb_evictable(umm, 0);
		for (j = 1; j < i; j++) {
			if (id == ainfo[j].mb_id) {
				print_message("evictable mb reused at iteration %d\n", id);
				goto out;
			}
		}
		ainfo[i].mb_id       = id;
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 0;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}
out:
	assert_int_equal(i, MDTEST_USABLE_EMB_CNT + 1);

	/* Fill non-evictable buckets. */
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 0;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	/*
	 * validate whether non-evictable mbs have actually consumed MDTEST_MAX_NEMB_CNT buckets.
	 */
	print_message("allocations in non-evictable mbs = %u\n", ainfo[0].num_allocs);
	print_message("space used in non-evictable mbs = %u\n",
		      ainfo[0].num_allocs * ainfo[0].alloc_size);
	po = (ainfo[0].num_allocs * ainfo[0].alloc_size + ZONE_MAX_SIZE - 1) / ZONE_MAX_SIZE;
	assert_true(po == MDTEST_MAX_NEMB_CNT);

	/* Validate and free all allocations in evictable MBs */
	for (j = 0; j < i; j++)
		free_bucket_by_pct(umm, &ainfo[j], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
}

static void
wal_mb_nemb_pct(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	int                      i, j, rc, found = 0;
	int                      soe_total;
	uint32_t                 nemb_max, emb_max, soe_rsrv;
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	daos_size_t              maxsz, cur_allocated1, cur_allocated, exp_ne_sz;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/*
	 * The setup for this test would have set environment variable
	 * DAOS_MD_ON_SSD_NEMB_PCT to 40 before creating the pool.
	 */
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 2048;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mb_limits(umm->umm_pool, &nemb_max, &emb_max, &soe_rsrv);
	assert_rc_equal(rc, 0);
	/*
	 * The SOEMBs (soe_rsrv active + 1 replacement) are carved out of the 40%
	 * non-evictable cache budget, so the non-evictable heap size is what is
	 * left of that budget after the reservation.
	 */
	soe_total = soe_rsrv ? soe_rsrv + 1 : 0;
	exp_ne_sz = (MDTEST_MB_VOS_CNT * 40 / 100 - soe_total) * MDTEST_MB_SIZE;
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("nemb space utilization is %lu max is %lu exp %lu\n", cur_allocated, maxsz,
		      exp_ne_sz);
	assert_int_equal(maxsz, exp_ne_sz);
	assert_int_equal(maxsz, nemb_max * MDTEST_MB_SIZE);
	assert_true(cur_allocated <= maxsz);

	/* Reopen pool after setting DAOS_MD_ON_SSD_NEMB_PCT to 80%
	 * It should not impact already created vos pool.
	 */
	d_setenv("DAOS_MD_ON_SSD_NEMB_PCT", "80", true);
	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("nemb space utilization is %lu max is %lu\n", cur_allocated1, maxsz);
	assert_true(maxsz == exp_ne_sz);
	assert_true(cur_allocated == cur_allocated1);

	/* Allocate from Evictable Buckets. */
	for (i = 1; i <= MDTEST_MB_CNT; i++) {
		/* Create an MB and fill it with allocs */
		ainfo[i].mb_id = umem_allot_mb_evictable(umm, 0);
		for (j = 1; j < i; j++) {
			if (ainfo[i].mb_id == ainfo[j].mb_id) {
				found = 1;
				break;
			}
		}
		if (found)
			break;
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 2048;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}
	i--;
	print_message("Created %d evictable buckets, expected = %ld\n", i,
		      (MDTEST_META_BLOB_SIZE - maxsz) / MDTEST_MB_SIZE - soe_rsrv);
	/* The soe_rsrv SOEMBs are reserved from the evictable pool and are not
	 * handed out by umem_allot_mb_evictable().
	 */
	assert_true(i == (MDTEST_META_BLOB_SIZE - maxsz) / MDTEST_MB_SIZE - soe_rsrv);
}

static void
nemb_unused(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	int                      i, j, rc;
	int                      emb_cnt = MDTEST_USABLE_EMB_CNT;
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	daos_size_t              maxsz, nemb_full_size, nemb_init_size, cur_allocated;
	uint32_t                 id, found;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	rc = umempobj_get_mbusage(umm->umm_pool, 0, &nemb_init_size, &maxsz);
	assert_true(rc == 0);
	print_message("phase0: nemb space utilization is %lu max is %lu\n", nemb_init_size, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 512 * 1024;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &nemb_full_size, &maxsz);
	assert_true(rc == 0);
	print_message("phase1: nemb space utilization is %lu max is %lu\n", nemb_full_size, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);

	free_bucket_by_pct(umm, &ainfo[0], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("phase2: nemb space utilization is %lu max is %lu\n", cur_allocated, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	assert_true(nemb_init_size == cur_allocated);

	umem_heap_gc(umm);

	for (i = 1; i <= emb_cnt; i++) {
		/* Create an MB and fill it with allocs */
		ainfo[i].mb_id = umem_allot_mb_evictable(umm, 0);
		for (j = 1; j < i; j++)
			assert_false(ainfo[i].mb_id == ainfo[j].mb_id);
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 512 * 1024;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}
	/* Make sure that we can only create emb_cnt evictable MBs */
	id = umem_allot_mb_evictable(umm, 0);
	print_message("Got id %d\n", id);
	for (j = 1; j <= emb_cnt; j++) {
		if (id == ainfo[j].mb_id)
			break;
	}
	assert_true(j <= emb_cnt);
	found = 0;
	for (j = 1; j <= emb_cnt; j++)
		if (umem_cache_offisloaded(&umm->umm_pool->up_store, ainfo[j].start_umoff))
			found++;
	print_message("phase3: Found %d evictable MBs loaded\n", found);
	D_ASSERT(found == (MDTEST_MB_VOS_CNT - MDTEST_MAX_NEMB_CNT - MDTEST_SOE_RSRV_CNT));

	for (i = 1; i <= emb_cnt; i++)
		free_bucket_by_pct(umm, &ainfo[i], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);

	umem_heap_gc(umm);
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("phase4: nemb space utilization is %lu max is %lu\n", cur_allocated, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	assert_true(nemb_full_size == cur_allocated);

	free_bucket_by_pct(umm, &ainfo[0], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("phase5: nemb space utilization is %lu max is %lu\n", cur_allocated, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	assert_true(nemb_init_size == cur_allocated);

	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* After a restart gc may not recalim all of the free MBs. Hence rerun it multiple times */
	umem_heap_gc(umm);
	umem_heap_gc(umm);

	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("phase6: nemb space utilization is %lu max is %lu\n", cur_allocated, maxsz);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	assert_true(nemb_init_size == cur_allocated);

	for (i = 1; i <= emb_cnt; i++) {
		/* Create an MB and fill it with allocs */
		ainfo[i].mb_id = umem_allot_mb_evictable(umm, 0);
		for (j = 1; j < i; j++)
			assert_false(ainfo[i].mb_id == ainfo[j].mb_id);
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 512 * 1024;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}

	/* Make sure that we can only create emb_cnt evictable MBs */
	id = umem_allot_mb_evictable(umm, 0);
	for (j = 1; j <= emb_cnt; j++) {
		if (id == ainfo[j].mb_id)
			break;
	}
	assert_true(j <= emb_cnt);
	found = 0;
	for (j = 1; j <= emb_cnt; j++)
		if (umem_cache_offisloaded(&umm->umm_pool->up_store, ainfo[j].start_umoff))
			found++;

	print_message("phase7: Found %d evictable MBs loaded\n", found);
	D_ASSERT(found == (MDTEST_MB_VOS_CNT - MDTEST_MAX_NEMB_CNT - MDTEST_SOE_RSRV_CNT));

	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("phase8: nemb space utilization is %lu max is %lu\n", cur_allocated, maxsz);
	assert_true(nemb_full_size == cur_allocated);
}

static void
free_bucket_soembtest(struct umem_instance *umm, struct bucket_alloc_info *ainfo, int hint,
		      void (*chkpt_fn)(void *arg), void *arg)
{
	int                     num_free;
	umem_off_t              umoff, *ptr, next_umoff, *prev_ptr, baseoffset;
	struct umem_pin_handle *p_hdl;
	struct umem_cache_range rg = {0};
	int                     rc, pg_id, npg_id;
	int                     free_incr = hint / 10 + 1;
	int                     tfree     = 0;

	if (UMOFF_IS_NULL(ainfo->start_umoff))
		return;
	print_message("SOEMB Free BEFORE: Bucket %d, start off %lu num_allocation %d\n",
		      ainfo->mb_id, ainfo->start_umoff, ainfo->num_allocs);

	rg.cr_off  = umem_get_mb_base_offset(umm, ainfo->mb_id);
	rg.cr_size = 1;
	rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
	assert_true(rc == 0);

	baseoffset = umem_get_mb_base_offset(umm, 0);
	umoff      = ainfo->start_umoff;
	num_free   = tfree;
	pg_id      = (umoff - baseoffset) / MDTEST_MB_SIZE;
	prev_ptr   = &ainfo->start_umoff;
	while (ainfo->num_allocs) {
		ptr        = (umem_off_t *)umem_off2ptr(umm, umoff);
		next_umoff = *ptr;
		if (num_free && pg_id) {
			umem_tx_begin(umm, NULL);
			umem_free(umm, umoff);
			if (prev_ptr != &ainfo->start_umoff)
				umem_tx_add_ptr(umm, prev_ptr, sizeof(umoff));
			*prev_ptr = next_umoff;
			umem_tx_commit(umm);
			num_free--;
			if (((ainfo->num_allocs-- % CHECKPOINT_FREQ) == 0) && (chkpt_fn != NULL))
				chkpt_fn(arg);
		} else
			prev_ptr = ptr;
		umoff = next_umoff;
		if (UMOFF_IS_NULL(umoff))
			break;
		npg_id = (umoff - baseoffset) / MDTEST_MB_SIZE;
		if (npg_id != pg_id) {
			print_message("Freed %d blocks from page %d\n", tfree - num_free, pg_id);
			pg_id = npg_id;
			if (pg_id)
				tfree += free_incr;
			num_free = tfree;
		}
	}
	if (chkpt_fn != NULL)
		chkpt_fn(arg);
	umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	print_message("SOEMB Free AFTER: Bucket %d, start off %lu num_allocation %d\n",
		      ainfo->mb_id, ainfo->start_umoff, ainfo->num_allocs);
}

static void
nemb_spill_test(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	int                      rc, spill_num_allocs;
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	daos_size_t              maxsz, cur_allocated, cur_allocated1, pg_alloc_sz;
	daos_size_t              cur_allocated2;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/*
	 * Obtain number of allocation possible per bucket.
	 */
	ainfo[2].mb_id       = umem_allot_mb_evictable(umm, 0);
	ainfo[2].num_allocs  = 0;
	ainfo[2].start_umoff = UMOFF_NULL;
	ainfo[2].alloc_size  = 512 * 1024;
	ainfo[2].allow_spill = 0;
	assert_true(ainfo[2].mb_id != 0);
	alloc_bucket_to_full(umm, &ainfo[2], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[2].mb_id, &pg_alloc_sz, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu pg_alloc_sz =  %lu\n", maxsz, pg_alloc_sz);

	/*
	 * Validate that allocation to the default (non-evictable) bucket stays within the
	 * non-evictable buckets.
	 */
	print_message("Stage 1\n");
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 512 * 1024;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated);
	assert_true(rc == 0);
	assert_true(maxsz == (MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE));
	assert_true(cur_allocated > (pg_alloc_sz * (MDTEST_MAX_NEMB_CNT - 1)));
	assert_true(cur_allocated < maxsz);

	/*
	 * umem_alloc_from_bucket() passes a single bucket to use (ubr_bkt_max == 1), so once that
	 * evictable bucket is full the allocation spills over to the non-evictable (NEMB)
	 * buckets rather than to SOE buckets. After the spill the non-evictable utilization
	 * should be near full.
	 */
	print_message("Stage 2\n");
	ainfo[1].mb_id       = umem_allot_mb_evictable(umm, 0);
	ainfo[1].num_allocs  = 0;
	ainfo[1].start_umoff = UMOFF_NULL;
	ainfo[1].alloc_size  = 512 * 1024;
	ainfo[1].allow_spill = 1;
	assert_true(ainfo[1].mb_id != 0);
	alloc_bucket_to_full(umm, &ainfo[1], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated);
	assert_true(cur_allocated > (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));
	assert_true(cur_allocated < maxsz);

	/*
	 * Free the allocations in the default bucket. Now further allocation in the evictable
	 * bucket should spill over and refill the freed non-evictable buckets.
	 */
	print_message("Stage 3\n");
	free_bucket_by_pct(umm, &ainfo[0], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
	print_message("Triggering gc\n");
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated1);
	assert_true(cur_allocated1 < MDTEST_MB_SIZE);
	spill_num_allocs = ainfo[1].num_allocs;
	alloc_bucket_to_full(umm, &ainfo[1], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated1);
	assert_true(cur_allocated == cur_allocated1);
	assert_true(cur_allocated < maxsz);
	assert_true(spill_num_allocs < ainfo[1].num_allocs);

	/*
	 * Do a 50% free from the evictable bucket (and its non-evictable spill-over), trigger
	 * gc and do allocation in the default bucket. The non-evictable utilization should grow
	 * using the freed space.
	 */
	print_message("Stage 4\n");
	free_bucket_by_pct(umm, &ainfo[1], 50, checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated1);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	/* 50% includes the evictable MB, hence cur_allocated1 is not exactly cur_allocated/2 */
	print_message("expected: %lu < %lu\n", cur_allocated1,
		      (cur_allocated / 2 + MDTEST_MB_SIZE));
	assert_true(cur_allocated1 < (cur_allocated / 2 + MDTEST_MB_SIZE));

	print_message("Triggering gc\n");
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	umem_heap_gc(umm);

	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 512 * 1024;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated2, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated2);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	print_message("expected: %lu > %lu\n", cur_allocated2, cur_allocated1);
	assert_true(cur_allocated2 > cur_allocated1);

	/*
	 * Restart the pool and check whether the evictable bucket and its non-evictable
	 * spill-over allocations are accessible without explicit pin.
	 */
	print_message("Stage 5\n");
	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);
	traverse_bucket(umm, &ainfo[1]);

	/*
	 * Check whether gc of the spilled-over non-evictable buckets works post restart.
	 */
	print_message("Stage 6\n");
	free_bucket_by_pct(umm, &ainfo[1], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated1);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);

	print_message("Triggering gc\n");
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	umem_heap_gc(umm);

	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated2, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated2);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	print_message("expected: %lu > %lu\n", cur_allocated2, (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));
	assert_true(cur_allocated2 > (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));

	/*
	 * Similarly check whether freed non-evictable buckets will be
	 * reused for spill-over post gc.
	 */
	print_message("Stage 7\n");
	free_bucket_by_pct(umm, &ainfo[0], 100, checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated1, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated1);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	print_message("expected: %lu < MDTEST_MB_SIZE\n", cur_allocated1);
	assert_true(cur_allocated1 < MDTEST_MB_SIZE);

	print_message("Triggering gc\n");
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	umem_heap_gc(umm);

	alloc_bucket_to_full(umm, &ainfo[1], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated2, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated2);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	print_message("expected: %lu > %lu\n", cur_allocated2, (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));
	assert_true(cur_allocated2 > (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));

	/*
	 * Selectively vary freed blocks from the non-evictable spill-over buckets and
	 * reallocate post gc. Validate that all of the non-evictable buckets are reused.
	 */
	print_message("Stage 8\n");
	free_bucket_soembtest(umm, &ainfo[1], ainfo[2].num_allocs, checkpoint_fn,
			      &arg->ctx.tc_po_hdl);

	print_message("Triggering gc\n");
	umem_heap_gc(umm);
	umem_heap_gc(umm);
	umem_heap_gc(umm);

	alloc_bucket_to_full(umm, &ainfo[1], checkpoint_fn, &arg->ctx.tc_po_hdl);
	rc = umempobj_get_mbusage(umm->umm_pool, 0, &cur_allocated2, &maxsz);
	assert_true(rc == 0);
	print_message("non-evictable MBs max_size = %lu current utilization = %lu\n", maxsz,
		      cur_allocated2);
	assert_true(maxsz == MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE);
	assert_true(cur_allocated2 > (pg_alloc_sz * MDTEST_MAX_NEMB_CNT));
}

static int
umoff_in_freelist(umem_off_t *free_list, int cnt, umem_off_t umoff, bool clear)
{
	int i;

	for (i = 0; i < cnt; i++)
		if (umoff == free_list[i])
			break;

	if (i < cnt) {
		if (clear)
			free_list[i] = UMOFF_NULL;
		return 1;
	}
	return 0;
}

static void
wal_umempobj_block_reuse_internal(void **state, int restart)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	umem_off_t               umoff, next_umoff, nnext_umoff;
	umem_off_t              *ptr_cur, *ptr_next;
	umem_off_t              *free_list[MDTEST_MB_CNT + 1];
	umem_off_t              *free_list_bk[MDTEST_MB_CNT + 1];
	int                      free_num[MDTEST_MB_CNT + 1];
	struct bucket_alloc_info ainfo[MDTEST_MB_CNT + 1];
	int                      i, j, cnt, rc, num, total_frees;
	int                      emb_cnt = MDTEST_USABLE_EMB_CNT;
	struct umem_pin_handle  *p_hdl;
	struct umem_cache_range  rg = {0};
	uint64_t                 space_used_before, space_used_after;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* Allocate from NE Buckets. It should use 80% 360M i.e, 16 buckets */
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 512;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	/* Allocate from Evictable Buckets. */
	for (i = 1; i <= emb_cnt; i++) {
		/* Create an MB and fill it with allocs */
		ainfo[i].mb_id       = umem_allot_mb_evictable(umm, 0);
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 512;
		ainfo[i].allow_spill = 0;
		assert_true(ainfo[i].mb_id != 0);
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}

	/* Free few allocations from each NE bucket */
	umem_tx_begin(umm, NULL);
	umoff       = ainfo[0].start_umoff;
	num         = ainfo[0].num_allocs;
	free_num[0] = num / 10000;
	cnt         = 0;
	D_ALLOC_ARRAY(free_list[0], free_num[0]);
	for (j = 1; j <= num; j++) {
		ptr_cur    = (umem_off_t *)umem_off2ptr(umm, umoff);
		next_umoff = *ptr_cur;
		if ((j % 10000) == 0) {
			if (UMOFF_IS_NULL(next_umoff))
				break;
			ptr_next    = (umem_off_t *)umem_off2ptr(umm, next_umoff);
			nnext_umoff = *ptr_next;
			umem_tx_add_ptr(umm, ptr_cur, sizeof(umoff));
			*ptr_cur = nnext_umoff;
			umem_free(umm, next_umoff);
			print_message("id=0:Freeing offset %lu\n", next_umoff);
			ainfo->num_allocs--;
			free_list[0][cnt++] = next_umoff;
			umoff               = nnext_umoff;
		} else
			umoff = next_umoff;
		if (UMOFF_IS_NULL(umoff))
			break;
	}
	umem_tx_commit(umm);
	assert_true(cnt == free_num[0]);
	print_message("id=0:Total frees %d\n", cnt);

	/* Free few allocations from each E bucket */
	for (i = 1; i <= emb_cnt; i++) {
		rg.cr_off  = umem_get_mb_base_offset(umm, ainfo[i].mb_id);
		rg.cr_size = 1;
		rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
		assert_true(rc == 0);

		umem_tx_begin(umm, NULL);
		umoff       = ainfo[i].start_umoff;
		num         = ainfo[i].num_allocs;
		free_num[i] = num / 10000;
		cnt         = 0;
		D_ALLOC_ARRAY(free_list[i], free_num[i]);
		for (j = 1; j <= num; j++) {
			ptr_cur    = (umem_off_t *)umem_off2ptr(umm, umoff);
			next_umoff = *ptr_cur;
			if ((j % 10000) == 0) {
				if (UMOFF_IS_NULL(next_umoff))
					break;
				ptr_next    = (umem_off_t *)umem_off2ptr(umm, next_umoff);
				nnext_umoff = *ptr_next;
				umem_tx_add_ptr(umm, ptr_cur, sizeof(umoff));
				*ptr_cur = nnext_umoff;
				umem_free(umm, next_umoff);
				print_message("id=%d:Freeing offset %lu\n", i, next_umoff);
				ainfo->num_allocs--;
				free_list[i][cnt++] = next_umoff;
				umoff               = nnext_umoff;
			} else
				umoff = next_umoff;
			if (UMOFF_IS_NULL(umoff))
				break;
		}
		umem_tx_commit(umm);
		umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
		assert_true(cnt == free_num[i]);
		print_message("id=%d:Total frees %d\n", ainfo[i].mb_id, cnt);
	}

	/* restart with or without checkpoint */
	if (restart) {
		wal_pool_refill(arg);
		cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
		umm  = vos_cont2umm(cont);
	}

	for (i = 0; i < emb_cnt + 1; i++) {
		D_ALLOC_ARRAY(free_list_bk[i], free_num[i]);
		memcpy(free_list_bk[i], free_list[i], free_num[i] * sizeof(umem_off_t));
	}

	/* Allocate from NE Buckets and it should reuse the previous freed blocks */
	for (j = 0; j < free_num[0]; j++) {
		umem_tx_begin(umm, NULL);
		umoff = umem_alloc(umm, ainfo[0].alloc_size);
		umem_tx_commit(umm);
		assert_true(!UMOFF_IS_NULL(umoff));
		assert_true(umoff_in_freelist(free_list[0], free_num[0], umoff, true));
	}

	/* New allocation should fail */
	umem_tx_begin(umm, NULL);
	umoff = umem_alloc(umm, ainfo[0].alloc_size);
	umem_tx_abort(umm, 1);
	assert_true(UMOFF_IS_NULL(umoff));

	/* Allocate from E Buckets and it should reuse the previous freed blocks */
	for (i = 1; i <= emb_cnt; i++) {
		print_message("Allocating from bucket %d\n", ainfo[i].mb_id);
		rg.cr_off  = umem_get_mb_base_offset(umm, ainfo[i].mb_id);
		rg.cr_size = 1;
		rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
		assert_true(rc == 0);

		for (j = 0; j < free_num[i]; j++) {
			umem_tx_begin(umm, NULL);
			umoff = umem_alloc_from_bucket(umm, ainfo[i].alloc_size,
						       BKT_REQ(ainfo[i].mb_id));
			assert_true(!UMOFF_IS_NULL(umoff));
			umem_tx_commit(umm);
			assert_true(umoff_in_freelist(free_list[i], free_num[i], umoff, true));
		}
		umem_tx_begin(umm, NULL);
		/* New allocation should fail */
		umoff = umem_alloc(umm, ainfo[i].alloc_size);
		umem_tx_abort(umm, 1);
		assert_true(UMOFF_IS_NULL(umoff));
		print_message("Finished reallocating for id = %d\n", ainfo[i].mb_id);
		umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	}

	/* Free the allocated memory to see whether they are properly accounted */
	rc = umempobj_get_heapusage(umm->umm_pool, &space_used_before);
	if (rc) {
		print_message("Failed to get heap usage\n");
		assert_true(rc == 0);
	}
	for (j = 0; j < free_num[0]; j++)
		umem_atomic_free(umm, free_list_bk[0][j]);
	D_FREE(free_list[0]);
	D_FREE(free_list_bk[0]);

	total_frees = free_num[0];

	for (i = 1; i <= emb_cnt; i++) {
		rg.cr_off  = umem_get_mb_base_offset(umm, ainfo[i].mb_id);
		rg.cr_size = 1;
		rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
		assert_true(rc == 0);

		for (j = 0; j < free_num[i]; j++) {
			umoff = umem_atomic_free(umm, free_list_bk[i][j]);
		}
		umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
		total_frees += free_num[i];
		D_FREE(free_list[i]);
		D_FREE(free_list_bk[i]);
	}
	rc = umempobj_get_heapusage(umm->umm_pool, &space_used_after);
	if (rc) {
		print_message("Failed to get heap usage\n");
		assert_true(rc == 0);
	}
	print_message("Space usage: before free %lu, after free %lu, expected %lu\n",
		      space_used_before, space_used_after, (space_used_before - total_frees * 512));
	assert_true(space_used_after <= (space_used_before - total_frees * 512));
}

static void
wal_umempobj_block_reuse(void **state)
{
	wal_umempobj_block_reuse_internal(state, 0);
}

static void
wal_umempobj_replay_block_reuse(void **state)
{
	wal_umempobj_block_reuse_internal(state, 1);
}

static void
wal_umempobj_chkpt_block_reuse(void **state)
{
	struct io_test_args *arg = *state;

	arg->checkpoint = true;
	arg->no_replay  = true;
	wal_umempobj_block_reuse_internal(state, 1);
	arg->checkpoint = false;
	arg->no_replay  = false;
	daos_fail_loc_set(0);
}

static void
wal_umempobj_mbusage_test(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	struct bucket_alloc_info ainfo[2];
	struct umem_pin_handle  *p_hdl;
	struct umem_cache_range  rg = {0};
	uint64_t                 allocated0, allocated1, maxsz0, maxsz1, maxsz_exp;
	uint64_t                 allocated, maxsz;
	int                      rc;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	maxsz_exp = MDTEST_MAX_NEMB_CNT * MDTEST_MB_SIZE;

	/* Allocate from NE Buckets. It should use 80% 360M i.e, 16 buckets */
	ainfo[0].mb_id       = 0;
	ainfo[0].num_allocs  = 0;
	ainfo[0].start_umoff = UMOFF_NULL;
	ainfo[0].alloc_size  = 512;
	ainfo[0].allow_spill = 0;
	alloc_bucket_to_full(umm, &ainfo[0], checkpoint_fn, &arg->ctx.tc_po_hdl);

	/* Create an MB and fill it with allocs */
	ainfo[1].mb_id       = umem_allot_mb_evictable(umm, 0);
	ainfo[1].num_allocs  = 0;
	ainfo[1].start_umoff = UMOFF_NULL;
	ainfo[1].alloc_size  = 512;
	ainfo[1].allow_spill = 0;
	assert_true(ainfo[1].mb_id != 0);
	alloc_bucket_to_full(umm, &ainfo[1], checkpoint_fn, &arg->ctx.tc_po_hdl);
	/* Keep it in the 75-90% range so it is not pinned as a SOEMB on reopen. */
	free_bucket_by_pct(umm, &ainfo[1], 15, checkpoint_fn, &arg->ctx.tc_po_hdl);

	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[0].mb_id, &allocated0, &maxsz0);
	print_message("NE usage max_size = %lu allocated = %lu\n", maxsz0, allocated0);
	assert_int_equal(rc, 0);
	assert_int_equal(maxsz0, maxsz_exp);

	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[1].mb_id, &allocated1, &maxsz1);
	print_message("E usage max_size = %lu allocated = %lu\n", maxsz1, allocated1);
	assert_int_equal(rc, 0);
	assert_int_equal(maxsz1, MDTEST_MB_SIZE);

	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[0].mb_id, &allocated, &maxsz);
	print_message("NE usage max_size = %lu allocated = %lu\n", maxsz, allocated);
	assert_int_equal(rc, 0);
	assert_int_equal(maxsz, maxsz_exp);
	assert_int_equal(allocated, allocated0);

	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[1].mb_id, &allocated, &maxsz);
	print_message("E usage max_size = %lu allocated = %lu\n", maxsz, allocated);
	assert_int_equal(rc, 0);
	/* allocated info is based on the hint */
	assert_true((allocated != 0) && (allocated < allocated1));
	assert_int_equal(maxsz, MDTEST_MB_SIZE);

	rg.cr_off  = umem_get_mb_base_offset(umm, ainfo[1].mb_id);
	rg.cr_size = 1;
	rc         = umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl);
	assert_true(rc == 0);
	rc = umempobj_get_mbusage(umm->umm_pool, ainfo[1].mb_id, &allocated, &maxsz);
	umem_cache_unpin(&umm->umm_pool->up_store, p_hdl);
	print_message("E usage max_size = %lu allocated = %lu\n", maxsz, allocated);
	assert_int_equal(rc, 0);
	/* allocated info is based on the actual stats recorded */
	assert_int_equal(allocated, allocated1);
	assert_int_equal(maxsz, MDTEST_MB_SIZE);
}

static void
dump_cache_stats(struct vos_pool *pool, char *op_str)
{
	struct umem_pool	*umm_pool = vos_pool2umm(pool)->umm_pool;
	struct umem_cache	*cache = vos_pool2store(pool)->cache;
	daos_size_t		 scm_used, ne_used, ne_tot;
	int			 rc;

	rc = umempobj_get_heapusage(umm_pool, &scm_used);
	assert_rc_equal(rc, 0);

	rc = umempobj_get_mbusage(umm_pool, UMEM_DEFAULT_MBKT_ID, &ne_used, &ne_tot);
	assert_int_equal(rc, 0);

	print_message("==================== (dump stats %s)\n", op_str);
	print_message("[Space usage]    Total used:%lu, NE used:%lu, NE total:%lu\n",
		      scm_used, ne_used, ne_tot);

	print_message("[Page stats]     NE:%u, Pinned:%u, Free:%u\n",
		      cache->ca_pgs_stats[UMEM_PG_STATS_NONEVICTABLE],
		      cache->ca_pgs_stats[UMEM_PG_STATS_PINNED],
		      cache->ca_pgs_stats[UMEM_PG_STATS_FREE]);

	print_message("[Swapping stats] Hit:%lu, Miss:%lu, Evict:%lu, Flush:%lu, Load:%lu\n",
		      cache->ca_cache_stats[UMEM_CACHE_STATS_HIT],
		      cache->ca_cache_stats[UMEM_CACHE_STATS_MISS],
		      cache->ca_cache_stats[UMEM_CACHE_STATS_EVICT],
		      cache->ca_cache_stats[UMEM_CACHE_STATS_FLUSH],
		      cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD]);
	print_message("====================\n");
}

static int
obj_rw(struct io_test_args *arg, daos_unit_oid_t oid, char *dkey, char *akey,
       daos_iod_type_t iod_type, daos_epoch_t epoch, int io_size, char *buf, bool update)
{
	daos_recx_t	recx = {.rx_idx = 0, .rx_nr = 1};
	daos_key_t	dkey_iov, akey_iov;
	daos_iod_t	iod = { 0 };
	d_sg_list_t	sgl = { 0 };
	int		rc;

	arg->oid = oid;
	d_iov_set(&dkey_iov, dkey, strlen(dkey));
	d_iov_set(&akey_iov, akey, strlen(akey));

	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);

	sgl.sg_iovs[0].iov_buf = buf;
	sgl.sg_iovs[0].iov_buf_len = io_size;
	sgl.sg_iovs[0].iov_len = io_size;

	iod.iod_name = akey_iov;
	iod.iod_nr = 1;
	iod.iod_type = iod_type;
	iod.iod_size = io_size;
	iod.iod_recxs = (iod_type == DAOS_IOD_SINGLE) ? NULL : &recx;

	if (update)
		rc = io_test_obj_update(arg, epoch, 0, &dkey_iov, &iod, &sgl, NULL, true);
	else
		rc = io_test_obj_fetch(arg, epoch, 0, &dkey_iov, &iod, &sgl, true);

	d_sgl_fini(&sgl, false);

	return rc;
}

static inline uint64_t
verify_space(struct vos_pool *pool, uint32_t bkt_id, uint64_t prev_used, int64_t delta, char *op_str)
{
	struct umem_pool	*umm_pool = vos_pool2umm(pool)->umm_pool;
	daos_size_t		allocated, total;
	int			rc;

	rc = umempobj_get_mbusage(umm_pool, bkt_id, &allocated, &total);
	assert_int_equal(rc, 0);

	print_message("[%s] %s %u used space: %lu/%lu\n", op_str,
		      bkt_id == UMEM_DEFAULT_MBKT_ID ? "Non-evictable" : "Evictable",
		      bkt_id, allocated, total);

	if (delta == INT64_MAX)
		return allocated;

	if (delta == 0)
		assert_true(allocated == prev_used);
	else if (delta > 0)
		assert_true(allocated > (prev_used + delta));
	else if (delta < 0)
		assert_true(allocated <= (prev_used + delta));

	return allocated;
}

static void
reclaim_obj(struct io_test_args *arg, daos_unit_oid_t *oid, int oid_nr, daos_epoch_t *epoch)
{
	daos_epoch_range_t	epr;
	int			i, rc;

	/* Punch object */
	for (i = 0; i < oid_nr; i++) {
		rc = vos_obj_punch(arg->ctx.tc_co_hdl, *oid, (*epoch)++, 0, 0, NULL, 0,
				   NULL, NULL);
		oid++;
		assert_rc_equal(rc, 0);
	}

	/* Aggregate punched object */
	epr.epr_lo = 0;
	epr.epr_hi = (*epoch)++;
	rc = vos_aggregate(arg->ctx.tc_co_hdl, &epr, NULL, NULL, 0);
	assert_rc_equal(rc, 0);

	/* Wait GC done */
	gc_wait();
}

/* Update/punch object, re-open pool, verify space usage and bucket ID */
static void
p2_basic_test(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_pool		*pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	struct vos_container	*cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	struct umem_cache	*cache;
	daos_unit_oid_t		oid;
	char			dkey[UPDATE_DKEY_SIZE] = { 0 };
	char			akey[UPDATE_AKEY_SIZE] = { 0 };
	char			*buf;
	daos_epoch_t		epoch = 1;
	daos_size_t		io_size = 512;
	struct vos_object	*obj;
	/*
	 * Zone 0 is the default non-evictable bucket and the first
	 * MDTEST_SOE_RSRV_CNT evictable zones are reserved as SOEMBs, so the
	 * first evictable bucket handed out to an object is MDTEST_SOE_RSRV_CNT + 1.
	 */
	uint32_t                 bkt_id = MDTEST_SOE_RSRV_CNT + 1, missed, loaded;
	uint64_t		used[2], ne_init;
	int			rc;

	dts_key_gen(dkey, UPDATE_DKEY_SIZE, UPDATE_DKEY);
	dts_key_gen(akey, UPDATE_AKEY_SIZE, UPDATE_AKEY);

	D_ALLOC(buf, io_size);
	assert_non_null(buf);
	dts_buf_render(buf, io_size);

	/* Get initial space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, 0, INT64_MAX, "Init");
	ne_init = used[0];

	/* Update object1 */
	oid = dts_unit_oid_gen(0, 0);
	rc = obj_rw(arg, oid, dkey, akey, DAOS_IOD_SINGLE, epoch++, io_size, buf, true);
	assert_rc_equal(rc, 0);

	/* Verify object1 bucket ID */
	rc = vos_obj_acquire(cont, oid, false, &obj);
	assert_rc_equal(rc, 0);

	assert_int_equal(obj->obj_bkt_id0, bkt_id);

	vos_obj_release(obj, 0, true);

	/* Verify space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], 1, "Object1");
	used[1] = verify_space(pool, bkt_id, 0, INT64_MAX, "Object1");

	/* Reclaim object1 */
	reclaim_obj(arg, &oid, 1, &epoch);

	/* Verify space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], -1, "Reclaim object1");
	used[1] = verify_space(pool, bkt_id, used[1], -used[1], "Reclaim object1");

	/* Update object2 */
	oid = dts_unit_oid_gen(0, 0);
	rc = obj_rw(arg, oid, dkey, akey, DAOS_IOD_ARRAY, epoch++, io_size, buf, true);
	assert_rc_equal(rc, 0);

	/* Verify object2 bucket ID */
	rc = vos_obj_acquire(cont, oid, false, &obj);
	assert_rc_equal(rc, 0);

	assert_int_equal(obj->obj_bkt_id0, bkt_id);

	/* Verify space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], 1, "Object2.1");
	used[1] = verify_space(pool, bkt_id, used[1], io_size, "Object2.1");

	/* Update object2 again */
	dts_key_gen(dkey, UPDATE_DKEY_SIZE, UPDATE_DKEY);
	dts_key_gen(akey, UPDATE_AKEY_SIZE, UPDATE_AKEY);
	rc = obj_rw(arg, oid, dkey, akey, DAOS_IOD_SINGLE, epoch++, io_size, buf, true);
	assert_rc_equal(rc, 0);

	/* Verify object2 bucket ID */
	assert_int_equal(obj->obj_bkt_id0, bkt_id);

	vos_obj_release(obj, 0, true);

	/* Verify space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], 0, "Object2.2");
	used[1] = verify_space(pool, bkt_id, used[1], io_size, "Object2.2");

	/* Re-open pool */
	arg->checkpoint = true;
	wal_pool_refill(arg);
	pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	cache = vos_pool2store(pool)->cache;
	arg->checkpoint = false;

	missed = cache->ca_cache_stats[UMEM_CACHE_STATS_MISS];
	loaded = cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD];

	/* Verify NE space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], 0, "Re-open");

	/* Fetch object2 */
	rc = obj_rw(arg, oid, dkey, akey, DAOS_IOD_SINGLE, DAOS_EPOCH_MAX, io_size, buf, false);
	assert_rc_equal(rc, 0);

	dump_cache_stats(pool, "after re-open & fetch");
	/* Verify cache stats */
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_MISS], missed + 1);
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD], loaded + 1);

	/* Verify E space usage */
	used[1] = verify_space(pool, bkt_id, used[1], 0, "Re-open");

	/* Verify object2 bucket ID */
	rc = vos_obj_acquire(cont, oid, false, &obj);
	assert_rc_equal(rc, 0);

	assert_int_equal(obj->obj_bkt_id0, bkt_id);
	vos_obj_release(obj, 0, true);

	/* Reclaim object2 */
	reclaim_obj(arg, &oid, 1, &epoch);

	/* Verify space usage */
	used[0] = verify_space(pool, UMEM_DEFAULT_MBKT_ID, used[0], -1, "Reclaim object2");
	used[1] = verify_space(pool, bkt_id, used[1], -used[1], "Reclaim object2");
	assert_int_equal(used[0], ne_init);

	D_FREE(buf);
}

static int
fill_one(struct io_test_args *arg, daos_unit_oid_t oid, char *dkey, char *akey,
	 daos_epoch_t *epoch, daos_size_t io_size, char *buf, uint32_t *ret_id)
{
	struct vos_object	*obj;
	struct vos_container	*cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	uint32_t		 bkt_id = UMEM_DEFAULT_MBKT_ID;
	uint64_t		 used, total = 0, prev_used = 0;
	daos_size_t		 written = 0;
	int			 rc = 0;

	while (written < MDTEST_MB_SIZE) {
		rc = obj_rw(arg, oid, dkey, akey, DAOS_IOD_ARRAY, (*epoch)++, io_size, buf, true);
		if (rc != 0)
			break;
		written += io_size;

		if (bkt_id == UMEM_DEFAULT_MBKT_ID) {
			rc = vos_obj_acquire(cont, oid, false, &obj);
			assert_rc_equal(rc, 0);

			bkt_id = obj->obj_bkt_id0;
			vos_obj_release(obj, 0, false);
			/* All evictable buckets are used up */
			if (bkt_id == UMEM_DEFAULT_MBKT_ID) {
				rc = 1;
				break;
			}
		}

		rc = umempobj_get_mbusage(vos_cont2umm(cont)->umm_pool, bkt_id, &used, &total);
		assert_int_equal(rc, 0);
		assert_int_equal(total, MDTEST_MB_SIZE);

		/* This evictable bucket is filled up */
		if (used == prev_used)
			break;

		prev_used = used;
	}

	print_message("Filled bucket:%u total:%lu, used:%lu/%lu, written:%lu, rc:%d\n",
		      bkt_id, total, used, prev_used, written, rc);
	*ret_id = bkt_id;

	return rc;
}

/* Fill all evictable buckets */
static void
p2_fill_test(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_pool		*pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	struct umem_cache	*cache = vos_pool2store(pool)->cache;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	struct vos_object       *obj;
	daos_unit_oid_t		oids[MDTEST_MAX_EMB_CNT];
	daos_epoch_t		epoch = 1;
	char			dkey[UPDATE_DKEY_SIZE] = { 0 };
	char			akey[UPDATE_AKEY_SIZE] = { 0 };
	char			*buf;
	uint32_t		missed, loaded, evicted;
	daos_size_t		io_size = 800;
	uint32_t		bkt_ids[MDTEST_MAX_EMB_CNT];
	uint64_t		bkt_used[MDTEST_MAX_EMB_CNT];
	uint64_t		ne_used, ne_init;
	uint32_t                 soemb_ids[MDTEST_SOE_RSRV_CNT], soemb_cnt;
	int			i, rc, obj_cnt = 0;
	int                      emb_cnt = MDTEST_USABLE_EMB_CNT;

	dts_key_gen(dkey, UPDATE_DKEY_SIZE, UPDATE_DKEY);
	dts_key_gen(akey, UPDATE_AKEY_SIZE, UPDATE_AKEY);

	D_ALLOC(buf, io_size);
	assert_non_null(buf);
	dts_buf_render(buf, io_size);

	/* Get initial space usage */
	ne_init = verify_space(pool, UMEM_DEFAULT_MBKT_ID, 0, INT64_MAX, "Init");

	/* Fill up pool: one object per usable evictable bucket */
	while (obj_cnt < emb_cnt) {
		oids[obj_cnt] = dts_unit_oid_gen(0, 0);
		rc = fill_one(arg, oids[obj_cnt], dkey, akey, &epoch, io_size, buf,
			      &bkt_ids[obj_cnt]);
		if (rc)
			break;
		bkt_used[obj_cnt] = verify_space(pool, bkt_ids[obj_cnt], 0, INT64_MAX, "Fill");

		obj_cnt++;
		print_message("%d objects are allocated.\n", obj_cnt);

		if (obj_cnt && (obj_cnt % 4 == 0))
			checkpoint_fn(&arg->ctx.tc_po_hdl);
	}
	assert_true(obj_cnt > 0);

	for (i = 0; i < obj_cnt; i++)
		bkt_used[i] = verify_space(pool, bkt_ids[i], bkt_used[i], 0, "Filled");

	missed = cache->ca_cache_stats[UMEM_CACHE_STATS_MISS];
	loaded = cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD];
	evicted = cache->ca_cache_stats[UMEM_CACHE_STATS_EVICT];

	/* Fetch first object to trigger cache miss and page evict */
	rc = obj_rw(arg, oids[0], dkey, akey, DAOS_IOD_ARRAY, DAOS_EPOCH_MAX, io_size, buf, false);
	assert_rc_equal(rc, 0);

	dump_cache_stats(pool, "after fetch");
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_MISS], missed + 1);
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD], loaded + 1);
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_EVICT], evicted + 1);

	/* Re-open pool */
	arg->checkpoint = true;
	wal_pool_refill(arg);
	pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	cache = vos_pool2store(pool)->cache;
	arg->checkpoint = false;

	/*
	 * SOEMBs are pinned at pool open. Confirm that object0's bucket is not one
	 * of the active SOEMBs - otherwise its page would already be resident and
	 * the fetch below would not fault.
	 */
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);
	rc   = umempobj_get_soemb_ids(umm->umm_pool, soemb_ids, MDTEST_SOE_RSRV_CNT, &soemb_cnt);
	assert_rc_equal(rc, 0);

	rc = vos_obj_acquire(cont, oids[0], false, &obj);
	assert_rc_equal(rc, 0);
	assert_false(id_in_list(obj->obj_bkt_id0, soemb_ids, (int)soemb_cnt));
	vos_obj_release(obj, 0, false);

	missed = cache->ca_cache_stats[UMEM_CACHE_STATS_MISS];
	loaded = cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD];

	/* Fetch first object to trigger cache miss */
	rc = obj_rw(arg, oids[0], dkey, akey, DAOS_IOD_ARRAY, DAOS_EPOCH_MAX, io_size, buf, false);
	assert_rc_equal(rc, 0);

	dump_cache_stats(pool, "after re-open & fetch");
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_MISS], missed + 1);
	assert_int_equal(cache->ca_cache_stats[UMEM_CACHE_STATS_LOAD], loaded + 1);

	ne_used = verify_space(pool, UMEM_DEFAULT_MBKT_ID, ne_init, 1, "Re-open");
	bkt_used[0] = verify_space(pool, bkt_ids[0], bkt_used[0], 0, "Re-open");

	/* Reclaim all objects */
	reclaim_obj(arg, &oids[0], obj_cnt, &epoch);
	dump_cache_stats(pool, "after reclaim objs");

	/* Verify used space */
	ne_used = verify_space(pool, UMEM_DEFAULT_MBKT_ID, ne_used, -1, "Reclaim objs");
	assert_int_equal(ne_used, ne_init);
	for (i = 0; i < obj_cnt; i++)
		bkt_used[i] = verify_space(pool, bkt_ids[i], bkt_used[i], -bkt_used[i],
					   "Reclaim objs");

	/* Close container */
	rc = vos_cont_close(arg->ctx.tc_co_hdl);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_CO_CREATE;

	/* Destroy container */
	rc = vos_cont_destroy(arg->ctx.tc_po_hdl, arg->ctx.tc_co_uuid);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_PO_CREATE_OPEN;

	gc_wait();

	dump_cache_stats(pool, "after cont destroy");

	ne_used = verify_space(pool, UMEM_DEFAULT_MBKT_ID, ne_used, -1, "Cont destroy");
	for (i = 0; i < obj_cnt; i++)
		bkt_used[i] = verify_space(pool, bkt_ids[i], bkt_used[i], -bkt_used[i],
					   "Cont destroy");

	D_FREE(buf);
}

/* Fill single evictable bucket with single array object */
static void
p2_fill_single(void **state)
{
	struct io_test_args  *arg  = *state;
	struct vos_container *cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	struct umem_pool     *umm_pool;
	struct vos_object    *obj;
	daos_unit_oid_t       oid;
	daos_epoch_t          epoch = 1;
	uint64_t              dkey  = 0;
	daos_key_t            dkey_iov;
	daos_iod_t            iod  = {0};
	daos_recx_t           recx = {0};
	d_sg_list_t           sgl  = {0};
	char                 *buf;
	uint32_t              bkt_id = UMEM_DEFAULT_MBKT_ID;
	uint32_t written = 0, total_written = 0, io_size = (4 << 10), chunk_size = (1 << 17);
	uint64_t ne_used = 0, ne_init = 0, ne_total = 0;
	uint64_t used = 0, total = 0, prev_used = 0;
	int      rc;

	D_ALLOC(buf, io_size);
	assert_non_null(buf);
	dts_buf_render(buf, io_size);

	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);

	sgl.sg_iovs[0].iov_buf     = buf;
	sgl.sg_iovs[0].iov_buf_len = io_size;
	sgl.sg_iovs[0].iov_len     = io_size;

	/* Get initial NE space usage */
	rc = umempobj_get_mbusage(vos_cont2umm(cont)->umm_pool, UMEM_DEFAULT_MBKT_ID, &ne_init,
				  &ne_total);
	assert_int_equal(rc, 0);

	oid      = dts_unit_oid_gen(DAOS_OT_ARRAY, 0);
	arg->oid = oid;

	/* Fill one evictable bucket with single array object */
	while (1) {
		if ((written * io_size) >= chunk_size) {
			dkey++;
			written = 0;
		}

		d_iov_set(&dkey_iov, &dkey, sizeof(dkey));

		iod.iod_name  = dkey_iov;
		iod.iod_nr    = 1;
		iod.iod_type  = DAOS_IOD_ARRAY;
		iod.iod_size  = 1;
		recx.rx_idx   = (written * io_size);
		recx.rx_nr    = io_size;
		iod.iod_recxs = &recx;

		rc = io_test_obj_update(arg, epoch++, 0, &dkey_iov, &iod, &sgl, NULL, true);
		if (rc != 0)
			break;

		if (bkt_id == UMEM_DEFAULT_MBKT_ID) {
			rc = vos_obj_acquire(cont, oid, false, &obj);
			assert_rc_equal(rc, 0);

			bkt_id = obj->obj_bkt_id0;
			vos_obj_release(obj, 0, false);
			assert_true(bkt_id != UMEM_DEFAULT_MBKT_ID);
		}

		rc = umempobj_get_mbusage(vos_cont2umm(cont)->umm_pool, bkt_id, &used, &total);
		assert_int_equal(rc, 0);
		assert_int_equal(total, MDTEST_MB_SIZE);

		/* This evictable bucket is filled up */
		if (used == prev_used)
			break;

		prev_used = used;
		written += 1;
		total_written += 1;
	}

	d_sgl_fini(&sgl, false);
	D_FREE(buf);

	/* Get NE usage */
	rc = umempobj_get_mbusage(vos_cont2umm(cont)->umm_pool, UMEM_DEFAULT_MBKT_ID, &ne_used,
				  &ne_total);
	assert_int_equal(rc, 0);
	assert_true(ne_used > ne_init);

	print_message("Bucket is filled. bkt_id:%u, io_size:%u, chunk_size:%u, written:%u, "
		      "used:" DF_U64 "/" DF_U64 ", NE_used:" DF_U64 "/" DF_U64 "\n",
		      bkt_id, io_size, chunk_size, total_written, used, total, ne_used - ne_init,
		      ne_total);

	assert_int_in_range(used * 100 / total, 97, 100);
	checkpoint_fn(&arg->ctx.tc_po_hdl);
	umm_pool = vos_cont2umm(cont)->umm_pool;
	/* Close container */
	rc = vos_cont_close(arg->ctx.tc_co_hdl);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_CO_CREATE;

	/* Destroy container */
	rc = vos_cont_destroy(arg->ctx.tc_po_hdl, arg->ctx.tc_co_uuid);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_PO_CREATE_OPEN;

	gc_wait();

	rc = umempobj_get_mbusage(umm_pool, bkt_id, &used, &total);
	assert_int_equal(rc, 0);
	assert_int_equal(total, MDTEST_MB_SIZE);
	print_message("Bucket %u usage after cont destroy. " DF_U64 "/" DF_U64 "\n", bkt_id, used,
		      total);
}

/*
 * wal_no_soemb_spill_test -- bkt_cnt == bkt_max caps growth, so a full request
 * falls straight through to NEMB instead of spilling into SOEMB.
 */
static void
wal_no_soemb_spill_test(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	struct bucket_alloc_info ainfo[2];
	umem_bucket_req_t        req = {0};
	uint32_t                 ids[2];
	umem_off_t               umoff;
	uint64_t                *ptr;
	int                      i;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* Fill 2 explicit buckets to ENOMEM so the capped request has no room. */
	for (i = 0; i < 2; i++) {
		ainfo[i].mb_id = umem_allot_mb_evictable(umm, 0);
		assert_int_not_equal(ainfo[i].mb_id, UMEM_DEFAULT_MBKT_ID);
		if (i == 1)
			assert_int_not_equal(ainfo[i].mb_id, ainfo[0].mb_id);
		ainfo[i].num_allocs  = 0;
		ainfo[i].start_umoff = UMOFF_NULL;
		ainfo[i].alloc_size  = 512 * 1024;
		ainfo[i].allow_spill = 0;
		alloc_bucket_to_full(umm, &ainfo[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
		ids[i] = ainfo[i].mb_id;
	}

	req.ubr_bkt_ids   = ids;
	req.ubr_bkt_cnt   = 2;
	req.ubr_bkt_max   = 2;
	req.ubr_bkt_flags = 0;

	/* bkt_cnt == bkt_max: no headroom, so this must land in NEMB. */
	umem_tx_begin(umm, NULL);
	umoff = umem_alloc_from_bucket(umm, 512 * 1024, &req);
	if (UMOFF_IS_NULL(umoff))
		umem_tx_abort(umm, 1);
	assert_false(UMOFF_IS_NULL(umoff));
	/* mb_id == NEMB proves SOEMB was never entered. */
	assert_true(umem_get_mb_from_offset(umm, umoff) == UMEM_DEFAULT_MBKT_ID);
	ptr  = (uint64_t *)umem_off2ptr(umm, umoff);
	*ptr = 0xcafebabe;
	umem_tx_commit(umm);

	/* Confirm the data survives a checkpoint/restart. */
	checkpoint_fn(&arg->ctx.tc_po_hdl);
	wal_pool_refill(arg);
	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	ptr = (uint64_t *)umem_off2ptr(umm, umoff);
	assert_true(*ptr == 0xcafebabe);

	for (i = 0; i < 2; i++)
		traverse_bucket(umm, &ainfo[i]);
}

/*
 * wal_soemb_spill_order_test -- validates SOEMB spill-over and promotion:
 * 1. bkt_cnt < bkt_max: a full request spills into an active SOEMB.
 * 2. SOEMB promotion prefers EMBs by utilization: 30-75% (u30), then 0-30% (u0),
 *    then 0% (empty), then 75-90% (u75) once no new EMB can be created; the 100%
 *    full fillers (u90) are never promoted ahead of these.
 * Candidates are depopulated to 15%, 50%, 0% and 80%; all allocations are 128K.
 * The request keeps at most WAL45_BKT_WIN pinned buckets: on each new spill past
 * that, the oldest SOEMB is dropped and bkt_max shrinks. The test ends when the
 * request falls to NEMB (the bkt_cnt == bkt_max case itself is covered by WAL44).
 */
/** Number of candidate EMBs depopulated to the different usage bands. */
#define WAL45_NCAND   4
/** Number of SOEMB promotions expected, in order */
#define WAL45_NEXP    WAL45_NCAND
/**Sliding window of bucket ids to be used in bucket array passed as argument to the request. */
#define WAL45_BKT_WIN 3
static void
wal_soemb_spill_order_test(void **state)
{
	struct io_test_args     *arg = *state;
	struct vos_container    *cont;
	struct umem_instance    *umm;
	struct bucket_alloc_info cand[WAL45_NCAND]          = {0};
	struct bucket_alloc_info filler[MDTEST_MAX_EMB_CNT] = {0};
	/* Target byte utilization of the candidates after depopulating. */
	static const int         cand_usage_pct[WAL45_NCAND] = {15, 50, 0, 80};
	daos_size_t              allocated, maxsz;
	umem_bucket_req_t        req = {0};
	umem_off_t               umoff;
	umem_off_t              *ptr;
	struct umem_cache_range  rg = {0};
	struct umem_pin_handle  *p_hdl[WAL45_BKT_WIN];
	uint32_t                 prev_ids[MDTEST_SOE_RSRV_CNT], prev_cnt;
	uint32_t                 cur_ids[MDTEST_SOE_RSRV_CNT], cur_cnt;
	uint32_t                 new_ids[MDTEST_SOE_RSRV_CNT];
	uint32_t                 bkt_ids[WAL45_BKT_WIN];
	uint32_t                 expected[WAL45_NEXP];
	uint32_t                 nemb_max, emb_max, soe_rsrv;
	uint32_t                 mb_id, target;
	size_t                   alloc_size = 128 * 1024;
	int                      i, j, rc, n_new, n_filler, n_promoted = 0;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	umm  = vos_cont2umm(cont);

	/* Step 1: identify the spill-over buckets pinned at pool open. */
	rc = umempobj_get_soemb_ids(umm->umm_pool, prev_ids, MDTEST_SOE_RSRV_CNT, &prev_cnt);
	assert_rc_equal(rc, 0);
	assert_int_equal(prev_cnt, MDTEST_SOE_RSRV_CNT);

	/* Step 2: fill the candidate EMBs to 100%, one at a time so each gets a distinct zone. */
	for (i = 0; i < WAL45_NCAND; i++) {
		cand[i].mb_id = umem_allot_mb_evictable(umm, 0);
		assert_int_not_equal(cand[i].mb_id, UMEM_DEFAULT_MBKT_ID);
		assert_false(id_in_list(cand[i].mb_id, prev_ids, (int)prev_cnt));
		for (j = 0; j < i; j++)
			assert_int_not_equal(cand[i].mb_id, cand[j].mb_id);
		cand[i].start_umoff = UMOFF_NULL;
		cand[i].alloc_size  = alloc_size;
		alloc_bucket_to_full(umm, &cand[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}

	/* Use up the remaining EMB zones so the 75-90% candidate is reachable via force pick.
	 * Leave one EMB zone free for the fresh active EMB.
	 */
	rc = umempobj_get_mb_limits(umm->umm_pool, &nemb_max, &emb_max, &soe_rsrv);
	assert_rc_equal(rc, 0);
	n_filler = (int)emb_max - WAL45_NCAND - 1;
	assert_true(n_filler >= 0 && n_filler <= MDTEST_MAX_EMB_CNT);
	for (i = 0; i < n_filler; i++) {
		filler[i].mb_id = umem_allot_mb_evictable(umm, 0);
		assert_int_not_equal(filler[i].mb_id, UMEM_DEFAULT_MBKT_ID);
		filler[i].start_umoff = UMOFF_NULL;
		filler[i].alloc_size  = alloc_size;
		alloc_bucket_to_full(umm, &filler[i], checkpoint_fn, &arg->ctx.tc_po_hdl);
	}

	/* Step 3: a fresh active EMB to drive the spill; this takes the last free zone. */
	target = umem_allot_mb_evictable(umm, 0);
	assert_int_not_equal(target, UMEM_DEFAULT_MBKT_ID);
	assert_false(id_in_list(target, prev_ids, (int)prev_cnt));
	for (i = 0; i < WAL45_NCAND; i++)
		assert_int_not_equal(target, cand[i].mb_id);
	for (i = 0; i < n_filler; i++)
		assert_int_not_equal(target, filler[i].mb_id);

	/*
	 * Step 4: depopulate the candidates to 15%, 50%, 0% and 80% utilization.
	 * SOEMB promotion order depends on the byte usage band of each candidate,
	 * so free until the byte usage reaches the target. free_bucket_by_pct()
	 * is not used as it frees a percentage of the allocation count; a "full"
	 * bucket is below 100% byte usage, so it would undershoot the target and
	 * could cross a band boundary (e.g. 80% falling below the 75% boundary).
	 */
	for (i = 0; i < WAL45_NCAND; i++) {
		/* Free from the list head until byte usage reaches the target. */
		rg.cr_off  = umem_get_mb_base_offset(umm, cand[i].mb_id);
		rg.cr_size = 1;
		assert_true(umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl[0]) == 0);
		while (!UMOFF_IS_NULL(cand[i].start_umoff)) {
			rc = umempobj_get_mbusage(umm->umm_pool, cand[i].mb_id, &allocated, &maxsz);
			assert_rc_equal(rc, 0);
			if (allocated <= maxsz * cand_usage_pct[i] / 100)
				break;
			umoff = *(umem_off_t *)umem_off2ptr(umm, cand[i].start_umoff);
			umem_atomic_free(umm, cand[i].start_umoff);
			cand[i].start_umoff = umoff;
			cand[i].num_allocs--;
		}
		umem_cache_unpin(&umm->umm_pool->up_store, p_hdl[0]);

		rc = umempobj_get_mbusage(umm->umm_pool, cand[i].mb_id, &allocated, &maxsz);
		assert_rc_equal(rc, 0);
		print_message("Candidate %u usage %lu/%lu (%lu%%)\n", cand[i].mb_id, allocated,
			      maxsz, allocated * 100 / maxsz);
	}

	/* Promotion order: 50% (u30), 15% (u0), 0% (empty), then 80% (u75). */
	expected[0] = cand[1].mb_id;
	expected[1] = cand[0].mb_id;
	expected[2] = cand[2].mb_id;
	expected[3] = cand[3].mb_id;

	rg.cr_off  = umem_get_mb_base_offset(umm, target);
	rg.cr_size = 1;
	assert_true(umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0, &p_hdl[0]) == 0);

	bkt_ids[0]        = target;
	req.ubr_bkt_ids   = bkt_ids;
	req.ubr_bkt_cnt   = 1;
	/* Allow the object to spread over up to all the usable EMBs before falling to NEMB. */
	req.ubr_bkt_max   = emb_max;
	req.ubr_bkt_flags = 0;

	/* Step 5: populate the target with spill on until the request falls to NEMB. */
	while (true) {
		umem_tx_begin(umm, NULL);
		umoff = umem_alloc_from_bucket(umm, alloc_size, &req);
		if (UMOFF_IS_NULL(umoff)) {
			umem_tx_abort(umm, 1);
			fail_msg("allocation failed before falling back to NEMB");
		}
		mb_id = umem_get_mb_from_offset(umm, umoff);
		ptr   = (umem_off_t *)umem_off2ptr(umm, umoff);
		*ptr  = UMOFF_NULL;
		umem_tx_commit(umm);

		/* 5a: landed in one of the requested buckets. */
		if (id_in_list(mb_id, bkt_ids, (int)req.ubr_bkt_cnt))
			continue;

		rc = umempobj_get_soemb_ids(umm->umm_pool, cur_ids, MDTEST_SOE_RSRV_CNT, &cur_cnt);
		assert_rc_equal(rc, 0);

		/*
		 * 5b: record newly promoted SOEMBs and check the promotion order. Done
		 * before the NEMB exit (5c) so the last demotion's promotion is seen.
		 */
		n_new = 0;
		for (i = 0; i < (int)cur_cnt; i++) {
			if (!id_in_list(cur_ids[i], prev_ids, (int)prev_cnt))
				new_ids[n_new++] = cur_ids[i];
		}
		for (i = 0; i < n_new; i++)
			print_message("SOEMB promoted: %u\n", new_ids[i]);
		/*
		 * A batch must cover the next expected ids, so a 90%+ EMB can only appear
		 * once all preferred bands are exhausted.
		 */
		for (j = n_promoted; j < n_promoted + n_new && j < WAL45_NEXP; j++)
			assert_true(id_in_list(expected[j], new_ids, n_new));
		n_promoted += n_new;
		memcpy(prev_ids, cur_ids, sizeof(cur_ids[0]) * cur_cnt);
		prev_cnt = cur_cnt;

		/* 5c: not a SOEMB, so it must be NEMB with the bucket list exhausted. */
		if (!id_in_list(mb_id, cur_ids, (int)cur_cnt)) {
			print_message("Spill to NEMB: mb_id=%u bkt_cnt=%u bkt_max=%u\n", mb_id,
				      req.ubr_bkt_cnt, req.ubr_bkt_max);
			assert_int_equal(mb_id, UMEM_DEFAULT_MBKT_ID);
			assert_int_equal(req.ubr_bkt_cnt, req.ubr_bkt_max);
			break;
		}

		/* 5d: spilled to a SOEMB, carry it in the next request. */
		print_message("Spill to SOEMB %u, bkt_cnt=%u bkt_max=%u\n", mb_id, req.ubr_bkt_cnt,
			      req.ubr_bkt_max);
		/*
		 * HACK: dropping the oldest pinned SOEMB avoids increasing the umem_cache size,
		 * which only holds two pinned EMBs besides the target.
		 * WARNING: dropped buckets are unpinned and may be evicted; do not free their
		 * allocations later in this test.
		 */
		if (req.ubr_bkt_cnt == WAL45_BKT_WIN) {
			umem_cache_unpin(&umm->umm_pool->up_store, p_hdl[1]);
			bkt_ids[1] = bkt_ids[2];
			p_hdl[1]   = p_hdl[2];
			req.ubr_bkt_cnt--;
			req.ubr_bkt_max--;
		}
		/* Own pin keeps it resident after SOEMB demotion drops the heap's pin. */
		rg.cr_off = umem_get_mb_base_offset(umm, mb_id);
		assert_true(umem_cache_pin(&umm->umm_pool->up_store, &rg, 1, 0,
					   &p_hdl[req.ubr_bkt_cnt]) == 0);
		bkt_ids[req.ubr_bkt_cnt++] = mb_id;
	}

	for (i = 0; i < (int)req.ubr_bkt_cnt; i++)
		umem_cache_unpin(&umm->umm_pool->up_store, p_hdl[i]);

	assert_true(n_promoted >= WAL45_NEXP);
}
#undef WAL45_NCAND
#undef WAL45_NEXP
#undef WAL45_BKT_WIN

/*
 * Large object (spreads over multiple E buckets) tests.
 *
 * Records are 1K array extents (stored in SCM, so in the object's E buckets), 128 records
 * per dkey. Record @n is in dkey (n / LOBJ_REC_PER_DKEY) at offset (n % LOBJ_REC_PER_DKEY).
 */
#define LOBJ_IO_SIZE        1024
#define LOBJ_REC_PER_DKEY   128
#define LOBJ_BKT_CNT        3
#define LOBJ_REC_MAX        (LOBJ_BKT_CNT * 2 * MDTEST_MB_SIZE / LOBJ_IO_SIZE)
/* Records to be written after the primary bucket is full in single E bucket mode */
#define LOBJ_OVERFLOW_REC   1024
#define LOBJ_ABORT_ALLOC_SZ (32 * 1024)

struct large_obj {
	daos_unit_oid_t lo_oid;
	daos_epoch_t    lo_epoch;
	uint32_t        lo_rec_nr;
	/* Generation of the first LOBJ_REC_PER_DKEY records, bumped on overwrite */
	uint32_t        lo_gen;
	uint32_t        lo_bkt_ids[VOS_OBJ_BKTS_MAX];
	uint32_t        lo_bkt_cnt;
	uint64_t        lo_bkt_used[VOS_OBJ_BKTS_MAX];
};

static void
lobj_buf_render(char *buf, uint32_t rec, uint32_t gen)
{
	int i;

	for (i = 0; i < LOBJ_IO_SIZE; i++)
		buf[i] = (char)(rec * 7 + gen * 13 + i);
}

static int
lobj_rw(struct io_test_args *arg, struct large_obj *lo, uint32_t rec, char *buf, bool update)
{
	uint64_t    dkey = rec / LOBJ_REC_PER_DKEY;
	daos_key_t  dkey_iov;
	daos_iod_t  iod  = {0};
	daos_recx_t recx = {0};
	d_sg_list_t sgl  = {0};
	int         rc;

	arg->oid = lo->lo_oid;
	d_iov_set(&dkey_iov, &dkey, sizeof(dkey));

	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	sgl.sg_iovs[0].iov_buf     = buf;
	sgl.sg_iovs[0].iov_buf_len = LOBJ_IO_SIZE;
	sgl.sg_iovs[0].iov_len     = LOBJ_IO_SIZE;

	iod.iod_name  = dkey_iov;
	iod.iod_nr    = 1;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	recx.rx_idx   = (rec % LOBJ_REC_PER_DKEY) * LOBJ_IO_SIZE;
	recx.rx_nr    = LOBJ_IO_SIZE;
	iod.iod_recxs = &recx;

	if (update)
		rc = io_test_obj_update(arg, ++lo->lo_epoch, 0, &dkey_iov, &iod, &sgl, NULL, true);
	else
		rc = io_test_obj_fetch(arg, lo->lo_epoch, 0, &dkey_iov, &iod, &sgl, true);

	d_sgl_fini(&sgl, false);
	return rc;
}

static void
lobj_update(struct io_test_args *arg, struct large_obj *lo, uint32_t rec)
{
	char buf[LOBJ_IO_SIZE];
	int  rc;

	lobj_buf_render(buf, rec, rec < LOBJ_REC_PER_DKEY ? lo->lo_gen : 0);
	rc = lobj_rw(arg, lo, rec, buf, true);
	assert_rc_equal(rc, 0);
}

static void
lobj_verify_rec(struct io_test_args *arg, struct large_obj *lo, uint32_t rec)
{
	char buf[LOBJ_IO_SIZE], expect[LOBJ_IO_SIZE];
	int  rc;

	memset(buf, 0, sizeof(buf));
	rc = lobj_rw(arg, lo, rec, buf, false);
	assert_rc_equal(rc, 0);
	lobj_buf_render(expect, rec, rec < LOBJ_REC_PER_DKEY ? lo->lo_gen : 0);
	assert_memory_equal(buf, expect, LOBJ_IO_SIZE);
}

/* Fetch & verify every @stride records, plus the last record */
static void
lobj_verify(struct io_test_args *arg, struct large_obj *lo, uint32_t stride)
{
	uint32_t rec;

	for (rec = 0; rec < lo->lo_rec_nr; rec += stride)
		lobj_verify_rec(arg, lo, rec);
	lobj_verify_rec(arg, lo, lo->lo_rec_nr - 1);
	print_message("Verified %u records of object " DF_UOID "\n", lo->lo_rec_nr,
		      DP_UOID(lo->lo_oid));
}

static uint64_t
lobj_bkt_usage(struct io_test_args *arg, uint32_t bkt_id)
{
	struct umem_pool *umm_pool = vos_cont2umm(vos_hdl2cont(arg->ctx.tc_co_hdl))->umm_pool;
	uint64_t          used, total;
	int               rc;

	rc = umempobj_get_mbusage(umm_pool, bkt_id, &used, &total);
	assert_rc_equal(rc, 0);
	return used;
}

/* Retrieve the object buckets from the object cache */
static void
lobj_get_bkts(struct io_test_args *arg, struct large_obj *lo, uint32_t *ids, uint32_t *cnt)
{
	struct vos_container *cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	struct vos_object    *obj;
	umem_bucket_req_t     req;
	int                   rc;

	rc = vos_obj_acquire(cont, lo->lo_oid, false, &obj);
	assert_rc_equal(rc, 0);
	vos_obj_bkt2req(obj, ids, &req);
	*cnt = req.ubr_bkt_cnt;
	/* The in-memory bucket count must match the bucket list */
	assert_int_equal(obj->obj_bkt_cnt, req.ubr_bkt_cnt);
	vos_obj_release(obj, 0, false);
}

/* Bucket list of the object must not be changed (e.g. reloaded from durable format) */
static void
lobj_check_bkts(struct io_test_args *arg, struct large_obj *lo)
{
	uint32_t ids[VOS_OBJ_BKTS_MAX], cnt;

	lobj_get_bkts(arg, lo, ids, &cnt);
	assert_int_equal(cnt, lo->lo_bkt_cnt);
	assert_memory_equal(ids, lo->lo_bkt_ids, sizeof(ids[0]) * cnt);
}

/*
 * Write a large object until it spreads over @bkt_cnt E buckets (multiple E buckets mode),
 * or until LOBJ_OVERFLOW_REC records are written after the primary bucket is full (single
 * E bucket mode, @bkt_cnt == 1).
 */
static void
lobj_fill(struct io_test_args *arg, struct large_obj *lo, uint32_t bkt_cnt, daos_epoch_t epoch)
{
	uint32_t ids[VOS_OBJ_BKTS_MAX], cnt = 0;
	uint64_t ne_init, ne_used, used, prev_used = 0;
	uint32_t overflow = 0;
	int      i, j;

	memset(lo, 0, sizeof(*lo));
	lo->lo_oid   = dts_unit_oid_gen(DAOS_OT_ARRAY, 0);
	lo->lo_epoch = epoch;
	ne_init      = lobj_bkt_usage(arg, UMEM_DEFAULT_MBKT_ID);

	while (lo->lo_rec_nr < LOBJ_REC_MAX) {
		lobj_update(arg, lo, lo->lo_rec_nr);
		if ((++lo->lo_rec_nr % CHECKPOINT_FREQ) == 0)
			checkpoint_fn(&arg->ctx.tc_po_hdl);

		lobj_get_bkts(arg, lo, ids, &cnt);
		assert_true(cnt >= 1 && cnt <= bkt_cnt);
		if (bkt_cnt > 1) {
			if (cnt == bkt_cnt)
				break;
			continue;
		}

		/* Single E bucket mode, the overflow goes to NE bucket */
		used = lobj_bkt_usage(arg, ids[0]);
		if (overflow > 0 || (prev_used != 0 && used == prev_used)) {
			if (++overflow == LOBJ_OVERFLOW_REC)
				break;
		}
		prev_used = used;
	}
	assert_true(lo->lo_rec_nr < LOBJ_REC_MAX);

	lo->lo_bkt_cnt = cnt;
	memcpy(lo->lo_bkt_ids, ids, sizeof(ids[0]) * cnt);
	ne_used = lobj_bkt_usage(arg, UMEM_DEFAULT_MBKT_ID);

	print_message("Object " DF_UOID " written %u records, NE used: " DF_U64 " -> " DF_U64 "\n",
		      DP_UOID(lo->lo_oid), lo->lo_rec_nr, ne_init, ne_used);
	for (i = 0; i < cnt; i++) {
		assert_int_not_equal(ids[i], UMEM_DEFAULT_MBKT_ID);
		for (j = 0; j < i; j++)
			assert_int_not_equal(ids[i], ids[j]);
		lo->lo_bkt_used[i] = lobj_bkt_usage(arg, ids[i]);
		print_message("  bucket[%d]: %u, used: " DF_U64 "\n", i, ids[i],
			      lo->lo_bkt_used[i]);
	}

	/* The overflow data landed in NE bucket */
	if (bkt_cnt == 1)
		assert_true(ne_used >= ne_init + (uint64_t)LOBJ_OVERFLOW_REC * LOBJ_IO_SIZE);
}

/* All the space consumed by the object (in the object's E buckets) is reclaimed */
static void
lobj_check_reclaimed(struct io_test_args *arg, struct large_obj *lo, struct umem_pool *umm_pool)
{
	uint64_t used, total;
	int      i, rc;

	for (i = 0; i < lo->lo_bkt_cnt; i++) {
		rc = umempobj_get_mbusage(umm_pool, lo->lo_bkt_ids[i], &used, &total);
		assert_rc_equal(rc, 0);
		print_message("  bucket[%d]: %u, used: " DF_U64 " -> " DF_U64 "\n", i,
			      lo->lo_bkt_ids[i], lo->lo_bkt_used[i], used);
		assert_true(used < lo->lo_bkt_used[i] / 10);
	}
}

static void
lobj_pool_reopen(struct io_test_args *arg, bool checkpoint)
{
	arg->checkpoint = checkpoint;
	wal_pool_refill(arg);
	arg->checkpoint = false;
}

static bool lobj_multi_ebkt_saved;

static int
setup_mb_io_single_ebkt(void **state)
{
	lobj_multi_ebkt_saved  = vos_multi_ebkt_enabled;
	vos_multi_ebkt_enabled = false;
	return setup_mb_io_v2(state);
}

static int
teardown_mb_io_single_ebkt(void **state)
{
	int rc;

	rc                     = teardown_mb_io(state);
	vos_multi_ebkt_enabled = lobj_multi_ebkt_saved;
	return rc;
}

/* Legacy pool doesn't support VOS_POOL_FEAT_MULTI_EBKT */
static int
setup_mb_io_legacy(void **state)
{
	int rc;

	d_setenv("DAOS_NEMB_EMPTY_RECYCLE_THRESHOLD", "1", true);
	memset(&test_args, 0, sizeof(test_args));
	rc     = vts_ctx_init_ex(&test_args.ctx, MDTEST_VOS_SIZE_V2, MDTEST_META_BLOB_SIZE_V2,
				 MDTEST_DATA_BLOB_SIZE_V2, VOS_POF_EXTERNAL_CHKPT, VOS_POOL_DF_2_8);
	*state = (void *)&test_args;
	return rc;
}

/* Large object I/O: update/fetch/overwrite across pool reopen (WAL replay & checkpoint) */
static void
p2_large_obj_io(void **state)
{
	struct io_test_args *arg  = *state;
	struct vos_pool     *pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	struct large_obj     lo;
	uint32_t             rec;

	assert_true(vos_pool_multi_ebkt(pool));
	lobj_fill(arg, &lo, LOBJ_BKT_CNT, 1);
	assert_int_equal(lo.lo_bkt_cnt, LOBJ_BKT_CNT);
	lobj_verify(arg, &lo, 1);

	/* Reopen pool after checkpoint, the bucket chain is loaded from meta blob */
	lobj_pool_reopen(arg, true);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);

	/* Overwrite the first dkey and append more records */
	lo.lo_gen++;
	for (rec = 0; rec < LOBJ_REC_PER_DKEY; rec++)
		lobj_update(arg, &lo, rec);
	for (rec = 0; rec < LOBJ_REC_PER_DKEY; rec++)
		lobj_update(arg, &lo, lo.lo_rec_nr++);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);

	/* Reopen pool without checkpoint, the overwrite/append are restored by WAL replay */
	lobj_pool_reopen(arg, false);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);
}

/* Large object GC: reclaim by object punch & aggregation, then by container destroy */
static void
p2_large_obj_gc(void **state)
{
	struct io_test_args *arg  = *state;
	struct vos_pool     *pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	struct umem_pool    *umm_pool;
	struct large_obj     lo[2];
	daos_epoch_t         epoch;
	int                  rc;

	assert_true(vos_pool_multi_ebkt(pool));
	lobj_fill(arg, &lo[0], LOBJ_BKT_CNT, 1);
	assert_int_equal(lo[0].lo_bkt_cnt, LOBJ_BKT_CNT);

	/* Reopen pool to drop the cached object, GC needs to pin buckets from durable chain */
	lobj_pool_reopen(arg, true);
	lobj_check_bkts(arg, &lo[0]);
	/* lobj_check_bkts() loaded the object into cache, reopen again to drop it */
	lobj_pool_reopen(arg, true);

	epoch = lo[0].lo_epoch + 1;
	reclaim_obj(arg, &lo[0].lo_oid, 1, &epoch);
	print_message("Object " DF_UOID " reclaimed by punch & aggregation\n",
		      DP_UOID(lo[0].lo_oid));
	umm_pool = vos_cont2umm(vos_hdl2cont(arg->ctx.tc_co_hdl))->umm_pool;
	lobj_check_reclaimed(arg, &lo[0], umm_pool);

	/* Fill another large object, then reclaim it by container destroy */
	lobj_fill(arg, &lo[1], LOBJ_BKT_CNT, epoch);
	assert_int_equal(lo[1].lo_bkt_cnt, LOBJ_BKT_CNT);
	lobj_pool_reopen(arg, true);

	umm_pool = vos_cont2umm(vos_hdl2cont(arg->ctx.tc_co_hdl))->umm_pool;
	rc       = vos_cont_close(arg->ctx.tc_co_hdl);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_CO_CREATE;

	rc = vos_cont_destroy(arg->ctx.tc_po_hdl, arg->ctx.tc_co_uuid);
	assert_rc_equal(rc, 0);
	arg->ctx.tc_step = TCX_PO_CREATE_OPEN;

	gc_wait();
	print_message("Object " DF_UOID " reclaimed by container destroy\n", DP_UOID(lo[1].lo_oid));
	lobj_check_reclaimed(arg, &lo[1], umm_pool);
}

/*
 * Single E bucket mode (legacy pool or DAOS_MD_ON_SSD_MULTI_EBKT=0): the object never
 * spills over to other E buckets, the overflow goes to NE bucket.
 */
static void
p2_large_obj_single_ebkt(void **state)
{
	struct io_test_args  *arg  = *state;
	struct vos_pool      *pool = vos_hdl2pool(arg->ctx.tc_po_hdl);
	struct vos_object    *obj;
	struct vos_obj_p2_df *p2;
	struct umem_pool     *umm_pool;
	struct large_obj      lo;
	daos_epoch_t          epoch;
	uint64_t              ne_used, ne_reclaimed;
	uint32_t              rec;
	bool                  legacy;
	int                   rc;

	legacy = !(pool->vp_feats & VOS_POOL_FEAT_MULTI_EBKT);
	print_message("%s pool, multiple E buckets mode is %s\n", legacy ? "Legacy" : "Current",
		      vos_multi_ebkt_enabled ? "enabled" : "disabled");
	assert_false(vos_pool_multi_ebkt(pool));

	lobj_fill(arg, &lo, 1, 1);
	assert_int_equal(lo.lo_bkt_cnt, 1);
	ne_used = lobj_bkt_usage(arg, UMEM_DEFAULT_MBKT_ID);

	/* Check the durable format, legacy pool only persists the primary bucket */
	rc = vos_obj_acquire(vos_hdl2cont(arg->ctx.tc_co_hdl), lo.lo_oid, false, &obj);
	assert_rc_equal(rc, 0);
	assert_null(obj->obj_bkt_nodes);
	p2 = (struct vos_obj_p2_df *)obj->obj_df;
	assert_int_equal(p2->p2_bkt_id0, lo.lo_bkt_ids[0]);
	assert_int_equal(p2->p2_bkt_cnt, legacy ? 0 : 1);
	assert_true(UMOFF_IS_NULL(p2->p2_bkt_extra));
	vos_obj_release(obj, 0, false);

	lobj_verify(arg, &lo, 1);
	lobj_pool_reopen(arg, true);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);

	/* Overwrite the first dkey, it must not spill over to other E buckets */
	lo.lo_gen++;
	for (rec = 0; rec < LOBJ_REC_PER_DKEY; rec++)
		lobj_update(arg, &lo, rec);
	lobj_pool_reopen(arg, false);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);

	epoch = lo.lo_epoch + 1;
	reclaim_obj(arg, &lo.lo_oid, 1, &epoch);
	umm_pool = vos_cont2umm(vos_hdl2cont(arg->ctx.tc_co_hdl))->umm_pool;
	lobj_check_reclaimed(arg, &lo, umm_pool);

	/* The overflow data in NE bucket is reclaimed as well */
	ne_reclaimed = lobj_bkt_usage(arg, UMEM_DEFAULT_MBKT_ID);
	print_message("NE used: " DF_U64 " -> " DF_U64 "\n", ne_used, ne_reclaimed);
	assert_true(ne_reclaimed + (uint64_t)LOBJ_OVERFLOW_REC * LOBJ_IO_SIZE <= ne_used);
}

/*
 * tx abort after a new E bucket being added: the durable bucket chain is rolled back while
 * the in-memory chain keeps the new bucket, the next tx must re-persist the bucket chain.
 */
static void
p2_large_obj_tx_abort(void **state)
{
	struct io_test_args  *arg  = *state;
	struct vos_container *cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	struct vos_object    *obj;
	struct vos_obj_p2_df *p2;
	struct umem_instance *umm;
	struct large_obj      lo;
	uint32_t              ids[VOS_OBJ_BKTS_MAX], cnt;
	umem_off_t            off;
	int                   rc;

	assert_true(vos_pool_multi_ebkt(vos_cont2pool(cont)));
	/* The new bucket will be appended to the existing extra bucket node */
	lobj_fill(arg, &lo, LOBJ_BKT_CNT - 1, 1);
	assert_int_equal(lo.lo_bkt_cnt, LOBJ_BKT_CNT - 1);

	rc = vos_obj_acquire(cont, lo.lo_oid, true, &obj);
	assert_rc_equal(rc, 0);
	umm = vos_obj2umm(obj);
	p2  = (struct vos_obj_p2_df *)obj->obj_df;
	cnt = obj->obj_bkt_cnt;
	assert_int_equal(p2->p2_bkt_cnt, cnt);

	rc = umem_tx_begin(umm, NULL);
	assert_rc_equal(rc, 0);
	while (obj->obj_bkt_cnt == cnt) {
		off = vos_obj_alloc(umm, obj, LOBJ_ABORT_ALLOC_SZ, false);
		assert_false(UMOFF_IS_NULL(off));
	}
	assert_int_equal(obj->obj_bkt_cnt, cnt + 1);
	/* The new bucket is persisted within the same tx of allocation */
	assert_int_equal(p2->p2_bkt_cnt, cnt + 1);

	rc = umem_tx_abort(umm, -DER_CANCELED);
	assert_rc_equal(rc, -DER_CANCELED);
	assert_int_equal(p2->p2_bkt_cnt, cnt);
	assert_int_equal(obj->obj_bkt_cnt, cnt + 1);

	rc = umem_tx_begin(umm, NULL);
	assert_rc_equal(rc, 0);
	rc = vos_obj_persist_bkts(obj);
	assert_rc_equal(rc, 0);
	rc = umem_tx_commit(umm);
	assert_rc_equal(rc, 0);
	assert_int_equal(p2->p2_bkt_cnt, cnt + 1);
	vos_obj_release(obj, 0, false);

	lobj_get_bkts(arg, &lo, ids, &cnt);
	lo.lo_bkt_cnt = cnt;
	memcpy(lo.lo_bkt_ids, ids, sizeof(ids[0]) * cnt);

	/* The durable chain must match the in-memory one, with or without WAL replay */
	lobj_pool_reopen(arg, false);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);
	lobj_pool_reopen(arg, true);
	lobj_check_bkts(arg, &lo);
	lobj_verify(arg, &lo, 1);
}

#undef LOBJ_ABORT_ALLOC_SZ
#undef LOBJ_IO_SIZE
#undef LOBJ_REC_PER_DKEY
#undef LOBJ_BKT_CNT
#undef LOBJ_REC_MAX
#undef LOBJ_OVERFLOW_REC

static const struct CMUnitTest wal_tests[] = {
    {"WAL01: Basic pool/cont create/destroy test", wal_tst_pool_cont, NULL, NULL},
    {"WAL02: Basic pool/cont create/destroy test with checkpointing", wal_tst_pool_cont,
      wal02_setup, wal02_teardown},
};

static const struct CMUnitTest wal_kv_basic_tests[] = {
    {"WAL10: Basic SV/EV small/large update/fetch/verify", wal_kv_basic, NULL, NULL},
    {"WAL11: Basic SV/EV large TX update/fetch/verify", wal_kv_large, NULL, NULL},
    {"WAL12: Basic SV/EV small/large update/fetch/verify checkpoint", wal_kv_basic,
     wal12_setup, wal_kv_teardown},
    {"WAL13: Interrupt replay", wal_io_multiple_updates, wal13_setup, wal_kv_teardown},
    {"WAL13: Interrupt checkpoint", wal_io_multiple_updates, wal14_setup, wal_kv_teardown},
};

static const struct CMUnitTest wal_io_tests[] = {
    {"WAL20: Update/fetch/verify test", wal_io_multiple_refills, NULL, NULL},
    {"WAL21: 10K update/fetch/verify test", wal_io_multiple_updates, NULL, NULL},
    {"WAL22: Objects Update(overwrite)/fetch test", wal_io_multiple_objects_ovwr, NULL, NULL},
    {"WAL23: Objects Update/fetch test", wal_io_multiple_objects, NULL, NULL},
};

static const struct CMUnitTest wal_io_int_tests[] = {
    {"WAL24: Key query punch with subsequent update", wal_io_query_key_punch_update, NULL, NULL},
};

static const struct CMUnitTest wal_MB_tests[] = {
    {"WAL30: UMEM MB Basic Test", wal_mb_tests, setup_mb_io, teardown_mb_io},
    {"WAL31: UMEM MB EMB selection based on utilization Test", wal_mb_utilization_tests,
     setup_mb_io, teardown_mb_io},
    {"WAL32: UMEM MB EMB eviction by other EMBs Test", wal_mb_emb_evicts_emb, setup_mb_io,
     teardown_mb_io},
    {"WAL33: UMEM MB EMB eviction by NEMB expansion Test", wal_mb_nemb_evicts_emb, setup_mb_io,
     teardown_mb_io},
    {"WAL34: UMEM MB garbage collection", wal_umempobj_block_reuse, setup_mb_io, teardown_mb_io},
    {"WAL35: UMEM MB checkpoint restart garbage collection", wal_umempobj_chkpt_block_reuse,
     setup_mb_io, teardown_mb_io},
    {"WAL36: UMEM MB restart replay garbage collection", wal_umempobj_replay_block_reuse,
     setup_mb_io, teardown_mb_io},
    {"WAL37: UMEM MB stats test ", wal_umempobj_mbusage_test, setup_mb_io, teardown_mb_io},
    {"WAL38: P2 basic", p2_basic_test, setup_mb_io, teardown_mb_io},
    {"WAL39: P2 fill evictable buckets", p2_fill_test, setup_mb_io, teardown_mb_io},
    {"WAL40: nemb pct test", wal_mb_nemb_pct, setup_mb_io_nembpct, teardown_mb_io_nembpct},
    {"WAL41: nemb unused test", nemb_unused, setup_mb_io, teardown_mb_io},
    {"WAL42: nemb spill test", nemb_spill_test, setup_mb_io, teardown_mb_io},
    {"WAL43: P2 fill single", p2_fill_single, setup_mb_io_v2, teardown_mb_io},
    {"WAL44: bkt_cnt eq bkt_max blocks soemb spill, falls to NEMB", wal_no_soemb_spill_test,
     setup_mb_io, teardown_mb_io},
    {"WAL45: soemb spill (bkt_cnt lt bkt_max) and promotion order by emb utilization",
     wal_soemb_spill_order_test, setup_mb_io, teardown_mb_io},
    {"WAL46: P2 large object (multiple E buckets) I/O", p2_large_obj_io, setup_mb_io_v2,
     teardown_mb_io},
    {"WAL47: P2 large object (multiple E buckets) GC", p2_large_obj_gc, setup_mb_io_v2,
     teardown_mb_io},
    {"WAL48: P2 large object in single E bucket mode", p2_large_obj_single_ebkt,
     setup_mb_io_single_ebkt, teardown_mb_io_single_ebkt},
    {"WAL49: P2 large object on legacy pool", p2_large_obj_single_ebkt, setup_mb_io_legacy,
     teardown_mb_io},
    {"WAL50: P2 large object bucket chain on tx abort", p2_large_obj_tx_abort, setup_mb_io_v2,
     teardown_mb_io},
};

int
run_wal_tests(const char *cfg)
{
	char		 test_name[DTS_CFG_MAX];
	const char	*akey = "hashed";
	const char	*dkey = "hashed";
	int		 i, rc;

	if (!bio_nvme_configured(SMD_DEV_TYPE_META)) {
		print_message("MD_ON_SSD mode isn't enabled, skip all tests.\n");
		return 0;
	}

	dts_create_config(test_name, "WAL Pool and container tests %s", cfg);
	D_PRINT("Running %s\n", test_name);
	rc = cmocka_run_group_tests_name(test_name, wal_tests, setup_wal_test, teardown_wal_test);

	dts_create_config(test_name, "WAL Basic SV and EV IO tests %s", cfg);
	D_PRINT("Running %s\n", test_name);
	otype = 0;
	rc += cmocka_run_group_tests_name(test_name, wal_kv_basic_tests, setup_wal_io, teardown_io);

	for (i = 0; i < (sizeof(type_list) / sizeof(int)); i++) {
		otype = type_list[i];
		if (is_daos_obj_type_set(otype, DAOS_OT_DKEY_UINT64))
			dkey = "uint";
		if (is_daos_obj_type_set(otype, DAOS_OT_DKEY_LEXICAL))
			dkey = "lex";
		if (is_daos_obj_type_set(otype, DAOS_OT_AKEY_UINT64))
			akey = "uint";
		if (is_daos_obj_type_set(otype, DAOS_OT_AKEY_LEXICAL))
			akey = "lex";
		dts_create_config(test_name, "WAL0 Basic IO tests dkey=%-6s akey=%s %s", dkey, akey,
				  cfg);
		test_name[3] = '1';
		D_PRINT("Running %s\n", test_name);
		rc +=
		    cmocka_run_group_tests_name(test_name, wal_io_tests, setup_wal_io, teardown_io);
		if (otype == DAOS_OT_MULTI_UINT64) {
			test_name[3] = '2';
			D_PRINT("Running %s\n", test_name);
			rc += cmocka_run_group_tests_name(test_name, wal_io_int_tests, setup_wal_io,
							  teardown_io);
		}
	}

	if (umempobj_get_backend_type() == DAOS_MD_BMEM_V2) {
		dts_create_config(test_name, "Memory Bucket tests with WAL %s", cfg);
		D_PRINT("Running %s\n", test_name);
		rc += cmocka_run_group_tests_name(test_name, wal_MB_tests, NULL, NULL);
	}
	return rc;
}
