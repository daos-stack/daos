/**
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of vos/tests/
 *
 * vos/tests/vts_io.c
 *
 * Author: Vishwanath Venkatesan <vishwanath.venaktesan@intel.com>
 */
#ifndef VOS_STANDALONE
#error "VOS_STANDALONE required"
#endif

#define D_LOGFAC	DD_FAC(tests)

#include "vts_io.h"
#include <daos_api.h>
#include <daos/checksum.h>
#include <daos/object.h>
#include <daos_srv/srv_csum.h>
#include "vts_array.h"

#define NO_FLAGS	    (0)

/** epoch generator */
static daos_epoch_t		vts_epoch_gen;

static struct vts_counter	vts_cntr;
static uint64_t			update_akey_sv;
static uint64_t			update_akey_array;
static bool			vts_nest_iterators;

/**
 * Stores the last key and can be used for
 * punching or overwrite
 */
char		last_dkey[UPDATE_DKEY_SIZE];
char		last_akey[UPDATE_AKEY_SIZE];

struct io_test_flag {
	char			*tf_str;
	unsigned int		 tf_bits;
};

static struct io_test_flag io_test_flags[] = {
	{
		.tf_str		= "default",
		.tf_bits	= 0,
	},
	{
		.tf_str		= "ZC",
		.tf_bits	= TF_ZERO_COPY,
	},
	{
		.tf_str		= "extent",
		.tf_bits	= TF_REC_EXT,
	},
	{
		.tf_str		= "ZC + extent",
		.tf_bits	= TF_ZERO_COPY | TF_REC_EXT,
	},
	{
		.tf_str		= NULL,
	},
};

#define vts_key_gen_helper(dest, len, ukey, lkey, arg)					\
	do {										\
		if (is_daos_obj_type_set((arg)->otype, DAOS_OT_##ukey##_UINT64))	\
			dts_key_gen(dest, len, NULL);					\
		else									\
			dts_key_gen(dest, len, (arg)->lkey);				\
	} while (0)

void
vts_key_gen(char *dest, size_t len, bool is_dkey, struct io_test_args *arg)
{
	memset(dest, 0, len);
	if (is_dkey) {
		vts_key_gen_helper(dest, len, DKEY, dkey, arg);
	} else if (arg->ta_flags & TF_FIXED_AKEY) {
		if (is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64)) {
			if (arg->ta_flags & TF_REC_EXT) {
				memcpy(&dest[0], &update_akey_array,
				       sizeof(update_akey_array));
			} else {
				memcpy(&dest[0], &update_akey_sv,
				       sizeof(update_akey_sv));
			}
		} else {
			if (arg->ta_flags & TF_REC_EXT)
				strcpy(&dest[0], UPDATE_AKEY_ARRAY);
			else
				strcpy(&dest[0], UPDATE_AKEY_SV);
		}
	} else {
		vts_key_gen_helper(dest, len, AKEY, akey, arg);
	}

}

void
set_iov(d_iov_t *iov, char *buf, int int_flag)
{
	if (int_flag)
		d_iov_set(iov, buf, sizeof(uint64_t));
	else
		d_iov_set(iov, buf, strlen(buf));
}

daos_epoch_t
gen_rand_epoch(void)
{
	vts_epoch_gen += rand() % 100;
	return vts_epoch_gen;
}

daos_unit_oid_t
gen_oid(enum daos_otype_t type)
{
	vts_cntr.cn_oids++;
	return dts_unit_oid_gen(type, 0);
}

static uint32_t	oid_seed;
static uint64_t	oid_count;

void
reset_oid_stable(uint32_t seed)
{
	oid_seed = seed;
	oid_count = 0;
}

daos_unit_oid_t
gen_oid_stable(enum daos_otype_t type)
{
	daos_unit_oid_t	uoid = {0};
	uint64_t	hdr;

	hdr = oid_seed;
	oid_seed += 2441; /* prime */
	hdr <<= 32;

	uoid.id_pub.lo = oid_count;
	oid_count += 66179; /* prime */
	uoid.id_pub.lo |= hdr;
	daos_obj_set_oid(&uoid.id_pub, type, OR_RP_3, 1, oid_seed);
	oid_count += 1171; /* prime */

	vts_cntr.cn_oids++;
	return uoid;
}

void
inc_cntr(unsigned long op_flags)
{
	if (op_flags & (TF_OVERWRITE | TF_PUNCH)) {
		vts_cntr.cn_punch++;
	} else {
		vts_cntr.cn_dkeys++;
		if (op_flags & TF_FIXED_AKEY)
			vts_cntr.cn_fa_dkeys++;
	}
}

static enum daos_otype_t init_type;
static int init_num_keys;

static void
test_args_init(struct io_test_args *args, uint64_t scm_sz, uint64_t meta_sz, uint64_t data_sz,
	       unsigned int flags)
{
	int	rc;

	memset(args, 0, sizeof(*args));
	memset(&vts_cntr, 0, sizeof(vts_cntr));

	vts_epoch_gen = d_hlc_get();

	rc = vts_ctx_init(&args->ctx, scm_sz, meta_sz, data_sz, flags);
	if (rc != 0)
		print_error("rc = "DF_RC"\n", DP_RC(rc));
	assert_rc_equal(rc, 0);
	args->oid = gen_oid(init_type);
	args->otype = init_type;
	args->dkey = UPDATE_DKEY;
	args->akey = UPDATE_AKEY;
	args->akey_size = UPDATE_AKEY_SIZE;
	args->dkey_size = UPDATE_DKEY_SIZE;
	if (is_daos_obj_type_set(init_type, DAOS_OT_AKEY_UINT64)) {
		dts_key_gen((char *)&update_akey_sv,
			    sizeof(update_akey_sv), NULL);
		dts_key_gen((char *)&update_akey_array,
			    sizeof(update_akey_array), NULL);
		args->akey = NULL;
		args->akey_size = sizeof(uint64_t);
	}
	if (is_daos_obj_type_set(init_type, DAOS_OT_DKEY_UINT64)) {
		args->dkey = NULL;
		args->dkey_size = sizeof(uint64_t);
	}
	snprintf(args->fname, VTS_BUF_SIZE, "%s/vpool.test_%x",
		 vos_path, init_type);


}

void
test_args_reset(struct io_test_args *args, uint64_t scm_sz, uint64_t meta_sz, uint64_t data_sz,
		unsigned int flags)
{
	vts_ctx_fini(&args->ctx);
	test_args_init(args, scm_sz, meta_sz, data_sz, flags);
}

static struct io_test_args	test_args;
bool				g_force_checksum;
bool				g_force_no_zero_copy;

int
setup_io(void **state)
{
	struct vos_ts_table	*table;

	srand(time(NULL));
	test_args_init(&test_args, VPOOL_SIZE, 0, VPOOL_SIZE, 0);

	table = vos_ts_table_get(true);
	if (table == NULL)
		return -1;

	*state = &test_args;
	return 0;
}

int
teardown_io(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_ts_table	*table = vos_ts_table_get(true);
	int			 rc;

	if (table) {
		vos_ts_table_free(&table, NULL);
		rc = vos_ts_table_alloc(&table, NULL);
		if (rc != 0) {
			printf("Fatal error, table couldn't be reallocated\n");
			exit(rc);
		}
		vos_ts_table_set(table);
	}

	if (arg == NULL) {
		print_message("state not set, likely due to group-setup"
			      " issue\n");
		return 0;
	}

	assert_ptr_equal(arg, &test_args);
	vts_ctx_fini(&arg->ctx);
	return 0;
}

static int
io_recx_iterate(struct io_test_args *arg, vos_iter_param_t *param,
		daos_key_t *akey, int akey_id, int *recs, bool print_ent)
{
	daos_handle_t	ih = DAOS_HDL_INVAL;
	char		fetch_buf[8192];
	d_iov_t	iov_out;
	int		itype;
	int		nr = 0;
	int		rc;

	param->ip_akey = *akey;
	if (arg->ta_flags & TF_REC_EXT)
		itype = VOS_ITER_RECX;
	else
		itype = VOS_ITER_SINGLE;

	rc = vos_iter_prepare(itype, param, &ih, NULL);
	if (rc != 0) {
		if (rc == -DER_NONEXIST)
			rc = 0;
		else
			print_error("Failed to create recx iterator: "DF_RC"\n",
				DP_RC(rc));
		return rc;
	}

	rc = vos_iter_probe(ih, NULL);
	if (rc != 0 && rc != -DER_NONEXIST) {
		print_error("Failed to set iterator cursor: "DF_RC"\n",
			DP_RC(rc));
		goto out;
	}

	/* 8k fetch_buf is large enough to hold largest recx */
	d_iov_set(&iov_out, fetch_buf, sizeof(fetch_buf));

	while (rc == 0) {
		vos_iter_entry_t  ent;

		memset(&ent, 0, sizeof(ent));
		rc = vos_iter_fetch(ih, &ent, NULL);
		if (rc != 0) {
			print_error("Failed to fetch recx: "DF_RC"\n",
				    DP_RC(rc));
			goto out;
		}

		rc = vos_iter_copy(ih, &ent, &iov_out);
		if (rc != 0) {
			print_error("Failed to copy recx: "DF_RC"\n",
				    DP_RC(rc));
			goto out;
		}

		nr++;
		if (print_ent) {
			if (nr == 1) {
				char *buf = param->ip_akey.iov_buf;

				if (is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64))
					D_PRINT("akey[%d]: "DF_U64"\n", akey_id,
						*(uint64_t *)buf);
				else
					D_PRINT("akey[%d]: %s\n", akey_id, buf);
			}

			D_PRINT("\trecx %u : %s\n",
				(unsigned int)ent.ie_recx.rx_idx,
				bio_iov2req_buf(&ent.ie_biov) == NULL ?
				"[NULL]" :
				(char *)bio_iov2req_buf(&ent.ie_biov));
			D_PRINT("\tepoch: "DF_U64"\n", ent.ie_epoch);
		}

		rc = vos_iter_next(ih, NULL);
		if (rc != 0 && rc != -DER_NONEXIST) {
			print_error("Failed to move cursor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}
	}
	rc = 0;
out:
	vos_iter_finish(ih);
	*recs += nr;
	return rc;
}

static int
io_akey_iterate(struct io_test_args *arg, vos_iter_param_t *param,
		daos_key_t *dkey, int dkey_id, int *akeys, int *recs,
		bool print_ent)
{
	daos_handle_t   ih = DAOS_HDL_INVAL;
	int		nr = 0;
	int		rc;

	param->ip_dkey = *dkey;
	rc = vos_iter_prepare(VOS_ITER_AKEY, param, &ih, NULL);
	if (rc != 0) {
		print_error("Failed to create akey iterator: "DF_RC"\n",
			DP_RC(rc));
		goto out;
	}

	rc = vos_iter_probe(ih, NULL);
	if (rc == -DER_NONEXIST) {
		rc = 0;
		goto out;
	}
	if (rc != 0) {
		print_error("Failed to set iterator cursor: "DF_RC"\n",
			DP_RC(rc));
		goto out;
	}

	while (rc == 0) {
		vos_iter_entry_t  ent;

		rc = vos_iter_fetch(ih, &ent, NULL);
		if (rc != 0) {
			print_error("Failed to fetch akey: "DF_RC"\n",
				    DP_RC(rc));
			goto out;
		}

		if (print_ent && nr == 0) {
			char *buf = param->ip_dkey.iov_buf;

			if (is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64))
				D_PRINT("dkey[%d]: "DF_U64"\n", dkey_id,
					*(uint64_t *)buf);
			else
				D_PRINT("dkey[%d]: %s\n", dkey_id, buf);
		}

		if (vts_nest_iterators)
			param->ip_ih = ih;
		rc = io_recx_iterate(arg, param, &ent.ie_key, nr,
				     recs, print_ent);

		nr++;

		rc = vos_iter_next(ih, NULL);
		if (rc != 0 && rc != -DER_NONEXIST) {
			print_error("Failed to move cursor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}
	}
	rc = 0;
out:
	vos_iter_finish(ih);
	*akeys += nr;
	return rc;
}

static int
io_obj_iter_test(struct io_test_args *arg, daos_epoch_range_t *epr,
		 vos_it_epc_expr_t expr,
		 int *num_dkeys, int *num_akeys, int *num_recs,
		 bool print_ent)
{
	char			buf[UPDATE_AKEY_SIZE];
	daos_key_t              saved_dkey = {0};
	char                    dkey_buf[UPDATE_DKEY_SIZE];
	vos_iter_param_t	param;
	daos_handle_t		ih;
	bool			iter_fa;
	int			nr = 0;
	int			akeys = 0;
	int			recs = 0;
	int			rc;

	iter_fa = (arg->ta_flags & TF_FIXED_AKEY);

	memset(&param, 0, sizeof(param));
	param.ip_hdl		= arg->ctx.tc_co_hdl;
	param.ip_oid		= arg->oid;
	param.ip_epr		= *epr;
	param.ip_epc_expr	= expr;

	if (iter_fa) {
		vts_key_gen(buf, UPDATE_AKEY_SIZE, false, arg);
		set_iov(&param.ip_akey, &buf[0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	}

	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &ih, NULL);
	if (rc != 0) {
		print_error("Failed to prepare d-key iterator\n");
		return rc;
	}

	rc = vos_iter_probe(ih, NULL);
	if (rc != 0 && rc != -DER_NONEXIST) {
		print_error("Failed to set iterator cursor: %d\n",
			    rc);
		goto out;
	}

	while (rc == 0) {
		vos_iter_entry_t	ent;
		daos_anchor_t		anchor;

		rc = vos_iter_fetch(ih, &ent, NULL);
		if (rc == -DER_NONEXIST) {
			print_message("Finishing d-key iteration\n");
			break;
		}

		if (rc != 0) {
			print_error("Failed to fetch dkey: "DF_RC"\n",
				    DP_RC(rc));
			goto out;
		}

		if (vts_nest_iterators)
			param.ip_ih = ih;
		rc = io_akey_iterate(arg, &param, &ent.ie_key, nr,
				     &akeys, &recs, print_ent);
		if (rc != 0)
			goto out;

		nr++;

		if ((arg->ta_flags & TF_IT_SET_ANCHOR)) {
			if (nr == 2) {
				/** Save the old key for later use */
				assert_true(ent.ie_key.iov_len <= sizeof(dkey_buf));
				memcpy(dkey_buf, ent.ie_key.iov_buf, ent.ie_key.iov_len);
				d_iov_set(&saved_dkey, dkey_buf, ent.ie_key.iov_len);
			} else if (nr == 10) {
				/** Manually set the anchor back to the saved key */
				rc = vos_obj_key2anchor(arg->ctx.tc_co_hdl, arg->oid, &saved_dkey,
							NULL, &anchor);
				assert_rc_equal(rc, 0);
				goto probe_from_anchor;
			} else if (nr == 11) {
				printf(DF_KEY " expected to be " DF_KEY "\n", DP_KEY(&saved_dkey),
				       DP_KEY(&ent.ie_key));
				assert_memory_equal(saved_dkey.iov_buf, ent.ie_key.iov_buf,
						    ent.ie_key.iov_len);
			}
		}

		rc = vos_iter_next(ih, NULL);
		if (rc == -DER_NONEXIST) {
			print_message("Finishing d-key iteration\n");
			break;
		}

		if (rc != 0) {
			print_error("Failed to move cursor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		if (!(arg->ta_flags & TF_IT_ANCHOR))
			continue;

		rc = vos_iter_fetch(ih, &ent, &anchor);
		if (rc != 0) {
			assert_true(rc != -DER_NONEXIST);
			print_error("Failed to fetch anchor: %d\n",
				    rc);
			goto out;
		}

probe_from_anchor:
		rc = vos_iter_probe(ih, &anchor);
		if (rc != 0) {
			assert_true(rc != -DER_NONEXIST);
			print_error("Failed to probe anchor: %d\n",
				    rc);
			goto out;
		}
	}
	rc = 0;
 out:
	vos_iter_finish(ih);
	*num_dkeys = nr;
	*num_akeys = akeys;
	*num_recs  = recs;
	return rc;
}

static struct daos_csummer *
io_test_init_csummer()
{
	enum DAOS_HASH_TYPE  type       = HASH_TYPE_CRC16;
	size_t               chunk_size = 1 << 12;
	struct daos_csummer *csummer    = NULL;

	assert_success(daos_csummer_init_with_type(&csummer, type, chunk_size, 0));

	return csummer;

}

static int
io_test_add_csums(daos_iod_t *iod, d_sg_list_t *sgl,
		  struct daos_csummer **p_csummer,
		  struct dcs_iod_csums **p_iod_csums)
{
	int rc = 0;

	*p_csummer = io_test_init_csummer();
	rc = daos_csummer_calc_iods(*p_csummer, sgl, iod, NULL, 1, false,
				    NULL, 0, p_iod_csums);
	if (rc)
		daos_csummer_destroy(p_csummer);
	return rc;
}

int
io_test_obj_update(struct io_test_args *arg, daos_epoch_t epoch, uint64_t flags,
		   daos_key_t *dkey, daos_iod_t *iod, d_sg_list_t *sgl,
		   struct dtx_handle *dth, bool verbose)
{
	struct bio_sglist	*bsgl;
	struct dcs_iod_csums	*iod_csums = NULL;
	struct daos_csummer	*csummer = NULL;
	d_iov_t			*srv_iov;
	daos_epoch_range_t	 epr = {arg->epr_lo, epoch};
	daos_handle_t		 ioh;
	bool			 use_checksums;
	int			 rc = 0;

	use_checksums = arg->ta_flags & TF_USE_CSUMS || g_force_checksum;

	if (arg->ta_flags & TF_DELETE) {
		rc = vos_obj_array_remove(arg->ctx.tc_co_hdl, arg->oid, &epr,
					  dkey, &iod->iod_name,
					  &iod->iod_recxs[0]);
		return rc;
	}
	if (use_checksums && iod->iod_size > 0) {
		rc = io_test_add_csums(iod, sgl, &csummer, &iod_csums);
		if (rc != 0)
			return rc;
	}

	if (!(arg->ta_flags & TF_ZERO_COPY)) {
		rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, epoch, 0,
				    flags, dkey, 1, iod, iod_csums, sgl);
		if (rc != 0 && verbose)
			print_error("Failed to update: "DF_RC"\n", DP_RC(rc));
		goto end;
	}
	/* Punch can't be zero copy */
	assert_true(iod->iod_size > 0);

	rc = vos_update_begin(arg->ctx.tc_co_hdl, arg->oid, epoch, flags, dkey,
			      1, iod, iod_csums, 0, &ioh, dth);
	if (rc != 0) {
		if (verbose && rc != -DER_INPROGRESS)
			print_error("Failed to prepare ZC update: "DF_RC"\n",
				DP_RC(rc));
		goto end;
	}

	srv_iov = &sgl->sg_iovs[0];
	rc = bio_iod_prep(vos_ioh2desc(ioh), BIO_CHK_TYPE_IO, NULL, 0);
	if (rc)
		goto end;

	bsgl = vos_iod_sgl_at(ioh, 0);
	assert_true(bsgl != NULL);

	rc = bio_iod_copy(vos_ioh2desc(ioh), sgl, 1);
	assert_rc_equal(rc, 0);
	/*
	for (i = off = 0; i < bsgl->bs_nr_out; i++) {
		biov = &bsgl->bs_iovs[i];
		pmemobj_memcpy_persist(bio_iov2req_buf(biov),
				       srv_iov->iov_buf + off,
				       bio_iov2req_len(biov));
		off += bio_iov2req_len(biov);
	}
	*/
	assert_true(srv_iov->iov_len == sgl->sg_iovs[0].iov_len);

	rc = bio_iod_post(vos_ioh2desc(ioh), rc);
end:
	if (rc == 0 && (arg->ta_flags & TF_ZERO_COPY))
		rc = vos_update_end(ioh, 0, dkey, rc, NULL, dth);
	if (rc != 0 && verbose && rc != -DER_INPROGRESS &&
		(arg->ta_flags & TF_ZERO_COPY))
		print_error("Failed to submit ZC update: "DF_RC"\n", DP_RC(rc));
	if (use_checksums && iod->iod_size > 0) {
		daos_csummer_free_ic(csummer, &iod_csums);
		daos_csummer_destroy(&csummer);
	}

	return rc;
}

static int
io_test_vos_obj_fetch(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch, uint64_t flags,
		      daos_key_t *dkey,  daos_iod_t *iod, d_sg_list_t *sgl, bool use_checksums)
{
	daos_handle_t	 ioh;
	struct bio_desc *biod;
	int		 rc;

	rc = vos_fetch_begin(coh, oid, epoch, dkey, 1, iod, flags, NULL, &ioh, NULL);
	assert_success(rc);

	biod = vos_ioh2desc(ioh);
	rc = bio_iod_prep(biod, BIO_CHK_TYPE_IO, NULL, CRT_BULK_RW);
	assert_success(rc);

	biod = vos_ioh2desc(ioh);
	rc = bio_iod_copy(biod, sgl, 1);
	assert_success(rc);

	if (use_checksums) {
		struct dcs_ci_list	*csum_infos = vos_ioh2ci(ioh);
		struct dcs_iod_csums	*iod_csums = NULL;
		struct daos_csummer	*csummer;
		daos_iom_t		*maps = NULL;

		csummer = io_test_init_csummer();

		rc = daos_csummer_alloc_iods_csums(csummer, iod, 1, false, NULL, &iod_csums);

		if (rc < DER_SUCCESS) {
			daos_csummer_destroy(&csummer);
			fail_msg("daos_csummer_alloc_iods_csums failed. "DF_RC"\n", DP_RC(rc));
		}

		rc = ds_csum_add2iod(iod, csummer, bio_iod_sgl(biod, 0),
				     csum_infos, NULL, iod_csums);
		if (rc != DER_SUCCESS) {
			daos_csummer_free_ic(csummer, &iod_csums);
			daos_csummer_destroy(&csummer);
			fail_msg("ds_csum_add2iod failed. "DF_RC"\n", DP_RC(rc));
		}


		rc = ds_iom_create(biod, iod, 1, 0, &maps);
		if (rc != DER_SUCCESS) {
			daos_csummer_free_ic(csummer, &iod_csums);
			daos_csummer_destroy(&csummer);
			fail_msg("ds_iom_create failed. "DF_RC"\n", DP_RC(rc));
		}

		rc = daos_csummer_verify_iod(csummer, iod, sgl, iod_csums, NULL, -1, maps);
		if (rc != DER_SUCCESS)
			print_error("ds_csum_add2iod failed. "DF_RC"\n", DP_RC(rc));

		daos_csummer_free_ic(csummer, &iod_csums);
		daos_csummer_destroy(&csummer);
		ds_iom_free(&maps, 1);
	}

	rc = bio_iod_post(biod, rc);
	assert_success(rc);

	rc = vos_fetch_end(ioh, NULL, rc);
	assert_success(rc);
	return rc;
}

int
io_test_obj_fetch(struct io_test_args *arg, daos_epoch_t epoch, uint64_t flags,
		  daos_key_t *dkey, daos_iod_t *iod, d_sg_list_t *sgl,
		  bool verbose)
{
	struct bio_sglist	*bsgl;
	struct bio_iov		*biov;
	d_iov_t			*dst_iov;
	daos_handle_t		 ioh;
	unsigned int		 off;
	int			 i;
	int			 rc;
	bool			 use_checksums;

	use_checksums = arg->ta_flags & TF_USE_CSUMS || g_force_checksum;

	if (!(arg->ta_flags & TF_ZERO_COPY) || g_force_no_zero_copy) {
		rc = io_test_vos_obj_fetch(arg->ctx.tc_co_hdl, arg->oid, epoch, flags,
					   dkey, iod, sgl, use_checksums);
		if (rc != 0 && verbose)
			print_error("Failed to fetch: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, epoch, dkey,
			     1, iod, flags, NULL, &ioh, NULL);
	if (rc != 0) {
		if (verbose && rc != -DER_INPROGRESS)
			print_error("Failed to prepare ZC update: "DF_RC"\n",
				DP_RC(rc));
		return rc;
	}

	dst_iov = &sgl->sg_iovs[0];
	rc = bio_iod_prep(vos_ioh2desc(ioh), BIO_CHK_TYPE_IO, NULL, 0);
	if (rc)
		goto end;

	bsgl = vos_iod_sgl_at(ioh, 0);
	assert_true(bsgl != NULL);

	for (i = off = 0; i < bsgl->bs_nr_out; i++) {
		biov = &bsgl->bs_iovs[i];
		if (!bio_addr_is_hole(&biov->bi_addr))
			memcpy(dst_iov->iov_buf + off, bio_iov2req_buf(biov),
			       bio_iov2req_len(biov));
		off += bio_iov2req_len(biov);
	}
	dst_iov->iov_len = off;
	assert_true(dst_iov->iov_buf_len >= dst_iov->iov_len);

	rc = bio_iod_post(vos_ioh2desc(ioh), 0);
end:
	rc = vos_fetch_end(ioh, NULL, rc);
	if (((flags & VOS_COND_FETCH_MASK) && rc == -DER_NONEXIST) ||
	    rc == -DER_INPROGRESS)
		goto skip;
	if (rc != 0 && verbose)
		print_error("Failed to submit ZC update: "DF_RC"\n", DP_RC(rc));
skip:
	return rc;
}

static int
io_update_and_fetch_dkey(struct io_test_args *arg, daos_epoch_t update_epoch,
			 daos_epoch_t fetch_epoch)
{
	int			rc = 0;
	d_iov_t			val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			update_buf[UPDATE_BUF_SIZE];
	char			fetch_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	unsigned int		recx_size;
	unsigned int		recx_nr;

	/* Setup */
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

	if (!(arg->ta_flags & TF_PUNCH)) {
		if (arg->ta_flags & TF_OVERWRITE) {
			memcpy(dkey_buf, last_dkey, arg->dkey_size);
			memcpy(akey_buf, last_akey, arg->akey_size);
		} else {
			vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
			memcpy(last_dkey, dkey_buf, arg->dkey_size);

			vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
			memcpy(last_akey, akey_buf, arg->akey_size);
		}

		set_iov(&dkey, &dkey_buf[0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		set_iov(&akey, &akey_buf[0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

		dts_buf_render(update_buf, UPDATE_BUF_SIZE);
		d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);
		iod.iod_size = recx_size;
		rex.rx_nr    = recx_nr;
	} else {
		set_iov(&dkey, &last_dkey[0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
		set_iov(&akey, &last_akey[0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

		memset(update_buf, 0, UPDATE_BUF_SIZE);
		d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);
		rex.rx_nr    = recx_nr;
		iod.iod_size = 0;
	}

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	rex.rx_idx	= hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));

	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;

	/* Act */
	rc = io_test_obj_update(arg, update_epoch, 0, &dkey, &iod, &sgl,
				NULL, true);
	if (rc)
		goto exit;

	/* Changes */
	inc_cntr(arg->ta_flags);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &fetch_buf[0], UPDATE_BUF_SIZE);

	iod.iod_size = DAOS_REC_ANY;

	/* Act again */
	rc = io_test_obj_fetch(arg, fetch_epoch, 0, &dkey, &iod, &sgl, true);
	if (rc)
		goto exit;

	/* Verify */
	if (arg->ta_flags & TF_REC_EXT)
		assert_int_equal(iod.iod_size, UPDATE_REC_SIZE);
	else
		assert_int_equal(iod.iod_size, UPDATE_BUF_SIZE);
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

exit:
	return rc;
}

static inline int
hold_obj(struct vos_container *cont, daos_unit_oid_t oid, daos_epoch_range_t *epr,
	 daos_epoch_t bound, uint64_t flags, uint32_t intent, struct vos_object **obj_p,
	 struct vos_ts_set *ts_set, struct umem_instance *umm)
{
	int rc;

	rc = vos_obj_hold(cont, oid, epr, bound, flags, intent, obj_p, ts_set);
	if (rc)
		return rc;

	if (flags & VOS_OBJ_CREATE) {
		assert_ptr_not_equal(*obj_p, NULL);

		if (umm != NULL) {
			rc = umem_tx_begin(umm, NULL);
			assert_rc_equal(rc, 0);
		}

		rc = vos_obj_incarnate(*obj_p, epr, bound, flags, intent, ts_set);

		if (umm != NULL)
			rc = umem_tx_end(umm, rc);
	}

	return rc;
}

static inline int
hold_objects(struct vos_object **objs, daos_handle_t *coh, daos_unit_oid_t *oid,
	     int start, int end, bool no_create, int exp_rc)
{
	int			i = 0, rc = 0;
	daos_epoch_range_t	epr = {0, 1};
	uint64_t		hold_flags;

	hold_flags = no_create ? 0 : VOS_OBJ_CREATE;
	hold_flags |= VOS_OBJ_VISIBLE;
	for (i = start; i < end; i++) {
		rc = hold_obj(vos_hdl2cont(*coh), *oid, &epr, 0, hold_flags,
			      no_create ? DAOS_INTENT_DEFAULT : DAOS_INTENT_UPDATE,
			      &objs[i], 0, NULL);
		if (rc != exp_rc)
			return 1;
	}

	return 0;
}

static void
io_oi_test(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_obj_df	*obj[2];
	struct vos_container	*cont;
	daos_unit_oid_t		oid;
	int			rc = 0;

	oid = gen_oid(arg->otype);

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	assert_ptr_not_equal(cont, NULL);

	rc = umem_tx_begin(vos_cont2umm(cont), NULL);
	assert_rc_equal(rc, 0);

	rc = vos_oi_find_alloc(cont, oid, 1, true, &obj[0], NULL);
	assert_rc_equal(rc, 0);

	rc = vos_oi_find_alloc(cont, oid, 2, true, &obj[1], NULL);
	assert_rc_equal(rc, 0);

	rc = umem_tx_end(vos_cont2umm(cont), 0);
	assert_rc_equal(rc, 0);
}

static void
io_obj_cache_test(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_test_ctx	*ctx = &arg->ctx;
	struct daos_lru_cache	*occ = NULL;
	struct vos_object	*objs[20];
	struct umem_instance	*ummg;
	struct umem_instance	*umml;
	struct vos_object	*obj1, *obj2;
	daos_epoch_range_t	 epr = {0, 1};
	daos_unit_oid_t		 oids[2];
	char			*po_name;
	uuid_t			 pool_uuid;
	daos_handle_t		 l_poh, l_coh;
	struct daos_lru_cache   *old_cache;
	int			 i, rc;
	struct vos_tls          *tls;

	rc = vos_obj_cache_create(10, &occ);
	assert_rc_equal(rc, 0);

	tls             = vos_tls_get(true);
	old_cache       = tls->vtl_ocache;
	tls->vtl_ocache = occ;

	rc = vts_alloc_gen_fname(&po_name);
	assert_int_equal(rc, 0);

	uuid_generate_time_safe(pool_uuid);
	rc = vos_pool_create(po_name, pool_uuid, VPOOL_256M, 0 /* data_sz */, 0 /* meta_sz */,
			     0 /* flags */, 0 /* version */, &l_poh);
	assert_rc_equal(rc, 0);

	rc = vos_cont_create(l_poh, ctx->tc_co_uuid);
	assert_rc_equal(rc, 0);

	rc = vos_cont_open(l_poh, ctx->tc_co_uuid, &l_coh);
	assert_rc_equal(rc, 0);

	oids[0] = gen_oid(arg->otype);
	oids[1] = gen_oid(arg->otype);

	ummg = vos_cont2umm(vos_hdl2cont(ctx->tc_co_hdl));
	umml = vos_cont2umm(vos_hdl2cont(l_coh));

	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0,
		      VOS_OBJ_CREATE | VOS_OBJ_VISIBLE, DAOS_INTENT_UPDATE, &objs[0], 0, ummg);
	assert_rc_equal(rc, 0);

	/** Hold object for discard */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_DISCARD,
		      DAOS_INTENT_DISCARD, &obj1, 0, ummg);
	assert_rc_equal(rc, 0);
	/** Second discard should fail */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_DISCARD,
		      DAOS_INTENT_DISCARD, &obj2, 0, ummg);
	assert_rc_equal(rc, -DER_BUSY);
	/** Should prevent simultaneous aggregation */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_AGGREGATE,
		     DAOS_INTENT_PURGE, &obj2, 0, ummg);
	assert_rc_equal(rc, -DER_BUSY);
	/** Should prevent simultaneous hold for create as well */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0,
				   VOS_OBJ_CREATE | VOS_OBJ_VISIBLE, DAOS_INTENT_UPDATE, &obj2,
				   0, ummg);
	assert_rc_equal(rc, -DER_UPDATE_AGAIN);

	/** Need to be able to hold for read though or iteration won't work */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_VISIBLE,
		      DAOS_INTENT_DEFAULT, &obj2, 0, ummg);
	vos_obj_release(obj2, 0, false);
	vos_obj_release(obj1, VOS_OBJ_DISCARD, false);

	/** Hold object for aggregation */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_AGGREGATE,
		      DAOS_INTENT_PURGE, &obj1, 0, ummg);
	assert_rc_equal(rc, 0);
	/** Discard should fail */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_DISCARD,
		      DAOS_INTENT_DISCARD, &obj2, 0, ummg);
	assert_rc_equal(rc, -DER_BUSY);
	/** Second aggregation should fail */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_AGGREGATE,
		      DAOS_INTENT_PURGE, &obj2, 0, ummg);
	assert_rc_equal(rc, -DER_BUSY);
	/** Simultaneous create should work */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0,
		      VOS_OBJ_CREATE | VOS_OBJ_VISIBLE, DAOS_INTENT_UPDATE, &obj2, 0, ummg);
	assert_rc_equal(rc, 0);
	vos_obj_release(obj2, 0, false);

	/** Need to be able to hold for read though or iteration won't work */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_VISIBLE,
		      DAOS_INTENT_DEFAULT, &obj2, 0, ummg);
	vos_obj_release(obj2, 0, false);
	vos_obj_release(obj1, VOS_OBJ_AGGREGATE, false);

	/** Now that other one is done, this should work */
	rc = hold_obj(vos_hdl2cont(ctx->tc_co_hdl), oids[0], &epr, 0, VOS_OBJ_DISCARD,
		      DAOS_INTENT_DISCARD, &obj2, 0, ummg);
	assert_rc_equal(rc, 0);
	vos_obj_release(obj2, VOS_OBJ_DISCARD, false);

	vos_obj_release(objs[0], 0, false);

	rc = hold_obj(vos_hdl2cont(l_coh), oids[1], &epr, 0,
		      VOS_OBJ_CREATE | VOS_OBJ_VISIBLE, DAOS_INTENT_UPDATE, &objs[0], 0, umml);
	assert_rc_equal(rc, 0);
	vos_obj_release(objs[0], 0, false);

	rc = hold_objects(objs, &ctx->tc_co_hdl, &oids[0], 0, 10, true, 0);
	assert_int_equal(rc, 0);

	rc = hold_objects(objs, &ctx->tc_co_hdl, &oids[1], 10, 15, true, -DER_NONEXIST);
	assert_int_equal(rc, 0);

	rc = hold_objects(objs, &l_coh, &oids[1], 10, 15, true, 0);
	assert_int_equal(rc, 0);
	rc = hold_obj(vos_hdl2cont(l_coh), oids[1], &epr, 0, VOS_OBJ_VISIBLE,
		      DAOS_INTENT_DEFAULT, &objs[16], 0, NULL);
	assert_rc_equal(rc, 0);

	vos_obj_release(objs[16], 0, false);

	for (i = 0; i < 5; i++)
		vos_obj_release(objs[i], 0, false);
	for (i = 10; i < 15; i++)
		vos_obj_release(objs[i], 0, false);

	rc = hold_objects(objs, &l_coh, &oids[1], 15, 20, true, 0);
	assert_int_equal(rc, 0);

	for (i = 5; i < 10; i++)
		vos_obj_release(objs[i], 0, false);
	for (i = 15; i < 20; i++)
		vos_obj_release(objs[i], 0, false);

	rc = vos_cont_close(l_coh);
	assert_rc_equal(rc, 0);
	rc = vos_cont_destroy(l_poh, ctx->tc_co_uuid);
	assert_rc_equal(rc, 0);
	rc = vos_pool_close(l_poh);
	assert_rc_equal(rc, 0);
	rc = vos_pool_destroy(po_name, pool_uuid);
	assert_rc_equal(rc, 0);
	vos_obj_cache_destroy(occ);
	tls->vtl_ocache = old_cache;
	free(po_name);
}

static int
io_prepare_nested_dkey_iter(struct io_test_args *arg, daos_unit_oid_t oid, uint32_t flags,
			    daos_handle_t *parent_ih, daos_handle_t *dkey_ih)
{
	vos_iter_param_t param = {0};
	vos_iter_entry_t ent;
	int              rc;

	*parent_ih          = DAOS_HDL_INVAL;
	*dkey_ih            = DAOS_HDL_INVAL;
	param.ip_hdl        = arg->ctx.tc_co_hdl;
	param.ip_epr.epr_lo = 0;
	param.ip_epr.epr_hi = 1;

	rc = vos_iter_prepare(VOS_ITER_OBJ, &param, parent_ih, NULL);
	if (rc != 0)
		return rc;

	rc = vos_iter_probe(*parent_ih, NULL);
	while (rc == 0) {
		rc = vos_iter_fetch(*parent_ih, &ent, NULL);
		if (rc != 0)
			break;
		if (memcmp(&ent.ie_oid, &oid, sizeof(oid)) == 0)
			break;
		rc = vos_iter_next(*parent_ih, NULL);
	}

	if (rc == 0 && memcmp(&ent.ie_oid, &oid, sizeof(oid)) == 0) {
		param.ip_oid   = oid;
		param.ip_ih    = *parent_ih;
		param.ip_flags = flags;
		rc             = vos_iter_prepare(VOS_ITER_DKEY, &param, dkey_ih, NULL);
	}

	if (rc != 0) {
		vos_iter_finish(*parent_ih);
		*parent_ih = DAOS_HDL_INVAL;
	}

	return rc;
}

static void
io_obj_discard_agg_iter_test(void **state)
{
	struct io_test_args  *arg  = *state;
	struct vos_container *cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	struct vos_object    *obj;
	daos_unit_oid_t       oids[2];
	daos_epoch_range_t    epr       = {0, 1};
	daos_handle_t         direct_ih = DAOS_HDL_INVAL;
	daos_handle_t         parent_ih = DAOS_HDL_INVAL;
	daos_handle_t         nested_ih = DAOS_HDL_INVAL;
	vos_iter_param_t      param     = {0};
	int                   i, rc;

	for (i = 0; i < ARRAY_SIZE(oids); i++) {
		oids[i] = gen_oid(arg->otype);
		rc      = hold_obj(cont, oids[i], &epr, 0, VOS_OBJ_CREATE | VOS_OBJ_VISIBLE,
				   DAOS_INTENT_UPDATE, &obj, 0, vos_cont2umm(cont));
		assert_rc_equal(rc, 0);
		vos_obj_release(obj, 0, false);
	}

	param.ip_hdl   = arg->ctx.tc_co_hdl;
	param.ip_oid   = oids[0];
	param.ip_epr   = epr;
	param.ip_flags = VOS_IT_FOR_DISCARD;

	/* A direct discard iterator must exclude a nested aggregation iterator. */
	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &direct_ih, NULL);
	assert_rc_equal(rc, 0);
	rc = io_prepare_nested_dkey_iter(arg, oids[0], VOS_IT_FOR_AGG, &parent_ih, &nested_ih);
	assert_rc_equal(rc, -DER_BUSY);
	/* A failed nested preparation must not release the discard reservation. */
	rc = io_prepare_nested_dkey_iter(arg, oids[0], VOS_IT_FOR_AGG, &parent_ih, &nested_ih);
	assert_rc_equal(rc, -DER_BUSY);
	vos_iter_finish(direct_ih);

	/* Finishing the discard iterator releases the object for aggregation. */
	rc = io_prepare_nested_dkey_iter(arg, oids[0], VOS_IT_FOR_AGG, &parent_ih, &nested_ih);
	assert_rc_equal(rc, 0);
	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &direct_ih, NULL);
	assert_rc_equal(rc, -DER_BUSY);
	/* A failed direct preparation must not release the aggregation reservation. */
	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &direct_ih, NULL);
	assert_rc_equal(rc, -DER_BUSY);
	vos_iter_finish(nested_ih);
	vos_iter_finish(parent_ih);

	/* Finishing the aggregation iterator releases the object for discard. */
	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &direct_ih, NULL);
	assert_rc_equal(rc, 0);
	vos_iter_finish(direct_ih);

	/* Discard and aggregation on distinct objects remain independent. */
	rc = vos_iter_prepare(VOS_ITER_DKEY, &param, &direct_ih, NULL);
	assert_rc_equal(rc, 0);
	rc = io_prepare_nested_dkey_iter(arg, oids[1], VOS_IT_FOR_AGG, &parent_ih, &nested_ih);
	assert_rc_equal(rc, 0);
	vos_iter_finish(nested_ih);
	vos_iter_finish(parent_ih);
	vos_iter_finish(direct_ih);
}

static void
io_multiple_dkey_test(void **state, unsigned int flags)
{
	struct io_test_args	*arg = *state;
	int			 i;
	int			 rc = 0;
	daos_epoch_t		 epoch = gen_rand_epoch();

	arg->ta_flags = flags;
	for (i = 0; i < init_num_keys; i++) {
		rc = io_update_and_fetch_dkey(arg, epoch, epoch);
		assert_rc_equal(rc, 0);
	}
}

static void
io_multiple_dkey(void **state)
{
	int	i;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) multi-key update/fetch/verify (%s)\n",
			      i, io_test_flags[i].tf_str);
		io_multiple_dkey_test(state, io_test_flags[i].tf_bits);
	}
}

static void
io_idx_overwrite_test(void **state, unsigned int flags)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		 epoch = gen_rand_epoch();
	int			 rc = 0;

	arg->ta_flags = flags;
	rc = io_update_and_fetch_dkey(arg, epoch, epoch);
	assert_rc_equal(rc, 0);

	arg->ta_flags |= TF_OVERWRITE;
	rc = io_update_and_fetch_dkey(arg, epoch, epoch);
	assert_rc_equal(rc, 0);
}

static void
io_idx_overwrite(void **state)
{
	int	i;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) overwrite (%s)\n",
			      i, io_test_flags[i].tf_str);
		io_idx_overwrite_test(state, io_test_flags[i].tf_bits);
	}
}

static void
io_iter_test_base(struct io_test_args *args)
{
	daos_epoch_range_t	epr;
	int			rc = 0;
	int			nr;
	int			akeys;
	int			recs;

	epr.epr_lo = vts_epoch_gen + 10;
	epr.epr_hi = DAOS_EPOCH_MAX;

	rc = io_obj_iter_test(args, &epr, VOS_IT_EPC_GE,
			      &nr, &akeys, &recs, false);
	assert_true(rc == 0 || rc == -DER_NONEXIST);

	/**
	 * Check if enumerated keys is equal to the number of
	 * keys updated
	 */
	print_message("Enumerated: %d, total_keys: %lu.\n",
		      nr, vts_cntr.cn_dkeys);
	print_message("Enumerated akeys: %d\n", akeys);
	assert_int_equal(nr, vts_cntr.cn_dkeys + ((args->ta_flags & TF_IT_SET_ANCHOR) ? 9 : 0));
}

static void
io_iter_test(void **state)
{
	struct io_test_args	*arg = *state;

	arg->ta_flags = TF_REC_EXT;
	io_iter_test_base(arg);
}

static void
io_iter_test_with_anchor(void **state)
{
	struct io_test_args	*arg = *state;

	arg->ta_flags = TF_IT_ANCHOR | TF_REC_EXT;
	io_iter_test_base(arg);
}

static void
io_iter_test_key2anchor(void **state)
{
	struct io_test_args *arg = *state;

	arg->ta_flags = TF_IT_SET_ANCHOR | TF_REC_EXT;
	io_iter_test_base(arg);
}

#define RANGE_ITER_KEYS (10)

static int
io_obj_range_iter_test(struct io_test_args *args, vos_it_epc_expr_t expr)
{
	int			i;
	int			nr, rc;
	int			akeys, recs;
	daos_epoch_range_t	epr;

	test_args_reset(args, VPOOL_SIZE, 0, VPOOL_SIZE, 0);

	args->ta_flags = 0;
	epr.epr_lo = gen_rand_epoch();
	epr.epr_hi = epr.epr_lo + RANGE_ITER_KEYS * 2 - 1;
	print_message("Updates lo: "DF_U64", hi: "DF_U64"\n",
		      epr.epr_lo, (epr.epr_lo + (RANGE_ITER_KEYS * 4) - 1));
	if (expr == VOS_IT_EPC_RR)
		print_message("Enum range lo:"DF_U64", hi:"DF_U64"\n",
			      epr.epr_hi, epr.epr_lo);
	else
		print_message("Enum range lo:"DF_U64", hi:"DF_U64"\n",
			      epr.epr_lo, epr.epr_hi);

	for (i = 0; i < RANGE_ITER_KEYS * 4; i += 2) {

		args->ta_flags = 0;
		rc = io_update_and_fetch_dkey(args, epr.epr_lo + i,
					      epr.epr_lo + i);
		if (rc != 0)
			return rc;

		args->ta_flags |= TF_OVERWRITE;
		i += 2;
		rc = io_update_and_fetch_dkey(args, epr.epr_lo + i,
					      epr.epr_lo + i);
		if (rc != 0)
			return rc;
	}

	rc = io_obj_iter_test(args, &epr, expr,
			      &nr, &akeys, &recs, false);
	if (rc == -DER_NONEXIST)
		rc = 0;
	if (rc != 0)
		return rc;

	if (recs != RANGE_ITER_KEYS) {
		print_message("Enumerated records: %d, total_records: %d.\n",
			      recs, RANGE_ITER_KEYS);
		rc = -DER_IO_INVAL;
	}

	return rc;
}

static int
io_obj_recx_range_iteration(struct io_test_args *args, vos_it_epc_expr_t expr)
{
	int			i;
	int			nr, rc;
	int			akeys, recs;
	daos_epoch_range_t	epr;
	daos_epoch_t		epoch;
	int			total_in_range = 0;

	test_args_reset(args, VPOOL_SIZE, 0, VPOOL_SIZE, 0);

	args->ta_flags = 0;
	epoch = gen_rand_epoch();
	epr.epr_lo = epoch + RANGE_ITER_KEYS * 2 - 1;
	epr.epr_hi = epoch + RANGE_ITER_KEYS * 3 - 1;
	print_message("Updates lo: "DF_U64", hi: "DF_U64"\n",
		      epoch, (epoch + (RANGE_ITER_KEYS * 4) - 1));
	if (expr == VOS_IT_EPC_RR)
		print_message("Enum range lo:"DF_U64", hi:"DF_U64"\n",
			      epr.epr_hi, epr.epr_lo);
	else
		print_message("Enum range lo:"DF_U64", hi:"DF_U64"\n",
			      epr.epr_lo, epr.epr_hi);

	args->ta_flags |= TF_OVERWRITE;
	for (i = 1; i < RANGE_ITER_KEYS * 4; i++) {
		rc = io_update_and_fetch_dkey(args, epoch + i,
					      epoch + i);
		if (rc != 0)
			return rc;

		if ((epoch + i <= epr.epr_hi) &&
		    (epoch + i >= epr.epr_lo))
			total_in_range++;
	}

	rc = io_obj_iter_test(args, &epr, expr,
			      &nr, &akeys, &recs, false);
	if (rc == -DER_NONEXIST)
		rc = 0;
	if (rc != 0)
		return rc;

	if (recs != total_in_range) {
		print_message("Enumerated records: %d, total_records: %d.\n",
			      recs, total_in_range);
		rc = -DER_IO_INVAL;
	}
	return rc;
}

static void
io_obj_iter_test_base(void **state, vos_it_epc_expr_t direction)
{
	struct io_test_args	*args = *state;
	int			 rc;

	rc = io_obj_range_iter_test(args, direction);
	assert_rc_equal(rc, 0);
}

static void
io_obj_forward_iter_test(void **state)
{
	io_obj_iter_test_base(state, VOS_IT_EPC_RE);
}

static void
io_obj_reverse_iter_test(void **state)
{
	io_obj_iter_test_base(state, VOS_IT_EPC_RR);
}

static void
io_obj_recx_iter_test(void **state, vos_it_epc_expr_t direction)
{
	struct io_test_args	*args = *state;
	int			 rc;

	rc = io_obj_recx_range_iteration(args, direction);
	assert_rc_equal(rc, 0);
}

static void
io_obj_forward_recx_iter_test(void **state)
{
	io_obj_recx_iter_test(state, VOS_IT_EPC_RE);
}

static void
io_obj_reverse_recx_iter_test(void **state)
{
	io_obj_recx_iter_test(state, VOS_IT_EPC_RR);
}

union entry_info {
	daos_unit_oid_t	oid;
	daos_key_t	key;
};

enum {
	FILTER_LEVEL,
	PRE_LEVEL,
	POST_LEVEL,
	NUM_LEVELS,
};

struct iter_info {
	/* Single iteration checking */
	union {
		daos_unit_oid_t	oid;
		daos_key_t	key;
	};
	/* Counts */
	struct {
		int	calls;
		int	aborts;
		int	skips;
		int	yields;
	};
	/* Config */
	struct {
		int	abort_iter;
		int	skip_iter;
	};
};

struct all_info {
	struct iter_info	obj[NUM_LEVELS];
	struct iter_info	dkey[NUM_LEVELS];
	struct iter_info	akey[NUM_LEVELS];
	struct iter_info	value[NUM_LEVELS];
};

#define ITER_OBJ_NR 10
#define ITER_DKEY_NR 10
#define ITER_EV_NR 10
#define ITER_SV_NR 10

static int
key_compare(const daos_key_t *key1, const daos_key_t *key2)
{
	if (key1->iov_len != key2->iov_len)
		return 1;

	return memcmp(key1->iov_buf, key2->iov_buf, key1->iov_len);
}

static void
handle_cb(vos_iter_type_t type, const union entry_info *entry, struct all_info *info, int level,
	  unsigned int *acts)
{
	struct iter_info	*type_info = NULL;
	int			 current;

	switch (type) {
	case VOS_ITER_OBJ:
		type_info = &info->obj[0];
		assert(daos_unit_oid_compare(type_info[level].oid, entry->oid));
		type_info[level].oid = entry->oid;
		break;
	case VOS_ITER_DKEY:
		type_info = &info->dkey[0];
		assert(key_compare(&type_info[level].key, &entry->key));
		type_info[level].key = entry->key;
		break;
	case VOS_ITER_AKEY:
		type_info = &info->akey[0];
		assert(key_compare(&type_info[level].key, &entry->key));
		type_info[level].key = entry->key;
		break;
	case VOS_ITER_SINGLE:
	case VOS_ITER_RECX:
		type_info = &info->value[0];
		break;
	default:
		D_ASSERT(0);
		break;
	}

	D_ASSERT(type_info != NULL);

	*acts = 0;
	current = ++type_info[level].calls;
	if ((current % 2) == 0) {
		*acts |= VOS_ITER_CB_YIELD;
		type_info[level].yields++;
	}
	if (current == type_info[level].skip_iter) {
		type_info[level].skips++;
		*acts |= VOS_ITER_CB_SKIP;
	} else if (current == type_info[level].abort_iter) {
		type_info[level].aborts++;
		*acts |= VOS_ITER_CB_ABORT;
	}
}

static int
iter_filter_cb(daos_handle_t ih, vos_iter_desc_t *desc, void *cb_arg, unsigned int *acts)
{
	struct all_info	*info = cb_arg;

	handle_cb(desc->id_type, (union entry_info *)desc, info, 0, acts);
	return 0;
}

static int
iter_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct all_info	*info = cb_arg;

	handle_cb(type, (union entry_info *)&entry->ie_key, info, 1, acts);
	return 0;
}

static int
iter_post_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
	     vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct all_info	*info = cb_arg;

	handle_cb(type, (union entry_info *)&entry->ie_key, info, 2, acts);
	return 0;
}

#define PRINT_TYPE(name, field, level)					\
	do {								\
		D_PRINT(" " #name "\n");				\
		D_PRINT("  calls:  %10d\n", info.field[level].calls);	\
		D_PRINT("  skips:  %10d\n", info.field[level].skips);	\
		D_PRINT("  aborts: %10d\n", info.field[level].aborts);	\
		D_PRINT("  yields: %10d\n", info.field[level].yields);	\
	} while (0)

static void
gen_io(struct io_test_args *arg, int obj_nr, int dkey_nr, int sv_nr, int ev_nr, daos_epoch_t *epoch)
{
	int			oidx, didx, aidx, rc;
	d_iov_t			val_iov;
	daos_key_t		dkey;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			update_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));

	dts_buf_render(update_buf, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);
	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;
	iod.iod_size	= val_iov.iov_len;

	rex.rx_nr	= 1;

	iod.iod_nr	= 1;
	iod.iod_type	= DAOS_IOD_ARRAY;


	for (oidx = 0; oidx < obj_nr; oidx++) {
		arg->oid = gen_oid(arg->otype);
		for (didx = 0; didx < dkey_nr; didx++) {
			vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
			set_iov(&dkey, &dkey_buf[0],
				is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
			rex.rx_idx	= hash_key(&dkey,
				is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
			iod.iod_type	= DAOS_IOD_SINGLE;
			for (aidx = 0; aidx < sv_nr; aidx++) {
				vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
				set_iov(&iod.iod_name, &akey_buf[0],
					is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
				rc = io_test_obj_update(arg, (*epoch)++, 0, &dkey, &iod, &sgl,
							NULL, true);
				assert_rc_equal(rc, 0);
			}
			iod.iod_recxs	= &rex;
			iod.iod_type	= DAOS_IOD_ARRAY;
			for (aidx = 0; aidx < ev_nr; aidx++) {
				vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
				set_iov(&iod.iod_name, &akey_buf[0],
					is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
				rc = io_test_obj_update(arg, (*epoch)++, 0, &dkey, &iod, &sgl,
							NULL, true);
				assert_rc_equal(rc, 0);
			}
		}
	}
	memcpy(last_akey, akey_buf, arg->akey_size);
}

static void
vos_iterate_test(void **state)
{
	struct io_test_args	*arg = *state;
	struct all_info		info = {0};
	vos_iter_param_t	param = {0};
	struct vos_iter_anchors	anchors = {0};
	daos_epoch_t		epoch = d_hlc_get();
	int			rc = 0;
	unsigned long		old_flags = arg->ta_flags;

	arg->ta_flags = 0;
	test_args_reset(arg, VPOOL_SIZE, 0, VPOOL_SIZE, 0);

	gen_io(arg, ITER_OBJ_NR, ITER_DKEY_NR, ITER_SV_NR, ITER_EV_NR, &epoch);

	param.ip_hdl = arg->ctx.tc_co_hdl;
	param.ip_flags = VOS_IT_RECX_VISIBLE;
	param.ip_epc_expr = VOS_IT_EPC_RR;
	param.ip_ih = DAOS_HDL_INVAL;
	param.ip_epr.epr_hi = epoch;
	param.ip_epr.epr_lo = 0;
	param.ip_filter_cb = iter_filter_cb;
	param.ip_filter_arg = &info;

	info.obj[FILTER_LEVEL].skip_iter = 6;
	info.obj[FILTER_LEVEL].abort_iter = 9;
	info.obj[PRE_LEVEL].skip_iter = 7;
	info.obj[POST_LEVEL].skip_iter = 2;

	info.dkey[FILTER_LEVEL].skip_iter = 25;
	info.dkey[PRE_LEVEL].skip_iter = 36;
	info.dkey[PRE_LEVEL].abort_iter = 46;
	info.dkey[POST_LEVEL].skip_iter = 34;

	info.akey[FILTER_LEVEL].skip_iter = 125;
	info.akey[PRE_LEVEL].skip_iter = 126;
	info.akey[PRE_LEVEL].abort_iter = 173;
	info.akey[POST_LEVEL].skip_iter = 109;

	info.value[PRE_LEVEL].skip_iter = 100;
	info.value[PRE_LEVEL].abort_iter = 199;

	rc = vos_iterate(&param, VOS_ITER_OBJ, true, &anchors, iter_pre_cb, iter_post_cb, &info,
			 NULL);
	assert_rc_equal(rc, 0);

#ifdef VERBOSE
	for (rc = 0; rc < NUM_LEVELS; rc++) {
		PRINT_TYPE(objects, obj, rc);
		PRINT_TYPE(dkeys, dkey, rc);
		PRINT_TYPE(akeys, akey, rc);
		PRINT_TYPE(value, value, rc);
	}
#endif

	assert_int_equal(info.obj[FILTER_LEVEL].calls, 9);
	assert_int_equal(info.obj[FILTER_LEVEL].skips, 1);
	assert_int_equal(info.obj[FILTER_LEVEL].aborts, 1);
	assert_int_equal(info.obj[PRE_LEVEL].calls, 7);
	assert_int_equal(info.obj[PRE_LEVEL].aborts, 0);
	assert_int_equal(info.obj[PRE_LEVEL].skips, 1);
	assert_int_equal(info.obj[POST_LEVEL].calls, 6);
	assert_int_equal(info.obj[POST_LEVEL].skips, 1);
	assert_int_equal(info.obj[POST_LEVEL].aborts, 0);

	assert_int_equal(info.dkey[FILTER_LEVEL].calls, 57);
	assert_int_equal(info.dkey[FILTER_LEVEL].skips, 1);
	assert_int_equal(info.dkey[FILTER_LEVEL].aborts, 0);
	assert_int_equal(info.dkey[PRE_LEVEL].calls, 56);
	assert_int_equal(info.dkey[PRE_LEVEL].skips, 1);
	assert_int_equal(info.dkey[PRE_LEVEL].aborts, 1);
	assert_int_equal(info.dkey[POST_LEVEL].calls, 54);
	assert_int_equal(info.dkey[POST_LEVEL].skips, 1);
	assert_int_equal(info.dkey[POST_LEVEL].aborts, 0);

	assert_int_equal(info.akey[FILTER_LEVEL].calls, 1074);
	assert_int_equal(info.akey[FILTER_LEVEL].skips, 1);
	assert_int_equal(info.akey[FILTER_LEVEL].aborts, 0);
	assert_int_equal(info.akey[PRE_LEVEL].calls, 1073);
	assert_int_equal(info.akey[PRE_LEVEL].skips, 1);
	assert_int_equal(info.akey[PRE_LEVEL].aborts, 1);
	assert_int_equal(info.akey[POST_LEVEL].calls, 1071);
	assert_int_equal(info.akey[POST_LEVEL].skips, 1);
	assert_int_equal(info.akey[POST_LEVEL].aborts, 0);

	/** No filter for value at present */
	assert_int_equal(info.value[FILTER_LEVEL].calls, 0);
	assert_int_equal(info.value[FILTER_LEVEL].skips, 0);
	assert_int_equal(info.value[FILTER_LEVEL].aborts, 0);
	assert_int_equal(info.value[PRE_LEVEL].calls, 1071);
	assert_int_equal(info.value[PRE_LEVEL].skips, 1);
	assert_int_equal(info.value[PRE_LEVEL].aborts, 1);
	assert_int_equal(info.value[POST_LEVEL].calls, 1069);
	assert_int_equal(info.value[POST_LEVEL].skips, 0);
	assert_int_equal(info.value[POST_LEVEL].aborts, 0);

	arg->ta_flags = old_flags;
}

#define ITER_DELETE_ENTRIES	  3
#define ITER_DELETE_SCHED_ENTRIES 2

struct iter_delete_entry {
	daos_unit_oid_t oid;
	daos_key_t      dkey;
	daos_key_t      akey;
	daos_recx_t     recx;
	char            dkey_buf[UPDATE_DKEY_SIZE];
	char            akey_buf[UPDATE_AKEY_SIZE];
	char            data[64];
	unsigned int    visits;
};

struct iter_delete_config {
	vos_iter_type_t delete_type;
	vos_iter_type_t value_type;
	vos_iter_type_t callback_type;
	bool            post_callback;
	bool            delete_on_sched_yield;
	bool            aggregate_on_sched_yield;
	unsigned int    entry_count;
};

static struct iter_delete_config iter_delete_configs[] = {
	{VOS_ITER_OBJ, VOS_ITER_RECX, VOS_ITER_RECX, false, false, true, 1},
	{VOS_ITER_DKEY, VOS_ITER_RECX, VOS_ITER_RECX, false, false, true, ITER_DELETE_ENTRIES},
	{VOS_ITER_AKEY, VOS_ITER_RECX, VOS_ITER_RECX, false, false, true, ITER_DELETE_ENTRIES},
	{VOS_ITER_OBJ, VOS_ITER_RECX, VOS_ITER_RECX, false, false, true, ITER_DELETE_ENTRIES},
	{VOS_ITER_OBJ, VOS_ITER_SINGLE, VOS_ITER_SINGLE, false, false, true, ITER_DELETE_ENTRIES},
	{VOS_ITER_OBJ, VOS_ITER_RECX, VOS_ITER_RECX, true, false, true, ITER_DELETE_ENTRIES},
	{VOS_ITER_OBJ, VOS_ITER_RECX, VOS_ITER_RECX, false, true, true, ITER_DELETE_SCHED_ENTRIES},
	// {VOS_ITER_RECX, VOS_ITER_RECX, VOS_ITER_RECX, false, false, false, ITER_DELETE_ENTRIES},
};

struct iter_delete_survivors_arg {
	const struct iter_delete_config *config;
	struct vos_test_ctx             *ctx;
	struct iter_delete_entry         entries[ITER_DELETE_ENTRIES];
	int                              deleted_index;
	daos_epoch_t                     delete_epoch;
	uint64_t                         sched_seq;
	unsigned int                     yield_count;
	bool                             delete_pending;
	bool                             aggregate_pending;
};

static struct iter_delete_survivors_arg *iter_delete_sched_arg;
static void iter_delete_check_entries(struct iter_delete_survivors_arg *arg, bool reclaimed);

static void
iter_delete_key_init(daos_key_t *key, char *buf, size_t size, bool integer_key,
		     unsigned int key_index)
{
	uint64_t key_value = key_index + 1;

	if (integer_key)
		memcpy(buf, &key_value, sizeof(key_value));
	else
		snprintf(buf, size, "iter_key_%u", key_index);
	set_iov(key, buf, integer_key);
}

static daos_unit_oid_t
iter_delete_test_oid(enum daos_otype_t type, uint64_t oid_lo)
{
	daos_unit_oid_t oid = {0};

	oid.id_shard = 1;
	oid.id_pub.lo = oid_lo;
	daos_obj_set_oid(&oid.id_pub, type, OR_RP_1, MAX_NUM_GROUPS, 0);

	return oid;
}

static void
iter_delete_on_sched_seq_advance(struct iter_delete_survivors_arg *arg)
{
	struct iter_delete_entry *deleted = &arg->entries[arg->deleted_index];
	daos_epoch_range_t        epr     = {.epr_lo = 0, .epr_hi = arg->delete_epoch};
	daos_key_t *dkey = arg->config->delete_type == VOS_ITER_OBJ ? NULL : &deleted->dkey;
	daos_key_t *akey = arg->config->delete_type == VOS_ITER_AKEY ? &deleted->akey : NULL;

	if (!arg->delete_pending && !arg->aggregate_pending)
		return;

	if (arg->delete_pending) {
		arg->delete_pending = false;
		if (arg->config->delete_type == VOS_ITER_RECX)
			assert_success(vos_obj_array_remove(arg->ctx->tc_co_hdl, deleted->oid, &epr,
							    &deleted->dkey, &deleted->akey,
							    &deleted->recx));
		else
			assert_success(vos_obj_punch(arg->ctx->tc_co_hdl, deleted->oid,
						     arg->delete_epoch, 0, 0, dkey,
						     akey == NULL ? 0 : 1, akey, NULL));
	}
	arg->aggregate_pending = false;
	assert_success(vos_aggregate(arg->ctx->tc_co_hdl, &epr, NULL, NULL,
				     VOS_AGG_FL_FORCE_SCAN | VOS_AGG_FL_FORCE_MERGE));
	while (!vos_gc_pool_idle(arg->ctx->tc_po_hdl))
		assert_success(vos_gc_pool(arg->ctx->tc_po_hdl, -1, NULL, NULL));
	if (!arg->config->delete_on_sched_yield)
		iter_delete_check_entries(arg, false);
	arg->sched_seq++;
	arg->yield_count++;
}

static uint64_t
iter_delete_sched_seq_get(void)
{
	if (iter_delete_sched_arg == NULL)
		return 0;

	iter_delete_on_sched_seq_advance(iter_delete_sched_arg);
	return iter_delete_sched_arg->sched_seq;
}

static int
iter_delete_survivors_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
			     vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	struct iter_delete_survivors_arg *arg = cb_arg;
	struct iter_delete_entry         *current;
	daos_unit_oid_t    oid = type == VOS_ITER_OBJ ? entry->ie_oid : param->ip_oid;
	daos_epoch_t       epoch = entry->ie_epoch + 1;
	daos_epoch_range_t epr = {.epr_lo = 0, .epr_hi = epoch};
	daos_key_t        *dkey;
	daos_key_t        *akey;
	unsigned int       entry_index;

	if (type != arg->config->callback_type)
		return 0;
	if (arg->config->delete_on_sched_yield)
		epoch = max(epoch, 2);
	epr.epr_hi = epoch;
	for (entry_index = 0; entry_index < arg->config->entry_count; entry_index++) {
		current = &arg->entries[entry_index];
		if (daos_unit_oid_compare(current->oid, oid) == 0 &&
		    (type == VOS_ITER_OBJ || (key_compare(&current->dkey, &param->ip_dkey) == 0 &&
				     key_compare(&current->akey, &param->ip_akey) == 0)) &&
		    (type != VOS_ITER_RECX || current->recx.rx_idx == entry->ie_recx.rx_idx))
			break;
	}
	assert_true(entry_index < arg->config->entry_count);
	current = &arg->entries[entry_index];
	assert_int_equal(++current->visits, 1);
	if (arg->deleted_index >= 0)
		return 0;

	arg->deleted_index = entry_index;
	arg->delete_epoch  = epoch;
	if (arg->config->delete_on_sched_yield) {
		arg->delete_pending = true;
		assert_int_equal(daos_unit_oid_compare(current->oid, arg->entries[0].oid), 0);
		assert_int_equal(arg->entries[arg->config->entry_count - 1].visits, 0);
		return 0;
	}

	dkey = arg->config->delete_type == VOS_ITER_OBJ ? NULL : &current->dkey;
	akey = arg->config->delete_type == VOS_ITER_AKEY ? &current->akey : NULL;
	if (arg->config->delete_type == VOS_ITER_RECX)
		assert_rc_equal(vos_obj_array_remove(arg->ctx->tc_co_hdl, current->oid, &epr,
						     &current->dkey, &current->akey,
						     &current->recx), -DER_BUSY);
	else
		assert_success(vos_obj_punch(arg->ctx->tc_co_hdl, current->oid, epoch, 0, 0, dkey,
					     akey == NULL ? 0 : 1, akey, NULL));
	arg->aggregate_pending = true;
	return 0;
}

static int
iter_delete_setup(void **state)
{
	const struct iter_delete_config  *config = *state;
	struct io_test_args              *arg    = &test_args;
	struct iter_delete_survivors_arg *iter_arg;
	vos_iter_type_t                   delete_type = config->delete_type;
	vos_iter_type_t                   value_type  = config->value_type;
	void                             *io_state    = NULL;
	unsigned int                      entry_index;
	int                               rc;

	D_ALLOC_PTR(iter_arg);
	if (iter_arg == NULL)
		return -DER_NOMEM;
	iter_arg->config        = config;
	iter_arg->ctx           = &arg->ctx;
	iter_arg->deleted_index = -1;
	*state                  = iter_arg;
#if !FAULT_INJECTION
	return 0;
#endif
	rc = setup_io(&io_state);
	if (rc != 0)
		goto out;
	arg->ta_flags = TF_USE_CSUMS;
	if (value_type == VOS_ITER_RECX)
		arg->ta_flags |= TF_REC_EXT;
	for (entry_index = 0; entry_index < config->entry_count; entry_index++) {
		struct iter_delete_entry *current = &iter_arg->entries[entry_index];
		daos_iod_t                iod     = {0};
		d_iov_t                   value;
		d_sg_list_t               sgl = {0};

		if (config->delete_type == VOS_ITER_OBJ) {
			current->oid = iter_delete_test_oid(arg->otype, entry_index + 1);
		} else {
			current->oid = arg->oid;
		}
		iter_delete_key_init(&current->dkey, current->dkey_buf, sizeof(current->dkey_buf),
				     is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64),
				     delete_type == VOS_ITER_DKEY ? entry_index : 0);
		iter_delete_key_init(&current->akey, current->akey_buf, sizeof(current->akey_buf),
				     is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64),
				     delete_type == VOS_ITER_AKEY ? entry_index : 0);
		memset(current->data, 'a' + entry_index, sizeof(current->data));
		current->recx.rx_idx =
		    delete_type == VOS_ITER_RECX ? entry_index * 2 * sizeof(current->data) : 0;
		current->recx.rx_nr = sizeof(current->data);
		iod.iod_name        = current->akey;
		iod.iod_type  = value_type == VOS_ITER_RECX ? DAOS_IOD_ARRAY : DAOS_IOD_SINGLE;
		iod.iod_size  = value_type == VOS_ITER_RECX ? 1 : sizeof(current->data);
		iod.iod_nr    = 1;
		iod.iod_recxs = value_type == VOS_ITER_RECX ? &current->recx : NULL;
		d_iov_set(&value, current->data, sizeof(current->data));
		sgl.sg_nr   = 1;
		sgl.sg_iovs = &value;
		arg->oid    = current->oid;
		rc          = io_test_obj_update(arg, 1, 0, &current->dkey, &iod, &sgl, NULL, true);
		if (rc != 0)
			goto out;
	}
	if (!config->delete_on_sched_yield)
		daos_fail_loc_set(DAOS_MEM_PMEM_FREE_POISON | DAOS_FAIL_ALWAYS);
	daos_fail_value_set(0x21);
	return 0;
out:
	io_state = arg;
	teardown_io(&io_state);
	*state = (void *)config;
	D_FREE(iter_arg);
	return rc;
}

static int
iter_delete_teardown(void **state)
{
	struct iter_delete_survivors_arg *iter_arg = *state;
	int                               rc       = 0;

#if FAULT_INJECTION
	void *io_state = &test_args;

	if (vos_tls_get(true) != NULL)
		vos_tls_get(true)->vtl_sched_seq_fn = NULL;
	iter_delete_sched_arg = NULL;
	daos_fail_loc_reset();
	rc = teardown_io(&io_state);
#endif
	*state = (void *)iter_arg->config;
	D_FREE(iter_arg);
	return rc;
}

static void
iter_delete_check_entries(struct iter_delete_survivors_arg *iter_arg, bool reclaimed)
{
	vos_iter_type_t                   delete_type   = iter_arg->config->delete_type;
	vos_iter_type_t                   value_type    = iter_arg->config->value_type;
	unsigned int                      entry_index;
	for (entry_index = 0; entry_index < iter_arg->config->entry_count; entry_index++) {
		struct iter_delete_entry *current = &iter_arg->entries[entry_index];
		daos_iod_t                iod     = {0};
		d_iov_t                   value;
		d_sg_list_t               sgl                            = {0};
		char                      fetched[sizeof(current->data)] = {0};
		char                      empty[sizeof(current->data)]   = {0};
		bool                      same_deleted_object =
		    delete_type == VOS_ITER_OBJ &&
		    daos_unit_oid_compare(current->oid,
					  iter_arg->entries[iter_arg->deleted_index].oid) == 0;
		bool deleted_at_yield = iter_arg->config->aggregate_on_sched_yield &&
					 !iter_arg->config->delete_on_sched_yield &&
					 delete_type != VOS_ITER_RECX &&
					 entry_index == (unsigned int)iter_arg->deleted_index;
		bool entry_deleted = iter_arg->config->delete_on_sched_yield ?
				     (delete_type == VOS_ITER_OBJ ? same_deleted_object :
				      entry_index == (unsigned int)iter_arg->deleted_index) :
				     deleted_at_yield ||
				     (reclaimed && entry_index ==
				      (unsigned int)iter_arg->deleted_index);

		iod.iod_name  = current->akey;
		iod.iod_type  = value_type == VOS_ITER_RECX ? DAOS_IOD_ARRAY : DAOS_IOD_SINGLE;
		iod.iod_size  = DAOS_REC_ANY;
		iod.iod_nr    = 1;
		iod.iod_recxs = value_type == VOS_ITER_RECX ? &current->recx : NULL;
		d_iov_set(&value, fetched, sizeof(fetched));
		sgl.sg_nr   = 1;
		sgl.sg_iovs = &value;
		assert_success(vos_obj_fetch(
		    iter_arg->ctx->tc_co_hdl, current->oid,
		    iter_arg->config->delete_on_sched_yield ? iter_arg->delete_epoch : 1, 0,
		    &current->dkey, 1, &iod, &sgl));
		if (entry_deleted) {
			if (delete_type == VOS_ITER_RECX) {
				assert_memory_equal(fetched, empty, sizeof(fetched));
			} else {
				assert_int_equal(iod.iod_size, 0);
				assert_int_equal(sgl.sg_nr_out, 0);
			}
		} else {
			assert_int_equal(iod.iod_size,
					 value_type == VOS_ITER_RECX ? 1 : sizeof(current->data));
			assert_int_equal(sgl.sg_nr_out, 1);
			assert_int_equal(value.iov_len, sizeof(fetched));
			assert_memory_equal(fetched, current->data, sizeof(fetched));
		}
	}
}

static void
iteration_continues_after_deletion(void **state)
{
	struct iter_delete_survivors_arg *iter_arg = *state;
	bool                             post_callback = iter_arg->config->post_callback;
	vos_iter_param_t                 param = {0};
	struct vos_iter_anchors          anchors = {0};
	daos_epoch_range_t               epr = {.epr_lo = 0, .epr_hi = 2};
	struct iter_delete_entry        *deleted;
	unsigned int                    entry_index;
	int                             rc;

#if !FAULT_INJECTION
	skip();
#endif
	param.ip_hdl        = iter_arg->ctx->tc_co_hdl;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_epc_expr   = VOS_IT_EPC_RE;
	if (iter_arg->config->aggregate_on_sched_yield) {
		iter_delete_sched_arg = iter_arg;
		iter_arg->sched_seq   = 0;
		vos_tls_get(true)->vtl_sched_seq_fn = iter_delete_sched_seq_get;
	}
	rc = vos_iterate_obj(&param, &anchors, post_callback ? NULL : iter_delete_survivors_pre_cb,
			     post_callback ? iter_delete_survivors_pre_cb : NULL, iter_arg, NULL);
	if (iter_arg->config->aggregate_on_sched_yield) {
		vos_tls_get(true)->vtl_sched_seq_fn = NULL;
		iter_delete_sched_arg = NULL;
	}
	assert_success(rc);
	assert_true(iter_arg->deleted_index >= 0);
	if (iter_arg->config->aggregate_on_sched_yield) {
		assert_false(iter_arg->delete_pending);
		assert_false(iter_arg->aggregate_pending);
		assert_int_equal(iter_arg->yield_count, 1);
	}
	if (!iter_arg->config->delete_on_sched_yield ||
	    iter_arg->config->delete_type == VOS_ITER_RECX) {
		for (entry_index = 0; entry_index < iter_arg->config->entry_count; entry_index++)
			assert_int_equal(iter_arg->entries[entry_index].visits, 1);
	}
	iter_delete_check_entries(iter_arg, false);

	if (!iter_arg->config->delete_on_sched_yield) {
		deleted = &iter_arg->entries[iter_arg->deleted_index];
		if (iter_arg->config->delete_type == VOS_ITER_RECX)
			assert_success(vos_obj_array_remove(iter_arg->ctx->tc_co_hdl, deleted->oid, &epr,
							    &deleted->dkey, &deleted->akey, &deleted->recx));
		assert_success(vos_aggregate(iter_arg->ctx->tc_co_hdl, &epr, NULL, NULL,
					     VOS_AGG_FL_FORCE_SCAN | VOS_AGG_FL_FORCE_MERGE));
		while (!vos_gc_pool_idle(iter_arg->ctx->tc_po_hdl))
			assert_success(vos_gc_pool(iter_arg->ctx->tc_po_hdl, -1, NULL, NULL));
	}
	iter_delete_check_entries(iter_arg, true);
}

static int
io_update_and_fetch_incorrect_dkey(struct io_test_args *arg,
				   daos_epoch_t update_epoch,
				   daos_epoch_t fetch_epoch)
{

	int			rc = 0;
	d_iov_t		val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			update_buf[UPDATE_BUF_SIZE];
	char			fetch_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));

	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	memcpy(last_akey, akey_buf, arg->akey_size);

	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	dts_buf_render(update_buf, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);
	iod.iod_size	= val_iov.iov_len;

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	rex.rx_nr	= 1;
	rex.rx_idx	= hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));

	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;
	iod.iod_type	= DAOS_IOD_ARRAY;

	rc = io_test_obj_update(arg, update_epoch, 0, &dkey, &iod, &sgl,
				NULL, true);
	if (rc)
		goto exit;

	inc_cntr(arg->ta_flags);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &fetch_buf[0], UPDATE_BUF_SIZE);

	/* will be set to zero after fetching a nonexistent key */
	iod.iod_size = -1;

	/* Injecting an incorrect dkey for fetch! */
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);

	rc = io_test_obj_fetch(arg, fetch_epoch, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, 0);
exit:
	return rc;
}

/** fetch from a nonexistent object */
static void
io_fetch_wo_object(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	d_iov_t		val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			fetch_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	rex.rx_nr	= 1;
	rex.rx_idx	= hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));

	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;
	iod.iod_type	= DAOS_IOD_ARRAY;

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &fetch_buf[0], UPDATE_BUF_SIZE);

	/* should be set to zero after fetching a nonexistent object */
	iod.iod_size = -1;
	arg->oid = gen_oid(arg->otype);

	rc = io_test_obj_fetch(arg, 1, 0, &dkey, &iod, &sgl, true);
	assert_rc_equal(rc, 0);
	assert_int_equal(iod.iod_size, 0);
}

static int
io_oid_iter_test(struct io_test_args *arg)
{
	vos_iter_param_t	param;
	daos_handle_t		ih;
	int			nr = 0;
	int			rc = 0;

	memset(&param, 0, sizeof(param));
	param.ip_hdl	= arg->ctx.tc_co_hdl;
	param.ip_epr.epr_lo = vts_epoch_gen + 10;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;

	rc = vos_iter_prepare(VOS_ITER_OBJ, &param, &ih, NULL);
	if (rc != 0) {
		print_error("Failed to prepare obj iterator\n");
		return rc;
	}

	rc = vos_iter_probe(ih, NULL);
	if (rc != 0) {
		print_error("Failed to set iterator cursor: "DF_RC"\n",
			DP_RC(rc));
		goto out;
	}

	while (1) {
		vos_iter_entry_t	ent;
		daos_anchor_t		anchor;

		rc = vos_iter_fetch(ih, &ent, NULL);
		if (rc == -DER_NONEXIST) {
			print_message("Finishing obj iteration\n");
			break;
		}

		if (rc != 0) {
			print_error("Failed to fetch objid: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		D_DEBUG(DB_TRACE, "Object ID: "DF_UOID"\n",
			DP_UOID(ent.ie_oid));
		nr++;

		rc = vos_iter_next(ih, NULL);
		if (rc == -DER_NONEXIST)
			break;

		if (rc != 0) {
			print_error("Failed to move cursor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		if (!(arg->ta_flags & TF_IT_ANCHOR))
			continue;

		rc = vos_iter_fetch(ih, &ent, &anchor);
		if (rc != 0) {
			assert_true(rc != -DER_NONEXIST);
			print_error("Failed to fetch anchor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		rc = vos_iter_probe(ih, &anchor);
		if (rc != 0) {
			assert_true(rc != -DER_NONEXIST);
			print_error("Failed to probe anchor: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}
	}
out:
	print_message("Enumerated %d, total_oids: %lu\n", nr, vts_cntr.cn_oids);
	assert_int_equal(nr, vts_cntr.cn_oids);
	vos_iter_finish(ih);
	return rc;
}

static void
pool_cont_same_uuid(void **state)
{

	struct io_test_args	*arg = *state;
	uuid_t			pool_uuid, co_uuid;
	daos_handle_t		poh, coh;
	d_iov_t		val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			update_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	daos_unit_oid_t		oid;
	int			ret = 0;

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));

	uuid_generate(pool_uuid);
	uuid_copy(co_uuid, pool_uuid);

	ret = vos_pool_create(arg->fname, pool_uuid, VPOOL_256M, 0 /* data_sz */, 0 /* meta_sz */,
			      0 /* flags */, 0 /* version */, &poh);
	assert_rc_equal(ret, 0);

	ret = vos_cont_create(poh, co_uuid);
	assert_rc_equal(ret, 0);

	ret = vos_pool_close(poh);
	assert_rc_equal(ret, 0);

	poh = DAOS_HDL_INVAL;
	ret = vos_pool_open(arg->fname, pool_uuid, 0, &poh);
	assert_rc_equal(ret, 0);

	ret = vos_cont_open(poh, co_uuid, &coh);
	assert_rc_equal(ret, 0);

	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	dts_buf_render(update_buf, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);
	iod.iod_size = UPDATE_BUF_SIZE;
	rex.rx_nr    = 1;

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;
	iod.iod_type	= DAOS_IOD_ARRAY;

	oid = gen_oid(arg->otype);
	ret = vos_obj_update(coh, oid, 10, 0, 0, &dkey, 1, &iod, NULL, &sgl);
	assert_rc_equal(ret, 0);

	ret = vos_cont_close(coh);
	assert_rc_equal(ret, 0);

	ret = vos_cont_destroy(poh, co_uuid);
	assert_rc_equal(ret, 0);

	ret = vos_pool_close(poh);
	assert_rc_equal(ret, 0);

	ret = vos_pool_destroy(arg->fname, pool_uuid);
	assert_rc_equal(ret, 0);
}

static void
io_fetch_no_exist_dkey_base(void **state, unsigned long flags)
{
	struct io_test_args	*arg = *state;
	int			rc;

	arg->ta_flags = flags;
	rc = io_update_and_fetch_incorrect_dkey(arg, 1, 1);
	assert_rc_equal(rc, 0);
}

static void
io_fetch_no_exist_dkey(void **state)
{
	io_fetch_no_exist_dkey_base(state, NO_FLAGS);
}

static void
io_fetch_no_exist_dkey_zc(void **state)
{
	io_fetch_no_exist_dkey_base(state, TF_ZERO_COPY);
}

static void
io_fetch_no_exist_object_base(void **state, unsigned long flags)
{
	struct io_test_args	*arg = *state;

	arg->ta_flags = flags;
	io_fetch_wo_object(state);
}

static void
io_fetch_no_exist_object(void **state)
{
	io_fetch_no_exist_object_base(state, NO_FLAGS);
}

static void
io_fetch_no_exist_object_zc(void **state)
{
	io_fetch_no_exist_object_base(state, TF_ZERO_COPY);
}

static void
io_simple_one_key_test(void **state, unsigned int flags)
{
	struct io_test_args	*arg = *state;
	int			rc;

	arg->ta_flags = flags;
	rc = io_update_and_fetch_dkey(arg, 1, 1);
	assert_rc_equal(rc, 0);
}

static void
io_simple_one_key(void **state)
{
	int	i;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) Simple update/fetch/verify test (%s)\n",
			      i, io_test_flags[i].tf_str);
		io_simple_one_key_test(state, io_test_flags[i].tf_bits);
	}
}

static void
io_simple_one_key_cross_container(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc;
	d_iov_t		val_iov;
	daos_recx_t		rex;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_DKEY_SIZE];
	char			update_buf[UPDATE_BUF_SIZE];
	char			fetch_buf[UPDATE_BUF_SIZE];
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_epoch_t		epoch;
	daos_unit_oid_t		l_oid;

	/* Creating an additional container */
	uuid_generate_time_safe(arg->addn_co_uuid);
	rc = vos_cont_create(arg->ctx.tc_po_hdl, arg->addn_co_uuid);
	if (rc) {
		print_error("vos container creation error: "DF_RC"\n",
			    DP_RC(rc));
		return;
	}

	rc = vos_cont_open(arg->ctx.tc_po_hdl, arg->addn_co_uuid,
			   &arg->addn_co);
	if (rc) {
		print_error("vos container open error: "DF_RC"\n", DP_RC(rc));
		goto failed;
	}

	memset(&iod, 0, sizeof(iod));
	memset(&rex, 0, sizeof(rex));
	memset(&sgl, 0, sizeof(sgl));
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	memset(update_buf, 0, UPDATE_BUF_SIZE);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	dts_buf_render(update_buf, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &update_buf[0], UPDATE_BUF_SIZE);

	if (arg->ta_flags & TF_REC_EXT) {
		iod.iod_size = UPDATE_REC_SIZE;
		rex.rx_nr    = UPDATE_BUF_SIZE / UPDATE_REC_SIZE;
	} else {
		iod.iod_size = UPDATE_BUF_SIZE;
		rex.rx_nr    = 1;
	}
	rex.rx_idx	= hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));

	iod.iod_name	= akey;
	iod.iod_recxs	= &rex;
	iod.iod_nr	= 1;
	iod.iod_type	= DAOS_IOD_ARRAY;

	l_oid = gen_oid(arg->otype);
	epoch = gen_rand_epoch();
	rc  = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, epoch, 0, 0, &dkey,
			     1, &iod, NULL, &sgl);
	if (rc) {
		print_error("Failed to update "DF_RC"\n", DP_RC(rc));
		goto failed;
	}

	rc = vos_obj_update(arg->addn_co, l_oid, epoch, 0, 0, &dkey, 1, &iod,
			    NULL, &sgl);
	if (rc) {
		print_error("Failed to update "DF_RC"\n", DP_RC(rc));
		goto failed;
	}

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &fetch_buf[0], UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	/**
	 * Fetch from second container with local obj id
	 * This should succeed.
	 */
	rc = vos_obj_fetch(arg->addn_co, l_oid, epoch,
			   0, &dkey, 1, &iod, &sgl);
	assert_memory_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

	memset(fetch_buf, 0, UPDATE_BUF_SIZE);
	d_iov_set(&val_iov, &fetch_buf[0], UPDATE_BUF_SIZE);
	iod.iod_size = DAOS_REC_ANY;

	/**
	 * Fetch the objiD used in first container
	 * from second container should throw an error
	 */
	rc = vos_obj_fetch(arg->addn_co, arg->oid, epoch,
			   0, &dkey, 1, &iod, &sgl);
	/* This fetch should fail */
	assert_memory_not_equal(update_buf, fetch_buf, UPDATE_BUF_SIZE);

failed:
	rc = vos_cont_close(arg->addn_co);
	assert_rc_equal(rc, 0);

	rc = vos_cont_destroy(arg->ctx.tc_po_hdl, arg->addn_co_uuid);
	assert_rc_equal(rc, 0);
}

static void
io_simple_punch(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc;

	/*
	 * Punch the last updated key at a future
	 * epoch
	 */
	rc = io_update_and_fetch_dkey(arg, 10, 10);
	assert_rc_equal(rc, 0);
}

static void
io_simple_near_epoch_test(void **state, int flags)
{
	struct io_test_args	*arg = *state;
	daos_epoch_t		epoch = gen_rand_epoch();
	int			rc;

	arg->ta_flags = flags;
	rc = io_update_and_fetch_dkey(arg, epoch, epoch + 1000);
	assert_rc_equal(rc, 0);
}

static void
io_simple_near_epoch(void **state)
{
	int	i;

	for (i = 0; io_test_flags[i].tf_str != NULL; i++) {
		print_message("\t%d) near epoch update/verify (%s)\n",
			      i, io_test_flags[i].tf_str);
		io_simple_near_epoch_test(state, io_test_flags[i].tf_bits);
	}
}

#define SGL_TEST_BUF_SIZE (1024)
#define SGL_TEST_BUF_COUNT (4)
static void
io_sgl_update(void **state)
{
	/* This tests uses multiple buffers for the update/write */
	struct io_test_args	*arg = *state;
	int			rc = 0;
	int			i;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			*update_buffs[SGL_TEST_BUF_COUNT];
	char			fetch_buf[SGL_TEST_BUF_COUNT *
					  SGL_TEST_BUF_SIZE];
	char			ground_truth[SGL_TEST_BUF_COUNT *
					     SGL_TEST_BUF_SIZE];

	memset(&rex, 0, sizeof(rex));
	memset(&iod, 0, sizeof(iod));

	/* Set up dkey and akey */
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	rex.rx_idx = hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	rex.rx_nr = 1;

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = SGL_TEST_BUF_COUNT * SGL_TEST_BUF_SIZE;
	iod.iod_name = akey;
	iod.iod_recxs = &rex;
	iod.iod_nr = 1;

	/* Allocate memory for the scatter-gather list */
	rc = d_sgl_init(&sgl, SGL_TEST_BUF_COUNT);
	assert_rc_equal(rc, 0);

	/* Allocate memory for the SGL_TEST_BUF_COUNT buffers */
	for (i = 0; i < SGL_TEST_BUF_COUNT; i++) {
		D_ALLOC_ARRAY(update_buffs[i], SGL_TEST_BUF_SIZE);
		assert_non_null(update_buffs[i]);
		/* Fill the buffer with random letters */
		dts_buf_render(update_buffs[i], SGL_TEST_BUF_SIZE);
		/* Set ground truth */
		memcpy(&ground_truth[i * SGL_TEST_BUF_SIZE], update_buffs[i],
			SGL_TEST_BUF_SIZE);
		/* Attach the buffer to the scatter-gather list */
		d_iov_set(&sgl.sg_iovs[i], update_buffs[i],
			SGL_TEST_BUF_SIZE);
	}

	/* Write/Update */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 1, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	d_sgl_fini(&sgl, true);

	if (rc) {
		print_error("Failed to update: "DF_RC"\n", DP_RC(rc));
		goto exit;
	}
	inc_cntr(arg->ta_flags);

	/* Now fetch */
	memset(fetch_buf, 0, SGL_TEST_BUF_COUNT * SGL_TEST_BUF_SIZE);
	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	d_iov_set(sgl.sg_iovs, &fetch_buf[0], SGL_TEST_BUF_COUNT *
		     SGL_TEST_BUF_SIZE);
	rc = vos_obj_fetch(arg->ctx.tc_co_hdl, arg->oid, 1, 0, &dkey, 1, &iod,
			   &sgl);
	if (rc) {
		print_error("Failed to fetch: "DF_RC"\n", DP_RC(rc));
		goto exit;
	}
	d_sgl_fini(&sgl, false);
	/* Test if ground truth matches fetch_buf */
	assert_memory_equal(ground_truth, fetch_buf, SGL_TEST_BUF_COUNT *
			    SGL_TEST_BUF_SIZE);
exit:
	assert_rc_equal(rc, 0);
}

static void
io_sgl_fetch(void **state)
{
	/* This tests uses multiple buffers for the fetch/read */
	struct io_test_args	*arg = *state;
	int			rc = 0;
	int			i;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rex;
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			*fetch_buffs[SGL_TEST_BUF_COUNT];
	char			update_buf[SGL_TEST_BUF_COUNT *
					  SGL_TEST_BUF_SIZE];
	char			ground_truth[SGL_TEST_BUF_COUNT *
					     SGL_TEST_BUF_SIZE];

	memset(&rex, 0, sizeof(rex));
	memset(&iod, 0, sizeof(iod));

	/* Set up dkey and akey */
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	rex.rx_idx = hash_key(&dkey, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	rex.rx_nr = 1;

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = SGL_TEST_BUF_COUNT * SGL_TEST_BUF_SIZE;
	iod.iod_name = akey;
	iod.iod_recxs = &rex;
	iod.iod_nr = 1;

	/* Fill the buffer with random letters */
	dts_buf_render(&update_buf[0], SGL_TEST_BUF_COUNT * SGL_TEST_BUF_SIZE);
	/* Set ground truth */
	memcpy(&ground_truth[0], &update_buf[0], SGL_TEST_BUF_COUNT *
		SGL_TEST_BUF_SIZE);
	/* Attach the buffer to the scatter-gather list */
	d_sgl_init(&sgl, 1);
	d_iov_set(sgl.sg_iovs, &update_buf[0], SGL_TEST_BUF_COUNT *
		     SGL_TEST_BUF_SIZE);

	/* Write/Update */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 1, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	d_sgl_fini(&sgl, false);
	if (rc)
		goto exit;
	inc_cntr(arg->ta_flags);

	/* Allocate memory for the scatter-gather list */
	d_sgl_init(&sgl, SGL_TEST_BUF_COUNT);

	/* Allocate memory for the SGL_TEST_BUF_COUNT fetch buffers */
	for (i = 0; i < SGL_TEST_BUF_COUNT; i++) {
		D_ALLOC_ARRAY(fetch_buffs[i], SGL_TEST_BUF_SIZE);
		assert_non_null(fetch_buffs[i]);
		memset(fetch_buffs[i], 0, SGL_TEST_BUF_SIZE);
		/* Attach the buffer to the scatter-gather list */
		d_iov_set(&sgl.sg_iovs[i], fetch_buffs[i],
			SGL_TEST_BUF_SIZE);
	}
	/* Now fetch */
	rc = vos_obj_fetch(arg->ctx.tc_co_hdl, arg->oid, 1, 0, &dkey, 1, &iod,
			   &sgl);
	if (rc)
		goto exit;
	/* Test if ground truth matches fetch_buffs */
	for (i = 0; i < SGL_TEST_BUF_COUNT; i++) {
		assert_memory_equal(&ground_truth[i * SGL_TEST_BUF_SIZE],
			fetch_buffs[i], SGL_TEST_BUF_SIZE);
	}
	d_sgl_fini(&sgl, true);
exit:
	assert_rc_equal(rc, 0);
}

static void
io_fetch_hole(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	d_iov_t		val_iov;
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_recx_t		rexs[3];
	daos_iod_t		iod;
	d_sg_list_t		sgl;
	char			dkey_buf[UPDATE_DKEY_SIZE];
	char			akey_buf[UPDATE_AKEY_SIZE];
	char			update_buf[3 * 1024];
	char			fetch_buf[3 * 1024];
	char			ground_truth[3 * 1024];

	memset(&rexs, 0, 2 * sizeof(daos_recx_t));
	memset(&iod, 0, sizeof(iod));
	memset(&sgl, 0, sizeof(sgl));

	/* Set up dkey and akey */
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	/* Set up rexs */
	rexs[0].rx_idx = 0;
	rexs[0].rx_nr = 1024;
	rexs[1].rx_idx = 1024;
	rexs[1].rx_nr = 1024;
	rexs[2].rx_idx = 2 * 1024;
	rexs[2].rx_nr = 1024;

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = 1;
	iod.iod_name = akey;
	iod.iod_recxs = rexs;
	iod.iod_nr = 3;

	/* Fill the update buffer */
	dts_buf_render(&update_buf[0], 3 * 1024);
	/* Set ground truth */
	memcpy(&ground_truth[0], &update_buf[0], 3 * 1024);

	/* Attach buffer to sgl */
	d_iov_set(&val_iov, &update_buf[0], 3 * 1024);
	sgl.sg_iovs = &val_iov;
	sgl.sg_nr = 1;

	/* Write/Update */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 1, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	assert_rc_equal(rc, 0);
	inc_cntr(arg->ta_flags);

	/* Fetch */
	d_iov_set(&val_iov, &fetch_buf[0], 3 * 1024);
	rc = vos_obj_fetch(arg->ctx.tc_co_hdl, arg->oid, 1, 0, &dkey, 1, &iod,
			   &sgl);
	assert_rc_equal(rc, 0);

	assert_memory_equal(ground_truth, fetch_buf, 3 * 1024);

	/* Now just update the first and third extents */
	memset(update_buf, 0, 3 * 1024);
	/* This time only render enough for two extents */
	memset(&update_buf[0], 97, 1024); /* 97 = 'a' */
	memset(&update_buf[1024], 99, 1024); /* 99 = 'c' */
	update_buf[2047] = '\0';
	/* Update ground truth */
	memcpy(&ground_truth[0], &update_buf[0], 1024);
	memcpy(&ground_truth[2 * 1024], &update_buf[1024], 1024);

	/* Update the IOD */
	rexs[1].rx_idx = 2 * 1024;
	iod.iod_nr = 2;
	d_iov_set(&val_iov, &update_buf[0], 2 * 1024);
	sgl.sg_iovs = &val_iov;
	/* Update using epoch 2 */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 2, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	assert_rc_equal(rc, 0);

	/* Now fetch all three and test that the "hole" is untouched */
	rexs[0].rx_nr = 3 * 1024;
	iod.iod_nr = 1;
	memset(fetch_buf, 0, 3 * 1024);
	d_iov_set(&val_iov, &fetch_buf[0], 3 * 1024);
	/* Fetch using epoch 2 */
	rc = vos_obj_fetch(arg->ctx.tc_co_hdl, arg->oid, 2, 0, &dkey, 1, &iod,
			   &sgl);
	assert_rc_equal(rc, 0);

	/* Test if ground truth matches fetch_buf */
	assert_memory_equal(ground_truth, fetch_buf, 3 * 1024);
}

static void
io_pool_overflow_test(void **state)
{
	struct io_test_args	*args = *state;
	int			 i;
	int			 rc;
	daos_epoch_t		 epoch;

	test_args_reset(args, VPOOL_SIZE, 0, VPOOL_SIZE, 0);

	epoch = gen_rand_epoch();
	for (i = 0; i < init_num_keys; i++) {
		rc = io_update_and_fetch_dkey(args, epoch, epoch);
		if (rc) {
			assert_rc_equal(rc, -DER_NOSPACE);
			break;
		}
	}
}

static int
io_pool_overflow_teardown(void **state)
{
	test_args_reset((struct io_test_args *)*state, VPOOL_SIZE, 0, VPOOL_SIZE, 0);
	return 0;
}

static int
oid_iter_test_setup(void **state)
{
	struct io_test_args	*arg = *state;
	struct vos_obj_df	*obj_df;
	struct vos_container	*cont;
	daos_unit_oid_t		 oids[VTS_IO_OIDS];
	int			 i;
	int			 rc;

	cont = vos_hdl2cont(arg->ctx.tc_co_hdl);
	assert_ptr_not_equal(cont, NULL);

	rc = umem_tx_begin(vos_cont2umm(cont), NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < VTS_IO_OIDS; i++) {
		oids[i] = gen_oid(arg->otype);

		rc = vos_oi_find_alloc(cont, oids[i], 1, true, &obj_df, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = umem_tx_end(vos_cont2umm(cont), 0);
	assert_rc_equal(rc, 0);

	return 0;
}

static void
oid_iter_test_base(void **state, unsigned int flags)
{
	struct io_test_args	*arg = *state;
	int			 rc;

	arg->ta_flags = flags;
	rc = io_oid_iter_test(arg);
	assert_true(rc == 0 || rc == -DER_NONEXIST);
}

static void
oid_iter_test(void **state)
{
	oid_iter_test_base(state, NO_FLAGS);
}

static void
oid_iter_test_with_anchor(void **state)
{
	oid_iter_test_base(state, TF_IT_ANCHOR);
}

/* Enough keys to span multiple bytes to test integer key sort order */
#define NUM_KEYS	15
#define KEY_INC		127
#define MAX_INT_KEY	(NUM_KEYS * KEY_INC)

static void gen_query_tree(struct io_test_args *arg, daos_unit_oid_t oid, daos_epoch_t epoch)
{
	daos_iod_t		iod = {0};
	d_sg_list_t		sgl = {0};
	daos_key_t		dkey;
	daos_key_t		akey;
	d_iov_t			val_iov;
	daos_recx_t		recx;
	uint64_t		dkey_value;
	uint64_t		akey_value;
	int			i, j;
	uint32_t		update_var = 0xdeadbeef;
	int			rc = 0;

	d_iov_set(&dkey, &dkey_value, sizeof(dkey_value));
	d_iov_set(&akey, &akey_value, sizeof(akey_value));

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_name = akey;
	iod.iod_recxs = &recx;
	iod.iod_nr = 1;

	/* Attach buffer to sgl */
	d_iov_set(&val_iov, &update_var, sizeof(update_var));
	sgl.sg_iovs = &val_iov;
	sgl.sg_nr = 1;

	for (i = 1; i <= NUM_KEYS; i++) {
		for (j = 1; j <= NUM_KEYS; j++) {
			dkey_value = i * KEY_INC;
			akey_value = j * KEY_INC;
			iod.iod_size = sizeof(update_var);
			/* Set up rexs */
			recx.rx_idx = 0;
			recx.rx_nr = 1;

			rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0,
					    0, &dkey, 1, &iod, NULL, &sgl);
			assert_rc_equal(rc, 0);

			recx.rx_idx = 1;
			rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0,
					    0, &dkey, 1, &iod, NULL, &sgl);
			assert_rc_equal(rc, 0);

			recx.rx_idx = 2;
			rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0,
					    0, &dkey, 1, &iod, NULL, &sgl);
			assert_rc_equal(rc, 0);

			recx.rx_idx = 1;
			recx.rx_nr = 2;
			iod.iod_size = 0; /* punch */
			rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0,
					    0, &dkey, 1, &iod, NULL, &sgl);
			assert_rc_equal(rc, 0);
		}
	}

	/* One extra punch of all records at last akey in second to last dkey
	 * Checked in io_query_key
	 */
	recx.rx_idx = 0;
	recx.rx_nr = 100;
	iod.iod_size = 0; /* punch */
	dkey_value = MAX_INT_KEY - KEY_INC;
	akey_value = MAX_INT_KEY;
	rc = vos_obj_update(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 1,
			    &iod, NULL, &sgl);
	assert_rc_equal(rc, 0);

}

static void
io_query_key(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	int			i, j;
	struct dtx_handle	*dth;
	struct dtx_id		xid;
	daos_epoch_t		epoch = d_hlc_get();
	daos_key_t		dkey;
	daos_key_t		akey;
	daos_key_t		dkey_read;
	daos_key_t		akey_read;
	daos_recx_t		recx_read;
	daos_unit_oid_t		oid;
	uint64_t		dkey_value;
	uint64_t		akey_value;

	d_iov_set(&dkey, &dkey_value, sizeof(dkey_value));
	d_iov_set(&akey, &akey_value, sizeof(akey_value));

	oid = gen_oid(arg->otype);

	gen_query_tree(arg, oid, epoch);

	for (i = 1; i <= NUM_KEYS; i++) {
		for (j = 1; j <= NUM_KEYS; j++) {
			dkey_value = i * KEY_INC;
			akey_value = j * KEY_INC;

			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_MAX | DAOS_GET_RECX,
					       epoch + 3, &dkey, &akey,
					       &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);

			/* Read before punch */
			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_MAX | DAOS_GET_RECX,
					       epoch + 2, &dkey, &akey,
					       &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 2);
			assert_int_equal(recx_read.rx_nr, 1);

			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_DKEY | DAOS_GET_AKEY |
					       DAOS_GET_MAX | DAOS_GET_RECX,
					       epoch + 3, &dkey_read,
					       &akey_read, &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);
			assert_int_equal(*(uint64_t *)dkey_read.iov_buf,
					 dkey_value);
			assert_int_equal(*(uint64_t *)akey_read.iov_buf,
					 akey_value);

			/* Read before punch */
			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_DKEY | DAOS_GET_AKEY |
					       DAOS_GET_MAX | DAOS_GET_RECX,
					       epoch + 2, &dkey_read,
					       &akey_read, &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 2);
			assert_int_equal(recx_read.rx_nr, 1);
			assert_int_equal(*(uint64_t *)dkey_read.iov_buf,
					 dkey_value);
			assert_int_equal(*(uint64_t *)akey_read.iov_buf,
					 akey_value);

			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_MIN | DAOS_GET_RECX,
					       epoch + 3, &dkey, &akey,
					       &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);

			/* Read before punch */
			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_MIN | DAOS_GET_RECX,
					       epoch + 2, &dkey, &akey,
					       &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);

			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_DKEY | DAOS_GET_AKEY |
					       DAOS_GET_MIN | DAOS_GET_RECX,
					       epoch + 3, &dkey_read,
					       &akey_read, &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);
			assert_int_equal(*(uint64_t *)dkey_read.iov_buf,
					 KEY_INC);
			assert_int_equal(*(uint64_t *)akey_read.iov_buf,
					 KEY_INC);

			/* Read before punch */
			rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
					       DAOS_GET_DKEY | DAOS_GET_AKEY |
					       DAOS_GET_MIN | DAOS_GET_RECX,
					       epoch + 2, &dkey_read,
					       &akey_read, &recx_read, NULL, 0, 0, NULL);
			assert_rc_equal(rc, 0);
			assert_int_equal(recx_read.rx_idx, 0);
			assert_int_equal(recx_read.rx_nr, 1);
			assert_int_equal(*(uint64_t *)dkey_read.iov_buf,
					 KEY_INC);
			assert_int_equal(*(uint64_t *)akey_read.iov_buf,
					 KEY_INC);

			epoch += 4;
		}
	}

	epoch++; /* Extra punch in gen_query_tree */

	/* Now punch the first and last akey */
	akey_value = MAX_INT_KEY;
	dkey_value = MAX_INT_KEY;
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 1,
			   &akey, NULL);
	assert_rc_equal(rc, 0);

	akey_value = KEY_INC;
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 1,
			   &akey, NULL);
	assert_rc_equal(rc, 0);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_AKEY |
			       DAOS_GET_MIN, epoch++, &dkey, &akey_read, NULL,
			       NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)akey_read.iov_buf, KEY_INC * 2);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_AKEY |
			       DAOS_GET_MAX, epoch++, &dkey, &akey_read, NULL,
			       NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)akey_read.iov_buf, MAX_INT_KEY - KEY_INC);

	/* Punch all of the akeys in last dkey */
	for (i = 2; i < NUM_KEYS; i++) {
		akey_value = i * KEY_INC;
		rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0,
				   &dkey, 1, &akey, NULL);
		assert_rc_equal(rc, 0);
	}
	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_AKEY |
			       DAOS_GET_MAX, epoch++, &dkey, &akey_read, NULL,
			       NULL, 0, 0, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_AKEY |
			       DAOS_GET_DKEY | DAOS_GET_MAX, epoch++,
			       &dkey_read, &akey_read, NULL, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)akey_read.iov_buf, MAX_INT_KEY);
	assert_int_equal(*(uint64_t *)dkey_read.iov_buf, MAX_INT_KEY - KEY_INC);

	/* Now check the extra punch from gen_query_tree */
	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_AKEY |
			       DAOS_GET_DKEY | DAOS_GET_RECX | DAOS_GET_MAX,
			       epoch++, &dkey_read, &akey_read,
			       &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)akey_read.iov_buf, MAX_INT_KEY - KEY_INC);
	assert_int_equal(*(uint64_t *)dkey_read.iov_buf, MAX_INT_KEY - KEY_INC);
	assert_int_equal(recx_read.rx_nr, 1);
	assert_int_equal(recx_read.rx_idx, 0);

	/* Now punch the first and last dkey */
	dkey_value = MAX_INT_KEY;
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 0,
			   NULL, NULL);
	assert_rc_equal(rc, 0);

	dkey_value = KEY_INC;
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, &dkey, 0,
			   NULL, NULL);
	assert_rc_equal(rc, 0);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_DKEY |
			       DAOS_GET_MIN, epoch++, &dkey_read, NULL, NULL,
			       NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)dkey_read.iov_buf, KEY_INC * 2);

	/* Only execute the transactional tests when rollback is available */

	vts_dtx_begin(&oid, arg->ctx.tc_co_hdl, epoch++, 0, &dth);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_DKEY |
			       DAOS_GET_MAX, 0 /* Ignored epoch */, &dkey_read,
			       NULL, NULL, NULL, 0, 0, dth);
	assert_rc_equal(rc, 0);
	assert_int_equal(*(uint64_t *)dkey_read.iov_buf, MAX_INT_KEY - KEY_INC);

	vts_dtx_end(dth);

	/* Now punch the object at earlier epoch */
	vts_dtx_begin(&oid, arg->ctx.tc_co_hdl, epoch - 3, 0, &dth);
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, 0 /* ignored epoch */, 0, 0,
			   NULL, 0, NULL, dth);
	assert_rc_equal(rc, -DER_TX_RESTART);
	vts_dtx_end(dth);

	vts_dtx_begin(&oid, arg->ctx.tc_co_hdl, epoch + 1, 0, &dth);
	/* Now punch the object */
	rc = vos_obj_punch(arg->ctx.tc_co_hdl, oid, epoch++, 0, 0, NULL, 0,
			   NULL, dth);
	assert_rc_equal(rc, 0);
	xid = dth->dth_xid;
	vts_dtx_end(dth);

	rc = vos_dtx_commit(arg->ctx.tc_co_hdl, &xid, 1, false, NULL);
	assert_rc_equal(rc, 1);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid, DAOS_GET_DKEY |
			       DAOS_GET_MAX, epoch++, &dkey_read, NULL, NULL,
			       NULL, 0, 0, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);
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
io_query_key_punch_update(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	daos_epoch_t		epoch = d_hlc_get();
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
	update_dkey(state, oid, epoch++, 12, "Hello");

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_MAX | DAOS_GET_DKEY | DAOS_GET_RECX,
			       epoch++, &dkey, &akey, &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(recx_read.rx_nr, sizeof("Hello"));
	assert_int_equal(recx_read.rx_idx, 0);
	assert_int_equal(*(uint64_t *)dkey.iov_buf, 12);
}

static void
io_query_key_negative(void **state)
{
	struct io_test_args	*arg = *state;
	int			rc = 0;
	daos_key_t		dkey_read;
	daos_key_t		akey_read;
	daos_recx_t		recx_read;
	daos_unit_oid_t		oid;

	oid = gen_oid(arg->otype);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_DKEY | DAOS_GET_AKEY |
			       DAOS_GET_MAX | DAOS_GET_RECX, 4,
			       &dkey_read, &akey_read,
			       &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, oid,
			       DAOS_GET_DKEY | DAOS_GET_AKEY |
			       DAOS_GET_MIN | DAOS_GET_RECX, 4,
			       &dkey_read, &akey_read,
			       &recx_read, NULL, 0, 0, NULL);
	assert_rc_equal(rc, -DER_NONEXIST);

	gen_query_tree(arg, oid, d_hlc_get());

	rc = vos_obj_query_key(arg->ctx.tc_co_hdl, arg->oid,
			       DAOS_GET_DKEY | DAOS_GET_MAX, 4,
			       NULL, NULL, NULL, NULL, 0, 0, NULL);
	assert_rc_equal(rc, -DER_INVAL);
}

static int
gang_sv_io(struct io_test_args *arg, daos_epoch_t epoch, char *dkey_buf, char *akey_buf,
	   char *update_buf, char *fetch_buf, daos_size_t rsize)
{
	daos_iod_t	iod = { 0 };
	daos_key_t	dkey, akey;
	d_iov_t		val_iov;
	d_sg_list_t	sgl = { 0 };
	int		rc;

	set_iov(&dkey, dkey_buf, is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	set_iov(&akey, akey_buf, is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	iod.iod_name = akey;
	iod.iod_type = DAOS_IOD_SINGLE;
	iod.iod_size = rsize;
	iod.iod_nr = 1;

	dts_buf_render(update_buf, rsize);
	d_iov_set(&val_iov, update_buf, rsize);
	sgl.sg_nr = 1;
	sgl.sg_iovs = &val_iov;

	rc = io_test_obj_update(arg, epoch, 0, &dkey, &iod, &sgl, NULL, true);
	if (rc)
		return rc;

	memset(fetch_buf, 0, rsize);
	d_iov_set(&val_iov, fetch_buf, rsize);
	iod.iod_size = DAOS_REC_ANY;

	rc = io_test_obj_fetch(arg, epoch, 0, &dkey, &iod, &sgl, true);
	if (rc)
		return rc;

	/* Verify */
	assert_int_equal(iod.iod_size, rsize);
	assert_memory_equal(update_buf, fetch_buf, rsize);

	return 0;
}

static void
gang_sv_test(void **state)
{
	struct io_test_args	*arg = *state;
	char			dkey_buf[UPDATE_DKEY_SIZE], akey_buf[UPDATE_AKEY_SIZE];
	char			*update_buf, *fetch_buf;
	daos_size_t		rsize = (27UL << 20);	/* 27MB */
	daos_epoch_t		epoch = d_hlc_get();
	int			rc;

	D_ALLOC(update_buf, rsize);
	assert_non_null(update_buf);

	D_ALLOC(fetch_buf, rsize);
	assert_non_null(fetch_buf);

	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);

	print_message("Gang SV update/fetch.\n");
	rc = gang_sv_io(arg, epoch, dkey_buf, akey_buf, update_buf, fetch_buf, rsize);
	assert_rc_equal(rc, 0);

	print_message("Gang SV ZC update/fetch.\n");
	epoch++;
	arg->ta_flags |= TF_ZERO_COPY;
	rc = gang_sv_io(arg, epoch, dkey_buf, akey_buf, update_buf, fetch_buf, rsize);
	assert_rc_equal(rc, 0);

	print_message("Gang SV update/fetch with CSUM.\n");
	epoch++;
	arg->ta_flags &= ~TF_ZERO_COPY;
	arg->ta_flags |= TF_USE_CSUMS;
	rc = gang_sv_io(arg, epoch, dkey_buf, akey_buf, update_buf, fetch_buf, rsize);
	assert_rc_equal(rc, 0);

	print_message("Gang SV overwrite with CSUM.\n");
	rc = gang_sv_io(arg, epoch, dkey_buf, akey_buf, update_buf, fetch_buf, rsize);
	assert_rc_equal(rc, 0);

	D_FREE(update_buf);
	D_FREE(fetch_buf);
}

static void
io_csum_fetch_single(void **state)
{
	const enum DAOS_HASH_TYPE csum_type       = HASH_TYPE_CRC64;
	const size_t              csum_chunk_size = 1u << 12;

	struct io_test_args      *arg;
	daos_key_t                dkey;
	daos_key_t                akey;
	daos_iod_t                iod;
	d_sg_list_t               sgl;
	struct daos_recx_ep_list *rel;
	struct dcs_ci_list       *cil;
	struct dcs_csum_info     *ci;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic;
	struct hash_ft           *hf;
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[UPDATE_AKEY_SIZE];
	char                     *update_buf;
	const size_t              update_buf_size = 2 * csum_chunk_size;
	daos_handle_t             ioh;
	daos_epoch_t              epoch;
	int                       rc;

	arg = *state;

	/* Allocate update buffer */
	D_ALLOC(update_buf, update_buf_size);
	assert_non_null(update_buf);

	/* Set up unique dkey and akey */
	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	vts_key_gen(&akey_name[0], arg->akey_size, false, arg);
	set_iov(&akey, &akey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = update_buf_size;
	iod.iod_name  = akey;
	iod.iod_recxs = NULL;
	iod.iod_nr    = 1;

	/* Fill the buffer with random letters */
	dts_buf_render(&update_buf[0], update_buf_size);
	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	d_iov_set(sgl.sg_iovs, &update_buf[0], update_buf_size);

	/* Compute update buffer checksum */
	rc = daos_csummer_init_with_type(&csummer, csum_type, csum_chunk_size, 0);
	assert_rc_equal(rc, 0);
	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, &ic);
	assert_rc_equal(rc, 0);

	/* Write/Update and update mocking counters */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 42, 0, 0, &dkey, 1, &iod, ic, &sgl);
	assert_rc_equal(rc, 0);
	inc_cntr(arg->ta_flags);

	/* Fetch checksum info */
	iod.iod_size = 0;
	rc           = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &dkey, 1, &iod,
				       VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);

	/* Check fetched csum info */
	rel = vos_ioh2recx_list(ioh);
	assert_null(rel);
	cil = vos_ioh2ci(ioh);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	ci = dcs_csum_info_get(cil, 0);
	assert_true(ci_is_valid(ci));
	assert_int_equal(ci->cs_nr, 1);
	hf = daos_mhash_type2algo(ci->cs_type);
	assert_int_equal(hf->cf_type, csum_type);
	assert_true(daos_csummer_compare_csum_info(csummer, ic->ic_data, ci));
	epoch = vos_ioh2sv_epoch(ioh);
	assert_int_equal(epoch, 42);

	/* Cleanup */
	rc = vos_fetch_end(ioh, NULL, rc);
	assert_rc_equal(rc, 0);
	daos_csummer_free_ic(csummer, &ic);
	daos_csummer_destroy(&csummer);
	d_sgl_fini(&sgl, false);
	D_FREE(update_buf);
}

/*
 * Write two versions of an SV at distinct epochs and verify that vos_ioh2sv_epoch() returns the
 * actual stored epoch (not the requested fetch epoch) for four cases:
 *
 *   1. EPOCH_MAX resolves to the latest version (epoch 20).
 *   2. An intermediate epoch (15) resolves to the nearest earlier version via the B-tree LE probe
 *      (epoch 10).
 *   3. An exact-epoch fetch (10) returns that stored epoch directly.
 *   4. An epoch before any write (9) yields an empty result and returns 0 because the key is not
 *      yet visible and akey_fetch_single() is never reached, leaving ic_sv_epoch at its
 *      zero-initialised value.
 */
static void
io_csum_sv_epoch(void **state)
{
	const enum DAOS_HASH_TYPE csum_type       = HASH_TYPE_CRC64;
	const size_t              csum_chunk_size = 1u << 12;

	struct io_test_args      *arg;
	daos_key_t                dkey;
	daos_key_t                akey;
	daos_iod_t                iod;
	d_sg_list_t               sgl;
	struct dcs_ci_list       *cil;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic;
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[UPDATE_AKEY_SIZE];
	char                     *buf;
	const size_t              buf_size = csum_chunk_size;
	daos_handle_t             ioh;
	int                       rc;

	arg = *state;

	D_ALLOC(buf, buf_size);
	assert_non_null(buf);

	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	vts_key_gen(&akey_name[0], arg->akey_size, false, arg);
	set_iov(&akey, &akey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = buf_size;
	iod.iod_name  = akey;
	iod.iod_recxs = NULL;
	iod.iod_nr    = 1;

	rc = daos_csummer_init_with_type(&csummer, csum_type, csum_chunk_size, 0);
	assert_rc_equal(rc, 0);
	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	d_iov_set(sgl.sg_iovs, buf, buf_size);

	/* Write version 1 at epoch 10 */
	dts_buf_render(buf, buf_size);
	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, &ic);
	assert_rc_equal(rc, 0);
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 10, 0, 0, &dkey, 1, &iod, ic, &sgl);
	assert_rc_equal(rc, 0);
	daos_csummer_free_ic(csummer, &ic);

	/* Write version 2 at epoch 20 */
	dts_buf_render(buf, buf_size);
	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, &ic);
	assert_rc_equal(rc, 0);
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 20, 0, 0, &dkey, 1, &iod, ic, &sgl);
	assert_rc_equal(rc, 0);
	daos_csummer_free_ic(csummer, &ic);

	/*
	 * Case 1: EPOCH_MAX - the LE probe finds the latest stored epoch (20).
	 */
	iod.iod_size = 0;
	rc           = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &dkey, 1, &iod,
				       VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(vos_ioh2sv_epoch(ioh), 20);
	cil = vos_ioh2ci(ioh);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);

	/*
	 * Case 2: intermediate epoch (15) - the LE probe resolves to the nearest earlier version,
	 * which was stored at epoch 10.
	 */
	iod.iod_size = 0;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, 15, &dkey, 1, &iod, VOS_OF_FETCH_CSUM,
			     NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(vos_ioh2sv_epoch(ioh), 10);
	cil = vos_ioh2ci(ioh);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);

	/*
	 * Case 3: exact stored epoch (10) - the LE probe lands exactly on the stored epoch;
	 * vos_ioh2sv_epoch() returns 10.
	 */
	iod.iod_size = 0;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, 10, &dkey, 1, &iod, VOS_OF_FETCH_CSUM,
			     NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(vos_ioh2sv_epoch(ioh), 10);
	cil = vos_ioh2ci(ioh);
	assert_int_equal(cil->dcl_csum_infos_nr, 1);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);

	/*
	 * Case 4: epoch before any write (9) - vos_obj_hold() finds no visible key at epoch 9,
	 * short-circuits before reaching akey_fetch_single(), and vos_fetch_begin() returns a valid
	 * ioh with an empty result. vos_ioh2sv_epoch() returns 0 (ic_sv_epoch was never set).
	 */
	iod.iod_size = 0;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, 9, &dkey, 1, &iod, VOS_OF_FETCH_CSUM,
			     NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal(vos_ioh2sv_epoch(ioh), 0);
	cil = vos_ioh2ci(ioh);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);

	daos_csummer_destroy(&csummer);
	d_sgl_fini(&sgl, false);
	D_FREE(buf);
}

/**
 * Helper: write the \a recx_nr records of \a rec_size bytes starting at the index \a recx_idx at
 * \a epoch with the update flags \a flags and the checksum computed by \a csummer, returned in
 * \a p_ic. The written bytes are returned in \a p_buf, to be freed by the caller, unless it is
 * NULL.
 */
static void
io_csum_update_recx_data(struct io_test_args *arg, daos_epoch_t epoch, uint64_t flags,
			 daos_key_t *dkey, const daos_key_t *akey, uint64_t recx_idx,
			 size_t recx_nr, size_t rec_size, struct daos_csummer *csummer,
			 struct dcs_iod_csums **p_ic, char **p_buf)
{
	char       *buf;
	daos_iod_t  iod;
	daos_recx_t recx;
	d_sg_list_t sgl;
	int         rc;

	D_ALLOC(buf, recx_nr * rec_size);
	assert_non_null(buf);

	recx.rx_idx = recx_idx;
	recx.rx_nr  = recx_nr;

	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = *akey;
	iod.iod_recxs = &recx;
	iod.iod_size  = rec_size;
	iod.iod_nr    = 1;

	/* Fill the buffer with random letters */
	dts_buf_render(&buf[0], recx_nr * rec_size);
	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	d_iov_set(sgl.sg_iovs, &buf[0], recx_nr * rec_size);

	/* Compute update buffer checksum */
	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, p_ic);
	assert_rc_equal(rc, 0);

	/* Write/Update and update mocking counters */
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, epoch, 0, flags, dkey, 1, &iod, *p_ic,
			    &sgl);
	assert_rc_equal(rc, 0);
	inc_cntr(arg->ta_flags);

	/* Cleanup */
	d_sgl_fini(&sgl, false);
	if (p_buf != NULL)
		*p_buf = buf;
	else
		D_FREE(buf);
}

static void
io_csum_update_recx(struct io_test_args *arg, daos_epoch_t epoch, daos_key_t *dkey,
		    const daos_key_t *akey, uint64_t recx_idx, size_t recx_size,
		    struct daos_csummer *csummer, struct dcs_iod_csums **p_ic)
{
	io_csum_update_recx_data(arg, epoch, 0, dkey, akey, recx_idx, recx_size, 1, csummer, p_ic,
				 NULL);
}

/**
 * Verify that VOS correctly fills the checksum info list when fetching two
 * overlapping ARRAY extents written at different chunk-boundary alignments.
 *
 * Write layout (chunk_size = 64 bytes):
 *   Write 1: offset 0, length 128 (chunk-aligned)
 *            spans chunks [0,64) and [64,128) -> cs_nr = 2
 *   Write 2: offset 32, length 128 (not chunk-aligned)
 *            spans chunks [32,64), [64,128), and [128,160) -> cs_nr = 3
 *
 * After fetching, the checksum info list must contain one entry per write
 * with cs_nr equal to the number of chunks it spans, and the checksums must
 * match those computed at write time.
 */
static void
io_csum_fetch_recx(void **state)
{
	const enum DAOS_HASH_TYPE csum_type       = HASH_TYPE_CRC16;
	const size_t              csum_chunk_size = 1u << 6;
	const size_t              recx_size       = 2 * csum_chunk_size;
	const daos_off_t          recx2_idx       = csum_chunk_size / 2;

	struct io_test_args      *arg;
	daos_key_t                dkey;
	daos_key_t                akey;
	daos_recx_t               recx;
	daos_iod_t                iod;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic[2] = {NULL, NULL};
	struct daos_recx_ep_list *rel;
	struct dcs_ci_list       *cil;
	struct dcs_csum_info     *ci;
	struct hash_ft           *hf;
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[UPDATE_AKEY_SIZE];
	daos_handle_t             ioh;
	int                       rc;

	arg = *state;

	/* Set up dkey and akey */
	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	vts_key_gen(&akey_name[0], arg->akey_size, false, arg);
	set_iov(&akey, &akey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	/* Create csummer */
	rc = daos_csummer_init_with_type(&csummer, csum_type, csum_chunk_size, 0);
	assert_rc_equal(rc, 0);

	/* Write 1: chunk-aligned at offset 0, epoch 1 -> cs_nr=2 */
	io_csum_update_recx(arg, 1, &dkey, &akey, 0, recx_size, csummer, &ic[0]);

	/* Write 2: non-aligned at offset recx2_idx=32, epoch 2 -> cs_nr=3 */
	io_csum_update_recx(arg, 2, &dkey, &akey, recx2_idx, recx_size, csummer, &ic[1]);

	/* Fetch recx and checksums info */
	recx.rx_idx   = 0;
	recx.rx_nr    = recx_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = akey;
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);

	/* Check fetched recx info */
	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, 2);
	assert_int_equal(rel->re_items[0].re_recx.rx_idx, 0);
	assert_int_equal(rel->re_items[0].re_recx.rx_nr, recx_size);
	assert_int_equal(rel->re_items[0].re_ep, 1);
	assert_int_equal(rel->re_items[1].re_recx.rx_idx, recx2_idx);
	assert_int_equal(rel->re_items[1].re_recx.rx_nr, recx_size);
	assert_int_equal(rel->re_items[1].re_ep, 2);

	/* Check fetched csum info */
	cil = vos_ioh2ci(ioh);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 2);

	/* Write 1: chunk-aligned -> 2 chunks -> cs_nr=2 */
	ci = dcs_csum_info_get(cil, 0);
	assert_true(ci_is_valid(ci));
	assert_int_equal(ci->cs_nr, 2);
	hf = daos_mhash_type2algo(ci->cs_type);
	assert_int_equal(hf->cf_type, csum_type);
	assert_true(daos_csummer_compare_csum_info(csummer, ic[0]->ic_data, ci));

	/* Write 2: non-aligned start at recx2_idx=32 -> spans 3 chunks -> cs_nr=3 */
	ci = dcs_csum_info_get(cil, 1);
	assert_true(ci_is_valid(ci));
	assert_int_equal(ci->cs_nr, 3);
	hf = daos_mhash_type2algo(ci->cs_type);
	assert_int_equal(hf->cf_type, csum_type);
	assert_true(daos_csummer_compare_csum_info(csummer, ic[1]->ic_data, ci));

	/* Cleanup */
	daos_recx_ep_list_free(rel, iod.iod_nr);
	rc = vos_fetch_end(ioh, NULL, rc);
	assert_rc_equal(rc, 0);
	for (int i = 0; i < 2; i++) {
		if (ic[i] != NULL)
			daos_csummer_free_ic(csummer, &ic[i]);
	}
	daos_csummer_destroy(&csummer);
}

/**
 * Helper: write recx [recx_idx, recx_idx+recx_size) at the given epoch WITHOUT a checksum.
 */
static void
io_csum_write_no_csum(struct io_test_args *arg, daos_epoch_t epoch, daos_key_t *dkey,
		      daos_key_t *akey, uint64_t recx_idx, size_t recx_size)
{
	daos_recx_t recx;
	daos_iod_t  iod;
	d_sg_list_t sgl;
	char       *buf;
	int         rc;

	D_ALLOC(buf, recx_size);
	assert_non_null(buf);
	dts_buf_render(buf, recx_size);

	rc = d_sgl_init(&sgl, 1);
	assert_rc_equal(rc, 0);
	d_iov_set(sgl.sg_iovs, buf, recx_size);

	recx.rx_idx   = recx_idx;
	recx.rx_nr    = recx_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = *akey;
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;

	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, epoch, 0, 0, dkey, 1, &iod, NULL, &sgl);
	assert_rc_equal(rc, 0);

	/* Cleanup */
	d_sgl_fini(&sgl, false);
	D_FREE(buf);
}

/**
 * Verify that entries without stored checksums are visible in the recx list
 * returned by VOS_OF_FETCH_CSUM, and that the csum list is empty.
 *
 * When no entry in the akey has ever stored a checksum the EVT root has
 * tr_csum_len==0, so evt_entry_csum_fill() leaves every entry's en_csum
 * zero-initialised and ci_is_valid() reliably returns false.  Because null
 * placeholders would only ever fill the entire csum list in that case, an
 * empty csum list (dcl_csum_infos_nr==0) is the correct signal for
 * "no checksums stored for any extent in this akey".
 *
 *   write [0, 64) at epoch 1 WITHOUT checksum
 *   write [64, 128) at epoch 2 WITHOUT checksum
 *   fetch [0, 128) with VOS_OF_FETCH_CSUM:
 *     expect re_nr == 2            (no-csum entries are visible)
 *     expect dcl_csum_infos_nr == 0 (empty csum list, not null placeholders)
 */
static void
io_csum_fetch_recx_missing_csum(void **state)
{
	const size_t              recx_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg;
	struct daos_recx_ep_list *rel;
	struct dcs_ci_list       *cil;
	daos_key_t                dkey;
	daos_key_t                akey;
	daos_recx_t               recx;
	daos_iod_t                iod;
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[UPDATE_AKEY_SIZE];
	daos_handle_t             ioh;
	int                       rc = 0;

	arg = *state;

	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	vts_key_gen(&akey_name[0], arg->akey_size, false, arg);
	set_iov(&akey, &akey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));

	/* Write both extents WITHOUT any checksum (keeps EVT root tr_csum_len == 0) */
	io_csum_write_no_csum(arg, 1, &dkey, &akey, 0, recx_size);
	io_csum_write_no_csum(arg, 2, &dkey, &akey, recx_size, recx_size);

	/* Fetch [0, 2*recx_size) with VOS_OF_FETCH_CSUM */
	recx.rx_idx   = 0;
	recx.rx_nr    = 2 * recx_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = akey;
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_rc_equal(rc, 0);

	/* Both no-csum extents must appear in the recx list (gate was removed) */
	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, 2);

	/* Csum list must be empty: no checksums were stored for this akey */
	cil = vos_ioh2ci(ioh);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, 0);

	/* Cleanup */
	daos_recx_ep_list_free(rel, iod.iod_nr);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);
}

/** Expected recx list entry and checksum info of one physical extent fetched with FETCH_CSUM */
struct csum_fetch_expect {
	daos_off_t            cfe_idx;
	daos_size_t           cfe_nr;
	daos_epoch_t          cfe_ep;
	/** checksum computed at write time, covering the whole physical extent */
	struct dcs_iod_csums *cfe_ic;
	/** number of csum chunks of the whole physical extent */
	uint32_t              cfe_cs_nr;
};

/**
 * Helper: fetch [recx_idx, recx_idx+recx_size) at DAOS_EPOCH_MAX with VOS_OF_FETCH_CSUM and check
 * that the recx list and the checksum info list both describe the expected physical extents, in the
 * expected order.
 */
static void
io_csum_fetch_recx_check(struct io_test_args *arg, daos_key_t *dkey, const daos_key_t *akey,
			 struct daos_csummer *csummer, uint64_t recx_idx, size_t recx_size,
			 const struct csum_fetch_expect *cfe, unsigned int cfe_nr)
{
	struct daos_recx_ep_list *rel;
	struct dcs_ci_list       *cil;
	daos_recx_t               recx;
	daos_iod_t                iod;
	daos_handle_t             ioh;
	unsigned int              i;
	int                       rc;

	recx.rx_idx   = recx_idx;
	recx.rx_nr    = recx_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = *akey;
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;

	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_success(rc);

	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, cfe_nr);
	cil = vos_ioh2ci(ioh);
	assert_non_null(cil);
	assert_int_equal(cil->dcl_csum_infos_nr, cfe_nr);

	for (i = 0; i < cfe_nr; i++) {
		struct dcs_csum_info *ci;

		/* the recx list always describes the whole physical extent */
		assert_int_equal(rel->re_items[i].re_recx.rx_idx, cfe[i].cfe_idx);
		assert_int_equal(rel->re_items[i].re_recx.rx_nr, cfe[i].cfe_nr);
		assert_int_equal(rel->re_items[i].re_ep, cfe[i].cfe_ep);
		/* so must its checksum info: one checksum per chunk of the physical extent */
		ci = dcs_csum_info_get(cil, i);
		assert_true(ci_is_valid(ci));
		assert_int_equal(ci->cs_nr, cfe[i].cfe_cs_nr);
		assert_true(daos_csummer_compare_csum_info(csummer, cfe[i].cfe_ic->ic_data, ci));
	}

	daos_recx_ep_list_free(rel, iod.iod_nr);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, 0);
}

/**
 * Verify that VOS_OF_FETCH_CSUM reports the checksum of the whole physical extent, paired with the
 * whole physical extent in the recx list, even when only a part of the extent is visible.
 *
 * The following three cases are tested, all with a chunk size of 64 bytes:
 *	1. leading overwrite: W2 hides the first chunk of W1.
 *	2. fetch range clip: the fetched range starts in the second chunk of W1.
 *	3. middle overwrite: W2 splits W1 into two visible parts of the same physical extent.
 *
 * Note: A regular fetch trims the checksums of the leading chunks hidden by newer extents or lying
 * before the fetched range (evt_entry_csum_update()), because they must line up with the bio_iov
 * which starts at the visible part of the extent.  The csum-only fetch has no bio_iov and records
 * the physical extent in the recx list, so its checksums must not be trimmed.
 */
static void
io_csum_fetch_recx_partial(void **state)
{
	enum { TESTS_NB = 3 };
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC16;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic[TESTS_NB][2] = {0};
	daos_key_t                dkey;
	daos_key_t                akey[TESTS_NB];
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[TESTS_NB][UPDATE_AKEY_SIZE];
	int                       i;
	int                       rc;

	arg = *state;
	assert_true(arg->dkey_size <= UPDATE_DKEY_SIZE);
	assert_true(arg->akey_size <= UPDATE_AKEY_SIZE);

	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	for (i = 0; i < TESTS_NB; i++) {
		vts_key_gen(&akey_name[i][0], arg->akey_size, false, arg);
		set_iov(&akey[i], &akey_name[i][0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	}

	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/**
	 * 1. leading overwrite:  W1 [0, 128) @1, W2 [0, 64) @2, fetch [0, 128)
	 *        -> rel = {W2 [0, 64) @2, W1 [0, 128) @1}, cs_nr = {1, 2}
	 */
	io_csum_update_recx(arg, 1, &dkey, &akey[0], 0, 2 * chunk_size, csummer, &ic[0][0]);
	io_csum_update_recx(arg, 2, &dkey, &akey[0], 0, chunk_size, csummer, &ic[0][1]);
	{
		const struct csum_fetch_expect cfe[] = {
		    {0, chunk_size, 2, ic[0][1], 1},
		    {0, 2 * chunk_size, 1, ic[0][0], 2},
		};

		io_csum_fetch_recx_check(arg, &dkey, &akey[0], csummer, 0, 2 * chunk_size, cfe,
					 ARRAY_SIZE(cfe));
	}

	/**
	 * 2. fetch range clip:   W1 [0, 128) @1, fetch [64, 128)
	 *	-> rel = {W1 [0, 128) @1}, cs_nr = {2}
	 */
	io_csum_update_recx(arg, 1, &dkey, &akey[1], 0, 2 * chunk_size, csummer, &ic[1][0]);
	{
		const struct csum_fetch_expect cfe[] = {
		    {0, 2 * chunk_size, 1, ic[1][0], 2},
		};

		io_csum_fetch_recx_check(arg, &dkey, &akey[1], csummer, chunk_size, chunk_size, cfe,
					 ARRAY_SIZE(cfe));
	}

	/**
	 * 3. middle overwrite:   W1 [0, 192) @1, W2 [64, 128) @2, fetch [0, 192)
	 *	-> the visible parts of W1 are two entries of the same physical extent
	 *	-> rel = {W1 [0, 192) @1, W2 [64, 128) @2, W1 [0, 192) @1}, cs_nr = {3, 1, 3}
	 */
	io_csum_update_recx(arg, 1, &dkey, &akey[2], 0, 3 * chunk_size, csummer, &ic[2][0]);
	io_csum_update_recx(arg, 2, &dkey, &akey[2], chunk_size, chunk_size, csummer, &ic[2][1]);
	{
		const struct csum_fetch_expect cfe[] = {
		    {0, 3 * chunk_size, 1, ic[2][0], 3},
		    {chunk_size, chunk_size, 2, ic[2][1], 1},
		    {0, 3 * chunk_size, 1, ic[2][0], 3},
		};

		io_csum_fetch_recx_check(arg, &dkey, &akey[2], csummer, 0, 3 * chunk_size, cfe,
					 ARRAY_SIZE(cfe));
	}

	/* Cleanup */
	for (i = 0; i < TESTS_NB; i++) {
		if (ic[i][0] != NULL)
			daos_csummer_free_ic(csummer, &ic[i][0]);
		if (ic[i][1] != NULL)
			daos_csummer_free_ic(csummer, &ic[i][1]);
	}
	daos_csummer_destroy(&csummer);
}

/** Helper: set \a iod as an array iod of the akey \a akey, with the recx [idx, idx + nr) */
static void
io_csum_array_iod(daos_iod_t *iod, daos_recx_t *recx, const daos_key_t *akey, uint64_t idx,
		  uint64_t nr)
{
	recx->rx_idx   = idx;
	recx->rx_nr    = nr;
	iod->iod_type  = DAOS_IOD_ARRAY;
	iod->iod_name  = *akey;
	iod->iod_recxs = recx;
	iod->iod_size  = 1;
	iod->iod_nr    = 1;
}

/** Helper: set \a iod as the single value iod of the akey \a akey, of \a size bytes */
static void
io_csum_sv_iod(daos_iod_t *iod, const daos_key_t *akey, size_t size)
{
	iod->iod_type  = DAOS_IOD_SINGLE;
	iod->iod_name  = *akey;
	iod->iod_recxs = NULL;
	iod->iod_size  = size;
	iod->iod_nr    = 1;
}

/** Helper: write a single value of \a size bytes to the akey \a akey at \a epoch, with its csum */
static void
io_csum_update_sv(struct io_test_args *arg, daos_epoch_t epoch, daos_key_t *dkey,
		  const daos_key_t *akey, size_t size, struct daos_csummer *csummer)
{
	struct dcs_iod_csums *ic = NULL;
	daos_iod_t            iod;
	d_sg_list_t           sgl;
	char                 *buf;
	int                   rc;

	D_ALLOC(buf, size);
	assert_non_null(buf);
	dts_buf_render(&buf[0], size);
	io_csum_sv_iod(&iod, akey, size);
	rc = d_sgl_init(&sgl, 1);
	assert_success(rc);
	d_iov_set(sgl.sg_iovs, &buf[0], size);

	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, &ic);
	assert_success(rc);
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, epoch, 0, 0, dkey, 1, &iod, ic, &sgl);
	assert_success(rc);
	inc_cntr(arg->ta_flags);

	daos_csummer_free_ic(csummer, &ic);
	d_sgl_fini(&sgl, false);
	D_FREE(buf);
}

/** Helper: vos_fetch_begin() of the \a nr iods \a iods with \a flags shall fail with -DER_INVAL */
static void
io_csum_fetch_refused(struct io_test_args *arg, daos_key_t *dkey, unsigned int nr, daos_iod_t *iods,
		      uint32_t flags, struct daos_recx_ep_list *shadows)
{
	daos_handle_t ioh = DAOS_HDL_INVAL;
	int           rc;

	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, dkey, nr, iods, flags,
			     shadows, &ioh, NULL);
	if (rc == 0)
		vos_fetch_end(ioh, NULL, 0);
	assert_rc_equal(rc, -DER_INVAL);
}

/**
 * Verify that the invalid VOS_OF_FETCH_CSUM requests on arrays are refused with -DER_INVAL,
 * whatever the data.
 */
static void
io_csum_fetch_recx_invalid(void **state)
{
	enum { AKEY_NR = 3 };
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */
	const size_t              w1_size    = 2 * chunk_size;

	struct io_test_args      *arg = *state;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic          = NULL;
	struct daos_recx_ep_list  shadow      = {0};
	struct daos_recx_ep       shadow_item = {0};
	daos_key_t                dkey;
	daos_key_t                akey[AKEY_NR];
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[AKEY_NR][UPDATE_AKEY_SIZE];
	daos_recx_t               recxs[2];
	daos_iod_t                iods[2];
	daos_handle_t             ioh;
	int                       i;
	int                       rc;

	assert_true(arg->dkey_size <= UPDATE_DKEY_SIZE);
	assert_true(arg->akey_size <= UPDATE_AKEY_SIZE);

	/* Generate the dkey and the akeys of the test */
	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	for (i = 0; i < AKEY_NR; i++) {
		vts_key_gen(&akey_name[i][0], arg->akey_size, false, arg);
		set_iov(&akey[i], &akey_name[i][0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	}

	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/* The akey 0 has W1 [0, 2 * chunk_size) @1, the other akeys nothing */
	io_csum_update_recx(arg, 1, &dkey, &akey[0], 0, w1_size, csummer, &ic);
	daos_csummer_free_ic(csummer, &ic);

	/* 1. two arrays, one with data */
	io_csum_array_iod(&iods[0], &recxs[0], &akey[0], 0, w1_size);
	io_csum_array_iod(&iods[1], &recxs[1], &akey[1], 0, w1_size);
	io_csum_fetch_refused(arg, &dkey, 2, iods, VOS_OF_FETCH_CSUM, NULL);

	/* 2. two arrays, without data */
	io_csum_array_iod(&iods[0], &recxs[0], &akey[1], 0, w1_size);
	io_csum_array_iod(&iods[1], &recxs[1], &akey[2], 0, w1_size);
	io_csum_fetch_refused(arg, &dkey, 2, iods, VOS_OF_FETCH_CSUM, NULL);

	/* 3. a shadow over the first chunk of W1, newer than W1: the second chunk is visible. */
	io_csum_array_iod(&iods[0], &recxs[0], &akey[0], 0, w1_size);
	shadow.re_nr               = 1;
	shadow.re_total            = 1;
	shadow.re_ep_valid         = true;
	shadow.re_items            = &shadow_item;
	shadow_item.re_recx.rx_idx = 0;
	shadow_item.re_recx.rx_nr  = chunk_size;
	shadow_item.re_ep          = 2;
	io_csum_fetch_refused(arg, &dkey, 1, iods, VOS_OF_FETCH_CSUM, &shadow);

	/* 4. VOS_OF_FETCH_RECX_LIST */
	io_csum_fetch_refused(arg, &dkey, 1, iods, VOS_OF_FETCH_CSUM | VOS_OF_FETCH_RECX_LIST,
			      NULL);

	/* 5. an update */
	io_csum_array_iod(&iods[0], &recxs[0], &akey[1], 0, w1_size);
	rc = vos_update_begin(arg->ctx.tc_co_hdl, arg->oid, 2, VOS_OF_FETCH_CSUM, &dkey, 1, iods,
			      NULL, 0, &ioh, NULL);
	if (rc == 0)
		vos_update_end(ioh, 0, &dkey, 0, NULL, NULL);
	assert_rc_equal(rc, -DER_INVAL);

	daos_csummer_destroy(&csummer);
}

/** Verify that VOS refuses a VOS_OF_FETCH_CSUM request of several iods, whatever their types */
static void
io_csum_fetch_iods_invalid(void **state)
{
	enum { AKEY_NR = 3 };
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */
	const size_t              size       = 2 * chunk_size;

	struct io_test_args      *arg = *state;
	struct daos_csummer      *csummer;
	struct dcs_iod_csums     *ic = NULL;
	daos_key_t                dkey;
	daos_key_t                akey[AKEY_NR];
	char                      dkey_name[UPDATE_DKEY_SIZE];
	char                      akey_name[AKEY_NR][UPDATE_AKEY_SIZE];
	daos_recx_t               recx;
	daos_iod_t                iods[2];
	int                       i;
	int                       rc;

	assert_true(arg->dkey_size <= UPDATE_DKEY_SIZE);
	assert_true(arg->akey_size <= UPDATE_AKEY_SIZE);

	/* Generate the dkey and the akeys of the test */
	vts_key_gen(&dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_name[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	for (i = 0; i < AKEY_NR; i++) {
		vts_key_gen(&akey_name[i][0], arg->akey_size, false, arg);
		set_iov(&akey[i], &akey_name[i][0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	}

	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/* The akey 0 has the array W1 [0, 2 * chunk_size) @1, the akeys 1 and 2 a single value */
	io_csum_update_recx(arg, 1, &dkey, &akey[0], 0, size, csummer, &ic);
	daos_csummer_free_ic(csummer, &ic);
	io_csum_update_sv(arg, 1, &dkey, &akey[1], size, csummer);
	io_csum_update_sv(arg, 1, &dkey, &akey[2], size, csummer);

	/* 1. an array and a single value */
	io_csum_array_iod(&iods[0], &recx, &akey[0], 0, size);
	io_csum_sv_iod(&iods[1], &akey[1], 0);
	io_csum_fetch_refused(arg, &dkey, 2, iods, VOS_OF_FETCH_CSUM, NULL);

	/* 2. two single values */
	io_csum_sv_iod(&iods[0], &akey[1], 0);
	io_csum_sv_iod(&iods[1], &akey[2], 0);
	io_csum_fetch_refused(arg, &dkey, 2, iods, VOS_OF_FETCH_CSUM, NULL);

	daos_csummer_destroy(&csummer);
}

/** Number of akeys of the VOS402.x tests */
#define CSUM_COPY_AKEY_MAX 4

/** Keys and record size of the VOS402.x tests */
struct csum_copy_keys {
	daos_key_t cck_dkey;
	daos_key_t cck_akey[CSUM_COPY_AKEY_MAX];
	char       cck_dkey_name[UPDATE_DKEY_SIZE];
	char       cck_akey_name[CSUM_COPY_AKEY_MAX][UPDATE_AKEY_SIZE];
	size_t     cck_rec_size;
};

/** Expected entry of the recx list of a VOS_OF_FETCH_CSUM fetch, with the bytes of its extent */
struct csum_copy_expect {
	daos_off_t   cce_idx;
	daos_size_t  cce_nr;
	daos_epoch_t cce_ep;
	const char  *cce_data;
};

static void
io_csum_copy_keys_init(struct io_test_args *arg, struct csum_copy_keys *keys)
{
	int i;

	assert_true(arg->dkey_size <= UPDATE_DKEY_SIZE);
	assert_true(arg->akey_size <= UPDATE_AKEY_SIZE);

	keys->cck_rec_size = 1;
	vts_key_gen(&keys->cck_dkey_name[0], arg->dkey_size, true, arg);
	set_iov(&keys->cck_dkey, &keys->cck_dkey_name[0],
		is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	for (i = 0; i < CSUM_COPY_AKEY_MAX; i++) {
		vts_key_gen(&keys->cck_akey_name[i][0], arg->akey_size, false, arg);
		set_iov(&keys->cck_akey[i], &keys->cck_akey_name[i][0],
			is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	}
}

/**
 * Helper: write the records [recx_idx, recx_idx + recx_nr) of the akey \a akey_idx with a
 * checksum, see io_csum_update_recx_data(). Returns the bytes written, to be freed by the caller.
 */
static char *
io_csum_write(struct io_test_args *arg, struct daos_csummer *csummer, struct csum_copy_keys *keys,
	      int akey_idx, daos_epoch_t epoch, uint64_t flags, uint64_t recx_idx, size_t recx_nr)
{
	struct dcs_iod_csums *ic  = NULL;
	char                 *buf = NULL;

	io_csum_update_recx_data(arg, epoch, flags, &keys->cck_dkey, &keys->cck_akey[akey_idx],
				 recx_idx, recx_nr, keys->cck_rec_size, csummer, &ic, &buf);
	daos_csummer_free_ic(csummer, &ic);

	return buf;
}

/**
 * Helper: fetch the ranges \a recxs of the akey \a akey_idx at DAOS_EPOCH_MAX with
 * VOS_OF_FETCH_CSUM and check the entries listed.
 */
static void
io_csum_copy_check_recxs(struct io_test_args *arg, struct csum_copy_keys *keys, int akey_idx,
			 daos_recx_t *recxs, unsigned int recxs_nr,
			 const struct csum_copy_expect *cce, unsigned int cce_nr)
{
	struct daos_recx_ep_list *rel;
	daos_iod_t                iod;
	daos_handle_t             ioh;
	d_iov_t                   iov;
	int                       i;
	int                       rc;

	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = keys->cck_akey[akey_idx];
	iod.iod_recxs = recxs;
	iod.iod_size  = keys->cck_rec_size;
	iod.iod_nr    = recxs_nr;

	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys->cck_dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_success(rc);

	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, cce_nr);
	assert_int_equal(vos_ioh2ci_nr(ioh), cce_nr);

	/*
	 * The entries are copied in reverse order, to check that copying an entry does not depend
	 * on the copies before it.
	 */
	for (i = (int)cce_nr - 1; i >= 0; i--) {
		char  *buf;
		size_t buf_len;

		assert_int_equal(rel->re_items[i].re_recx.rx_idx, cce[i].cce_idx);
		assert_int_equal(rel->re_items[i].re_recx.rx_nr, cce[i].cce_nr);
		assert_int_equal(rel->re_items[i].re_ep, cce[i].cce_ep);
		assert_int_equal(rel->re_items[i].re_rec_size, keys->cck_rec_size);

		buf_len = cce[i].cce_nr * keys->cck_rec_size;
		D_ALLOC(buf, buf_len);
		assert_non_null(buf);

		memset(buf, 0xA5, buf_len);
		d_iov_set(&iov, buf, buf_len);
		/* iov_len is an output: the accessor sets it to the number of bytes copied */
		iov.iov_len = 0;

		rc = vos_ioh_recx_copy(ioh, i, &iov);
		assert_success(rc);
		assert_int_equal(iov.iov_len, buf_len);
		assert_memory_equal(buf, cce[i].cce_data, buf_len);

		D_FREE(buf);
	}

	/* one recx list per iod, not per range of the iod */
	daos_recx_ep_list_free(rel, 1);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_success(rc);
}

static void
io_csum_copy_check(struct io_test_args *arg, struct csum_copy_keys *keys, int akey_idx,
		   uint64_t recx_idx, size_t recx_nr, const struct csum_copy_expect *cce,
		   unsigned int cce_nr)
{
	daos_recx_t recx = {recx_idx, recx_nr};

	io_csum_copy_check_recxs(arg, keys, akey_idx, &recx, 1, cce, cce_nr);
}

/**
 * Verify that vos_ioh_recx_copy() returns the bytes of the whole physical extent of every entry
 * listed by VOS_OF_FETCH_CSUM, when extents written at distinct major epochs hide a part of it.
 */
static void
io_csum_copy_distinct_epochs(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	char                     *w1;
	char                     *w2;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/* 1. leading overwrite: W1 [0, 128) @1, W2 [0, 64) @2, fetch [0, 128) -> {W2, W1} */
	w1 = io_csum_write(arg, csummer, &keys, 0, 1, 0, 0, 2 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 0, 2, 0, 0, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, chunk_size, 2, w2},
		    {0, 2 * chunk_size, 1, w1},
		};

		io_csum_copy_check(arg, &keys, 0, 0, 2 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/* 2. fetch range clip: W1 [0, 128) @1, fetch [64, 128) -> {W1} */
	w1 = io_csum_write(arg, csummer, &keys, 1, 1, 0, 0, 2 * chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 2 * chunk_size, 1, w1},
		};

		io_csum_copy_check(arg, &keys, 1, chunk_size, chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);

	/* 3. middle overwrite: W1 [0, 192) @1, W2 [64, 128) @2, fetch [0, 192) -> {W1, W2, W1} */
	w1 = io_csum_write(arg, csummer, &keys, 2, 1, 0, 0, 3 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 2, 2, 0, chunk_size, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 3 * chunk_size, 1, w1},
		    {chunk_size, chunk_size, 2, w2},
		    {0, 3 * chunk_size, 1, w1},
		};

		io_csum_copy_check(arg, &keys, 2, 0, 3 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/* 4. no overlap: W1 [0, 64) @1, W2 [64, 128) @2, fetch [0, 128) -> {W1, W2} */
	w1 = io_csum_write(arg, csummer, &keys, 3, 1, 0, 0, chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 3, 2, 0, chunk_size, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, chunk_size, 1, w1},
		    {chunk_size, chunk_size, 2, w2},
		};

		io_csum_copy_check(arg, &keys, 3, 0, 2 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	daos_csummer_destroy(&csummer);
}

/** Same as VOS402.1, with extents written at the same major epoch, as the updates of a DTX are */
static void
io_csum_copy_same_epoch(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */
	const daos_epoch_t        epoch      = 42;

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	char                     *w1;
	char                     *w2;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/*
	 * Wn [lo, hi) @E.m is the n-th write of a case: the bytes lo to hi (excluded) at the major
	 * epoch E and the minor epoch of rank m, a later write having the greater one. Without a
	 * DTX handle, an update has the minor epoch VOS_SUB_OP_MAX (m = 1), and a VOS_OF_REBUILD
	 * update the greater EVT_REBUILD_MINOR_MIN (m = 2).
	 */

	/* 1. leading overwrite: W1 [0, 128) @42.1, W2 [0, 64) @42.2, fetch [0, 128) -> {W2, W1} */
	w1 = io_csum_write(arg, csummer, &keys, 0, epoch, 0, 0, 2 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 0, epoch, VOS_OF_REBUILD, 0, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, chunk_size, epoch, w2},
		    {0, 2 * chunk_size, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 0, 0, 2 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/*
	 * 2. middle overwrite: W1 [0, 192) @42.1, W2 [64, 128) @42.2, fetch [0, 192)
	 *      -> {W1, W2, W1}
	 */
	w1 = io_csum_write(arg, csummer, &keys, 1, epoch, 0, 0, 3 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 1, epoch, VOS_OF_REBUILD, chunk_size, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 3 * chunk_size, epoch, w1},
		    {chunk_size, chunk_size, epoch, w2},
		    {0, 3 * chunk_size, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 1, 0, 3 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/* 3. hidden extent: W1 [0, 64) @42.1, W2 [0, 128) @42.2, fetch [0, 128) -> {W2} */
	w1 = io_csum_write(arg, csummer, &keys, 2, epoch, 0, 0, chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 2, epoch, VOS_OF_REBUILD, 0, 2 * chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 2 * chunk_size, epoch, w2},
		};

		io_csum_copy_check(arg, &keys, 2, 0, 2 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/*
	 * 4. overwrite inside a chunk: W1 [0, 128) @42.1, W2 [16, 32) @42.2, fetch [0, 128)
	 *      -> {W1, W2, W1}
	 */
	w1 = io_csum_write(arg, csummer, &keys, 3, epoch, 0, 0, 2 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 3, epoch, VOS_OF_REBUILD, chunk_size / 4,
			   chunk_size / 4);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 2 * chunk_size, epoch, w1},
		    {chunk_size / 4, chunk_size / 4, epoch, w2},
		    {0, 2 * chunk_size, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 3, 0, 2 * chunk_size, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	daos_csummer_destroy(&csummer);
}

#define CSUM_COPY_NVME_LEN (VOS_BLK_SZ + 500) /* not a multiple of the block size */
#define CSUM_COPY_SCM_LEN  1000
/* A pool with a data blob stores an extent on NVMe if >= DAOS_PROP_PO_DATA_THRESH_DEFAULT bytes. */
D_CASSERT(CSUM_COPY_SCM_LEN < DAOS_PROP_PO_DATA_THRESH_DEFAULT);
D_CASSERT(CSUM_COPY_NVME_LEN >= DAOS_PROP_PO_DATA_THRESH_DEFAULT);
D_CASSERT(CSUM_COPY_NVME_LEN % VOS_BLK_SZ != 0);

/**
 * Same kind of case as VOS402.2, on an extent stored on NVMe: the only VOS402.x test that copies
 * one with bio_read() instead of a memcpy() from SCM.
 */
static void
io_csum_copy_nvme(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = DAOS_PROP_PO_DATA_THRESH_DEFAULT;
	const daos_epoch_t        epoch      = 42;

	struct io_test_args      *arg = *state;
	vos_pool_info_t           pool_info;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	char                     *w1;
	char                     *w2;
	int                       rc;

	rc = vos_pool_query(arg->ctx.tc_po_hdl, &pool_info);
	assert_success(rc);
	if (NVME_TOTAL(&pool_info.pif_space) == 0) {
		print_message("NVMe isn't enabled (VOS_BDEV_CLASS=AIO emulates it), skip test\n");
		skip();
	}

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/*
	 * W1 [0, NVME_LEN) @42.1 is on NVMe, W2 [0, SCM_LEN) @42.2 is on SCM and hides its start:
	 * fetch [0, NVME_LEN) -> {W2, W1}
	 */
	w1 = io_csum_write(arg, csummer, &keys, 0, epoch, 0, 0, CSUM_COPY_NVME_LEN);
	w2 = io_csum_write(arg, csummer, &keys, 0, epoch, VOS_OF_REBUILD, 0, CSUM_COPY_SCM_LEN);
	{
		const struct csum_copy_expect cce[] = {
		    {0, CSUM_COPY_SCM_LEN, epoch, w2},
		    {0, CSUM_COPY_NVME_LEN, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 0, 0, CSUM_COPY_NVME_LEN, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	daos_csummer_destroy(&csummer);
}

/**
 * Verify that vos_ioh_recx_copy() copes with more entries than the array of extents of the fetch
 * handle holds at first.
 */
static void
io_csum_copy_many(void **state)
{
	/* save_ext_addr() allocates room for 8 entries and doubles the array when it is full */
	enum { EXTENTS_NB = 20 };
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	struct csum_copy_expect   cce[EXTENTS_NB];
	char                     *w[EXTENTS_NB];
	int                       i;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	for (i = 0; i < EXTENTS_NB; i++) {
		/* Wi [i * chunk_size, (i + 1) * chunk_size) @(i + 1), i = 0..19 */
		w[i] = io_csum_write(arg, csummer, &keys, 0, i + 1, 0, i * chunk_size, chunk_size);
		cce[i] = (struct csum_copy_expect){i * chunk_size, chunk_size, i + 1, w[i]};
	}

	/* fetch [0, EXTENTS_NB * chunk_size) -> {W0, W1, ..., W19} */
	io_csum_copy_check(arg, &keys, 0, 0, EXTENTS_NB * chunk_size, cce, EXTENTS_NB);

	for (i = 0; i < EXTENTS_NB; i++)
		D_FREE(w[i]);
	daos_csummer_destroy(&csummer);
}

/**
 * Same as VOS402.2 with records of 4 bytes: the other VOS402.x tests use records of 1 byte, where a
 * missing factor of the record size goes unnoticed.
 */
static void
io_csum_copy_rec_size(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              rec_size   = 4;
	const size_t              rec_nr     = 16;                /* records per csum chunk */
	const size_t              chunk_size = rec_nr * rec_size; /* 64 bytes */
	const daos_epoch_t        epoch      = 42;

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	char                     *w1;
	char                     *w2;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	keys.cck_rec_size = rec_size;
	rc                = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/* The offsets and lengths of the cases are in records */

	/* 1. leading overwrite: W1 [0, 32) @42.1, W2 [0, 16) @42.2, fetch [0, 32) -> {W2, W1} */
	w1 = io_csum_write(arg, csummer, &keys, 0, epoch, 0, 0, 2 * rec_nr);
	w2 = io_csum_write(arg, csummer, &keys, 0, epoch, VOS_OF_REBUILD, 0, rec_nr);
	{
		const struct csum_copy_expect cce[] = {
		    {0, rec_nr, epoch, w2},
		    {0, 2 * rec_nr, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 0, 0, 2 * rec_nr, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/*
	 * 2. middle overwrite: W1 [0, 48) @42.1, W2 [16, 32) @42.2, fetch [0, 48)
	 *      -> {W1, W2, W1}
	 */
	w1 = io_csum_write(arg, csummer, &keys, 1, epoch, 0, 0, 3 * rec_nr);
	w2 = io_csum_write(arg, csummer, &keys, 1, epoch, VOS_OF_REBUILD, rec_nr, rec_nr);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 3 * rec_nr, epoch, w1},
		    {rec_nr, rec_nr, epoch, w2},
		    {0, 3 * rec_nr, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 1, 0, 3 * rec_nr, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/*
	 * 3. unaligned to the chunks: W1 [5, 45) @42.1, W2 [10, 20) @42.2, fetch [5, 45)
	 *      -> {W1, W2, W1}
	 */
	w1 = io_csum_write(arg, csummer, &keys, 2, epoch, 0, 5, 40);
	w2 = io_csum_write(arg, csummer, &keys, 2, epoch, VOS_OF_REBUILD, 10, 10);
	{
		const struct csum_copy_expect cce[] = {
		    {5, 40, epoch, w1},
		    {10, 10, epoch, w2},
		    {5, 40, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 2, 5, 40, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	/* 4. fetch range clip: W1 [0, 48) @42.1, fetch [20, 40) -> {W1} */
	w1 = io_csum_write(arg, csummer, &keys, 3, epoch, 0, 0, 3 * rec_nr);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 3 * rec_nr, epoch, w1},
		};

		io_csum_copy_check(arg, &keys, 3, 20, 20, cce, ARRAY_SIZE(cce));
	}
	D_FREE(w1);

	daos_csummer_destroy(&csummer);
}

/**
 * Verify that, when the destination is larger than the extent, vos_ioh_recx_copy() sets iov_len to
 * the length of the extent and writes no byte after it.
 */
static void
io_csum_copy_larger_dest(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */
	const size_t              ext_size   = 2 * chunk_size;
	const size_t              dest_size  = ext_size + 16;

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	struct daos_recx_ep_list *rel;
	daos_recx_t               recx;
	daos_iod_t                iod;
	daos_handle_t             ioh;
	d_iov_t                   iov;
	char                     *w1;
	char                     *dest;
	size_t                    i;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/* W1 [0, 2 * chunk_size) @1, fetch [0, 2 * chunk_size) -> {W1} */
	w1 = io_csum_write(arg, csummer, &keys, 0, 1, 0, 0, ext_size);
	io_csum_array_iod(&iod, &recx, &keys.cck_akey[0], 0, ext_size);
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys.cck_dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_success(rc);
	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, 1);

	/* the destination is 16 bytes larger than the extent, and filled with 0x5A */
	D_ALLOC(dest, dest_size);
	assert_non_null(dest);
	memset(dest, 0x5A, dest_size);
	d_iov_set(&iov, dest, dest_size);

	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_success(rc);
	assert_int_equal(iov.iov_len, ext_size);
	assert_memory_equal(dest, w1, ext_size);
	for (i = ext_size; i < dest_size; i++)
		assert_int_equal(dest[i], 0x5A);

	D_FREE(dest);
	daos_recx_ep_list_free(rel, iod.iod_nr);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_success(rc);

	D_FREE(w1);
	daos_csummer_destroy(&csummer);
}

/** Verify that one iod with several ranges is listed, and copied, range after range. */
static void
io_csum_copy_multi_recx(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	daos_recx_t               recxs[] = {{0, chunk_size}, {chunk_size, chunk_size}};
	char                     *w1;
	char                     *w2;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	/*
	 * W1 [0, 128) @1, W2 [32, 96) @2, fetch [0, 64) and [64, 128)
	 *      -> {W1, W2} for the first range, {W2, W1} for the second one
	 */
	w1 = io_csum_write(arg, csummer, &keys, 0, 1, 0, 0, 2 * chunk_size);
	w2 = io_csum_write(arg, csummer, &keys, 0, 2, 0, chunk_size / 2, chunk_size);
	{
		const struct csum_copy_expect cce[] = {
		    {0, 2 * chunk_size, 1, w1},
		    {chunk_size / 2, chunk_size, 2, w2},
		    {chunk_size / 2, chunk_size, 2, w2},
		    {0, 2 * chunk_size, 1, w1},
		};

		io_csum_copy_check_recxs(arg, &keys, 0, recxs, ARRAY_SIZE(recxs), cce,
					 ARRAY_SIZE(cce));
	}
	D_FREE(w1);
	D_FREE(w2);

	daos_csummer_destroy(&csummer);
}

/** Verify the errors of vos_ioh_recx_copy(), and that the handle is still usable after them */
static void
io_csum_copy_errors(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	struct daos_recx_ep_list *rel;
	struct dcs_iod_csums     *ic = NULL;
	daos_recx_t               recx;
	daos_iod_t                iod;
	d_sg_list_t               sgl;
	daos_handle_t             ioh;
	d_iov_t                   iov;
	char                     *w1;
	const size_t              buf_size = 2 * chunk_size;
	char                     *buf;
	int                       rc;

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);

	D_ALLOC(buf, buf_size);
	assert_non_null(buf);

	/* W1 [0, 2 * chunk_size) @1 */
	w1 = io_csum_write(arg, csummer, &keys, 0, 1, 0, 0, buf_size);

	recx.rx_idx   = 0;
	recx.rx_nr    = buf_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = keys.cck_akey[0];
	iod.iod_recxs = &recx;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;

	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys.cck_dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_success(rc);
	rel = vos_ioh2recx_list(ioh);
	assert_non_null(rel);
	assert_int_equal(rel->re_nr, 1);

	/* 1. an index out of the entries listed */
	d_iov_set(&iov, buf, buf_size);
	rc = vos_ioh_recx_copy(ioh, 1, &iov);
	assert_rc_equal(rc, -DER_INVAL);
	rc = vos_ioh_recx_copy(ioh, UINT_MAX, &iov);
	assert_rc_equal(rc, -DER_INVAL);

	/* 2. NULL destination */
	rc = vos_ioh_recx_copy(ioh, 0, NULL);
	assert_rc_equal(rc, -DER_INVAL);
	d_iov_set(&iov, NULL, buf_size);
	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_rc_equal(rc, -DER_INVAL);

	/* 3. too small buffer: -DER_OVERFLOW, and the destination is left unchanged */
	memset(buf, 0x5A, buf_size);
	d_iov_set(&iov, buf, buf_size - 1);
	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_rc_equal(rc, -DER_OVERFLOW);
	assert_int_equal(iov.iov_len, buf_size - 1);
	assert_true(buf[0] == 0x5A && buf[buf_size - 1] == 0x5A);

	/* the failed calls left the handle usable: the entry can still be copied */
	d_iov_set(&iov, buf, buf_size);
	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_success(rc);
	assert_int_equal(iov.iov_len, buf_size);
	assert_memory_equal(buf, w1, buf_size);

	daos_recx_ep_list_free(rel, iod.iod_nr);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_success(rc);

	/* 4. fetch handle that was not opened with VOS_OF_FETCH_CSUM */
	iod.iod_size = DAOS_REC_ANY;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys.cck_dkey, 1, &iod,
			     VOS_OF_FETCH_SIZE_ONLY, NULL, &ioh, NULL);
	assert_success(rc);
	d_iov_set(&iov, buf, buf_size);
	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_rc_equal(rc, -DER_INVAL);
	rc = vos_fetch_end(ioh, NULL, 0);
	assert_success(rc);

	/* 5. single value, that lists no extent */
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_name  = keys.cck_akey[1];
	iod.iod_recxs = NULL;
	iod.iod_size  = buf_size;
	rc            = d_sgl_init(&sgl, 1);
	assert_success(rc);
	d_iov_set(sgl.sg_iovs, w1, buf_size);
	rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false, NULL, 0, &ic);
	assert_success(rc);
	rc = vos_obj_update(arg->ctx.tc_co_hdl, arg->oid, 1, 0, 0, &keys.cck_dkey, 1, &iod, ic,
			    &sgl);
	assert_success(rc);
	inc_cntr(arg->ta_flags);
	daos_csummer_free_ic(csummer, &ic);
	d_sgl_fini(&sgl, false);

	iod.iod_size = 0;
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys.cck_dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	assert_success(rc);
	assert_int_equal(vos_ioh2ci_nr(ioh), 1);
	d_iov_set(&iov, buf, buf_size);
	rc = vos_ioh_recx_copy(ioh, 0, &iov);
	assert_rc_equal(rc, -DER_INVAL);

	rc = vos_fetch_end(ioh, NULL, 0);
	assert_success(rc);

	D_FREE(w1);
	D_FREE(buf);
	daos_csummer_destroy(&csummer);
}

/**
 * Verify that a VOS_OF_FETCH_CSUM fetch fails with -DER_INVAL when the extent it lists has a gang
 * address, which only a corrupted VOS gives to an array extent.
 */
static void
io_csum_fetch_recx_gang(void **state)
{
	const enum DAOS_HASH_TYPE csum_type  = HASH_TYPE_CRC32;
	const size_t              chunk_size = 1u << 6; /* 64 bytes, one csum chunk */

	struct io_test_args      *arg = *state;
	struct csum_copy_keys     keys;
	struct daos_csummer      *csummer;
	daos_handle_t             ioh = DAOS_HDL_INVAL;
	daos_recx_t               recx;
	daos_iod_t                iod;
	char                     *w1;
	int                       rc;

	FAULT_INJECTION_REQUIRED();

	io_csum_copy_keys_init(arg, &keys);
	rc = daos_csummer_init_with_type(&csummer, csum_type, chunk_size, 0);
	assert_success(rc);
	w1 = io_csum_write(arg, csummer, &keys, 0, 1, 0, 0, chunk_size);

	recx.rx_idx   = 0;
	recx.rx_nr    = chunk_size;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_name  = keys.cck_akey[0];
	iod.iod_recxs = &recx;
	iod.iod_size  = keys.cck_rec_size;
	iod.iod_nr    = 1;

	daos_fail_loc_set(DAOS_VOS_GANG_RECX | DAOS_FAIL_ONCE);
	rc = vos_fetch_begin(arg->ctx.tc_co_hdl, arg->oid, DAOS_EPOCH_MAX, &keys.cck_dkey, 1, &iod,
			     VOS_OF_FETCH_CSUM, NULL, &ioh, NULL);
	daos_fail_loc_reset();
	assert_rc_equal(rc, -DER_INVAL);
	assert_true(daos_handle_is_inval(ioh));

	D_FREE(w1);
	daos_csummer_destroy(&csummer);
}

static const struct CMUnitTest iterator_tests[] = {
    {"VOS220: 100K update/fetch/verify test", io_multiple_dkey, NULL, NULL},
    {"VOS240.0: KV Iter tests (for dkey)", io_iter_test, NULL, NULL},
    {"VOS240.1: KV Iter tests with anchor (for dkey)", io_iter_test_with_anchor, NULL, NULL},
    {"VOS240.7: key2anchor iterator test", io_iter_test_key2anchor, NULL, NULL},
    {"VOS240.3: KV range Iteration tests (for dkey)", io_obj_forward_iter_test, NULL, NULL},
    {"VOS240.4: KV reverse range Iteration tests (for dkey)", io_obj_reverse_iter_test, NULL, NULL},
    {"VOS240.5 KV range iteration tests (for recx)", io_obj_forward_recx_iter_test, NULL, NULL},
    {"VOS240.6 KV reverse range iteration tests (for recx)", io_obj_reverse_recx_iter_test, NULL,
     NULL},
};

/** What the filter callback is given as id_agg_write, per level. */
struct agg_write_info {
	daos_epoch_t awi_obj;
	daos_epoch_t awi_dkey;
	daos_epoch_t awi_akey;
};

static int
agg_write_filter_cb(daos_handle_t ih, vos_iter_desc_t *desc, void *cb_arg, unsigned int *acts)
{
	struct agg_write_info *info = cb_arg;

	switch (desc->id_type) {
	case VOS_ITER_OBJ:
		info->awi_obj = desc->id_agg_write;
		break;
	case VOS_ITER_DKEY:
		info->awi_dkey = desc->id_agg_write;
		break;
	case VOS_ITER_AKEY:
		info->awi_akey = desc->id_agg_write;
		break;
	default:
		break;
	}
	return 0;
}

static int
agg_write_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		 vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	return 0;
}

static void
agg_write_iterate(struct io_test_args *arg, uint32_t flags, struct agg_write_info *info)
{
	vos_iter_param_t        param   = {0};
	struct vos_iter_anchors anchors = {0};
	int                     rc;

	memset(info, 0, sizeof(*info));
	param.ip_hdl        = arg->ctx.tc_co_hdl;
	param.ip_flags      = VOS_IT_RECX_VISIBLE | flags;
	param.ip_epc_expr   = VOS_IT_EPC_RR;
	param.ip_ih         = DAOS_HDL_INVAL;
	param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	param.ip_filter_cb  = agg_write_filter_cb;
	param.ip_filter_arg = info;
	rc = vos_iterate(&param, VOS_ITER_OBJ, true, &anchors, agg_write_pre_cb, NULL, info, NULL);
	assert_rc_equal(rc, 0);
}

/* With VOS_IT_AGG_LAST_WRITE the filter callback gets the epoch of the latest write of the object,
 * and what the write timestamp cache has for a key, rather than the timestamp of the last write
 * which needs aggregation: that one is not updated by every write.
 */
static void
iter_agg_last_write_test(void **state)
{
	struct io_test_args  *arg = *state;
	struct agg_write_info info;
	struct vos_obj_df    *obj_df;
	struct dtx_handle    *dth;
	daos_epoch_t          tx_epoch;
	daos_key_t            dkey;
	daos_iod_t            iod = {0};
	daos_recx_t           recx;
	d_sg_list_t           sgl;
	d_iov_t               val_iov;
	char                  buf[16];
	char                  dkey_buf[UPDATE_DKEY_SIZE];
	char                  akey_buf[UPDATE_AKEY_SIZE];
	unsigned long         old_flags = arg->ta_flags;
	int                   rc;

	arg->ta_flags = 0;
	test_args_reset(arg, VPOOL_SIZE, 0, VPOOL_SIZE, 0);
	/* have the timestamp of the writes which need aggregation recorded */
	vos_hdl2pool(arg->ctx.tc_po_hdl)->vp_feats |= VOS_POOL_FEAT_AGG_OPT;

	arg->oid = gen_oid(arg->otype);
	vts_key_gen(&dkey_buf[0], arg->dkey_size, true, arg);
	set_iov(&dkey, &dkey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_DKEY_UINT64));
	vts_key_gen(&akey_buf[0], arg->akey_size, false, arg);
	set_iov(&iod.iod_name, &akey_buf[0], is_daos_obj_type_set(arg->otype, DAOS_OT_AKEY_UINT64));
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	memset(buf, 'x', sizeof(buf));
	d_iov_set(&val_iov, buf, sizeof(buf));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &val_iov;

	/* an overwrite needs aggregation */
	recx.rx_idx = 0;
	recx.rx_nr  = sizeof(buf);
	rc          = io_test_obj_update(arg, 10, 0, &dkey, &iod, &sgl, NULL, true);
	assert_rc_equal(rc, 0);
	rc = io_test_obj_update(arg, 20, 0, &dkey, &iod, &sgl, NULL, true);
	assert_rc_equal(rc, 0);
	/* an extent which is neither overlapped nor adjacent does not */
	recx.rx_idx = 1000;
	rc          = io_test_obj_update(arg, 30, 0, &dkey, &iod, &sgl, NULL, true);
	assert_rc_equal(rc, 0);

	agg_write_iterate(arg, 0, &info);
	assert_int_equal(info.awi_obj, 20);
	assert_int_equal(info.awi_dkey, 20);
	assert_int_equal(info.awi_akey, 20);

	agg_write_iterate(arg, VOS_IT_AGG_LAST_WRITE, &info);
	assert_int_equal(info.awi_obj, 30);
	assert_true(info.awi_dkey == DAOS_EPOCH_MAX);
	assert_true(info.awi_akey == DAOS_EPOCH_MAX);

	/* A write with DTX is seen by the write timestamp cache of the keys. Its epoch has to be
	 * above the bound of the container, which is the HLC of the open.
	 */
	tx_epoch      = d_hlc_get();
	arg->ta_flags = TF_ZERO_COPY;
	recx.rx_idx   = 2000;
	vts_dtx_begin(&arg->oid, arg->ctx.tc_co_hdl, tx_epoch, 0, &dth);
	rc = io_test_obj_update(arg, tx_epoch, 0, &dkey, &iod, &sgl, dth, true);
	assert_rc_equal(rc, 0);
	vts_dtx_end(dth);
	arg->ta_flags = 0;
	agg_write_iterate(arg, VOS_IT_AGG_LAST_WRITE, &info);
	assert_true(info.awi_obj == tx_epoch);
	assert_true(info.awi_dkey == tx_epoch);
	assert_true(info.awi_akey == tx_epoch);

	/* A later one without DTX, as of migration, is not: the keys still report the write
	 * before it, only the object tells. The caller has to know about such writes.
	 */
	recx.rx_idx = 3000;
	rc          = io_test_obj_update(arg, tx_epoch + 1, 0, &dkey, &iod, &sgl, NULL, true);
	assert_rc_equal(rc, 0);
	agg_write_iterate(arg, VOS_IT_AGG_LAST_WRITE, &info);
	assert_true(info.awi_obj == tx_epoch + 1);
	assert_true(info.awi_dkey == tx_epoch);
	assert_true(info.awi_akey == tx_epoch);

	/* the stored timestamp is still what the iterator gives without the flag */
	agg_write_iterate(arg, 0, &info);
	assert_int_equal(info.awi_obj, 20);
	assert_int_equal(info.awi_akey, 20);

	/* the epoch of the latest write of the object is not known */
	rc = vos_oi_find(vos_hdl2cont(arg->ctx.tc_co_hdl), arg->oid, &obj_df, NULL);
	assert_rc_equal(rc, 0);
	obj_df->vo_max_write = 0;
	agg_write_iterate(arg, VOS_IT_AGG_LAST_WRITE, &info);
	assert_true(info.awi_obj == DAOS_EPOCH_MAX);
	obj_df->vo_max_write = tx_epoch + 1;

	arg->ta_flags = old_flags;
}

static const struct CMUnitTest io_tests[] = {
    {"VOS203: Simple update/fetch/verify test", io_simple_one_key, NULL, NULL},
    {"VOS204: Simple Punch test", io_simple_punch, NULL, NULL},
    {"VOS205: Simple near-epoch retrieval test", io_simple_near_epoch, NULL, NULL},
    {"VOS206: Simple scatter-gather list test, multiple update buffers", io_sgl_update, NULL, NULL},
    {"VOS207: Simple scatter-gather list test, multiple fetch buffers", io_sgl_fetch, NULL, NULL},
    {"VOS208: Extent hole test", io_fetch_hole, NULL, NULL},
    {"VOS220: 100K update/fetch/verify test", io_multiple_dkey, NULL, NULL},
    {"VOS222: overwrite test", io_idx_overwrite, NULL, NULL},
    {"VOS245.0: Object iter test (for oid)", oid_iter_test, oid_iter_test_setup, NULL},
    {"VOS245.1: Object iter test with anchor (for oid)", oid_iter_test_with_anchor,
     oid_iter_test_setup, NULL},
    {"VOS250.0: vos_iterate tests - Check single callback", vos_iterate_test, NULL, NULL},
    {"VOS250.1: vos_iterate with VOS_IT_AGG_LAST_WRITE", iter_agg_last_write_test, NULL, NULL},
    {"VOS280: Same Obj ID on two containers (obj_cache test)", io_simple_one_key_cross_container,
     NULL, NULL},
    {"VOS281.0: Fetch from non existent object", io_fetch_no_exist_object, NULL, NULL},
    {"VOS281.1: Fetch from non existent object with zero-copy", io_fetch_no_exist_object_zc, NULL,
     NULL},
    {"VOS282.0: Fetch from non existent dkey", io_fetch_no_exist_dkey, NULL, NULL},
    {"VOS282.1: Fetch from non existent dkey with zero-copy", io_fetch_no_exist_dkey_zc, NULL,
     NULL},
    {"VOS282.2: Accessing pool, container with same UUID", pool_cont_same_uuid, NULL, NULL},
    {"VOS299: Space overflow negative error test", io_pool_overflow_test, NULL,
     io_pool_overflow_teardown},
    {"VOS401.1: Fetch checksum of array value objects", io_csum_fetch_recx, NULL, NULL},
    {"VOS401.2: Fetch checksum with missing csum entries (no-csum entries visible)",
     io_csum_fetch_recx_missing_csum, NULL, NULL},
    {"VOS401.3: Fetch checksum of partially visible array extents", io_csum_fetch_recx_partial,
     NULL, NULL},
    {"VOS401.4: Refuse a checksum fetch of several arrays, with shadows or a recx list, an update",
     io_csum_fetch_recx_invalid, NULL, NULL},
    {"VOS401.5: Refuse a checksum fetch of several iods, whatever their types",
     io_csum_fetch_iods_invalid, NULL, NULL},
    {"VOS402.1: Copy the extents listed by a checksum fetch, distinct major epochs",
     io_csum_copy_distinct_epochs, NULL, NULL},
    {"VOS402.2: Copy the extents listed by a checksum fetch, same major epoch",
     io_csum_copy_same_epoch, NULL, NULL},
    {"VOS402.3: Copy the extents listed by a checksum fetch, extent of unaligned length on NVMe",
     io_csum_copy_nvme, NULL, NULL},
    {"VOS402.4: Copy the extents listed by a checksum fetch, many extents", io_csum_copy_many, NULL,
     NULL},
    {"VOS402.5: Copy the extents listed by a checksum fetch, 4 bytes records",
     io_csum_copy_rec_size, NULL, NULL},
    {"VOS402.6: Copy the extents listed by a checksum fetch, destination larger than the extent",
     io_csum_copy_larger_dest, NULL, NULL},
    {"VOS402.7: Copy the extents listed by a checksum fetch, one iod with several ranges",
     io_csum_copy_multi_recx, NULL, NULL},
    {"VOS402.8: Copy the extents listed by a checksum fetch, errors", io_csum_copy_errors, NULL,
     NULL},
    {"VOS402.9: Refuse a checksum fetch listing an array extent with a gang address",
     io_csum_fetch_recx_gang, NULL, NULL},
};

static const struct CMUnitTest iter_delete_tests[] = {
	{"VOS251.0: vos_iterate tests - object punch callback with aggregation at yield",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[0]},
	{"VOS251.1: vos_iterate tests - dkey punch callback preserves sibling iteration",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[1]},
	{"VOS251.2: vos_iterate tests - akey punch callback preserves sibling iteration",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[2]},
	{"VOS251.3: vos_iterate tests - object punch callback preserves sibling iteration",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[3]},
	{"VOS251.4: vos_iterate tests - object punch from SINGLE callback",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[4]},
	{"VOS251.5: vos_iterate tests - object punch from RECX post-callback",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[5]},
	{"VOS251.6: vos_iterate tests - object deleted in simulated scheduler-yield hook",
     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
     &iter_delete_configs[6]},
//	{"VOS251.7: vos_iterate tests - direct extent removal is busy while iterating",
//     iteration_continues_after_deletion, iter_delete_setup, iter_delete_teardown,
//     &iter_delete_configs[7]},
};

static const struct CMUnitTest int_tests[] = {
    {"VOS201: VOS object IO index", io_oi_test, NULL, NULL},
    {"VOS202: VOS object cache test", io_obj_cache_test, NULL, NULL},
    {"VOS202.1: Discard and aggregation iterator exclusion", io_obj_discard_agg_iter_test, NULL,
     NULL},
    {"VOS300.1: Test key query punch with subsequent update", io_query_key_punch_update, NULL,
     NULL},
    {"VOS300.2: Key query test", io_query_key, NULL, NULL},
    {"VOS300.3: Key query negative test", io_query_key_negative, NULL, NULL},
    {"VOS300.4: Gang SV update/fetch test", gang_sv_test, NULL, NULL},
    {"VOS400.1: Fetch checksum of a single value object", io_csum_fetch_single, NULL, NULL},
    {"VOS400.2: vos_fetch_begin records the stored SV epoch in the fetch handle", io_csum_sv_epoch,
     NULL, NULL},
};

static int
run_oclass_tests(const char *cfg)
{
	char        test_name[DTS_CFG_MAX];
	const char *akey = "hashed";
	const char *dkey = "hashed";
	int         rc;

	vts_nest_iterators = false;

	if (is_daos_obj_type_set(init_type, DAOS_OT_DKEY_UINT64))
		dkey = "uint";
	if (is_daos_obj_type_set(init_type, DAOS_OT_DKEY_LEXICAL))
		dkey = "lex";
	if (is_daos_obj_type_set(init_type, DAOS_OT_AKEY_UINT64))
		akey = "uint";
	if (is_daos_obj_type_set(init_type, DAOS_OT_AKEY_LEXICAL))
		akey = "lex";

	dts_create_config(test_name, "IO_oclass tests (dkey=%-6s akey=%s) %s", dkey, akey, cfg);
	D_PRINT("Running %s\n", test_name);

	rc = cmocka_run_group_tests_name(test_name, io_tests, setup_io, teardown_io);

	dts_create_config(test_name, "IO iterator deletion tests (dkey=%-6s akey=%s) %s", dkey,
			  akey, cfg);
	rc += cmocka_run_group_tests_name(test_name, iter_delete_tests, NULL, NULL);

	dts_create_config(test_name, "IO_iterator tests (nested=false dkey=%-6s akey=%s) %s", dkey,
			  akey, cfg);

	rc += cmocka_run_group_tests_name(test_name, iterator_tests, setup_io, teardown_io);

	dts_create_config(test_name, "IO_iterator tests (nested=true dkey=%-6s akey=%s) %s", dkey,
			  akey, cfg);

	vts_nest_iterators = true;

	rc += cmocka_run_group_tests_name(test_name, iterator_tests, setup_io, teardown_io);

	return rc;
}

static int
run_single_class_tests(const char *cfg)
{
	char test_name[DTS_CFG_MAX];

	dts_create_config(test_name, "IO single oclass tests %s", cfg);
	D_PRINT("Running %s\n", test_name);

	return cmocka_run_group_tests_name(test_name, int_tests, setup_io, teardown_io);
}

int
run_io_test(int *types, int num_types, int keys, const char *cfg)
{
	int rc = 0;
	int i;

	init_num_keys = VTS_IO_KEYS;
	if (keys)
		init_num_keys = keys;

	/** key query tests require integer classes, other general tests don't care */
	init_type = DAOS_OT_MULTI_UINT64;

	rc = run_single_class_tests(cfg);

	for (i = 0; i < num_types; i++) {
		init_type = types[i];
		rc += run_oclass_tests(cfg);
	}

	return rc;
}
