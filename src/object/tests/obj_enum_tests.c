/**
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * Unit tests of the unpacking of an object enumeration (../obj_enum.c): a test builds a page
 * of key descriptors and data as the server packs it, unpacks it with dc_obj_enum_unpack()
 * and looks at what each call of the callback was given.
 */
#define D_LOGFAC DD_FAC(tests)

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>

#include <daos/common.h>
#include <daos/object.h>
#include <daos/tests_lib.h>

#define OE_KDS_MAX  64
#define OE_BUF_LEN  4096
#define OE_CB_MAX   4
#define OE_NAME_LEN 8
/* the punch epoch of an akey in the tests */
#define OE_P        150

/* A page of an enumeration: the key descriptors and their data. */
struct oe_page {
	daos_key_desc_t op_kds[OE_KDS_MAX];
	int             op_nr;
	char            op_buf[OE_BUF_LEN];
	size_t          op_len;
};

/* What one call of the callback was given. */
struct oe_call {
	int          oc_top;
	char         oc_akey[OBJ_ENUM_UNPACK_MAX_IODS][OE_NAME_LEN];
	unsigned int oc_iod_nr[OBJ_ENUM_UNPACK_MAX_IODS];
	daos_size_t  oc_iod_size[OBJ_ENUM_UNPACK_MAX_IODS];
	daos_epoch_t oc_akey_punch[OBJ_ENUM_UNPACK_MAX_IODS];
};

struct oe_log {
	int            ol_nr;
	struct oe_call ol_calls[OE_CB_MAX];
};

static void
oe_add(struct oe_page *page, int type, const void *data, size_t len)
{
	assert_true(page->op_nr < OE_KDS_MAX);
	assert_true(page->op_len + len <= OE_BUF_LEN);
	page->op_kds[page->op_nr].kd_val_type = type;
	page->op_kds[page->op_nr].kd_key_len  = len;
	page->op_nr++;
	memcpy(page->op_buf + page->op_len, data, len);
	page->op_len += len;
}

/* The object and the dkey which every page starts with. */
static void
oe_page_init(struct oe_page *page)
{
	daos_unit_oid_t oid = {0};

	memset(page, 0, sizeof(*page));
	oid.id_pub.lo = 1;
	oid.id_pub.hi = 2;
	oe_add(page, OBJ_ITER_OBJ, &oid, sizeof(oid));
	oe_add(page, OBJ_ITER_DKEY, "d", 1);
}

/* An akey; \a punch, if not 0, is its "next punch", which the server packs after the key. */
static void
oe_add_akey(struct oe_page *page, const char *name, daos_epoch_t punch)
{
	assert_true(strlen(name) < OE_NAME_LEN);
	oe_add(page, OBJ_ITER_AKEY, name, strlen(name));
	if (punch != 0)
		oe_add(page, OBJ_ITER_AKEY_EPOCH, &punch, sizeof(punch));
}

/*
 * One record without inline data: an extent of an array (OBJ_ITER_RECX; \a rsize 0 is a punched
 * extent) or a single value (OBJ_ITER_SINGLE), of the pool map version \a version.
 */
static void
oe_add_rec(struct oe_page *page, int type, uint64_t idx, uint64_t rsize, uint32_t version)
{
	struct obj_enum_rec rec = {0};

	rec.rec_recx.rx_idx = idx;
	rec.rec_recx.rx_nr  = 1;
	rec.rec_epr.epr_lo  = 100;
	rec.rec_epr.epr_hi  = DAOS_EPOCH_MAX;
	rec.rec_size        = rsize;
	rec.rec_version     = version;
	oe_add(page, type, &rec, sizeof(rec));
}

static int
oe_unpack_cb(struct dc_obj_enum_unpack_io *io, void *arg)
{
	struct oe_log  *log = arg;
	struct oe_call *call;
	int             i;

	assert_true(log->ol_nr < OE_CB_MAX);
	call = &log->ol_calls[log->ol_nr++];
	memset(call, 0, sizeof(*call));

	call->oc_top = io->ui_iods_top;
	for (i = 0; i <= io->ui_iods_top; i++) {
		assert_true(io->ui_iods[i].iod_name.iov_len < OE_NAME_LEN);
		memcpy(call->oc_akey[i], io->ui_iods[i].iod_name.iov_buf,
		       io->ui_iods[i].iod_name.iov_len);
		call->oc_iod_nr[i]     = io->ui_iods[i].iod_nr;
		call->oc_iod_size[i]   = io->ui_iods[i].iod_size;
		call->oc_akey_punch[i] = io->ui_akey_punch_ephs[i];
	}
	return 0;
}

static void
oe_unpack(struct oe_page *page, struct oe_log *log)
{
	daos_unit_oid_t oid = {0};
	d_sg_list_t     sgl;
	d_iov_t         iov;
	int             rc;

	memset(log, 0, sizeof(*log));
	d_iov_set(&iov, page->op_buf, page->op_len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	rc = dc_obj_enum_unpack(oid, page->op_kds, page->op_nr, &sgl, NULL, oe_unpack_cb, log);
	assert_rc_equal(rc, 0);
}

/* iod \a i of a call is of akey \a name, has \a nr records and the punch epoch \a punch. */
static void
oe_check_iod(struct oe_call *call, int i, const char *name, unsigned int nr, daos_epoch_t punch)
{
	assert_true(i <= call->oc_top);
	assert_string_equal(call->oc_akey[i], name);
	assert_int_equal(call->oc_iod_nr[i], nr);
	assert_int_equal(call->oc_akey_punch[i], punch);
}

/*
 * The extents of one akey with another record size take another iod: a punched extent, which
 * has size 0, and one with data. Both iods have the punch epoch of the akey.
 */
static void
oe_akey_punch_rec_size(void **state)
{
	struct oe_page page;
	struct oe_log  log;

	oe_page_init(&page);
	oe_add_akey(&page, "a", OE_P);
	oe_add_rec(&page, OBJ_ITER_RECX, 8, 0, 1);
	oe_add_rec(&page, OBJ_ITER_RECX, 0, 1, 1);
	oe_add_akey(&page, "b", 0);
	oe_add_rec(&page, OBJ_ITER_RECX, 0, 1, 1);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 1);
	assert_int_equal(log.ol_calls[0].oc_top, 2);
	oe_check_iod(&log.ol_calls[0], 0, "a", 1, OE_P);
	assert_int_equal(log.ol_calls[0].oc_iod_size[0], 0);
	oe_check_iod(&log.ol_calls[0], 1, "a", 1, OE_P);
	assert_int_equal(log.ol_calls[0].oc_iod_size[1], 1);
	oe_check_iod(&log.ol_calls[0], 2, "b", 1, 0);
}

/* Each single value of an akey takes an iod: each has the punch epoch of the akey. */
static void
oe_akey_punch_singv(void **state)
{
	struct oe_page page;
	struct oe_log  log;

	oe_page_init(&page);
	oe_add_akey(&page, "s", OE_P);
	oe_add_rec(&page, OBJ_ITER_SINGLE, 0, 8, 1);
	oe_add_rec(&page, OBJ_ITER_SINGLE, 0, 16, 1);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 1);
	assert_int_equal(log.ol_calls[0].oc_top, 1);
	oe_check_iod(&log.ol_calls[0], 0, "s", 1, OE_P);
	oe_check_iod(&log.ol_calls[0], 1, "s", 1, OE_P);
}

/*
 * An IO has records of one type and one pool map version: the first record of an akey which
 * differs completes the IO, after the key and its punch epoch were read. The akey goes on in
 * the next IO with its punch epoch.
 */
static void
oe_akey_punch_new_io(void **state)
{
	struct oe_page page;
	struct oe_log  log;

	/* an array akey, then a single value akey with a punch */
	oe_page_init(&page);
	oe_add_akey(&page, "a", 0);
	oe_add_rec(&page, OBJ_ITER_RECX, 0, 1, 1);
	oe_add_akey(&page, "s", OE_P);
	oe_add_rec(&page, OBJ_ITER_SINGLE, 0, 8, 1);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 2);
	assert_int_equal(log.ol_calls[0].oc_top, 0);
	oe_check_iod(&log.ol_calls[0], 0, "a", 1, 0);
	assert_int_equal(log.ol_calls[1].oc_top, 0);
	oe_check_iod(&log.ol_calls[1], 0, "s", 1, OE_P);

	/* the records of one akey are of two pool map versions */
	oe_page_init(&page);
	oe_add_akey(&page, "a", OE_P);
	oe_add_rec(&page, OBJ_ITER_RECX, 0, 1, 1);
	oe_add_rec(&page, OBJ_ITER_RECX, 8, 1, 2);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 2);
	oe_check_iod(&log.ol_calls[0], 0, "a", 1, OE_P);
	oe_check_iod(&log.ol_calls[1], 0, "a", 1, OE_P);
}

/*
 * The IO is completed when its iods are used up: the akey goes on in the next IO with its
 * punch epoch, and the akey after it has none.
 */
static void
oe_akey_punch_iods_used_up(void **state)
{
	struct oe_page page;
	struct oe_log  log;
	int            i;

	oe_page_init(&page);
	oe_add_akey(&page, "s", OE_P);
	for (i = 0; i < OBJ_ENUM_UNPACK_MAX_IODS + 1; i++)
		oe_add_rec(&page, OBJ_ITER_SINGLE, 0, 8, 1);
	oe_add_akey(&page, "t", 0);
	oe_add_rec(&page, OBJ_ITER_SINGLE, 0, 8, 1);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 2);
	for (i = 0; i <= log.ol_calls[0].oc_top; i++)
		oe_check_iod(&log.ol_calls[0], i, "s", 1, OE_P);
	assert_int_equal(log.ol_calls[0].oc_top + 1 + 2, OBJ_ENUM_UNPACK_MAX_IODS + 2);
	oe_check_iod(&log.ol_calls[1], 0, "s", 1, OE_P);
	oe_check_iod(&log.ol_calls[1], 1, "t", 1, 0);
}

/*
 * An akey which has a punch epoch and no record is dropped, and the akey after it takes its
 * place: without the punch epoch of the one which was dropped.
 */
static void
oe_akey_punch_no_rec(void **state)
{
	struct oe_page page;
	struct oe_log  log;

	oe_page_init(&page);
	oe_add_akey(&page, "a", OE_P);
	oe_add_akey(&page, "b", 0);
	oe_add_rec(&page, OBJ_ITER_RECX, 0, 1, 1);
	oe_unpack(&page, &log);

	assert_int_equal(log.ol_nr, 1);
	assert_int_equal(log.ol_calls[0].oc_top, 0);
	oe_check_iod(&log.ol_calls[0], 0, "b", 1, 0);
}

static const struct CMUnitTest oe_tests[] = {
    {"OE01: the punch of an akey with extents of two record sizes", oe_akey_punch_rec_size, NULL,
     NULL},
    {"OE02: the punch of an akey with several single values", oe_akey_punch_singv, NULL, NULL},
    {"OE03: the punch of an akey which goes on in the next IO", oe_akey_punch_new_io, NULL, NULL},
    {"OE04: the punch of an akey when the iods are used up", oe_akey_punch_iods_used_up, NULL,
     NULL},
    {"OE05: the punch of an akey without records", oe_akey_punch_no_rec, NULL, NULL},
};

int
main(void)
{
	int rc;

	rc = daos_debug_init(DAOS_LOG_DEFAULT);
	if (rc != 0)
		return rc;
	rc = cmocka_run_group_tests_name("obj_enum", oe_tests, NULL, NULL);
	daos_debug_fini();
	return rc;
}
