/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025 Vdura Inc.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC DD_FAC(ddb)

#include <sys/types.h>
#include <time.h>

#include <daos.h>
#include <daos_errno.h>
#include <daos_types.h>
#include <daos/common.h>
#include <daos_srv/vos.h>
#include <daos_srv/vos_types.h>

#include "ddb_common.h"
#include "ddb_parse.h"
#include "ddb.h"
#include "ddb_vos.h"
#include "ddb_wal.h"
#include "ddb_printer.h"
#include "ddb_tree_path.h"

#define ilog_path_required_error_message "Path to object, dkey, or akey required\n"
#define error_msg_write_mode_only "Can only modify the VOS tree in 'write mode'\n"

#define DDB_POOL_SHOULD_OPEN(ctx)                                                                  \
	do {                                                                                       \
		if (daos_handle_is_inval((ctx)->dc_poh)) {                                         \
			ddb_error(ctx, "Cannot operate on a closed pool. Open it first.\n");       \
			return -DER_NO_HDL;                                                        \
		}                                                                                  \
	} while (0)

#define DDB_POOL_SHOULD_CLOSE(ctx)                                                                 \
	do {                                                                                       \
		if (daos_handle_is_valid((ctx)->dc_poh)) {                                         \
			ddb_error(ctx, "Cannot operate on an opened pool. Close it first.\n");     \
			return -DER_BUSY;                                                          \
		}                                                                                  \
	} while (0)

#define DDB_WAL_SHOULD_OPEN(ctx)                                                                   \
	do {                                                                                       \
		if ((ctx)->dc_wal_mc == NULL) {                                                    \
			ddb_error(ctx, "No WAL session is open. Run 'wal_open' first.\n");         \
			return -DER_NO_HDL;                                                        \
		}                                                                                  \
	} while (0)

#define DDB_WAL_SHOULD_CLOSE(ctx)                                                                  \
	do {                                                                                       \
		if ((ctx)->dc_wal_mc != NULL) {                                                    \
			ddb_error(ctx, "A WAL session is open. Run 'wal_close' first.\n");         \
			return -DER_BUSY;                                                          \
		}                                                                                  \
	} while (0)

int
ddb_run_version(struct ddb_ctx *ctx)
{
	ddb_printf(ctx, "ddb version %d.%d.%d\n",
		   DAOS_VERSION_MAJOR,
		   DAOS_VERSION_MINOR,
		   DAOS_VERSION_FIX);

	return 0;
}

bool
ddb_pool_is_open(struct ddb_ctx *ctx)
{
	return daos_handle_is_valid(ctx->dc_poh);
}

bool
ddb_wal_is_open(struct ddb_ctx *ctx)
{
	return ctx->dc_wal_mc != NULL;
}

int
ddb_run_open(struct ddb_ctx *ctx, struct open_options *opt)
{
	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	ctx->dc_write_mode = opt->write_mode;
	return dv_pool_open(opt->path, opt->db_path, ctx, &ctx->dc_poh, 0, opt->write_mode);
}

int
ddb_run_close(struct ddb_ctx *ctx)
{
	int rc;

	if (!ddb_pool_is_open(ctx))
		return 0;

	rc = dv_pool_close(ctx->dc_poh);
	ctx->dc_poh = DAOS_HDL_INVAL;
	ctx->dc_write_mode = false;

	return rc;
}

struct ls_ctx {
	struct ddb_ctx	*ctx;
	bool		 has_cont;
	bool		 has_obj;
	bool		 has_dkey;
	bool		 has_akey;
	bool		 print_details;
};

#define DF_IDX "[%d]"
#define DP_IDX(idx) idx

/*
 * Parse and verify @path. On failure @itp keeps the parts resolved so far: the caller must call
 * itp_free() on it whatever the result.
 */
static int
init_path_partial(struct ddb_ctx *ctx, char *path, struct dv_indexed_tree_path *itp)
{
	int rc;

	memset(itp, 0, sizeof(*itp));

	rc = itp_parse(path, itp);
	if (!SUCCESS(rc))
		return itp_handle_path_parse_error(ctx, rc);

	rc = dv_path_verify(ctx->dc_poh, itp);
	if (!SUCCESS(rc))
		return itp_handle_path_parse_error(ctx, rc);
	return 0;
}

/* Parse and verify @path. On failure nothing is left allocated in @itp. */
static int
init_path(struct ddb_ctx *ctx, char *path, struct dv_indexed_tree_path *itp)
{
	int rc;

	rc = init_path_partial(ctx, path, itp);
	if (!SUCCESS(rc))
		itp_free(itp);
	return rc;
}

static int
ls_cont_handler(struct ddb_cont *cont, void *args)
{
	struct ls_ctx *ctx = args;

	ctx->has_cont = true;
	if (ctx->print_details)
		ddb_print_cont(ctx->ctx, cont);
	else
		ddb_print_path(ctx->ctx, cont->ddbc_path, 0);

	return 0;
}

static int
ls_obj_handler(struct ddb_obj *obj, void *args)
{
	struct ls_ctx		*ctx = args;

	ctx->has_obj = true;
	if (ctx->print_details)
		ddb_print_obj(ctx->ctx, obj, ctx->has_cont);
	else
		ddb_print_path(ctx->ctx, obj->ddbo_path, ctx->has_cont);

	return 0;
}

static int
ls_dkey_handler(struct ddb_key *key, void *args)
{
	struct ls_ctx	*ctx = args;
	int		 indent = ctx->has_cont + ctx->has_obj;

	ctx->has_dkey = true;
	if (ctx->print_details)
		ddb_print_key(ctx->ctx, key, indent);
	else
		ddb_print_path(ctx->ctx, key->ddbk_path, indent);

	return 0;
}

static int
ls_akey_handler(struct ddb_key *key, void *args)
{
	struct ls_ctx	*ctx = args;
	int		 indent = ctx->has_cont + ctx->has_obj + ctx->has_dkey;

	ctx->has_akey = true;
	if (ctx->print_details)
		ddb_print_key(ctx->ctx, key, indent);
	else
		ddb_print_path(ctx->ctx, key->ddbk_path, indent);

	return 0;
}

static int
ls_sv_handler(struct ddb_sv *val, void *args)
{
	struct ls_ctx	*ctx = args;
	int		 indent = ctx->has_cont + ctx->has_obj + ctx->has_dkey + ctx->has_akey;

	if (ctx->print_details)
		ddb_print_sv(ctx->ctx, val, indent);
	else
		ddb_print_path(ctx->ctx, val->ddbs_path, indent);
	return 0;
}

static int
ls_array_handler(struct ddb_array *val, void *args)
{
	struct ls_ctx	*ctx = args;
	int		 indent = ctx->has_cont + ctx->has_obj + ctx->has_dkey + ctx->has_akey;

	if (ctx->print_details)
		ddb_print_array(ctx->ctx, val, indent);
	else
		ddb_print_path(ctx->ctx, val->ddba_path, indent);
	return 0;
}

static struct vos_tree_handlers handlers = {
	.ddb_cont_handler = ls_cont_handler,
	.ddb_obj_handler = ls_obj_handler,
	.ddb_dkey_handler = ls_dkey_handler,
	.ddb_akey_handler = ls_akey_handler,
	.ddb_array_handler = ls_array_handler,
	.ddb_sv_handler = ls_sv_handler,
};

int
ddb_run_ls(struct ddb_ctx *ctx, struct ls_options *opt)
{
	int rc;
	struct dv_indexed_tree_path itp = {0};
	struct dv_tree_path vtp;
	struct ls_ctx lsctx = {0};

	DDB_POOL_SHOULD_OPEN(ctx);

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		return rc;

	itp_to_vos_path(&itp, &vtp);

	ddb_print(ctx, "Listing contents of '");
	itp_print_full(ctx, &itp);
	ddb_print(ctx, "'\n");
	if (!SUCCESS(ddb_vtp_verify(ctx->dc_poh, &vtp))) {
		ddb_print(ctx, "Not a valid path\n");
		itp_free(&itp);
		return -DER_NONEXIST;
	}

	if (itp_has_recx_complete(&itp)) {
		itp_free(&itp);
		/* recx doesn't actually have anything under it. */
		return 0;
	}
	lsctx.print_details = opt->details;
	lsctx.ctx = ctx;
	rc = dv_iterate(ctx->dc_poh, &vtp, opt->recursive, &handlers, &lsctx, &itp);

	itp_free(&itp);

	return rc;
}

static int
print_superblock_cb(void *cb_arg, struct ddb_superblock *sb)
{
	struct ddb_ctx *ctx = cb_arg;

	ddb_print_superblock(ctx, sb);

	return 0;
}

int
ddb_run_superblock_dump(struct ddb_ctx *ctx)
{
	int rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	rc = dv_superblock(ctx->dc_poh, print_superblock_cb, ctx);
	if (rc == -DER_DF_INVAL)
		ddb_error(ctx, "Error with pool superblock");

	return rc;
}

struct dump_value_args {
	struct ddb_ctx			*dva_ctx;
	struct dv_indexed_tree_path	*dva_vtp;
	char				*dva_dst_path;
};

static int
print_value_cb(void *cb_args, d_iov_t *value)
{
	struct dump_value_args *args = cb_args;
	struct ddb_ctx *ctx = args->dva_ctx;
	char buf[256];

	if (value->iov_len == 0) {
		ddb_print(ctx, "No value at: ");
		itp_print_full(ctx, args->dva_vtp);
		ddb_print(ctx, "\n");
		return 0;
	}

	ddb_iov_to_printable_buf(value, buf, ARRAY_SIZE(buf), NULL);
	ddb_printf(ctx, "Value (size: %lu):\n", value->iov_len);
	ddb_printf(ctx, "%s\n", buf);
	return 0;
}

static int
write_file_value_cb(void *cb_args, d_iov_t *value)
{
	struct dump_value_args *args = cb_args;
	struct ddb_ctx *ctx = args->dva_ctx;

	D_ASSERT(ctx->dc_io_ft.ddb_write_file);

	if (value->iov_len == 0) {
		ddb_print(ctx, "No value at: ");
		itp_print_full(ctx, args->dva_vtp);
		ddb_print(ctx, "\n");

		return 0;
	}

	ddb_printf(ctx, "Dumping value (size: %lu) to: %s\n",
		   value->iov_len,  args->dva_dst_path);

	return ctx->dc_io_ft.ddb_write_file(args->dva_dst_path, value);
}

int
ddb_run_value_dump(struct ddb_ctx *ctx, struct value_dump_options *opt)
{
	struct dv_indexed_tree_path	itp = {0};
	struct dv_tree_path		vtp;
	struct dump_value_args		dva = {0};
	dv_dump_value_cb		cb = NULL;
	int				rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!opt->path) {
		ddb_error(ctx, "A VOS path to dump is required.\n");
		return -DER_INVAL;
	}

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		return rc;

	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (!itp_has_value(&itp)) {
		ddb_errorf(ctx, "Path [%s] is incomplete.\n", opt->path);
		itp_free(&itp);
		return -DDBER_INCOMPLETE_PATH_VALUE;
	}

	if (opt->dst && strlen(opt->dst) > 0)
		cb = write_file_value_cb;
	else
		cb = print_value_cb;

	dva.dva_dst_path = opt->dst;
	dva.dva_ctx = ctx;
	dva.dva_vtp = &itp;

	itp_to_vos_path(&itp, &vtp);

	rc = dv_dump_value(ctx->dc_poh, &vtp, cb, &dva);
	itp_free(&itp);

	return rc;
}

static void
print_csum_bufs(struct ddb_ctx *ctx, struct dcs_csum_info *ci)
{
	uint8_t *csum_buf;
	int      i;

	ddb_print(ctx, "0x");
	csum_buf = ci_idx2csum(ci, 0);
	for (i = 0; i < ci->cs_len; i++)
		ddb_printf(ctx, "%02" PRIx8, csum_buf[i]);

	for (i = 1; i < ci->cs_nr; i++) {
		int j;

		csum_buf = ci_idx2csum(ci, i);
		ddb_print(ctx, ", 0x");
		for (j = 0; j < ci->cs_len; j++)
			ddb_printf(ctx, "%02" PRIx8, csum_buf[j]);
	}
}

/*
 * Common code of print_csum_sv() (dump) and print_csum_check_sv() (check).
 *
 * Arguments:
 * - ctx:       ddb context the output is printed to.
 * - vtp:       path of the single value, printed above its checksum.
 * - sv_epoch:  epoch of the single value.
 * - cil:       checksum info list of the single value: empty when no checksum is stored.
 * - got_csums: NULL for a plain dump. When checking, got_csums[0] is non-NULL if the checksum of
 *              the single value failed to match, and then holds the recomputed value.
 * - verbose:   only matters when checking (it is always true for a dump): when false, only
 *              corrupted entries are printed -- matching entries and "no checksum stored" are
 *              both fully suppressed (not even the path/header), so a clean check produces no
 *              output at all.
 */
static int
print_csum_sv_internal(struct ddb_ctx *ctx, struct dv_indexed_tree_path *vtp, daos_epoch_t sv_epoch,
		       struct dcs_ci_list *cil, struct dcs_csum_info **got_csums, bool verbose)
{
	struct dcs_csum_info *ci;
	struct hash_ft       *hf;

	/* non-verbose check mode: only entries that are actually corrupted are printed */
	if (got_csums != NULL && got_csums[0] == NULL && !verbose)
		return 0;

	if (cil->dcl_csum_infos_nr == 0) {
		if (!verbose)
			return 0;
		ddb_print(ctx, "No checksum at ");
		itp_print_full(ctx, vtp);
		ddb_print(ctx, "\n");
		return 0;
	}
	D_ASSERT(cil->dcl_csum_infos_nr == 1);

	ci = dcs_csum_info_get(cil, 0);
	D_ASSERT(ci_is_valid(ci));
	D_ASSERT(ci->cs_nr == 1);

	hf = daos_mhash_type2algo(ci->cs_type);

	itp_print_full(ctx, vtp);
	ddb_print(ctx, "\n");
	ddb_printf(ctx, "Type: %s, Length: %" PRIu16 ", Epoch: %" PRIu64 ", Value: ", hf->cf_name,
		   ci->cs_len, sv_epoch);
	print_csum_bufs(ctx, ci);

	if (got_csums == NULL) {
		ddb_print(ctx, "\n");
		return 0;
	}

	ddb_printf(ctx, ", State: %s", got_csums[0] ? "NOK" : "OK");
	if (got_csums[0] != NULL) {
		ddb_print(ctx, " (got=");
		print_csum_bufs(ctx, got_csums[0]);
		ddb_print(ctx, ")");
	}
	ddb_print(ctx, "\n");

	return 0;
}

/*
 * Common code of print_csum_recx() (dump) and print_csum_check_recx() (check).
 *
 * Arguments:
 * - ctx:       ddb context the output is printed to.
 * - vtp:       path of the array value, printed once above the first extent that is printed.
 * - recx_rel:  record extents of the array value, one per entry of cil.
 * - cil:       checksum info list of the array value: empty when no checksum is stored, else one
 *              entry per extent of recx_rel.
 * - got_csums: NULL for a plain dump. When checking, one slot per entry of cil: got_csums[i] is
 *              non-NULL if the checksum of the i-th extent failed to match, and then holds the
 *              recomputed value.
 * - verbose:   only matters when checking (it is always true for a dump): when false, only
 *              corrupted extents are printed -- matching extents and "no checksum stored" are
 *              both fully suppressed (not even the path/header), so a clean check produces no
 *              output at all.
 */
static int
print_csum_recx_internal(struct ddb_ctx *ctx, struct dv_indexed_tree_path *vtp,
			 struct daos_recx_ep_list *recx_rel, struct dcs_ci_list *cil,
			 struct dcs_csum_info **got_csums, bool verbose)
{
	struct dcs_csum_info *ci;
	struct hash_ft       *hf;
	uint32_t              chunk_sz;
	bool                  header_printed = false;
	int                   i;

	if (cil->dcl_csum_infos_nr == 0) {
		if (!verbose)
			return 0;
		ddb_print(ctx, "No checksum at ");
		itp_print_full(ctx, vtp);
		ddb_print(ctx, "\n");
		return 0;
	}

	D_ASSERT(recx_rel != NULL);
	D_ASSERT(cil->dcl_csum_infos_nr == recx_rel->re_nr);

	ci = dcs_csum_info_get(cil, 0);
	D_ASSERT(ci_is_valid(ci));
	hf       = daos_mhash_type2algo(ci->cs_type);
	chunk_sz = ci->cs_chunksize;

	/* dcl_csum_infos_nr can be > 1 for a single path: e.g. overlapping recx writes at
	 * different epochs each contribute their own checksummed segment. */
	for (i = 0; i < cil->dcl_csum_infos_nr; i++) {
		struct daos_recx_ep *rep;

		/* non-verbose check mode: only entries that are actually corrupted are printed */
		if (got_csums != NULL && got_csums[i] == NULL && !verbose)
			continue;

		ci = dcs_csum_info_get(cil, i);
		D_ASSERT(ci_is_valid(ci));
		rep = &recx_rel->re_items[i];

		if (!header_printed) {
			itp_print_full(ctx, vtp);
			ddb_print(ctx, "\n");
			ddb_printf(ctx,
				   "Checksum Type: %s, Checksum Length: %" PRIu16
				   ", Chunk Size: %" PRIu32 ", Record Extent(s):\n",
				   hf->cf_name, ci->cs_len, chunk_sz);
			header_printed = true;
		}

		ddb_printf(ctx,
			   "- Record Indexes: {%" PRIu64 "-%" PRIu64 "}, Record Size: %" PRIu32
			   ", Epoch: %" PRIu64 ", Checksum Value(s): ",
			   rep->re_recx.rx_idx, rep->re_recx.rx_idx + rep->re_recx.rx_nr - 1,
			   rep->re_rec_size, rep->re_ep);
		print_csum_bufs(ctx, ci);

		if (got_csums == NULL) {
			ddb_print(ctx, "\n");
			continue;
		}

		ddb_printf(ctx, ", State: %s", got_csums[i] ? "NOK" : "OK");
		if (got_csums[i] != NULL) {
			ddb_print(ctx, " (got=");
			print_csum_bufs(ctx, got_csums[i]);
			ddb_print(ctx, ")");
		}
		ddb_print(ctx, "\n");
	}

	return 0;
}

struct dump_csum_args {
	struct ddb_ctx              *dca_ctx;
	struct dv_indexed_tree_path *dca_vtp;
	char                        *dca_dst_path;
};

static int
print_csum_recx(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		struct dcs_ci_list *cil)
{
	struct dump_csum_args *args = cb_args;

	return print_csum_recx_internal(args->dca_ctx, args->dca_vtp, recx_rel, cil, NULL, true);
}

static int
append_csums2value(d_iov_t *value, struct dcs_csum_info *ci)
{
	uint8_t *buf;
	size_t   new_len;
	int      i;

	new_len = value->iov_len + (ci->cs_nr * ci->cs_len);
	D_REALLOC(buf, value->iov_buf, value->iov_buf_len, new_len);
	if (buf == NULL)
		return -DER_NOMEM;
	value->iov_buf     = buf;
	value->iov_buf_len = new_len;

	for (i = 0; i < ci->cs_nr; i++) {
		uint8_t *csum_buf = ci_idx2csum(ci, i);

		memcpy((uint8_t *)value->iov_buf + value->iov_len, csum_buf, ci->cs_len);
		value->iov_len += ci->cs_len;
	}

	return 0;
}

static int
write_file_csum_recx(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		     struct dcs_ci_list *cil)
{
	struct dump_csum_args *args;
	struct ddb_ctx        *ctx;
	struct dcs_csum_info  *ci;
	struct hash_ft        *hf;
	struct daos_recx_ep   *rep;
	uint32_t               chunk_sz;
	d_iov_t                value = {0};
	int                    i;
	int                    rc;

	args = cb_args;
	ctx  = args->dca_ctx;

	if (cil->dcl_csum_infos_nr == 0) {
		ddb_print(ctx, "No checksum at ");
		itp_print_full(ctx, args->dca_vtp);
		ddb_print(ctx, "\n");
		rc = 0;
		goto out;
	}

	D_ASSERT(recx_rel != NULL);
	D_ASSERT(cil->dcl_csum_infos_nr == recx_rel->re_nr);

	ci = dcs_csum_info_get(cil, 0);
	D_ASSERT(ci_is_valid(ci));
	rep      = &recx_rel->re_items[0];
	hf       = daos_mhash_type2algo(ci->cs_type);
	chunk_sz = ci->cs_chunksize;

	itp_print_full(ctx, args->dca_vtp);
	ddb_print(ctx, "\n");
	ddb_printf(ctx,
		   "Dumping checksum(s) (Type: %s, Length: %" PRIu16 ", Chunk Size: %" PRIu32
		   ") at %s\n",
		   hf->cf_name, ci->cs_len, chunk_sz, args->dca_dst_path);

	ddb_printf(ctx,
		   "- Record Indexes: {%" PRIu64 "-%" PRIu64 "}, Record Size: %" PRIu32
		   ", Epoch: %" PRIu64 "\n",
		   rep->re_recx.rx_idx, rep->re_recx.rx_idx + rep->re_recx.rx_nr - 1,
		   rep->re_rec_size, rep->re_ep);
	rc = append_csums2value(&value, ci);
	if (!SUCCESS(rc))
		goto out_buf;

	for (i = 1; i < cil->dcl_csum_infos_nr; i++) {
		ci = dcs_csum_info_get(cil, i);
		D_ASSERT(ci_is_valid(ci));
		rep = &recx_rel->re_items[i];

		ddb_printf(ctx,
			   "- Record Indexes: {%" PRIu64 "-%" PRIu64 "}, Record Size: %" PRIu32
			   ", Epoch: %" PRIu64 "\n",
			   rep->re_recx.rx_idx, rep->re_recx.rx_idx + rep->re_recx.rx_nr - 1,
			   rep->re_rec_size, rep->re_ep);
		rc = append_csums2value(&value, ci);
		if (!SUCCESS(rc))
			goto out_buf;
	}

	rc = ctx->dc_io_ft.ddb_write_file(args->dca_dst_path, &value);

out_buf:
	D_FREE(value.iov_buf);
out:
	return rc;
}

static int
print_csum_sv(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
	      struct dcs_ci_list *cil)
{
	struct dump_csum_args *args = cb_args;

	return print_csum_sv_internal(args->dca_ctx, args->dca_vtp, sv_epoch, cil, NULL, true);
}

static int
write_file_csum_sv(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		   struct dcs_ci_list *cil)
{
	struct dump_csum_args *args;
	struct ddb_ctx        *ctx;
	struct dcs_csum_info  *ci;
	struct hash_ft        *hf;
	d_iov_t                value;
	int                    rc;

	args = cb_args;
	ctx  = args->dca_ctx;

	D_ASSERT(ctx->dc_io_ft.ddb_write_file);

	if (cil->dcl_csum_infos_nr == 0) {
		ddb_print(ctx, "No checksum at ");
		itp_print_full(ctx, args->dca_vtp);
		ddb_print(ctx, "\n");
		rc = 0;
		goto out;
	}
	D_ASSERT(cil->dcl_csum_infos_nr == 1);

	ci = dcs_csum_info_get(cil, 0);
	D_ASSERT(ci_is_valid(ci));
	D_ASSERT(ci->cs_nr == 1);
	hf = daos_mhash_type2algo(ci->cs_type);

	value.iov_buf     = ci_idx2csum(ci, 0);
	value.iov_len     = ci->cs_len;
	value.iov_buf_len = ci->cs_buf_len;

	ddb_printf(ctx,
		   "Dumping checksum (type: %s, length: %" PRIu16 ", epoch: %" PRIu64 ") to %s\n",
		   hf->cf_name, ci->cs_len, sv_epoch, args->dca_dst_path);
	rc = ctx->dc_io_ft.ddb_write_file(args->dca_dst_path, &value);

out:
	return rc;
}

int
ddb_run_csum_dump(struct ddb_ctx *ctx, struct csum_dump_options *opt)
{
	struct dv_indexed_tree_path itp = {0};
	struct dv_tree_path         vtp;
	struct dump_csum_args       dca = {0};
	dv_dump_csum_cb             cb  = NULL;
	int                         rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!opt->path) {
		ddb_error(ctx, "A VOS path to dump is required.\n");
		rc = -DER_INVAL;
		goto out;
	}

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		goto out;

	if (!itp_has_value(&itp)) {
		ddb_errorf(ctx, "Path [%s] is incomplete.\n", opt->path);
		rc = -DDBER_INCOMPLETE_PATH_VALUE;
		goto out_itp;
	}

	if (opt->dst && opt->dst[0] != '\0')
		cb = (itp_has_recx(&itp)) ? write_file_csum_recx : write_file_csum_sv;
	else
		cb = (itp_has_recx(&itp)) ? print_csum_recx : print_csum_sv;

	dca.dca_dst_path = opt->dst;
	dca.dca_ctx      = ctx;
	dca.dca_vtp      = &itp;

	itp_to_vos_path(&itp, &vtp);

	rc = dv_dump_csum(ctx->dc_poh, &vtp, opt->epoch, cb, &dca);

out_itp:
	itp_free(&itp);

out:
	return rc;
}

struct check_csum_args {
	struct ddb_ctx              *cca_ctx;
	struct dv_indexed_tree_path *cca_vtp;
	bool                         cca_verbose;
};

static int
print_csum_check_sv(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		    struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct check_csum_args *args = cb_args;

	return print_csum_sv_internal(args->cca_ctx, args->cca_vtp, sv_epoch, cil, got_csums,
				      args->cca_verbose);
}

static int
print_csum_check_recx(void *cb_args, struct daos_recx_ep_list *recx_rel, daos_epoch_t sv_epoch,
		      struct dcs_ci_list *cil, struct dcs_csum_info **got_csums)
{
	struct check_csum_args *args = cb_args;

	return print_csum_recx_internal(args->cca_ctx, args->cca_vtp, recx_rel, cil, got_csums,
					args->cca_verbose);
}

int
ddb_run_csum_check(struct ddb_ctx *ctx, struct csum_check_options *opt)
{
	struct dv_indexed_tree_path itp = {0};
	struct dv_tree_path         vtp;
	struct check_csum_args      cca = {0};
	dv_check_csum_cb            cb;
	int                         rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!opt->path) {
		ddb_error(ctx, "A VOS path to check is required.\n");
		rc = -DER_INVAL;
		goto out;
	}

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		goto out;

	if (!itp_has_value(&itp)) {
		ddb_errorf(ctx, "Path [%s] is incomplete.\n", opt->path);
		rc = -DDBER_INCOMPLETE_PATH_VALUE;
		goto out_itp;
	}

	cb = itp_has_recx(&itp) ? print_csum_check_recx : print_csum_check_sv;

	cca.cca_ctx     = ctx;
	cca.cca_vtp     = &itp;
	cca.cca_verbose = opt->verbose;

	itp_to_vos_path(&itp, &vtp);

	rc = dv_check_csum(ctx->dc_poh, &vtp, opt->epoch, cb, &cca);
	if (SUCCESS(rc) && opt->verbose)
		ddb_print(ctx, "OK: no corruption detected.\n");
	if (rc == -DER_CSUM)
		ddb_error(ctx, "Data corruption detected: one or more checksums do not match the "
			       "stored data, or the checksum metadata is inconsistent.\n");

out_itp:
	itp_free(&itp);

out:
	return rc;
}

static int
dump_ilog_entry_cb(void *cb_arg, struct ddb_ilog_entry *entry)
{
	struct ddb_ctx *ctx = cb_arg;

	ddb_print_ilog_entry(ctx, entry);

	return 0;
}

int
ddb_run_ilog_dump(struct ddb_ctx *ctx, struct ilog_dump_options *opt)
{
	struct dv_indexed_tree_path	 itp = {0};
	daos_handle_t			 coh;
	int				 rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!opt->path) {
		ddb_error(ctx, ilog_path_required_error_message);
		return -DER_INVAL;
	}

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		return rc;
	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (!itp_has_cont(&itp)) {
		ddb_error(ctx, ilog_path_required_error_message);
		return -DER_INVAL;
	}

	rc = dv_cont_open(ctx->dc_poh, itp_cont(&itp), &coh);
	if (!SUCCESS(rc)) {
		itp_free(&itp);
		return rc;
	}

	if (itp_has_akey(&itp)) {
		rc = dv_get_key_ilog_entries(coh, *itp_oid(&itp), itp_dkey(&itp), itp_akey(&itp),
					     dump_ilog_entry_cb, ctx);
	} else if (itp_has_dkey(&itp)) {
		rc = dv_get_key_ilog_entries(coh, *itp_oid(&itp), itp_dkey(&itp), NULL,
					     dump_ilog_entry_cb, ctx);
	} else if (itp_has_obj(&itp)) {
		rc = dv_get_obj_ilog_entries(coh, *itp_oid(&itp), dump_ilog_entry_cb, ctx);
	} else {
		ddb_error(ctx, ilog_path_required_error_message);
		rc = -DER_INVAL;
	}

	dv_cont_close(&coh);
	itp_free(&itp);

	return rc;
}

struct dtx_cb_args {
	struct ddb_ctx *ctx;
	uint32_t entry_count;
};

static int
active_dtx_cb(struct dv_dtx_active_entry *entry, void *cb_arg)
{
	struct dtx_cb_args *args = cb_arg;

	ddb_print_dtx_active(args->ctx, entry);
	args->entry_count++;

	return 0;
}

static int
committed_cb(struct dv_dtx_committed_entry *entry, void *cb_arg)
{
	struct dtx_cb_args *args = cb_arg;

	ddb_print_dtx_committed(args->ctx, entry);
	args->entry_count++;

	return 0;
}

int
ddb_run_dtx_dump(struct ddb_ctx *ctx, struct dtx_dump_options *opt)
{
	struct dv_indexed_tree_path	itp;
	int				rc;
	daos_handle_t			coh;
	bool				both = !(opt->committed ^ opt->active);
	struct dtx_cb_args	args = {.ctx = ctx, .entry_count = 0};

	DDB_POOL_SHOULD_OPEN(ctx);

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		return rc;

	if (!itp_has_cont(&itp)) {
		ddb_error(ctx, "Path to object is required.\n");
		itp_free(&itp);
		return -DER_INVAL;
	}

	rc = dv_cont_open(ctx->dc_poh, itp_cont(&itp), &coh);
	if (!SUCCESS(rc)) {
		itp_free(&itp);
		return rc;
	}

	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (both || opt->active) {
		ddb_print(ctx, "Active Transactions:\n");
		rc = dv_dtx_get_act_table(coh, active_dtx_cb, &args);
		if (!SUCCESS(rc)) {
			itp_free(&itp);
			return rc;
		}
		ddb_printf(ctx, "%" PRIu32 " Active Entries\n", args.entry_count);
	}
	if (both || opt->committed) {
		args.entry_count = 0;
		ddb_print(ctx, "Committed Transactions:\n");
		rc = dv_dtx_get_cmt_table(coh, committed_cb, &args);
		if (!SUCCESS(rc)) {
			itp_free(&itp);
			return rc;
		}
		ddb_printf(ctx, "%" PRIu32 " Committed Entries\n", args.entry_count);
	}

	dv_cont_close(&coh);
	itp_free(&itp);

	return 0;
}

int
ddb_run_rm(struct ddb_ctx *ctx, struct rm_options *opt)
{
	struct dv_indexed_tree_path	itp;
	struct dv_tree_path		vtp;
	int				rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	rc = init_path(ctx, opt->path, &itp);

	if (!SUCCESS(rc))
		return rc;
	itp_to_vos_path(&itp, &vtp);

	rc = dv_delete(ctx->dc_poh, &vtp);

	if (!SUCCESS(rc)) {
		ddb_errorf(ctx, "Error: "DF_RC"\n", DP_RC(rc));
		itp_free(&itp);

		return rc;
	}

	itp_print_full(ctx, &itp);
	ddb_print(ctx, " deleted\n");

	itp_free(&itp);

	return 0;
}

int
ddb_run_value_load(struct ddb_ctx *ctx, struct value_load_options *opt)
{
	struct dv_indexed_tree_path	itp = {0};
	struct dv_tree_path		vtp = {0};
	d_iov_t				iov = {0};
	size_t				file_size;
	int				rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	rc = init_path_partial(ctx, opt->dst, &itp);

	if (!SUCCESS(rc)) {
		/* It's okay that the path doesn't exist as long as the container does */
		if (itp_has_cont_complete(&itp)) {
			rc = 0;
		} else {
			D_ERROR("Must at least have a valid container\n");
			itp_free(&itp);
			return -DDBER_INVALID_CONT;
		}
	}

	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (!ctx->dc_io_ft.ddb_get_file_exists(opt->src)) {
		ddb_errorf(ctx, "Unable to access '%s'\n", opt->src);
		D_GOTO(done, rc = -DER_INVAL);
	}

	file_size = ctx->dc_io_ft.ddb_get_file_size(opt->src);
	if (file_size == 0)
		D_GOTO(done, rc = -DER_INVAL);
	rc = daos_iov_alloc(&iov, file_size, false);
	if (!SUCCESS(rc)) {
		ddb_errorf(ctx, "System error: "DF_RC"\n", DP_RC(rc));
		D_GOTO(done, rc);
	}

	rc = (int)ctx->dc_io_ft.ddb_read_file(opt->src, &iov);
	if (rc < 0) {
		ddb_errorf(ctx, "System error: "DF_RC"\n", DP_RC(rc));
		D_GOTO(done, rc);
	} else if (!(rc == iov.iov_buf_len && rc == iov.iov_len)) {
		D_ERROR("Bytes read from file does not match results from get file size\n");
		D_GOTO(done, rc = -DER_UNKNOWN);
	}

	itp_to_vos_path(&itp, &vtp);
	rc = dv_update(ctx->dc_poh, &vtp, &iov);
	if (!SUCCESS(rc)) {
		ddb_errorf(ctx, "Unable to update path: "DF_RC"\n", DP_RC(rc));
		D_GOTO(done, rc);
	}

done:
	daos_iov_free(&iov);
	itp_free(&itp);

	if (SUCCESS(rc))
		ddb_printf(ctx, "Successfully loaded file '%s'\n", opt->src);

	return rc;
}

static int
process_ilog_op(struct ddb_ctx *ctx, char *path, enum ddb_ilog_op op)
{
	struct dv_indexed_tree_path	itp = {0};
	daos_handle_t			coh = {0};
	int				rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	if (path == NULL) {
		ddb_error(ctx, ilog_path_required_error_message);
		return -DER_INVAL;
	}

	rc = init_path(ctx, path, &itp);

	if (!SUCCESS(rc))
		return rc;
	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (!itp_has_cont(&itp)) {
		ddb_error(ctx, ilog_path_required_error_message);
		return -DER_INVAL;
	}

	rc = dv_cont_open(ctx->dc_poh, itp_cont(&itp), &coh);
	if (!SUCCESS(rc)) {
		itp_free(&itp);
		return rc;
	}

	if (itp_has_akey(&itp)) {
		rc = dv_process_key_ilog_entries(coh, *itp_oid(&itp), itp_dkey(&itp),
						 itp_akey(&itp), op);
	} else if (itp_has_dkey(&itp)) {
		rc = dv_process_key_ilog_entries(coh, *itp_oid(&itp), itp_dkey(&itp), NULL, op);
	} else if (itp_has_obj(&itp)) {
		rc = dv_process_obj_ilog_entries(coh, *itp_oid(&itp), op);
	} else {
		ddb_error(ctx, ilog_path_required_error_message);
		rc = -DER_INVAL;
	}

	dv_cont_close(&coh);
	itp_free(&itp);

	if (SUCCESS(rc))
		ddb_print(ctx, "Done\n");
	else
		ddb_errorf(ctx, "Failed to %s ilogs: "DF_RC"\n",
			   op == DDB_ILOG_OP_ABORT ? "abort" : "persist", DP_RC(rc));
	return rc;
}

int
ddb_run_ilog_clear(struct ddb_ctx *ctx, struct ilog_clear_options *opt)
{
	return process_ilog_op(ctx, opt->path, DDB_ILOG_OP_ABORT);
}

int
ddb_run_ilog_commit(struct ddb_ctx *ctx, struct ilog_commit_options *opt)
{
	return process_ilog_op(ctx, opt->path, DDB_ILOG_OP_PERSIST);
}

int
ddb_run_dtx_cmt_clear(struct ddb_ctx *ctx, struct dtx_cmt_clear_options *opt)
{
	struct dv_indexed_tree_path	itp = {0};
	daos_handle_t			coh = {0};
	int				rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	if (opt->path == NULL) {
		ddb_error(ctx, "path is required\n");
		return -DER_INVAL;
	}

	rc = init_path(ctx, opt->path, &itp);
	if (!SUCCESS(rc))
		D_GOTO(done, rc);
	itp_print_full(ctx, &itp);
	ddb_print(ctx, "\n");

	if (!itp_has_cont(&itp))
		D_GOTO(done, rc = -DER_INVAL);

	rc = dv_cont_open(ctx->dc_poh, itp_cont(&itp), &coh);
	if (!SUCCESS(rc))
		D_GOTO(done, rc);

	rc = dv_dtx_clear_cmt_table(coh);
	if (rc < 0)
		D_GOTO(done, rc);

	ddb_printf(ctx, "Cleared %d dtx committed entries\n", rc);
	rc = 0;

done:
	itp_free(&itp);
	dv_cont_close(&coh);
	return rc;
}

static inline char *
dev_type2str(enum smd_dev_type st)
{
	switch (st) {
	case SMD_DEV_TYPE_DATA:
		return "Data";
	case SMD_DEV_TYPE_META:
		return "Meta";
	case SMD_DEV_TYPE_WAL:
		return "WAL";
	default:
		return "Unknown";
	}
}

static int
sync_smd_cb(void *cb_args, uuid_t pool_id, uint32_t vos_id, uint64_t blob_id, daos_size_t blob_size,
	    uuid_t dev_id, enum smd_dev_type st)
{
	struct ddb_ctx *ctx = cb_args;

	ddb_printf(ctx,
		   "> Sync Info - pool: " DF_UUIDF ", target id: %d, \t[%s],\t blob id: %#lx, "
		   "blob_size: %lu\n",
		   DP_UUID(pool_id), vos_id, dev_type2str(st), blob_id, blob_size);
	ddb_printf(ctx, "> Sync Info - dev : " DF_UUIDF ", target id: %d\n", DP_UUID(dev_id),
		   vos_id);

	return 0;
}

#define DEFAULT_NVME_CONF "/mnt/daos/daos_nvme.conf"
#define DEFAULT_DB_PATH   "/mnt/daos"
#define DDB_PATH_MAX      256

int
ddb_run_smd_sync(struct ddb_ctx *ctx, struct smd_sync_options *opt)
{
	char    nvme_conf[DDB_PATH_MAX] = DEFAULT_NVME_CONF;
	char    db_path[DDB_PATH_MAX]   = DEFAULT_DB_PATH;
	int	rc;

	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	if (opt->nvme_conf != NULL) {
		if (strlen(opt->nvme_conf) == 0 || strlen(opt->nvme_conf) >= DDB_PATH_MAX) {
			ddb_errorf(ctx, "Invalid nvme_conf '%s'\n", opt->nvme_conf);
			return -DER_INVAL;
		}
		strncpy(nvme_conf, opt->nvme_conf, ARRAY_SIZE(nvme_conf) - 1);
	}
	if (opt->db_path != NULL) {
		if (strlen(opt->db_path) == 0 || strlen(opt->db_path) >= DDB_PATH_MAX) {
			ddb_errorf(ctx, "Invalid db_path '%s'\n", opt->db_path);
			return -DER_INVAL;
		}
		strncpy(db_path, opt->db_path, ARRAY_SIZE(db_path) - 1);
	}

	ddb_printf(ctx, "Using nvme config file: '%s' and smd db path: '%s'\n", nvme_conf, db_path);
	rc = dv_sync_smd(nvme_conf, db_path, ctx, sync_smd_cb, ctx);
	ddb_printf(ctx, "Done: "DF_RC"\n", DP_RC(rc));
	return rc;
}

struct dump_vea_cb_args {
	struct ddb_ctx *dva_ctx;
	uint32_t	dva_count;
};

static int
dump_vea_cb(void *cb_arg, struct vea_free_extent *vfe)
{
	struct dump_vea_cb_args *args = cb_arg;

	ddb_printf(args->dva_ctx, "[Region %d] offset: %lu, block count: %d, age: %d\n",
		   args->dva_count,
		   vfe->vfe_blk_off,
		   vfe->vfe_blk_cnt,
		   vfe->vfe_age);

	args->dva_count++;
	return 0;
}

int
ddb_run_vea_dump(struct ddb_ctx *ctx)
{
	struct dump_vea_cb_args args = {.dva_ctx = ctx, .dva_count = 0};
	int			rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	rc = dv_enumerate_vea(ctx->dc_poh, dump_vea_cb, &args);

	ddb_printf(ctx, "Total Free Regions: %d\n", args.dva_count);

	return rc;
}

static int
parse_uint32_t(char *str)
{
	uint32_t result = atoi(str);
	char	 verify_str[32];

	snprintf(verify_str, ARRAY_SIZE(verify_str), "%d", result);

	if (strcmp(str, verify_str) == 0)
		return result;

	return -DER_INVAL;

}

struct update_vea_verify_region_cb_args {
	struct ddb_ctx		*ctx;
	struct vea_free_extent	 potential_extent;
};

/**
 *
 * @param n - new extent to insert or update
 * @param e - existing extent
 * @return
 */
static bool
vfe_overlap(struct vea_free_extent *n, struct vea_free_extent *e)
{
	uint64_t a_lo = n->vfe_blk_off;
	uint64_t a_hi = n->vfe_blk_off + n->vfe_blk_cnt - 1;
	uint64_t b_lo = e->vfe_blk_off;
	uint64_t b_hi = e->vfe_blk_off + e->vfe_blk_cnt - 1;

	return !(a_hi < b_lo || a_lo > b_hi);
}

static int
update_vea_verify_region_cb(void *cb_arg, struct vea_free_extent *vfe)
{
	struct update_vea_verify_region_cb_args *args = cb_arg;

	if (vfe_overlap(vfe, &args->potential_extent)) {
		ddb_errorf(args->ctx, "New free region {%lu, %d} overlaps with {%lu, %d}\n",
			   args->potential_extent.vfe_blk_off,
			   args->potential_extent.vfe_blk_cnt,
			   vfe->vfe_blk_off, vfe->vfe_blk_cnt);
		return -DER_INVAL;
	}

	return 0;
}

static int
verify_free(struct ddb_ctx *ctx, uint64_t offset, uint32_t blk_cnt)
{
	struct update_vea_verify_region_cb_args args = {0};

	args.potential_extent.vfe_blk_off = offset;
	args.potential_extent.vfe_blk_cnt = blk_cnt;
	args.ctx = ctx;
	return dv_enumerate_vea(ctx->dc_poh, update_vea_verify_region_cb, &args);
}

int
ddb_run_vea_update(struct ddb_ctx *ctx, struct vea_update_options *opt)
{
	uint64_t				offset;
	uint32_t				blk_cnt;
	int					rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	offset = parse_uint32_t(opt->offset);
	if (offset == 0) {
		ddb_errorf(ctx, "'%s' is not a valid offset\n", opt->offset);
		return -DER_INVAL;
	}
	blk_cnt = parse_uint32_t(opt->blk_cnt);
	if (blk_cnt == 0) {
		ddb_errorf(ctx, "'%s' is not a valid block size\n", opt->blk_cnt);
		return -DER_INVAL;
	}

	rc = verify_free(ctx, offset, blk_cnt);
	if (!SUCCESS(rc))
		return rc;

	ddb_printf(ctx, "Adding free region to vea {%" PRIu64 ", %" PRIu32 "}\n", offset, blk_cnt);
	rc = dv_vea_free_region(ctx->dc_poh, offset, blk_cnt);
	if (!SUCCESS(rc))
		ddb_errorf(ctx, "Unable to add new free region: "DF_RC"\n", DP_RC(rc));

	return rc;
}

/* Information used while modifying a dtx active entry */
struct dtx_modify_args {
	struct dv_indexed_tree_path	 itp;
	struct dtx_id			 dti;
	bool                             dti_all;
	daos_handle_t			 coh;
};

/* setup information needed for calling commit or abort active dtx entry */
static int
dtx_modify_init(struct ddb_ctx *ctx, char *path, char *dtx_id_str, struct dtx_modify_args *args)
{
	int				 rc;
	struct dv_indexed_tree_path	*itp = &args->itp;

	rc = init_path(ctx, path, itp);
	if (!SUCCESS(rc))
		D_GOTO(error, rc);

	itp_print_full(ctx, itp);
	ddb_print(ctx, "\n");

	if (!itp_has_cont(itp)) {
		ddb_error(ctx, "Path to container is required\n");
		D_GOTO(error, rc = -DER_INVAL);
	}

	rc = dv_cont_open(ctx->dc_poh, itp_cont(itp), &args->coh);
	if (!SUCCESS(rc)) {
		ddb_errorf(ctx, "Unable to open container: "DF_RC"\n", DP_RC(rc));
		D_GOTO(error, rc);
	}

	if (!args->dti_all) {
		rc = ddb_parse_dtx_id(dtx_id_str, &args->dti);
		if (!SUCCESS(rc)) {
			ddb_errorf(ctx, "Invalid dtx_id: %s\n", dtx_id_str);
			D_GOTO(error, rc);
		}
	}
	return 0;

error:
	dv_cont_close(&args->coh);
	itp_free(itp);
	return rc;
}

static void
dtx_modify_fini(struct dtx_modify_args *args)
{
	dv_cont_close(&args->coh);
	itp_free(&args->itp);
}

int
ddb_run_dtx_act_commit(struct ddb_ctx *ctx, struct dtx_act_options *opt)
{
	struct dtx_modify_args	args = {0};
	int			rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	rc = dtx_modify_init(ctx, opt->path, opt->dtx_id, &args);
	if (!SUCCESS(rc))
		return rc;
	/* Marking entries as committed returns the number of entries committed */
	rc = dv_dtx_commit_active_entry(args.coh, &args.dti);
	if (rc < 0) {
		ddb_errorf(ctx, "Error marking entry as committed: "DF_RC"\n", DP_RC(rc));
	} else if (rc > 0) {
		ddb_print(ctx, "Entry marked as committed\n");
		rc = 0;
	} else {
		ddb_print(ctx, "No entry found to mark as committed\n");
	}

	dtx_modify_fini(&args);

	return rc;
}

int
ddb_run_dtx_act_abort(struct ddb_ctx *ctx, struct dtx_act_options *opt)
{
	struct dtx_modify_args	args = {0};
	int			rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	rc = dtx_modify_init(ctx, opt->path, opt->dtx_id, &args);
	if (!SUCCESS(rc))
		return rc;

	rc = dv_dtx_abort_active_entry(args.coh, &args.dti);
	if (SUCCESS(rc)) {
		ddb_print(ctx, "Entry marked as aborted\n");
	} else if (rc == -DER_NONEXIST) {
		ddb_print(ctx, "No entry found to mark as aborted\n");
		rc = 0;
	} else {
		ddb_errorf(ctx, "Error marking entry as aborted: "DF_RC"\n", DP_RC(rc));
	}

	dtx_modify_fini(&args);
	return rc;
}

static inline bool
feature_write_action(struct feature_options *opt)
{
	return opt->set_compat_flags || opt->set_incompat_flags || opt->clear_compat_flags ||
	       opt->clear_incompat_flags;
}

int
ddb_run_feature(struct ddb_ctx *ctx, struct feature_options *opt)
{
	int      rc;
	uint64_t new_compat_flags;
	uint64_t new_incompat_flags;
	bool     close = false;

	if (!opt->show_features && !feature_write_action(opt))
		return -DER_INVAL;

	if (ddb_pool_is_open(ctx)) {
		if (feature_write_action(opt) && !ctx->dc_write_mode)
			return -DER_NO_PERM;
	} else {
		DDB_WAL_SHOULD_CLOSE(ctx);

		ctx->dc_write_mode = feature_write_action(opt);
		rc                 = dv_pool_open(opt->path, opt->db_path, ctx, &ctx->dc_poh,
						  VOS_POF_FOR_FEATURE_FLAG, ctx->dc_write_mode);
		if (rc) {
			ddb_errorf(ctx, "Unable to open VOS pool '%s'\n", opt->path);
			return rc;
		}
		close = true;
	}

	rc = dv_pool_get_flags(ctx->dc_poh, &new_compat_flags, &new_incompat_flags);
	if (rc) {
		ddb_error(ctx, "Error with pool superblock");
		goto out;
	}

	if (ctx->dc_write_mode) {
		if (opt->set_compat_flags || opt->clear_compat_flags) {
			new_compat_flags |= (opt->set_compat_flags & VOS_POOL_COMPAT_FLAG_SUPP);
			new_compat_flags &= ~(opt->clear_compat_flags & VOS_POOL_COMPAT_FLAG_SUPP);
		}
		if (opt->set_incompat_flags || opt->clear_incompat_flags) {
			new_incompat_flags |=
			    (opt->set_incompat_flags & VOS_POOL_INCOMPAT_FLAG_SUPP);
			new_incompat_flags &=
			    ~(opt->clear_incompat_flags & VOS_POOL_INCOMPAT_FLAG_SUPP);
		}
		rc = dv_pool_update_flags(ctx->dc_poh, new_compat_flags, new_incompat_flags);
		if (rc) {
			ddb_printf(ctx, "Failed to update flags: %d\n", rc);
			goto out;
		}
	}
	if (opt->show_features) {
		ddb_printf(ctx, "Compat Flags: %lu\n", new_compat_flags);
		ddb_printf(ctx, "Incompat Flags: %lu\n", new_incompat_flags);
	}
out:
	if (close) {
		rc = dv_pool_close(ctx->dc_poh);
		ctx->dc_poh        = DAOS_HDL_INVAL;
		ctx->dc_write_mode = false;
	}

	return rc;
}

int
ddb_run_rm_pool(struct ddb_ctx *ctx, struct rm_pool_options *opt)
{
	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	return dv_pool_destroy(opt->path, opt->db_path, ctx);
}

#define DTI_ALL "all"

struct dtx_active_entry_discard_invalid_cb_arg {
	struct ddb_ctx         *ctx;
	struct dtx_modify_args *args;
};

static int
dtx_active_entry_discard_invalid(struct dv_dtx_active_entry *entry, void *cb_arg)
{
	struct dtx_active_entry_discard_invalid_cb_arg *bundle    = cb_arg;
	struct ddb_ctx                                 *ctx       = bundle->ctx;
	struct dtx_modify_args                         *args      = bundle->args;
	int                                             discarded = 0;
	int                                             rc;

	ddb_printf(ctx, "ID: " DF_DTIF "\n", DP_DTI(&entry->ddtx_id));

	rc = dv_dtx_active_entry_discard_invalid(args->coh, &entry->ddtx_id, &discarded);
	if (SUCCESS(rc)) {
		ddb_printf(ctx, "Entry's record(s) discarded: %d\n", discarded);
	} else if (rc == -DER_NONEXIST) {
		ddb_print(ctx, "No entry found\n");
		rc = 0;
	} else {
		ddb_errorf(ctx, "Error: " DF_RC "\n", DP_RC(rc));
	}

	return rc;
}

int
ddb_run_dtx_act_discard_invalid(struct ddb_ctx *ctx, struct dtx_act_options *opt)
{
	struct dtx_modify_args                         args   = {0};
	struct dtx_active_entry_discard_invalid_cb_arg bundle = {.ctx = ctx, .args = &args};
	int                                            rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		return -DER_INVAL;
	}

	if (opt->dtx_id != NULL && strcmp(opt->dtx_id, DTI_ALL) == 0) {
		args.dti_all = true;
	}

	rc = dtx_modify_init(ctx, opt->path, opt->dtx_id, &args);
	if (!SUCCESS(rc)) {
		return rc;
	}

	if (args.dti_all) {
		rc = dv_dtx_get_act_table(args.coh, dtx_active_entry_discard_invalid, &bundle);
		if (!SUCCESS(rc)) {
			return rc;
		}
	} else {
		struct dv_dtx_active_entry entry = {.ddtx_id = args.dti};
		dtx_active_entry_discard_invalid(&entry, &bundle);
	}

	dtx_modify_fini(&args);
	return rc;
}

int
ddb_run_dev_list(struct ddb_ctx *ctx, struct dev_list_options *opt)
{
	char                 db_path[DDB_PATH_MAX] = DEFAULT_DB_PATH;
	struct bio_dev_info *dev_info              = NULL, *tmp;
	d_list_t             dev_list;
	int                  rc, dev_cnt = 0;

	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	if (opt->db_path != NULL) {
		if (strlen(opt->db_path) == 0 || strlen(opt->db_path) >= DDB_PATH_MAX) {
			ddb_errorf(ctx, "Invalid db_path '%s'\n", opt->db_path);
			return -DER_INVAL;
		}
		strncpy(db_path, opt->db_path, ARRAY_SIZE(db_path) - 1);
	}

	ddb_printf(ctx, "List devices, db_path='%s'\n", db_path);
	D_INIT_LIST_HEAD(&dev_list);
	rc = dv_dev_list(db_path, ctx, &dev_list, &dev_cnt);
	if (rc) {
		ddb_errorf(ctx, "List device failed. " DF_RC "\n", DP_RC(rc));
		return rc;
	}

	ddb_printf(ctx, "%d SSD devices in total\n", dev_cnt);
	d_list_for_each_entry_safe(dev_info, tmp, &dev_list, bdi_link) {
		ddb_printf(ctx, "Device:" DF_UUIDF " [inuse:%s, faulty:%s, plugged:%s]\n",
			   DP_UUID(dev_info->bdi_dev_id),
			   dev_info->bdi_flags & NVME_DEV_FL_INUSE ? "yes" : "no ",
			   dev_info->bdi_flags & NVME_DEV_FL_FAULTY ? "yes" : "no ",
			   dev_info->bdi_flags & NVME_DEV_FL_PLUGGED ? "yes" : "no ");

		d_list_del_init(&dev_info->bdi_link);
		bio_free_dev_info(dev_info);
	}

	return 0;
}

int
ddb_run_dev_replace(struct ddb_ctx *ctx, struct dev_replace_options *opt)
{
	char   db_path[DDB_PATH_MAX] = DEFAULT_DB_PATH;
	uuid_t old_devid, new_devid;
	int    rc;

	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	if (opt->db_path != NULL) {
		if (strlen(opt->db_path) == 0 || strlen(opt->db_path) >= DDB_PATH_MAX) {
			ddb_errorf(ctx, "Invalid db_path '%s'\n", opt->db_path);
			return -DER_INVAL;
		}
		strncpy(db_path, opt->db_path, ARRAY_SIZE(db_path) - 1);
	}

	if (opt->old_devid == NULL || opt->new_devid == NULL) {
		ddb_error(ctx, "Must specify both old and new device ID\n");
		return -DER_INVAL;
	}

	rc = uuid_parse(opt->old_devid, old_devid);
	if (rc) {
		ddb_errorf(ctx, "Invalid UUID string '%s' for old device\n", opt->old_devid);
		return -DER_INVAL;
	}

	rc = uuid_parse(opt->new_devid, new_devid);
	if (rc) {
		ddb_errorf(ctx, "Invalid UUID string '%s' for new device\n", opt->new_devid);
		return -DER_INVAL;
	}

	if (uuid_compare(old_devid, new_devid) == 0) {
		ddb_error(ctx, "Doesn't support replacing device by itself\n");
		return -DER_INVAL;
	}

	ddb_printf(ctx,
		   "Replace old device " DF_UUID " with new device " DF_UUID ", db_path='%s'\n",
		   DP_UUID(old_devid), DP_UUID(new_devid), db_path);

	rc = dv_dev_replace(db_path, ctx, old_devid, new_devid);
	if (rc)
		ddb_errorf(ctx, "Device replacing failed. " DF_RC "\n", DP_RC(rc));
	else
		ddb_print(ctx, "Device replacing succeeded\n");

	return rc;
}

enum { TIMESPEC_FMT_SIZE = sizeof("1970-01-01 00:00:00") };

static int
timespec2str(struct timespec *tspec, char *buf, size_t buf_size)
{
	struct tm date;
	size_t    buf_len;

	if (localtime_r(&(tspec->tv_sec), &date) == NULL)
		return d_errno2der(errno);

	buf_len = strftime(buf, buf_size, "%F %T", &date);
	if (buf_len != buf_size - 1)
		return -DER_INVAL;

	return 0;
}

static int
dtx_print_epoch(struct ddb_ctx *ctx, const daos_epoch_t epoch)
{
	struct timespec tspec;
	char            buf[TIMESPEC_FMT_SIZE];
	int             rc;

	rc = d_hlc2timespec(epoch, &tspec);
	if (!SUCCESS(rc)) {
		ddb_errorf(ctx, "Failed to convert DTX epoch %" PRIu64 " to timespec: " DF_RC "\n",
			   epoch, DP_RC(rc));
		goto out;
	}

	rc = timespec2str(&tspec, buf, TIMESPEC_FMT_SIZE);

	ddb_printf(ctx, "%s (%" PRIu64 ")", buf, epoch);
out:
	return rc;
}

static const char *stat_names[] = {"min", "max", "mean"};

static int
dtx_print_epoch_stat(struct ddb_ctx *ctx, const char *prefix, const daos_epoch_t epoch_stats[],
		     const char *align)
{
	int i;
	int rc;

	ddb_printf(ctx, "\t- %s%s", prefix, align);

	rc = 0;
	for (i = 0; i < DTX_TIME_STAT_COUNT; i++) {
		if (epoch_stats[i] == 0 || epoch_stats[i] == DAOS_EPOCH_MAX) {
			ddb_printf(ctx, "%s=NA (NA)", stat_names[i]);
		} else {
			ddb_printf(ctx, "%s=", stat_names[i]);
			rc = dtx_print_epoch(ctx, epoch_stats[i]);
			if (!SUCCESS(rc))
				goto out;
		}
		if (i < DTX_TIME_STAT_COUNT - 1)
			ddb_print(ctx, ", ");
	}
	ddb_print(ctx, "\n");

out:
	return rc;
}

static int
dtx_print_time_stat(struct ddb_ctx *ctx, const char *prefix, const uint64_t cmt_time_stats[],
		    const char *align)
{
	int i;
	int rc;

	ddb_printf(ctx, "\t- %s%s", prefix, align);

	rc = 0;
	for (i = 0; i < DTX_TIME_STAT_COUNT; i++) {
		if (cmt_time_stats[i] == 0 || cmt_time_stats[i] == UINT64_MAX) {
			ddb_printf(ctx, "%s=NA (NA)", stat_names[i]);
		} else {
			struct timespec tspec = {0};
			char            buf[TIMESPEC_FMT_SIZE];

			tspec.tv_sec = cmt_time_stats[i];
			rc           = timespec2str(&tspec, buf, TIMESPEC_FMT_SIZE);
			if (!SUCCESS(rc)) {
				ddb_errorf(ctx,
					   "Failed to convert DTX commit time %" PRIu64
					   " to timespec: " DF_RC "\n",
					   cmt_time_stats[i], DP_RC(rc));
				goto out;
			}
			ddb_printf(ctx, "%s=%s (%" PRIu64 ")", stat_names[i], buf,
				   cmt_time_stats[i]);
		}
		if (i < DTX_TIME_STAT_COUNT - 1)
			ddb_print(ctx, ", ");
	}
	ddb_print(ctx, "\n");

out:
	return rc;
}

struct dtx_stat_args {
	struct ddb_ctx          *ctx;
	struct dtx_stat_options *opt;
	uint32_t                 cont_seen;
	uint64_t                 cmt_cnt;
	struct dtx_time_stat     time_stat;
	daos_epoch_t             aggr_epoch;
};

static int
dtx_stat_print(struct ddb_ctx *ctx, uint64_t cmt_cnt, const struct dtx_time_stat *dts,
	       daos_epoch_t aggr_epoch)
{
	int rc = 0;

	ddb_printf(ctx, "\t- Committed DTX count:\t%" PRIu64 "\n", cmt_cnt);
	if (dts != NULL) {
		rc = dtx_print_time_stat(ctx, "Committed DTX time:", dts->dts_cmt_time, "\t");
		if (!SUCCESS(rc))
			goto done;
		rc = dtx_print_epoch_stat(ctx, "Committed DTX epoch:", dts->dts_epoch, "\t");
		if (!SUCCESS(rc))
			goto done;
	}
	ddb_print(ctx, "\t- DTX aggregated epoch:\t");
	if (aggr_epoch == 0 || aggr_epoch == DAOS_EPOCH_MAX)
		ddb_print(ctx, "NA (NA)");
	else {
		rc = dtx_print_epoch(ctx, aggr_epoch);
		if (!SUCCESS(rc))
			goto done;
	}
	ddb_print(ctx, "\n");

done:

	return rc;
}

static int
dtx_stat_cont(struct ddb_ctx *ctx, struct dv_indexed_tree_path *itp, struct dtx_stat_args *args)
{
	daos_handle_t   coh = {0};
	uint64_t             cmt_cnt_tmp;
	struct dtx_time_stat dts_tmp;
	struct dtx_stat      aggr_stat_tmp;
	int             rc;

	rc = dv_cont_open(ctx->dc_poh, itp_cont(itp), &coh);
	if (!SUCCESS(rc))
		goto done;

	if (args->opt->details)
		rc = vos_dtx_get_cmt_stat(coh, &cmt_cnt_tmp, &dts_tmp);
	else
		rc = vos_dtx_get_cmt_stat(coh, &cmt_cnt_tmp, NULL);
	if (!SUCCESS(rc))
		goto done;
	vos_dtx_stat(coh, &aggr_stat_tmp, 0);

	ddb_print(ctx, "DTX entries statistics of container ");
	itp_print_full(ctx, itp);
	ddb_print(ctx, "\n");
	if (args->opt->details)
		rc =
		    dtx_stat_print(ctx, cmt_cnt_tmp, &dts_tmp, aggr_stat_tmp.dtx_newest_aggregated);
	else
		rc = dtx_stat_print(ctx, cmt_cnt_tmp, NULL, aggr_stat_tmp.dtx_newest_aggregated);
	if (!SUCCESS(rc))
		goto done;

	args->cmt_cnt    = cmt_cnt_tmp;
	args->aggr_epoch = aggr_stat_tmp.dtx_newest_aggregated;
	if (args->opt->details)
		memcpy(&args->time_stat, &dts_tmp, sizeof(struct dtx_time_stat));

done:
	dv_cont_close(&coh);

	return rc;
}

static int
dtx_stat_cont_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		 vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct ddb_ctx             *ctx;
	struct dv_indexed_tree_path itp = {0};
	struct dtx_stat_args       *args;
	struct dtx_stat_args        args_tmp;
	int                         rc;

	if (type != VOS_ITER_COUUID) {
		rc = 0;
		goto done;
	}

	args = (struct dtx_stat_args *)cb_arg;
	memcpy(&args_tmp, args, sizeof(struct dtx_stat_args));
	ctx  = args->ctx;

	itp_set_cont(&itp, entry->ie_couuid, args->cont_seen);
	++(args->cont_seen);

	rc = dtx_stat_cont(ctx, &itp, &args_tmp);
	if (!SUCCESS(rc))
		goto done;

	if (args->opt->details) {
		if (args->aggr_epoch < args_tmp.aggr_epoch)
			args->aggr_epoch = args_tmp.aggr_epoch;
		if (args->time_stat.dts_cmt_time[DTX_TIME_STAT_MIN] >
		    args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MIN])
			args->time_stat.dts_cmt_time[DTX_TIME_STAT_MIN] =
			    args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MIN];
		if (args->time_stat.dts_cmt_time[DTX_TIME_STAT_MAX] <
		    args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MAX])
			args->time_stat.dts_cmt_time[DTX_TIME_STAT_MAX] =
			    args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MAX];
		if (args->time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN] == 0)
			args->time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN] =
			    args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN];
		else {
			long double tmp_mean;

			tmp_mean = args->time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN] *
				   (long double)args->cmt_cnt;
			tmp_mean +=
			    (long double)args_tmp.time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN] *
			    (long double)args_tmp.cmt_cnt;
			tmp_mean /= (long double)(args->cmt_cnt + args_tmp.cmt_cnt);
			args->time_stat.dts_cmt_time[DTX_TIME_STAT_MEAN] = tmp_mean;
		}
		if (args->time_stat.dts_epoch[DTX_TIME_STAT_MIN] >
		    args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MIN])
			args->time_stat.dts_epoch[DTX_TIME_STAT_MIN] =
			    args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MIN];
		if (args->time_stat.dts_epoch[DTX_TIME_STAT_MAX] <
		    args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MAX])
			args->time_stat.dts_epoch[DTX_TIME_STAT_MAX] =
			    args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MAX];
		if (args->time_stat.dts_epoch[DTX_TIME_STAT_MEAN] == 0)
			args->time_stat.dts_epoch[DTX_TIME_STAT_MEAN] =
			    args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MEAN];
		else {
			long double tmp_mean;

			tmp_mean = args->time_stat.dts_epoch[DTX_TIME_STAT_MEAN] *
				   (long double)args->cmt_cnt;
			tmp_mean += (long double)args_tmp.time_stat.dts_epoch[DTX_TIME_STAT_MEAN] *
				    (long double)args_tmp.cmt_cnt;
			tmp_mean /= (long double)(args->cmt_cnt + args_tmp.cmt_cnt);
			args->time_stat.dts_epoch[DTX_TIME_STAT_MEAN] = tmp_mean;
		}
	}

	args->cmt_cnt += args_tmp.cmt_cnt;
	if (args->aggr_epoch < args_tmp.aggr_epoch)
		args->aggr_epoch = args_tmp.aggr_epoch;

done:
	itp_free(&itp);

	return rc;
}

static int
dtx_stat_cont_warp(struct ddb_ctx *ctx, struct dtx_stat_args *args)
{
	struct dv_indexed_tree_path itp = {0};
	int                         rc;

	rc = init_path(ctx, args->opt->path, &itp);
	if (!SUCCESS(rc))
		goto done;

	if (!itp_has_cont(&itp)) {
		ddb_errorf(ctx, "Invalid container path " DF_PATH ".\n", DP_PATH(args->opt->path));
		rc = -DER_INVAL;
		goto done;
	}

	rc = dtx_stat_cont(ctx, &itp, args);
done:
	itp_free(&itp);
	return rc;
}

int
ddb_run_dtx_stat(struct ddb_ctx *ctx, struct dtx_stat_options *opt)
{
	vos_iter_param_t        param   = {0};
	struct dtx_stat_args    args    = {0};
	struct vos_iter_anchors anchors = {0};
	int                     rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	args.ctx = ctx;
	args.opt = opt;
	if (opt->path != NULL && opt->path[0] != '\0') {
		rc = dtx_stat_cont_warp(ctx, &args);
		goto done;
	}

	args.cmt_cnt                   = 0;
	args.time_stat.dts_cmt_time[DTX_TIME_STAT_MIN] = UINT64_MAX;
	args.time_stat.dts_epoch[DTX_TIME_STAT_MIN]    = DAOS_EPOCH_MAX;
	param.ip_hdl                   = ctx->dc_poh;
	param.ip_epr.epr_hi            = DAOS_EPOCH_MAX;
	do {
		rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchors, NULL, dtx_stat_cont_cb,
				 &args, NULL);
	} while (rc > 0);
	ddb_print(ctx, "DTX entries statistics of the pool:\n");
	if (opt->details)
		rc = dtx_stat_print(ctx, args.cmt_cnt, &args.time_stat, args.aggr_epoch);
	else
		rc = dtx_stat_print(ctx, args.cmt_cnt, NULL, args.aggr_epoch);

done:
	return rc;
}

struct dtx_aggr_args {
	struct ddb_ctx *ctx;
	uint32_t        cont_seen;
	uint64_t       *cmt_time;
};

static int
dtx_aggr_cont(struct ddb_ctx *ctx, struct dv_indexed_tree_path *itp, uint64_t *cmt_time)
{
	daos_handle_t coh = {0};
	int           rc;

	rc = dv_cont_open(ctx->dc_poh, itp_cont(itp), &coh);
	if (!SUCCESS(rc)) {
		ddb_error(ctx, "Failed to open container ");
		itp_print_full(ctx, itp);
		ddb_errorf(ctx, ": " DF_RC "\n", DP_RC(rc));
		return rc;
	}

	ddb_print(ctx, "Aggregating DTX entries of container ");
	itp_print_full(ctx, itp);
	ddb_print(ctx, "...\n");
	do {
		rc = vos_dtx_aggregate(coh, cmt_time);
	} while (rc > 0);
	if (rc < 0) {
		ddb_error(ctx, "Failed to aggregate DTX committed entries of container ");
		itp_print_full(ctx, itp);
		ddb_errorf(ctx, ": " DF_RC "\n", DP_RC(rc));
	}

	rc = dv_cont_close(&coh);
	if (!SUCCESS(rc)) {
		ddb_error(ctx, "Failed to close container ");
		itp_print_full(ctx, itp);
		ddb_errorf(ctx, ": " DF_RC "\n", DP_RC(rc));
	}

	return rc;
}

static int
dtx_aggr_cont_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		 vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct dv_indexed_tree_path itp = {0};
	struct dtx_aggr_args       *args;
	int                         rc;

	if (type != VOS_ITER_COUUID) {
		rc = 0;
		goto done;
	}

	args = (struct dtx_aggr_args *)cb_arg;

	itp_set_cont(&itp, entry->ie_couuid, args->cont_seen);
	++(args->cont_seen);

	rc = dtx_aggr_cont(args->ctx, &itp, args->cmt_time);

done:
	itp_free(&itp);

	return rc;
}

static int
dtx_aggr_cont_warp(struct ddb_ctx *ctx, char *path, uint64_t *epoch)
{
	struct dv_indexed_tree_path itp = {0};
	int                         rc;

	rc = init_path(ctx, path, &itp);
	if (!SUCCESS(rc))
		goto done;

	if (!itp_has_cont(&itp)) {
		ddb_errorf(ctx, "Invalid container path " DF_PATH ".\n", DP_PATH(path));
		rc = -DER_INVAL;
		goto done;
	}

	rc = dtx_aggr_cont(ctx, &itp, epoch);

done:
	itp_free(&itp);

	return rc;
}

int
ddb_run_dtx_aggr(struct ddb_ctx *ctx, struct dtx_aggr_options *opt)
{
	vos_iter_param_t        param   = {0};
	struct dtx_aggr_args    args    = {0};
	struct vos_iter_anchors anchors = {0};
	int                     rc;

	DDB_POOL_SHOULD_OPEN(ctx);

	if (!ctx->dc_write_mode) {
		ddb_error(ctx, error_msg_write_mode_only);
		rc = -DER_INVAL;
		goto done;
	}

	switch (opt->format) {
	case DDB_DTX_AGGR_NOW:
		args.cmt_time = NULL;
		break;
	case DDB_DTX_AGGR_CMT_DATE:
		rc = ddb_date2cmt_time(opt->cmt_date, &opt->cmt_time);
		if (!SUCCESS(rc)) {
			ddb_error(ctx, "'--date' option arg date format is invalid\n");
			goto done;
		}
	case DDB_DTX_AGGR_CMT_TIME:
		args.cmt_time = &opt->cmt_time;
		break;
	default:
		D_ASSERT(false && "Invalid dtx_aggr options");
	}

	if (opt->path != NULL && opt->path[0] != '\0') {
		rc = dtx_aggr_cont_warp(ctx, opt->path, args.cmt_time);
		goto done;
	}

	args.ctx            = ctx;
	param.ip_hdl        = ctx->dc_poh;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	do {
		rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchors, NULL, dtx_aggr_cont_cb,
				 &args, NULL);
	} while (rc > 0);

done:
	return rc;
}

int
ddb_run_prov_mem(struct ddb_ctx *ctx, struct prov_mem_options *opt)
{
	int rc = 0;

	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	if (opt->db_path == NULL || strlen(opt->db_path) == 0 ||
	    strlen(opt->db_path) >= DDB_PATH_MAX) {
		ddb_errorf(ctx, "db_path '%s' either too short (==0) or too long (>=%d).\n",
			   opt->db_path, DDB_PATH_MAX);
		return -DER_INVAL;
	}

	if (opt->tmpfs_mount == NULL || strlen(opt->tmpfs_mount) == 0 ||
	    strlen(opt->tmpfs_mount) >= DDB_PATH_MAX) {
		ddb_errorf(ctx, "tmpfs_mount '%s' either too short (==0) or too long (>=%d)\n",
			   opt->tmpfs_mount, DDB_PATH_MAX);
		return -DER_INVAL;
	}

	/** setup tmpfs and prepare the vos file on tmpfs_mount */
	rc = dv_run_prov_mem(opt->db_path, ctx, opt->tmpfs_mount, opt->tmpfs_mount_size);
	if (rc) {
		ddb_errorf(ctx, "Failed to prepare memory environment. " DF_RC "\n", DP_RC(rc));
	} else {
		ddb_printf(ctx, "Prepare the environment on '%s' Success.\n", opt->tmpfs_mount);
	}

	return rc;
}

int
ddb_run_wal_open(struct ddb_ctx *ctx, struct wal_open_options *opt)
{
	int rc;

	DDB_POOL_SHOULD_CLOSE(ctx);
	DDB_WAL_SHOULD_CLOSE(ctx);

	if (opt->path == NULL || opt->path[0] == '\0') {
		ddb_error(ctx, "A VOS target path ([/db_path/]<pool-uuid>/(vos-N|rdb-pool)) is "
			       "required\n");
		return -DER_INVAL;
	}

	rc = dw_open(opt->path, opt->db_path, ctx, &ctx->dc_wal_mc);
	switch (rc) {
	case 0:
		ctx->dc_write_mode = opt->write_mode;
		ddb_printf(ctx, "WAL of '%s' opened (no replay)%s\n", opt->path,
			   opt->write_mode ? " in write mode" : "");
		break;
	case -DER_NOTAPPLICABLE:
		ddb_errorf(ctx, "'%s' is not a MD-on-SSD target: no WAL to open.\n", opt->path);
		break;
	case -DER_NONEXIST:
		ddb_errorf(ctx, "No meta/WAL blob found for '%s' in the system DB.\n", opt->path);
		break;
	case -DER_UNINIT:
		ddb_errorf(ctx,
			   "Invalid meta or WAL header for '%s' (bad magic). The header may be "
			   "repaired with 'wal_repair_hdr' (not available yet).\n",
			   opt->path);
		break;
	case -DER_DF_INCOMPT:
		ddb_errorf(
		    ctx,
		    "Invalid meta or WAL header for '%s' (unsupported version). The header may be "
		    "repaired with 'wal_repair_hdr' (not available yet).\n",
		    opt->path);
		break;
	case -DER_CSUM:
		ddb_errorf(ctx,
			   "Invalid meta or WAL header for '%s' (bad checksum). The header may be "
			   "repaired with 'wal_repair_hdr' (not available yet).\n",
			   opt->path);
		break;
	case -DER_DF_INVAL:
		ddb_errorf(
		    ctx,
		    "Inconsistent meta or WAL header for '%s' (details in the DAOS log). "
		    "The header may be repaired with 'wal_repair_hdr' (not available yet).\n",
		    opt->path);
		break;
	case -DER_NO_SERVICE:
		ddb_errorf(ctx,
			   "Failed to open the WAL of '%s': VOS could not be initialized (see the "
			   "DAOS log for details).\n",
			   opt->path);
		break;
	case -DER_ALREADY:
		/* dwa_can_proceed() already reported the SPDK re-initialization limitation */
		break;
	default:
		ddb_errorf(ctx, "Failed to open the WAL of '%s': " DF_RC "\n", opt->path,
			   DP_RC(rc));
		break;
	}

	return rc;
}

int
ddb_run_wal_close(struct ddb_ctx *ctx)
{
	int rc;

	DDB_WAL_SHOULD_OPEN(ctx);

	rc                 = dw_close(ctx->dc_wal_mc);
	ctx->dc_wal_mc     = NULL;
	ctx->dc_write_mode = false;
	if (rc)
		ddb_errorf(ctx, "Failed to close the WAL session: " DF_RC "\n", DP_RC(rc));

	return rc;
}

int
ddb_run_wal_dump_hdr(struct ddb_ctx *ctx)
{
	struct ddb_wal_hdr hdr;

	DDB_WAL_SHOULD_OPEN(ctx);

	dw_hdr_get(ctx->dc_wal_mc, &hdr);
	ddb_print_wal_hdr(ctx, &hdr);

	return 0;
}
