/**
 * (C) Copyright 2018-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of daos
 *
 * vos/vos_io.c
 */
#define D_LOGFAC	DD_FAC(vos)

#include <daos/common.h>
#include <daos/checksum.h>
#include <daos/btree.h>
#include <daos_types.h>
#include <daos_srv/vos.h>
#include <daos.h>
#include "vos_internal.h"
#include "evt_priv.h"
#include <daos/mem.h>

struct vos_sv_addr {
	umem_off_t	sa_umoff;	/* SV record address */
	bio_addr_t	sa_addr;	/* SV payload address */
};

/** Whole physical extent of an array entry listed by a VOS_OF_FETCH_CSUM fetch */
struct vos_ext_addr {
	/** address of the first byte of the physical extent */
	bio_addr_t ea_addr;
	/** length of the physical extent in bytes */
	uint64_t   ea_len;
};

/** I/O context */
struct vos_io_context {
	EVT_ENT_ARRAY_LG_PTR(ic_ent_array);
	/** The epoch bound including uncertainty */
	daos_epoch_t		 ic_bound;
	daos_epoch_range_t	 ic_epr;
	/** Actual stored epoch of the single value found during fetch; 0 if none was fetched */
	daos_epoch_t              ic_sv_epoch;
	daos_unit_oid_t		 ic_oid;
	struct vos_container	*ic_cont;
	daos_iod_t		*ic_iods;
	struct dcs_iod_csums	*ic_iod_csums;
	/** reference on the object */
	struct vos_object        *ic_obj;
	/** BIO descriptor, has ic_iod_nr SGLs */
	struct bio_desc		*ic_biod;
	struct vos_ts_set	*ic_ts_set;
	/** Checksums for bio_iovs in \ic_biod */
	struct dcs_ci_list	 ic_csum_list;
	/** current dkey info */
	struct vos_ilog_info	 ic_dkey_info;
	/** current akey info */
	struct vos_ilog_info	 ic_akey_info;
	/** cursor of SGL & IOV in BIO descriptor */
	unsigned int		 ic_sgl_at;
	unsigned int		 ic_iov_at;
	/** reserved SCM extents */
	struct umem_rsrvd_act	*ic_rsrvd_scm;
	/** reserved offsets for SCM update */
	umem_off_t		*ic_umoffs;
	unsigned int		 ic_umoffs_cnt;
	/** reserved SV addresses */
	struct vos_sv_addr	*ic_sv_addrs;
	unsigned int		 ic_sv_addr_cnt;
	unsigned int		 ic_sv_addr_at;
	/** reserved NVMe extents */
	d_list_t		 ic_blk_exts;
	daos_size_t		 ic_space_held[DAOS_MEDIA_MAX];
	/** number DAOS IO descriptors */
	unsigned int		 ic_iod_nr;
	/** deduplication threshold size */
	uint32_t		 ic_dedup_th;
	/** dedup entries to be inserted after transaction done */
	d_list_t		 ic_dedup_entries;
	/** duped SG lists for dedup verify */
	struct bio_sglist	*ic_dedup_bsgls;
	/** bulk data buffers for dedup verify */
	struct bio_desc		**ic_dedup_bufs;
	/** the total size of the IO */
	uint64_t		 ic_io_size;
	/** flags */
	unsigned int              ic_update : 1, ic_size_fetch : 1, ic_save_recx : 1,
	    ic_dedup        : 1, /** candidate for dedup */
	    ic_dedup_verify : 1, ic_read_ts_only : 1, ic_check_existence : 1, ic_remove : 1,
	    ic_skip_fetch : 1, ic_agg_needed : 1, ic_skip_akey_support : 1, ic_rebuild : 1,
	    ic_csum_fetch : 1, ic_ec : 1; /**< see VOS_OF_EC */
	/**
	 * Input shadow recx lists, one for each iod. Now only used for degraded
	 * mode EC obj fetch handling.
	 */
	struct daos_recx_ep_list *ic_shadows;
	/**
	 * Output recx/epoch lists, one for each iod. To save the recx list when
	 * vos_fetch_begin() with VOS_OF_FETCH_RECX_LIST flag. User can get it
	 * by vos_ioh2recx_list() and shall free it by daos_recx_ep_list_free().
	 */
	struct daos_recx_ep_list *ic_recx_lists;
	/**
	 * Physical extents of the entries of the recx list of a VOS_OF_FETCH_CSUM fetch.
	 * Read by vos_ioh_recx_copy().
	 */
	struct vos_ext_addr      *ic_ext_addrs;
	unsigned int              ic_ext_addr_nr;
	unsigned int              ic_ext_addr_cap;
};

struct dedup_entry {
	d_list_t	 de_link;
	uint8_t		*de_csum_buf;
	uint16_t	 de_csum_type;
	int		 de_csum_len;
	bio_addr_t	 de_addr;
	size_t           de_data_len;
	int		 de_ref;
};

static inline struct dedup_entry *
dedup_rlink2entry(d_list_t *rlink)
{
	return container_of(rlink, struct dedup_entry, de_link);
}

static bool
dedup_key_cmp(struct d_hash_table *htable, d_list_t *rlink,
	      const void *key, unsigned int csum_len)
{
	struct dedup_entry	*entry = dedup_rlink2entry(rlink);
	struct dcs_csum_info	*csum = (struct dcs_csum_info *)key;

	D_ASSERT(entry->de_csum_len != 0);
	D_ASSERT(csum_len != 0);

	/** different containers might use different checksum algorithm */
	if (entry->de_csum_type != csum->cs_type)
		return false;

	/** overall checksum size (for all chunks) should match */
	if (entry->de_csum_len != csum_len)
		return false;

	D_ASSERT(csum->cs_csum != NULL);
	D_ASSERT(entry->de_csum_buf != NULL);

	return memcmp(entry->de_csum_buf, csum->cs_csum, csum_len) == 0;
}

static uint32_t
dedup_key_hash(struct d_hash_table *htable, const void *key,
	       unsigned int csum_len)
{
	struct dcs_csum_info	*csum = (struct dcs_csum_info *)key;

	D_ASSERT(csum_len != 0);
	D_ASSERT(csum->cs_csum != NULL);

	return d_hash_string_u32((const char *)csum->cs_csum, csum_len);
}

static void
dedup_rec_addref(struct d_hash_table *htable, d_list_t *rlink)
{
	struct dedup_entry	*entry = dedup_rlink2entry(rlink);

	entry->de_ref++;
}

static bool
dedup_rec_decref(struct d_hash_table *htable, d_list_t *rlink)
{
	struct dedup_entry	*entry = dedup_rlink2entry(rlink);

	D_ASSERT(entry->de_ref > 0);
	entry->de_ref--;

	return entry->de_ref == 0;
}

static void
dedup_rec_free(struct d_hash_table *htable, d_list_t *rlink)
{
	struct dedup_entry	*entry = dedup_rlink2entry(rlink);

	D_ASSERT(entry->de_ref == 0);
	D_ASSERT(entry->de_csum_buf != NULL);

	D_FREE(entry->de_csum_buf);
	D_FREE(entry);
}

static d_hash_table_ops_t dedup_hash_ops = {
	.hop_key_cmp	= dedup_key_cmp,
	.hop_key_hash	= dedup_key_hash,
	.hop_rec_addref	= dedup_rec_addref,
	.hop_rec_decref	= dedup_rec_decref,
	.hop_rec_free	= dedup_rec_free,
};

int
vos_dedup_init(struct vos_pool *pool)
{
	int	rc;

	rc = d_hash_table_create(D_HASH_FT_NOLOCK, 13, /* 8k buckets */
				 NULL, &dedup_hash_ops,
				 &pool->vp_dedup_hash);

	if (rc)
		D_ERROR(DF_UUID ": Init dedup hash failed. " DF_RC "\n", DP_UUID(pool->vp_id),
			DP_RC(rc));
	return rc;
}

void
vos_dedup_fini(struct vos_pool *pool)
{
	if (pool->vp_dedup_hash) {
		d_hash_table_destroy(pool->vp_dedup_hash, true);
		pool->vp_dedup_hash = NULL;
	}
}

void
vos_dedup_invalidate(struct vos_pool *pool)
{
	vos_dedup_fini(pool);
	vos_dedup_init(pool);
}

static bool
vos_dedup_lookup(struct vos_pool *pool, struct dcs_csum_info *csum,
		 daos_size_t csum_len, struct bio_iov *biov)
{
	struct dedup_entry	*entry;
	d_list_t		*rlink;

	if (!ci_is_valid(csum))
		return false;

	rlink = d_hash_rec_find(pool->vp_dedup_hash, csum, csum_len);
	if (rlink == NULL)
		return false;

	entry = dedup_rlink2entry(rlink);
	if (biov) {
		biov->bi_addr = entry->de_addr;
		BIO_ADDR_SET_DEDUP(&biov->bi_addr);
		biov->bi_data_len = entry->de_data_len;
		D_DEBUG(DB_IO, "Found dedup entry\n");
	}

	D_ASSERT(entry->de_ref > 1);

	d_hash_rec_decref(pool->vp_dedup_hash, rlink);

	return true;
}

static void
vos_dedup_update(struct vos_pool *pool, struct dcs_csum_info *csum,
		 daos_size_t csum_len, struct bio_iov *biov, d_list_t *list)
{
	struct dedup_entry	*entry;

	if (!ci_is_valid(csum) || csum_len == 0 ||
	    BIO_ADDR_IS_DEDUP(&biov->bi_addr))
		return;

	/* NVMe extent dedup isn't supported yet */
	if (bio_addr_is_hole(&biov->bi_addr) || bio_iov2media(biov) != DAOS_MEDIA_SCM)
		return;

	if (vos_dedup_lookup(pool, csum, csum_len, NULL))
		return;

	D_ALLOC_PTR(entry);
	if (entry == NULL) {
		return;
	}
	D_INIT_LIST_HEAD(&entry->de_link);

	D_ASSERT(csum_len != 0);
	D_ALLOC(entry->de_csum_buf, csum_len);
	if (entry->de_csum_buf == NULL) {
		D_FREE(entry);
		return;
	}
	entry->de_csum_len	= csum_len;
	entry->de_csum_type	= csum->cs_type;
	entry->de_addr		= biov->bi_addr;
	entry->de_data_len	= biov->bi_data_len;
	memcpy(entry->de_csum_buf, csum->cs_csum, csum_len);

	d_list_add_tail(&entry->de_link, list);
	D_DEBUG(DB_IO, "Inserted dedup entry in list\n");
}

static void
vos_dedup_process(struct vos_pool *pool, d_list_t *list, bool abort)
{
	struct dedup_entry	*entry, *tmp;
	struct dcs_csum_info	 csum = { 0 };
	int			 rc;

	d_list_for_each_entry_safe(entry, tmp, list, de_link) {
		d_list_del_init(&entry->de_link);

		if (abort)
			goto free_entry;

		/*
		 * No yield since vos_dedup_update() is called, so it's safe
		 * to insert entries to hash without checking.
		 */
		csum.cs_csum = entry->de_csum_buf;
		csum.cs_type = entry->de_csum_type;

		rc = d_hash_rec_insert(pool->vp_dedup_hash, &csum,
				       entry->de_csum_len, &entry->de_link,
				       false);
		if (rc == 0) {
			D_DEBUG(DB_IO, "Inserted dedup entry\n");
			continue;
		}
		D_ERROR("Insert dedup entry failed. "DF_RC"\n", DP_RC(rc));
free_entry:
		D_FREE(entry->de_csum_buf);
		D_FREE(entry);
	}
}

static void
vos_dedup_free_bsgl(struct vos_io_context *ioc, unsigned int sgl_idx,
		    unsigned int *buf_idx)
{
	struct bio_sglist	*bsgl_dup;
	int			 i;

	D_ASSERT(*buf_idx >= sgl_idx);
	bsgl_dup = &ioc->ic_dedup_bsgls[sgl_idx];
	D_ASSERT(bsgl_dup != NULL);

	for (i = 0; i < bsgl_dup->bs_nr_out; i++) {
		struct bio_iov	*biov = &bsgl_dup->bs_iovs[i];

		if (biov->bi_buf == NULL)
			goto next;

		D_ASSERT(!BIO_ADDR_IS_DEDUP(&biov->bi_addr));
		if (!BIO_ADDR_IS_DEDUP_BUF(&biov->bi_addr))
			goto next;

		biov->bi_buf = NULL;
		D_ASSERT(ioc->ic_dedup_bufs[*buf_idx] != NULL);
		bio_buf_free(ioc->ic_dedup_bufs[*buf_idx]);
		ioc->ic_dedup_bufs[*buf_idx] = NULL;
next:
		D_ASSERT(ioc->ic_dedup_bufs[*buf_idx] == NULL);
		(*buf_idx)++;
	}
	bio_sgl_fini(bsgl_dup);
}

static struct vos_io_context *
vos_ioh2ioc(daos_handle_t ioh)
{
	return (struct vos_io_context *)ioh.cookie;
}

static void
vos_dedup_verify_fini(daos_handle_t ioh)
{
	struct vos_io_context	*ioc;
	unsigned int		 buf_idx = 0;
	int			 i;

	D_ASSERT(daos_handle_is_valid(ioh));
	ioc = vos_ioh2ioc(ioh);

	if (ioc->ic_dedup_bsgls == NULL) {
		D_ASSERT(ioc->ic_dedup_bufs == NULL);
		return;
	}

	D_ASSERT(ioc->ic_dedup_verify);
	D_ASSERT(ioc->ic_dedup_bufs != NULL);

	for (i = 0; i < ioc->ic_iod_nr; i++)
		vos_dedup_free_bsgl(ioc, i, &buf_idx);

	D_FREE(ioc->ic_dedup_bsgls);
	D_FREE(ioc->ic_dedup_bufs);
}

static int
vos_dedup_dup_bsgl(struct vos_io_context *ioc, unsigned int sgl_idx,
		   unsigned int *buf_idx, void *bulk_ctxt,
		   unsigned int bulk_perm)
{
	struct bio_io_context	*bioc;
	struct bio_desc		*buf;
	struct bio_sglist	*bsgl, *bsgl_dup;
	int			 i, rc;

	D_ASSERT(ioc->ic_dedup_verify);
	D_ASSERT(*buf_idx >= sgl_idx);

	bsgl = bio_iod_sgl(ioc->ic_biod, sgl_idx);
	D_ASSERT(bsgl != NULL);
	bsgl_dup = &ioc->ic_dedup_bsgls[sgl_idx];
	D_ASSERT(bsgl_dup != NULL);

	rc = bio_sgl_init(bsgl_dup, bsgl->bs_nr_out);
	if (rc != 0)
		return rc;

	bsgl_dup->bs_nr_out = bsgl->bs_nr_out;

	bioc = vos_data_ioctxt(ioc->ic_cont->vc_pool);
	for (i = 0; i < bsgl->bs_nr_out; i++) {
		struct bio_iov	*biov = &bsgl->bs_iovs[i];
		struct bio_iov	*biov_dup = &bsgl_dup->bs_iovs[i];

		if (bio_iov2buf(biov) == NULL)
			goto next;

		*biov_dup = *biov;
		/* Original biov isn't deduped, don't duplicate buffer */
		if (!BIO_ADDR_IS_DEDUP(&biov->bi_addr))
			goto next;

		D_ASSERT(bio_iov2len(biov) != 0);
		buf = bio_buf_alloc(bioc, bio_iov2len(biov), bulk_ctxt,
				    bulk_perm);
		if (buf == NULL) {
			D_ERROR("Failed to alloc "DF_U64" bytes\n",
				bio_iov2len(biov));
			/* clear original/copied buffer addr */
			biov_dup->bi_buf = NULL;
			return -DER_NOMEM;
		}
		ioc->ic_dedup_bufs[*buf_idx] = buf;

		biov_dup->bi_buf = bio_buf_addr(buf);
		D_ASSERT(biov_dup->bi_buf != NULL);

		BIO_ADDR_CLEAR_DEDUP(&biov_dup->bi_addr);
		BIO_ADDR_SET_DEDUP_BUF(&biov_dup->bi_addr);
		biov_dup->bi_addr.ba_off = UMOFF_NULL;
next:
		(*buf_idx)++;
	}

	return 0;
}

int
vos_dedup_verify_init(daos_handle_t ioh, void *bulk_ctxt,
		      unsigned int bulk_perm)
{
	struct vos_io_context	*ioc;
	struct bio_sglist	*bsgl;
	unsigned int		 buf_idx = 0;
	int			 i, rc = 0;

	D_ASSERT(daos_handle_is_valid(ioh));
	ioc = vos_ioh2ioc(ioh);

	if (!ioc->ic_dedup_verify)
		return 0;

	D_ASSERT(ioc->ic_dedup_bsgls == NULL);
	D_ALLOC_ARRAY(ioc->ic_dedup_bsgls, ioc->ic_iod_nr);
	if (ioc->ic_dedup_bsgls == NULL)
		return -DER_NOMEM;

	for (i = 0; i < ioc->ic_iod_nr; i++) {
		bsgl = bio_iod_sgl(ioc->ic_biod, i);
		D_ASSERT(bsgl != NULL);

		buf_idx += bsgl->bs_nr_out;
	}

	D_ASSERT(buf_idx > 0);
	D_ALLOC_ARRAY(ioc->ic_dedup_bufs, buf_idx);
	if (ioc->ic_dedup_bufs == NULL) {
		D_FREE(ioc->ic_dedup_bsgls);
		return -DER_NOMEM;
	}

	buf_idx = 0;
	for (i = 0; i < ioc->ic_iod_nr; i++) {
		rc = vos_dedup_dup_bsgl(ioc, i, &buf_idx,
					bulk_ctxt, bulk_perm);
		if (rc)
			break;
	}

	if (rc)
		vos_dedup_verify_fini(ioh);

	return rc;
}

static inline struct umem_instance *
vos_ioc2umm(struct vos_io_context *ioc)
{
	return &ioc->ic_cont->vc_pool->vp_umm;
}

static daos_handle_t
vos_ioc2ioh(struct vos_io_context *ioc)
{
	daos_handle_t ioh;

	ioh.cookie = (uint64_t)ioc;
	return ioh;
}

static void
iod_empty_sgl(struct vos_io_context *ioc, unsigned int sgl_at)
{
	struct bio_sglist *bsgl;

	D_ASSERT(sgl_at < ioc->ic_iod_nr);
	ioc->ic_iods[sgl_at].iod_size = 0;
	bsgl = bio_iod_sgl(ioc->ic_biod, sgl_at);
	bsgl->bs_nr_out = 0;
}

static void
vos_ioc_reserve_fini(struct vos_io_context *ioc)
{
	if (ioc->ic_rsrvd_scm != NULL) {
		D_ASSERT(umem_rsrvd_act_cnt(ioc->ic_rsrvd_scm) == 0);
		umem_rsrvd_act_free(&ioc->ic_rsrvd_scm);
	}

	D_ASSERT(d_list_empty(&ioc->ic_blk_exts));
	D_ASSERT(d_list_empty(&ioc->ic_dedup_entries));
	D_FREE(ioc->ic_umoffs);
	D_FREE(ioc->ic_sv_addrs);
}

static int
vos_ioc_reserve_init(struct vos_io_context *ioc, struct dtx_handle *dth)
{
	struct umem_rsrvd_act	*scm;
	int			 total_acts = 0;
	unsigned int		 gang_nr, sv_nr = 0;
	int			 i;

	if (!ioc->ic_update)
		return 0;

	for (i = 0; i < ioc->ic_iod_nr; i++) {
		daos_iod_t *iod = &ioc->ic_iods[i];

		if (iod->iod_type == DAOS_IOD_SINGLE) {
			gang_nr = vos_irec_gang_nr(ioc->ic_cont->vc_pool, iod->iod_size);
			if (gang_nr > UINT8_MAX) {
				D_ERROR("Too large SV:"DF_U64", gang_nr:%u\n",
					iod->iod_size, gang_nr);
				return -DER_REC2BIG;
			}
			total_acts += gang_nr;
			sv_nr++;
		}
		total_acts += iod->iod_nr;
	}

	if (sv_nr > 0) {
		D_ALLOC_ARRAY(ioc->ic_sv_addrs, sv_nr);
		if (ioc->ic_sv_addrs == NULL)
			return -DER_NOMEM;
		ioc->ic_sv_addr_cnt = sv_nr;
	}

	D_ALLOC_ARRAY(ioc->ic_umoffs, total_acts);
	if (ioc->ic_umoffs == NULL)
		return -DER_NOMEM;

	if (vos_ioc2umm(ioc)->umm_ops->mo_reserve == NULL)
		return 0;

	umem_rsrvd_act_alloc(vos_ioc2umm(ioc), &ioc->ic_rsrvd_scm, total_acts);
	if (ioc->ic_rsrvd_scm == NULL)
		return -DER_NOMEM;

	if (!dtx_is_valid_handle(dth) || dth->dth_deferred == NULL)
		return 0;

	/** Reserve enough space for any deferred actions */
	umem_rsrvd_act_alloc(vos_ioc2umm(ioc), &scm, total_acts);
	if (scm == NULL) {
		D_FREE(ioc->ic_rsrvd_scm);
		return -DER_NOMEM;
	}

	dth->dth_deferred[dth->dth_deferred_cnt++] = scm;

	return 0;
}

static void
vos_ioc_destroy(struct vos_io_context *ioc, bool evict)
{
	if (ioc->ic_biod != NULL)
		bio_iod_free(ioc->ic_biod);

	dcs_csum_info_list_fini(&ioc->ic_csum_list);
	D_FREE(ioc->ic_ext_addrs);

	if (ioc->ic_obj)
		vos_obj_release(ioc->ic_obj, 0, evict);

	vos_ioc_reserve_fini(ioc);
	vos_ilog_fetch_finish(&ioc->ic_dkey_info);
	vos_ilog_fetch_finish(&ioc->ic_akey_info);
	vos_cont_decref(ioc->ic_cont);
	vos_ts_set_free(ioc->ic_ts_set);
	D_FREE(ioc);
}

static int
vos_check_akeys(int iod_nr, daos_iod_t *iods)
{
	int i, j;

	if (iod_nr == 0)
		return 0;

	for (i = 0; i < iod_nr - 1; i++) {
		for (j = i + 1; j < iod_nr; j++) {
			if (iods[i].iod_name.iov_len != iods[j].iod_name.iov_len)
				continue;

			if (iods[i].iod_name.iov_buf == iods[j].iod_name.iov_buf)
				return -DER_NO_PERM;

			if (iods[i].iod_name.iov_buf == NULL || iods[j].iod_name.iov_buf == NULL)
				continue;

			if (memcmp(iods[i].iod_name.iov_buf, iods[j].iod_name.iov_buf,
				   iods[i].iod_name.iov_len) == 0)
				return -DER_NO_PERM;
		}
	}

	return 0;
}

/**
 * A VOS_OF_FETCH_CSUM fetch lists the extents in the recx list and their checksums in the checksum
 * info list, in the same order, only for a request that is:
 * - a fetch: the VOS_OF_FETCH_CSUM flag has no meaning for an update;
 * - of one iod: each iod has its own recx list, but there is one checksum info list;
 * - without shadow: it adds DRT_SHADOW entries, which have no checksum, to the recx list;
 * - without VOS_OF_FETCH_RECX_LIST: it also fills the recx list, with the selected ranges.
 *
 * vos_ioh_recx_copy() takes the index of an entry of the recx list as the index of its extent, so
 * it needs the same.
 */
static bool
vos_csum_fetch_valid(bool read_only, unsigned int iod_nr, const struct daos_recx_ep_list *shadows,
		     uint32_t vos_flags)
{
	return read_only && iod_nr == 1 && shadows == NULL &&
	       (vos_flags & VOS_OF_FETCH_RECX_LIST) == 0;
}

static int
vos_ioc_create(daos_handle_t coh, daos_unit_oid_t oid, bool read_only,
	       daos_epoch_t epoch, unsigned int iod_nr,
	       daos_iod_t *iods, struct dcs_iod_csums *iod_csums,
	       uint32_t vos_flags, struct daos_recx_ep_list *shadows,
	       uint32_t dedup_th, struct dtx_handle *dth,
	       struct vos_io_context **ioc_pp)
{
	struct vos_container	*cont;
	struct vos_io_context	*ioc = NULL;
	struct bio_io_context	*bioc;
	daos_epoch_t		 bound;
	uint64_t		 cflags = 0;
	int			 i, rc;
	bool                     skip_akey_support = false;

	if (iod_nr == 0 &&
	    !(vos_flags &
	      (VOS_OF_FETCH_SET_TS_ONLY | VOS_OF_FETCH_CHECK_EXISTENCE))) {
		D_ERROR("Invalid iod_nr (0).\n");
		rc = -DER_IO_INVAL;
		goto error;
	}

	/* Refused before any allocation, whatever the data: a client chooses these flags */
	if ((vos_flags & VOS_OF_FETCH_CSUM) &&
	    !vos_csum_fetch_valid(read_only, iod_nr, shadows, vos_flags)) {
		D_ERROR("VOS_OF_FETCH_CSUM needs a fetch of one iod, no shadow and no "
			"VOS_OF_FETCH_RECX_LIST (update %d, iods %u, shadows %d, flags 0x%x)\n",
			!read_only, iod_nr, shadows != NULL, vos_flags);
		rc = -DER_INVAL;
		goto error;
	}

	cont = vos_hdl2cont(coh);
	if (vos_obj_skip_akey_supported(cont, oid))
		skip_akey_support = true;

	if (!read_only) {
		if (skip_akey_support) {
			/** No need to do full check in this case since
			 * writing akey twice in same operation is not allowed.
			 */
			rc = 0;
			if (iod_nr != 1)
				rc = -DER_NO_PERM;
		} else {
			rc = vos_check_akeys(iod_nr, iods);
		}
		if (rc != 0) {
			D_ERROR("Detected duplicate akeys, operation not allowed\n");
			return rc;
		}
	}

	D_ALLOC_PTR(ioc);
	if (ioc == NULL)
		return -DER_NOMEM;

	ioc->ic_io_size = 0;
	ioc->ic_iod_nr = iod_nr;
	ioc->ic_iods = iods;
	ioc->ic_epr.epr_hi = dtx_is_real_handle(dth) ? dth->dth_epoch : epoch;
	bound              = dtx_is_real_handle(dth) ? dth->dth_epoch_bound : epoch;
	ioc->ic_bound = MAX(bound, ioc->ic_epr.epr_hi);
	ioc->ic_epr.epr_lo = 0;
	ioc->ic_oid = oid;
	ioc->ic_cont       = cont;
	vos_cont_addref(cont);
	ioc->ic_update = !read_only;
	ioc->ic_size_fetch = ((vos_flags & VOS_OF_FETCH_SIZE_ONLY) != 0);
	ioc->ic_save_recx = ((vos_flags & VOS_OF_FETCH_RECX_LIST) != 0);
	ioc->ic_dedup = ((vos_flags & VOS_OF_DEDUP) != 0);
	ioc->ic_dedup_verify = ((vos_flags & VOS_OF_DEDUP_VERIFY) != 0);
	ioc->ic_skip_fetch = ((vos_flags & VOS_OF_SKIP_FETCH) != 0);
	ioc->ic_agg_needed = 0; /** Will be set if we detect a need for aggregation */
	ioc->ic_skip_akey_support = skip_akey_support ? 1 : 0;
	ioc->ic_dedup_th = dedup_th;
	if (vos_flags & VOS_OF_FETCH_CHECK_EXISTENCE)
		ioc->ic_read_ts_only = ioc->ic_check_existence = 1;
	else if (vos_flags & VOS_OF_FETCH_SET_TS_ONLY)
		ioc->ic_read_ts_only = 1;
	ioc->ic_remove = ((vos_flags & VOS_OF_REMOVE) != 0);
	ioc->ic_ec = ((vos_flags & VOS_OF_EC) != 0);
	ioc->ic_rebuild    = ((vos_flags & VOS_OF_REBUILD) != 0);
	ioc->ic_csum_fetch = ((vos_flags & VOS_OF_FETCH_CSUM) != 0);
	ioc->ic_umoffs_cnt = 0;
	ioc->ic_iod_csums = iod_csums;
	vos_ilog_fetch_init(&ioc->ic_dkey_info);
	vos_ilog_fetch_init(&ioc->ic_akey_info);
	D_INIT_LIST_HEAD(&ioc->ic_blk_exts);
	ioc->ic_shadows = shadows;
	D_INIT_LIST_HEAD(&ioc->ic_dedup_entries);

	rc = vos_ioc_reserve_init(ioc, dth);
	if (rc != 0)
		goto error;

	if (dtx_is_valid_handle(dth)) {
		if (read_only) {
			cflags = VOS_TS_READ_AKEY;
			if (vos_flags & VOS_OF_COND_DKEY_FETCH)
				cflags |= VOS_TS_READ_DKEY;
		} else {
			cflags = VOS_TS_WRITE_AKEY;
			if (vos_flags & VOS_COND_AKEY_UPDATE_MASK)
				cflags |= VOS_TS_READ_AKEY;
			/** This can be improved but for now, keep it simple.
			 *  It will mean updating read timestamps on any akeys
			 *  that don't have a condition set.
			 */
			if (vos_flags & VOS_OF_COND_PER_AKEY)
				cflags |= VOS_TS_READ_AKEY;
			if (vos_flags & VOS_COND_DKEY_UPDATE_MASK)
				cflags |= VOS_TS_READ_DKEY;
		}
	}

	rc = vos_ts_set_allocate(&ioc->ic_ts_set, vos_flags, cflags, iod_nr,
				 dth, cont->vc_pool->vp_sysdb);
	if (rc != 0)
		goto error;

	if (ioc->ic_read_ts_only || ioc->ic_check_existence) {
		*ioc_pp = ioc;
		return 0;
	}

	bioc = vos_data_ioctxt(cont->vc_pool);
	ioc->ic_biod = bio_iod_alloc(bioc, vos_ioc2umm(ioc), iod_nr,
			read_only ? BIO_IOD_TYPE_FETCH : BIO_IOD_TYPE_UPDATE);
	if (ioc->ic_biod == NULL) {
		rc = -DER_NOMEM;
		goto error;
	}

	rc = dcs_csum_info_list_init(&ioc->ic_csum_list, iod_nr);
	if (rc != 0)
		goto error;

	for (i = 0; i < iod_nr; i++) {
		int iov_nr = iods[i].iod_nr;
		unsigned int gang_nr;
		struct bio_sglist *bsgl;

		if (iods[i].iod_type == DAOS_IOD_SINGLE) {
			if (iov_nr != 1) {
				D_ERROR("Invalid iod_nr=%d, iod_type %d.\n",
					iov_nr, iods[i].iod_type);
				rc = -DER_IO_INVAL;
				goto error;
			}

			gang_nr = vos_irec_gang_nr(cont->vc_pool, iods[i].iod_size);
			if (gang_nr > UINT8_MAX) {
				D_ERROR("Too large SV:"DF_U64", gang_nr:%u\n",
					iods[i].iod_size, gang_nr);
				rc = -DER_REC2BIG;
				goto error;
			}
			if (gang_nr > 1)
				iov_nr = gang_nr;
		}

		/* Don't bother to initialize SGLs for size fetch */
		if (ioc->ic_size_fetch || ioc->ic_csum_fetch)
			continue;

		bsgl = bio_iod_sgl(ioc->ic_biod, i);
		rc = bio_sgl_init(bsgl, iov_nr);
		if (rc != 0)
			goto error;
	}

	*ioc_pp = ioc;
	return 0;
error:
	if (ioc != NULL)
		vos_ioc_destroy(ioc, false);
	return rc;
}

static int
iod_fetch(struct vos_io_context *ioc, struct bio_iov *biov)
{
	struct bio_sglist *bsgl;
	int iov_nr, iov_at;

	if (ioc->ic_size_fetch || ioc->ic_csum_fetch)
		return 0;

	bsgl = bio_iod_sgl(ioc->ic_biod, ioc->ic_sgl_at);
	D_ASSERT(bsgl != NULL);
	iov_nr = bsgl->bs_nr;
	iov_at = ioc->ic_iov_at;

	D_ASSERT(iov_nr > iov_at);
	D_ASSERT(iov_nr >= bsgl->bs_nr_out);

	if (iov_at == iov_nr - 1) {
		struct bio_iov *biovs;

		D_REALLOC_ARRAY(biovs, bsgl->bs_iovs, iov_nr, iov_nr * 2);
		if (biovs == NULL)
			return -DER_NOMEM;

		bsgl->bs_iovs = biovs;
		bsgl->bs_nr = iov_nr * 2;
	}

	bsgl->bs_iovs[iov_at] = *biov;
	bsgl->bs_nr_out++;
	ioc->ic_iov_at++;
	return 0;
}

/** Save the checksum to a list that can be retrieved later */
static int
save_csum(struct vos_io_context *ioc, struct dcs_csum_info *csum_info,
	  struct evt_entry *entry, daos_size_t rec_size)
{
	struct dcs_csum_info ci_duplicate;

	if (ioc->ic_size_fetch)
		return 0;

	/*
	 * Single value: entry is NULL (no physical extent to trim against), the checksum is
	 * always saved whole.
	 */
	if (entry == NULL)
		return dcs_csum_info_save(&ioc->ic_csum_list, csum_info);

	/*
	 * A csum-only fetch has no data and reports the whole physical extent instead (see
	 * akey_fetch_recx()), so its checksum is kept whole.
	 */
	if (ioc->ic_csum_fetch)
		return dcs_csum_info_save(&ioc->ic_csum_list, csum_info);

	/*
	 * Regular fetch returns only the visible part of the extent (its bio_iov starts at
	 * en_sel_ext.ex_lo), so the checksums of hidden or out-of-range leading chunks are
	 * dropped to stay aligned with the data.
	 */
	ci_duplicate = *csum_info;
	evt_entry_csum_update(&entry->en_ext, &entry->en_sel_ext, &ci_duplicate, rec_size);
	return dcs_csum_info_save(&ioc->ic_csum_list, &ci_duplicate);
}

static int
iod_gang_fetch(struct vos_io_context *ioc, struct bio_iov *biov)
{
	struct bio_iov	sub_iov = { 0 };
	uint64_t	tot_len;
	uint32_t	data_len;
	int		i, rc = 0;

	if (ioc->ic_size_fetch || ioc->ic_csum_fetch)
		return 0;

	if (biov->bi_addr.ba_gang_nr < 2) {
		D_ERROR("Invalid gang address nr:%u\n", biov->bi_addr.ba_gang_nr);
		return -DER_INVAL;
	}

	tot_len = bio_iov2len(biov);
	if (tot_len == 0) {
		D_ERROR("Invalid gang addr, nr:%u, rsize:"DF_U64"\n",
			biov->bi_addr.ba_gang_nr, bio_iov2len(biov));
		return -DER_INVAL;
	}

	for (i = 0; i < biov->bi_addr.ba_gang_nr; i++) {
		bio_gaddr_get(vos_ioc2umm(ioc), &biov->bi_addr, i, &sub_iov.bi_addr.ba_type,
			      &data_len, &sub_iov.bi_addr.ba_off);

		bio_iov_set_len(&sub_iov, data_len);
		if (tot_len < data_len) {
			D_ERROR("Invalid gang addr[%d], nr:%u, rsize:"DF_U64", len:"DF_U64"/%u\n",
				i, biov->bi_addr.ba_gang_nr, bio_iov2len(biov), tot_len, data_len);
			return -DER_INVAL;
		}
		tot_len -= data_len;

		rc = iod_fetch(ioc, &sub_iov);
		if (rc)
			return rc;
	}

	if (tot_len != 0) {
		D_ERROR("Invalid gang addr, nr:%u, rsize:"DF_U64", left:"DF_U64"\n",
			biov->bi_addr.ba_gang_nr, bio_iov2len(biov), tot_len);
		return -DER_INVAL;
	}

	return 0;
}

/** Fetch the single value within the specified epoch range of an key */
static int
akey_fetch_single(daos_handle_t toh, const daos_epoch_range_t *epr,
		  daos_size_t *rsize, struct vos_io_context *ioc)
{
	struct vos_svt_key	 key;
	struct vos_rec_bundle	 rbund;
	d_iov_t			 kiov; /* iov to carry key bundle */
	d_iov_t			 riov; /* iov to carry record bundle */
	struct bio_iov		 biov; /* iov to return data buffer */
	int			 rc;
	struct dcs_csum_info	csum_info = {0};
	bool			 standalone = ioc->ic_cont->vc_pool->vp_sysdb;

	d_iov_set(&kiov, &key, sizeof(key));
	key.sk_epoch	= ioc->ic_bound;
	key.sk_minor_epc = VOS_SUB_OP_MAX;

	tree_rec_bundle2iov(&rbund, &riov);
	memset(&biov, 0, sizeof(biov));
	rbund.rb_biov	= &biov;
	rbund.rb_csum = &csum_info;

	rc = dbtree_fetch(toh, BTR_PROBE_LE, DAOS_INTENT_DEFAULT, &kiov, &kiov,
			  &riov);
	if (vos_dtx_hit_inprogress(standalone))
		D_GOTO(out, rc = (rc == 0 ? -DER_INPROGRESS : rc));

	if (rc == -DER_NONEXIST) {
		rbund.rb_gsize = 0;
		bio_addr_set_hole(&biov.bi_addr, 1);
		rc = 0;
	} else if (rc != 0) {
		goto out;
	} else if (key.sk_epoch < epr->epr_lo) {
		/* The single value is before the valid epoch range (after a
		 * punch when incarnation log is available)
		 */
		rc = 0;
		rbund.rb_gsize = 0;
		bio_addr_set_hole(&biov.bi_addr, 1);
	} else if (key.sk_epoch > epr->epr_hi) {
		/* Uncertainty violation */
		D_GOTO(out, rc = -DER_TX_RESTART);
	} else {
		/* Real SV found within the valid epoch range; record its actual stored epoch. */
		ioc->ic_sv_epoch = key.sk_epoch;
	}

	if (ci_is_valid(&csum_info))
		save_csum(ioc, &csum_info, NULL, 0);
	if (ioc->ic_csum_fetch)
		goto out; /* iod_size not updated on csum-only fetch; caller must not rely on it */

	if (BIO_ADDR_IS_CORRUPTED(&rbund.rb_biov->bi_addr)) {
		D_DEBUG(DB_CSUM, "Found corrupted record\n");
		return -DER_CSUM;
	}

	if (BIO_ADDR_IS_HOLE(&biov.bi_addr) || !BIO_ADDR_IS_GANG(&biov.bi_addr))
		rc = iod_fetch(ioc, &biov);
	else
		rc = iod_gang_fetch(ioc, &biov);

	if (rc != 0)
		goto out;

	*rsize = rbund.rb_gsize;
	ioc->ic_io_size += rbund.rb_rsize;
out:
	return rc;
}

static inline void
biov_set_hole(struct bio_iov *biov, ssize_t len)
{
	memset(biov, 0, sizeof(*biov));
	bio_iov_set_len(biov, len);
	bio_addr_set_hole(&biov->bi_addr, 1);
}

/**
 * Calculate the bio_iov and extent chunk alignment and set appropriate
 * prefix & suffix on the biov so that whole chunks are fetched in case needed
 * for checksum calculation and verification.
 * Should only be called when the entity has a valid checksum.
 */
static void
biov_align_lens(struct bio_iov *biov, struct evt_entry *ent, daos_size_t rsize)
{
	struct evt_extent aligned_extent;

	aligned_extent = evt_entry_align_to_csum_chunk(ent, rsize);
	bio_iov_set_extra(biov,
			  (ent->en_sel_ext.ex_lo - aligned_extent.ex_lo) *
			  rsize,
			  (aligned_extent.ex_hi - ent->en_sel_ext.ex_hi) *
			  rsize);
}

/**
 * Save to recx/ep list, user can get it by vos_ioh2recx_list() and then free
 * the memory.
 */
static int
save_recx(struct vos_io_context *ioc, uint64_t rx_idx, uint64_t rx_nr,
	  daos_epoch_t ep, uint32_t rec_size, int type)
{
	struct daos_recx_ep_list	*recx_list;
	struct daos_recx_ep		 recx_ep;

	if (ioc->ic_recx_lists == NULL) {
		D_ALLOC_ARRAY(ioc->ic_recx_lists, ioc->ic_iod_nr);
		if (ioc->ic_recx_lists == NULL)
			return -DER_NOMEM;
	}

	recx_list = &ioc->ic_recx_lists[ioc->ic_sgl_at];
	recx_ep.re_recx.rx_idx = rx_idx;
	recx_ep.re_recx.rx_nr = rx_nr;
	recx_ep.re_ep = ep;
	recx_ep.re_type = type;
	recx_ep.re_rec_size = rec_size;

	return daos_recx_ep_add(recx_list, &recx_ep);
}

/**
 * Save the address and length of the whole physical extent of \a ent, so that vos_ioh_recx_copy()
 * can copy it later. Must be called along with save_recx(), to keep both lists in the same order.
 */
static int
save_ext_addr(struct vos_io_context *ioc, const struct evt_entry *ent, uint32_t rec_size)
{
	struct vos_ext_addr *ea;

	/* VOS only gives a gang address to single values: this extent is corrupted */
	if (BIO_ADDR_IS_GANG(&ent->en_addr) || DAOS_FAIL_CHECK(DAOS_VOS_GANG_RECX)) {
		D_ERROR("Gang address on the array extent " DF_ENT "\n", DP_ENT(ent));
		return -DER_INVAL;
	}

	if (ioc->ic_ext_addr_nr == ioc->ic_ext_addr_cap) {
		struct vos_ext_addr *addrs;
		unsigned int         cap;

		cap = (ioc->ic_ext_addr_cap == 0) ? 8 : ioc->ic_ext_addr_cap * 2;
		D_REALLOC_ARRAY(addrs, ioc->ic_ext_addrs, ioc->ic_ext_addr_cap, cap);
		if (addrs == NULL)
			return -DER_NOMEM;
		ioc->ic_ext_addrs    = addrs;
		ioc->ic_ext_addr_cap = cap;
	}

	ea          = &ioc->ic_ext_addrs[ioc->ic_ext_addr_nr];
	ea->ea_addr = ent->en_addr;
	/* Go back to the first byte of the whole extent: en_addr is the address of the first byte
	 * of the visible part of the extent.
	 */
	ea->ea_addr.ba_off -= (ent->en_sel_ext.ex_lo - ent->en_ext.ex_lo) * rec_size;
	ea->ea_len = (ent->en_ext.ex_hi - ent->en_ext.ex_lo + 1) * rec_size;

	ioc->ic_ext_addr_nr++;

	return 0;
}

/** Fetch an extent from an akey */
static int
akey_fetch_recx(daos_handle_t toh, const daos_epoch_range_t *epr,
		daos_recx_t *recx, daos_epoch_t shadow_ep, daos_size_t *rsize_p,
		struct vos_io_context *ioc)
{
	struct evt_entry	*ent;
	/* At present, this is not exposed in interface but passing it toggles
	 * sorting and clipping of rectangles
	 */
	struct evt_filter	 filter;
	struct bio_iov		 biov = {0};
	daos_size_t		 holes; /* hole width */
	daos_size_t		 rsize;
	daos_off_t		 index;
	daos_off_t               end;
	bool			 with_shadow = (shadow_ep != DAOS_EPOCH_MAX);
	uint32_t		 inob;
	int			 rc;
	bool			 standalone = ioc->ic_cont->vc_pool->vp_sysdb;

	index = recx->rx_idx;
	end   = recx->rx_idx + recx->rx_nr;

	filter.fr_ex.ex_lo = index;
	filter.fr_ex.ex_hi = end - 1;
	filter.fr_epoch = epr->epr_hi;
	filter.fr_epr.epr_lo = epr->epr_lo;
	filter.fr_epr.epr_hi = ioc->ic_bound;
	filter.fr_punch_epc = ioc->ic_akey_info.ii_prior_punch.pr_epc;
	filter.fr_punch_minor_epc =
		ioc->ic_akey_info.ii_prior_punch.pr_minor_epc;
	evt_ent_array_init(ioc->ic_ent_array, 0);

	rc = evt_find(toh, &filter, ioc->ic_ent_array);
	if (rc != 0 || vos_dtx_hit_inprogress(standalone))
		D_GOTO(failed, rc = (rc == 0 ? -DER_INPROGRESS : rc));

	holes = 0;
	rsize = 0;
	inob = ioc->ic_ent_array->ea_inob;
	if (ioc->ic_skip_fetch)
		goto fill;

	evt_ent_array_for_each(ent, ioc->ic_ent_array) {
		daos_off_t	 lo = ent->en_sel_ext.ex_lo;
		daos_off_t	 hi = ent->en_sel_ext.ex_hi;
		daos_size_t	 nr;

		D_ASSERTF(hi >= lo, "hi < lo, filter.fr_ex: " DF_EXT ", ent: " DF_ENT "\n",
			  DP_EXT(&filter.fr_ex), DP_ENT(ent));
		nr = hi - lo + 1;

		if (BIO_ADDR_IS_CORRUPTED(&ent->en_addr)) {
			D_DEBUG(DB_CSUM, "Found corrupted entity: "DF_ENT"\n",
				DP_ENT(ent));
			rc = -DER_CSUM;
			goto failed;
		}

		if (lo != index) {
			D_ASSERTF(lo > index,
				  DF_U64"/"DF_U64", "DF_EXT", "DF_ENT"\n",
				  lo, index, DP_EXT(&filter.fr_ex),
				  DP_ENT(ent));
			holes += lo - index;
		}

		if ((with_shadow && (ent->en_epoch < shadow_ep))) {
			index = lo + nr;
			holes += nr;
			continue;
		}

		/* Hole extent, with_shadow case only used for EC obj */
		if (bio_addr_is_hole(&ent->en_addr)) {
			if (with_shadow) {
				if (holes != 0) {
					/* process the prev hole */
					rc = save_recx(ioc, lo - holes, holes, shadow_ep, inob,
						       DRT_SHADOW);
					if (rc != 0)
						goto failed;
					biov_set_hole(&biov, holes * inob);
					/* skip the hole */
					rc = iod_fetch(ioc, &biov);
					if (rc != 0)
						goto failed;
					holes = 0;
				}
				/* process this punch ext, for degraded fetch just skip it */
				index = lo + nr;
				holes = nr;
				biov_set_hole(&biov, holes * inob);
				/* skip the hole */
				rc = iod_fetch(ioc, &biov);
				if (rc != 0)
					goto failed;
				holes = 0;
			} else {
				index = lo + nr;
				holes += nr;
			}
			continue;
		}

		if (holes != 0) {
			if (with_shadow) {
				rc = save_recx(ioc, lo - holes, holes,
					       shadow_ep, inob,
					       DRT_SHADOW);
				if (rc != 0)
					goto failed;
			}
			biov_set_hole(&biov, holes * inob);
			/* skip the hole */
			rc = iod_fetch(ioc, &biov);
			if (rc != 0)
				goto failed;
			holes = 0;
		}

		if (rsize == 0)
			rsize = inob;
		D_ASSERT(rsize == inob);

		if (ioc->ic_save_recx) {
			D_ASSERT(!ioc->ic_csum_fetch);
			rc = save_recx(ioc, lo, nr, ent->en_epoch,
				       inob, DRT_NORMAL);
			if (rc != 0)
				goto failed;
		}
		bio_iov_set(&biov, ent->en_addr, nr * inob);
		ioc->ic_io_size += nr * inob;
		if (ci_is_valid(&ent->en_csum)) {
			rc = save_csum(ioc, &ent->en_csum, ent, rsize);
			if (rc != 0)
				goto failed;
			biov_align_lens(&biov, ent, rsize);
		} else {
			bio_iov_set_extra(&biov, 0, 0);
		}

		if (ioc->ic_csum_fetch) {
			daos_off_t  ex_lo;
			daos_size_t ex_nr;

			D_ASSERT(!ioc->ic_save_recx);
			D_ASSERT(!with_shadow);
			D_ASSERT(ioc->ic_iod_nr == 1);

			ex_lo = ent->en_ext.ex_lo;
			ex_nr = ent->en_ext.ex_hi - ex_lo + 1;
			rc    = save_recx(ioc, ex_lo, ex_nr, ent->en_epoch, inob, DRT_NORMAL);
			if (rc != 0)
				goto failed;
			rc = save_ext_addr(ioc, ent, inob);
			if (rc != 0)
				goto failed;
		} else {
			rc = iod_fetch(ioc, &biov);
			if (rc != 0)
				goto failed;
		}

		index = lo + nr;
	}

fill:
	D_ASSERT(index <= end);
	if (index < end)
		holes += end - index;

	if (holes != 0) { /* trailing holes */
		if (with_shadow) {
			rc = save_recx(ioc, end - holes, holes, shadow_ep,
				       inob, DRT_SHADOW);
			if (rc != 0)
				goto failed;
		}
		biov_set_hole(&biov, holes * inob);
		rc = iod_fetch(ioc, &biov);
		if (rc != 0)
			goto failed;
	}
	if (rsize_p && *rsize_p == 0)
		*rsize_p = rsize;
failed:
	evt_ent_array_fini(ioc->ic_ent_array);
	return rc;
}

/* Trim the tail holes for the current sgl */
static void
ioc_trim_tail_holes(struct vos_io_context *ioc)
{
	struct bio_sglist *bsgl;
	struct bio_iov *biov;
	int i;

	if (ioc->ic_size_fetch || ioc->ic_csum_fetch)
		return;

	bsgl = bio_iod_sgl(ioc->ic_biod, ioc->ic_sgl_at);
	for (i = ioc->ic_iov_at - 1; i >= 0; i--) {
		biov = &bsgl->bs_iovs[i];
		if (bio_addr_is_hole(&biov->bi_addr))
			bsgl->bs_nr_out--;
		else
			break;
	}

	if (bsgl->bs_nr_out == 0)
		iod_empty_sgl(ioc, ioc->ic_sgl_at);
}

static int
key_ilog_check(struct vos_io_context *ioc, struct vos_krec_df *krec,
	       const struct vos_ilog_info *parent, daos_epoch_range_t *epr_out,
	       struct vos_ilog_info *info, bool has_cond)
{
	struct umem_instance	*umm;
	daos_epoch_range_t	 epr = ioc->ic_epr;
	int			 rc;

	umm = vos_obj2umm(ioc->ic_obj);
	rc = vos_ilog_fetch(umm, vos_cont2hdl(ioc->ic_cont),
			    DAOS_INTENT_DEFAULT, &krec->kr_ilog,
			    epr.epr_hi, ioc->ic_bound, has_cond, NULL, parent, info);
	if (rc != 0)
		goto out;

	rc = vos_ilog_check(info, &epr, epr_out, true);
out:
	D_CDEBUG(rc == 0, DB_TRACE, DB_IO, "ilog check returned "DF_RC" epr_in="
		 DF_X64"-"DF_X64" punch="DF_PUNCH" epr_out="DF_X64"-"DF_X64"\n",
		 DP_RC(rc), epr.epr_lo, epr.epr_hi, DP_PUNCH(&info->ii_prior_punch),
		 epr_out ? epr_out->epr_lo : 0, epr_out ? epr_out->epr_hi : 0);
	return rc;
}

static void
akey_fetch_recx_get(daos_recx_t *iod_recx, struct daos_recx_ep_list *shadow,
		    daos_recx_t *fetch_recx, daos_epoch_t *shadow_ep)
{
	struct daos_recx_ep	*recx_ep;
	daos_recx_t		*recx;
	uint32_t		 i;

	if (shadow == NULL)
		goto no_shadow;

	for (i = 0; i < shadow->re_nr; i++) {
		recx_ep = &shadow->re_items[i];
		recx = &recx_ep->re_recx;
		if (!DAOS_RECX_PTR_OVERLAP(iod_recx, recx))
			continue;

		fetch_recx->rx_idx = iod_recx->rx_idx;
		fetch_recx->rx_nr = min((iod_recx->rx_idx + iod_recx->rx_nr),
					(recx->rx_idx + recx->rx_nr)) -
				    iod_recx->rx_idx;
		D_ASSERT(fetch_recx->rx_nr > 0 &&
			 fetch_recx->rx_nr <= iod_recx->rx_nr);
		iod_recx->rx_idx += fetch_recx->rx_nr;
		iod_recx->rx_nr -= fetch_recx->rx_nr;
		*shadow_ep = recx_ep->re_ep;
		return;
	}

no_shadow:
	*fetch_recx = *iod_recx;
	iod_recx->rx_idx += fetch_recx->rx_nr;
	iod_recx->rx_nr -= fetch_recx->rx_nr;
	*shadow_ep = DAOS_EPOCH_MAX;
}

static bool
stop_check(struct vos_io_context *ioc, uint64_t cond, daos_iod_t *iod, int *rc,
	   bool check_uncertainty)
{
	uint64_t	flags;
	bool		standalone = ioc->ic_cont->vc_pool->vp_sysdb;

	if (*rc == 0)
		return false;

	if (*rc != -DER_NONEXIST)
		return true;

	if (vos_dtx_hit_inprogress(standalone)) {
		*rc = -DER_INPROGRESS;
		return true;
	}

	if (ioc->ic_check_existence)
		goto check;

	if (ioc->ic_ts_set == NULL) {
		*rc = 0;
		return true;
	}

	if (ioc->ic_read_ts_only) {
		*rc = 0;
		goto check;
	}

	if (iod != NULL && ioc->ic_ts_set->ts_flags & VOS_OF_COND_PER_AKEY) {
		/** Per akey flags have been specified */
		flags = iod->iod_flags;
	} else {
		flags = ioc->ic_ts_set->ts_flags;
	}

	if ((flags & cond) == 0) {
		*rc = 0;
		if (check_uncertainty)
			goto check;
		return true;
	}
check:
	if (vos_ts_wcheck(ioc->ic_ts_set, ioc->ic_epr.epr_hi,
			  ioc->ic_bound))
		*rc = -DER_TX_RESTART;

	return true;
}

static bool
has_uncertainty(const struct vos_io_context *ioc,
		const struct vos_ilog_info *info)
{
	return vos_has_uncertainty(ioc->ic_ts_set, info, ioc->ic_epr.epr_hi,
				   ioc->ic_bound);
}

static int
fetch_value(struct vos_io_context *ioc, daos_iod_t *iod, daos_handle_t toh,
	    const daos_epoch_range_t *epr, bool standalone)
{
	struct daos_recx_ep_list *shadow;
	int                       rc = 0;
	int                       i;

	if (ioc->ic_read_ts_only || ioc->ic_check_existence)
		return rc;

	if (iod->iod_type == DAOS_IOD_SINGLE) {
		rc = akey_fetch_single(toh, epr, &iod->iod_size, ioc);
		return rc;
	}

	iod->iod_size = 0;
	shadow = (ioc->ic_shadows == NULL) ? NULL :
					     &ioc->ic_shadows[ioc->ic_sgl_at];
	for (i = 0; i < iod->iod_nr; i++) {
		daos_recx_t	iod_recx;
		daos_recx_t	fetch_recx;
		daos_epoch_t	shadow_ep;
		daos_size_t	rsize = 0;

		if (iod->iod_recxs[i].rx_nr == 0) {
			D_DEBUG(DB_IO,
				"Skip empty read IOD at %d: idx %lu, nr %lu\n",
				i, (unsigned long)iod->iod_recxs[i].rx_idx,
				(unsigned long)iod->iod_recxs[i].rx_nr);
			continue;
		}

		iod_recx = iod->iod_recxs[i];
		while (iod_recx.rx_nr > 0) {
			akey_fetch_recx_get(&iod_recx, shadow, &fetch_recx,
					    &shadow_ep);
			rc = akey_fetch_recx(toh, epr, &fetch_recx, shadow_ep, &rsize, ioc);

			if (vos_dtx_continue_detect(rc, standalone))
				continue;

			if (rc != 0) {
				VOS_TX_LOG_FAIL(rc, "Failed to fetch index %d: "
						DF_RC"\n", i, DP_RC(rc));
				return rc;
			}
		}

		if (vos_dtx_hit_inprogress(standalone)) {
			D_DEBUG(DB_IO, "inprogress %d: idx %lu, nr %lu rsize "
				DF_U64"\n", i,
				(unsigned long)iod->iod_recxs[i].rx_idx,
				(unsigned long)iod->iod_recxs[i].rx_nr, rsize);
			continue;
		}

		D_DEBUG(DB_IO, "read IOD at %d: idx %lu, nr %lu rsize "
			DF_U64"\n", i, (unsigned long)iod->iod_recxs[i].rx_idx,
			(unsigned long)iod->iod_recxs[i].rx_nr, rsize);

		/*
		 * Empty tree or all holes, DAOS array API relies on zero
		 * iod_size to see if an array cell is empty.
		 */
		if (rsize == 0)
			continue;

		if (iod->iod_size == DAOS_REC_ANY)
			iod->iod_size = rsize;

		if (iod->iod_size != rsize) {
			D_ERROR("Cannot support mixed record size "
				DF_U64"/"DF_U64"\n", iod->iod_size, rsize);
			return -DER_INVAL;
		}
	}

	if (vos_dtx_hit_inprogress(standalone))
		return 0;

	ioc_trim_tail_holes(ioc);

	return rc;
}

static int
akey_fetch(struct vos_io_context *ioc, daos_handle_t ak_toh)
{
	daos_iod_t         *iod     = &ioc->ic_iods[ioc->ic_sgl_at];
	struct vos_krec_df *krec    = NULL;
	daos_epoch_range_t  val_epr = {0};
	daos_handle_t       toh     = DAOS_HDL_INVAL;
	int                 rc;
	int                 flags      = 0;
	bool                is_array   = (iod->iod_type == DAOS_IOD_ARRAY);
	bool                has_cond   = false;
	bool                standalone = ioc->ic_cont->vc_pool->vp_sysdb;

	D_DEBUG(DB_IO, "akey " DF_KEY " fetch %s epr " DF_X64 "-" DF_X64 "\n",
		DP_KEY(&iod->iod_name), iod->iod_type == DAOS_IOD_ARRAY ? "array" : "single",
		ioc->ic_epr.epr_lo, ioc->ic_epr.epr_hi);

	if (is_array) {
		if (iod->iod_nr == 0 || iod->iod_recxs == NULL) {
			D_ASSERT(iod->iod_nr == 0 && iod->iod_recxs == NULL);
			D_DEBUG(DB_TRACE,
				"akey " DF_KEY " fetch array bypassed - NULL iod_recxs.\n",
				DP_KEY(&iod->iod_name));
			return 0;
		}
		flags |= SUBTR_EVT;
	}

	rc = key_tree_prepare(
	    ioc->ic_obj, ak_toh, VOS_BTR_AKEY, &iod->iod_name, flags, DAOS_INTENT_DEFAULT, &krec,
	    (ioc->ic_check_existence || ioc->ic_read_ts_only) ? NULL : &toh, ioc->ic_ts_set);

	if (stop_check(ioc, VOS_OF_COND_AKEY_FETCH, iod, &rc, true)) {
		if (rc == 0 && !ioc->ic_read_ts_only)
			iod_empty_sgl(ioc, ioc->ic_sgl_at);
		VOS_TX_LOG_FAIL(rc, "Failed to get akey " DF_KEY " " DF_RC "\n",
				DP_KEY(&iod->iod_name), DP_RC(rc));
		goto out;
	}

	if (ioc->ic_ts_set != NULL) {
		if (ioc->ic_ts_set->ts_flags & VOS_OF_COND_PER_AKEY &&
		    iod->iod_flags & VOS_OF_COND_AKEY_FETCH) {
			has_cond = true;
		} else if (!(ioc->ic_ts_set->ts_flags & VOS_OF_COND_PER_AKEY) &&
			   ioc->ic_ts_set->ts_flags & VOS_OF_COND_AKEY_FETCH) {
			has_cond = true;
		}
	}

	rc = key_ilog_check(ioc, krec, &ioc->ic_dkey_info, &val_epr, &ioc->ic_akey_info, has_cond);

	if (stop_check(ioc, VOS_OF_COND_AKEY_FETCH, iod, &rc, false)) {
		if (rc == 0 && !ioc->ic_read_ts_only) {
			if (has_uncertainty(ioc, &ioc->ic_akey_info))
				goto fetch_value;
			iod_empty_sgl(ioc, ioc->ic_sgl_at);
		}
		VOS_TX_LOG_FAIL(rc, "Fetch akey failed: rc=" DF_RC "\n", DP_RC(rc));
		goto out;
	}

fetch_value:
	rc = fetch_value(ioc, iod, toh, &val_epr, standalone);
out:
	if (daos_handle_is_valid(toh))
		key_tree_release(toh, is_array);

	return vos_dtx_hit_inprogress(standalone) ? -DER_INPROGRESS : rc;
}

static void
iod_set_cursor(struct vos_io_context *ioc, unsigned int sgl_at)
{
	D_ASSERT(sgl_at < ioc->ic_iod_nr);
	D_ASSERT(ioc->ic_iods != NULL);

	ioc->ic_sgl_at = sgl_at;
	ioc->ic_iov_at = 0;
}

static int
dkey_fetch(struct vos_io_context *ioc, daos_key_t *dkey)
{
	struct vos_object	*obj = ioc->ic_obj;
	struct vos_krec_df	*krec;
	daos_handle_t		 toh = DAOS_HDL_INVAL;
	int			 i, rc;
	int                      flags = 0;
	bool			 has_cond;
	bool			 standalone = ioc->ic_cont->vc_pool->vp_sysdb;
	bool                     no_sub;

	rc = obj_tree_init(obj);
	if (rc != 0)
		return rc;

	no_sub = ioc->ic_iod_nr == 0 ||
		 (ioc->ic_skip_akey_support && (ioc->ic_check_existence || ioc->ic_read_ts_only));

	if (ioc->ic_skip_akey_support) {
		flags |= SUBTR_FLAT;
		if (!no_sub && ioc->ic_iods[0].iod_type == DAOS_IOD_ARRAY)
			flags |= SUBTR_EVT;
	}

	rc = key_tree_prepare(obj, obj->obj_toh, VOS_BTR_DKEY, dkey, flags, DAOS_INTENT_DEFAULT,
			      &krec, no_sub ? NULL : &toh, ioc->ic_ts_set);
	if (stop_check(ioc, VOS_COND_FETCH_MASK | VOS_OF_COND_PER_AKEY, NULL,
		       &rc, true)) {
		D_DEBUG(DB_IO, "Stop fetch "DF_UOID": "DF_RC"\n", DP_UOID(obj->obj_id),
			DP_RC(rc));
		if (rc == 0 && !ioc->ic_read_ts_only) {
			for (i = 0; i < ioc->ic_iod_nr; i++)
				iod_empty_sgl(ioc, i);
		} else {
			VOS_TX_LOG_FAIL(rc, "Failed to fetch dkey: "DF_RC"\n",
					DP_RC(rc));
		}
		goto out;
	}

	if (ioc->ic_ts_set != NULL && ioc->ic_ts_set->ts_flags & VOS_OF_COND_DKEY_FETCH)
		has_cond = true;
	else
		has_cond = false;

	rc = key_ilog_check(ioc, krec, &obj->obj_ilog_info, &ioc->ic_epr,
			    &ioc->ic_dkey_info, has_cond);

	if (stop_check(ioc, VOS_COND_FETCH_MASK | VOS_OF_COND_PER_AKEY, NULL,
		       &rc, false)) {
		if (rc == 0 && !ioc->ic_read_ts_only) {
			D_DEBUG(DB_IO, "Stop fetch "DF_UOID": "DF_RC"\n", DP_UOID(obj->obj_id),
				DP_RC(rc));
			if (has_uncertainty(ioc, &ioc->ic_dkey_info)) {
				/** There is a value in the uncertainty range so
				 *  we need to continue the fetch.
				 */
				goto fetch_akey;
			}
			for (i = 0; i < ioc->ic_iod_nr; i++)
				iod_empty_sgl(ioc, i);
		} else {
			VOS_TX_LOG_FAIL(rc, "Fetch dkey failed: rc="DF_RC"\n",
					DP_RC(rc));
		}
		goto out;
	}

fetch_akey:
	if (ioc->ic_iod_nr == 0)
		goto out;

	if (krec->kr_bmap & KREC_BF_NO_AKEY) {
		iod_set_cursor(ioc, 0);
		rc = fetch_value(ioc, &ioc->ic_iods[0], toh, &ioc->ic_epr, standalone);
	} else {
		for (i = 0; i < ioc->ic_iod_nr; i++) {
			iod_set_cursor(ioc, i);
			rc = akey_fetch(ioc, toh);
			if (vos_dtx_continue_detect(rc, standalone))
				continue;

			if (rc != 0)
				break;
		}
	}

	/* Add this check to prevent some new added logic after above for(). */
	if (vos_dtx_hit_inprogress(standalone))
		goto out;

out:
	if (daos_handle_is_valid(toh))
		key_tree_release(toh, (krec->kr_bmap & KREC_BF_EVT) != 0);

	return vos_dtx_hit_inprogress(standalone) ? -DER_INPROGRESS : rc;
}

uint64_t
vos_get_io_size(daos_handle_t ioh)
{
	return vos_ioh2ioc(ioh)->ic_io_size;
}

int
vos_fetch_end(daos_handle_t ioh, daos_size_t *size, int err)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	/* NB: it's OK to use the stale ioc->ic_obj for fetch_end */
	D_ASSERT(!ioc->ic_update);

	if (err == 0) {
		err = vos_tgt_health_check(ioc->ic_cont, false);
		if (err)
			DL_ERROR(err, "Fail fetch due to faulty NVMe.");
	}

	if (size != NULL && err == 0)
		*size = ioc->ic_io_size;
	vos_ioc_destroy(ioc, false);

	return err;
}

/** If the object/key doesn't exist, we should augment the set with any missing
 *  entries
 */
static void
vos_fetch_add_missing(struct vos_ts_set *ts_set, daos_key_t *dkey, int iod_nr,
		      daos_iod_t *iods)
{
	struct vos_akey_data	ad;

	ad.ad_is_iod = true;
	ad.ad_iods = iods;

	vos_ts_add_missing(ts_set, dkey, iod_nr, &ad);
}

int
vos_fetch_begin(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
		daos_key_t *dkey, unsigned int iod_nr,
		daos_iod_t *iods, uint32_t vos_flags,
		struct daos_recx_ep_list *shadows, daos_handle_t *ioh,
		struct dtx_handle *dth)
{
	struct vos_io_context	*ioc;
	int			 i, rc;

	D_DEBUG(DB_TRACE, "Fetch "DF_UOID", desc_nr %d, epoch "DF_X64"\n",
		DP_UOID(oid), iod_nr, epoch);

	rc = vos_tgt_health_check(vos_hdl2cont(coh), false);
	if (rc) {
		DL_ERROR(rc, DF_UOID": Reject fetch due to faulty NVMe.", DP_UOID(oid));
		return rc;
	}

	rc = vos_ioc_create(coh, oid, true, epoch, iod_nr, iods,
			    NULL, vos_flags, shadows, 0, dth, &ioc);
	if (rc != 0)
		return rc;

	vos_dth_set(dth, ioc->ic_cont->vc_pool->vp_sysdb);

	rc = vos_ts_set_add(ioc->ic_ts_set, ioc->ic_cont->vc_ts_idx, NULL, 0);
	D_ASSERT(rc == 0);

	rc = vos_obj_hold(ioc->ic_cont, oid, &ioc->ic_epr, ioc->ic_bound, VOS_OBJ_VISIBLE,
			  DAOS_INTENT_DEFAULT, &ioc->ic_obj, ioc->ic_ts_set);
	if (stop_check(ioc, VOS_COND_FETCH_MASK | VOS_OF_COND_PER_AKEY, NULL,
		       &rc, false)) {
		if (rc == 0) {
			if (ioc->ic_read_ts_only)
				goto out;

			if (ioc->ic_obj != NULL &&
			    has_uncertainty(ioc, &ioc->ic_obj->obj_ilog_info))
				goto fetch_dkey;
			for (i = 0; i < iod_nr; i++)
				iod_empty_sgl(ioc, i);
		}
		goto out;
	}
fetch_dkey:
	if (dkey == NULL || dkey->iov_len == 0) {
		if (!ioc->ic_read_ts_only)
			rc = -DER_INVAL;
	} else {
		rc = dkey_fetch(ioc, dkey);
	}

out:
	vos_dth_set(NULL, ioc->ic_cont->vc_pool->vp_sysdb);

	if (rc == -DER_NONEXIST || rc == -DER_INPROGRESS ||
	    (rc == 0 && ioc->ic_read_ts_only)) {
		if (vos_ts_wcheck(ioc->ic_ts_set, ioc->ic_epr.epr_hi,
				  ioc->ic_bound))
			rc = -DER_TX_RESTART;
	}

	if (rc == -DER_NONEXIST || rc == 0) {
		vos_fetch_add_missing(ioc->ic_ts_set, dkey, iod_nr, iods);
		if (!vos_ts_set_update(ioc->ic_ts_set, ioc->ic_epr.epr_hi))
			rc = -DER_TX_RESTART;
	}

	if (rc != 0) {
		daos_recx_ep_list_free(ioc->ic_recx_lists, ioc->ic_iod_nr);
		ioc->ic_recx_lists = NULL;
		rc = vos_fetch_end(vos_ioc2ioh(ioc), NULL, rc);
		*ioh = DAOS_HDL_INVAL;
	} else {
		*ioh = vos_ioc2ioh(ioc);
	}

	return rc;
}

static struct bio_iov *
iod_update_biov(struct vos_io_context *ioc)
{
	struct bio_sglist *bsgl;
	struct bio_iov *biov;

	bsgl = bio_iod_sgl(ioc->ic_biod, ioc->ic_sgl_at);
	D_ASSERT(bsgl->bs_nr_out != 0);
	D_ASSERT(bsgl->bs_nr_out > ioc->ic_iov_at);

	biov = &bsgl->bs_iovs[ioc->ic_iov_at];
	ioc->ic_iov_at++;

	return biov;
}

static inline struct vos_sv_addr *
iod_get_sv_addr(struct vos_io_context *ioc)
{
	struct vos_sv_addr	*sv_addr;

	D_ASSERTF(ioc->ic_sv_addr_at < ioc->ic_sv_addr_cnt, "sv_at:%u >= sv_cnt:%u\n",
		  ioc->ic_sv_addr_at, ioc->ic_sv_addr_cnt);

	sv_addr = &ioc->ic_sv_addrs[ioc->ic_sv_addr_at];
	ioc->ic_sv_addr_at++;

	return sv_addr;
}

static int
akey_update_single(daos_handle_t toh, uint32_t pm_ver, daos_size_t rsize,
		   daos_size_t gsize, struct vos_io_context *ioc,
		   uint16_t minor_epc)
{
	struct vos_svt_key	 key;
	struct vos_rec_bundle	 rbund;
	struct dcs_csum_info	 csum;
	d_iov_t			 kiov, riov;
	struct bio_iov		 biov;
	struct dcs_csum_info	*value_csum;
	struct vos_sv_addr	*sv_addr;
	daos_epoch_t		 epoch = ioc->ic_epr.epr_hi;
	int			 rc;

	D_ASSERT(ioc->ic_iov_at == 0);

	ci_set_null(&csum);
	d_iov_set(&kiov, &key, sizeof(key));
	key.sk_epoch		= epoch;
	key.sk_minor_epc	= minor_epc;

	sv_addr = iod_get_sv_addr(ioc);
	D_ASSERT(!UMOFF_IS_NULL(sv_addr->sa_umoff));
	bio_iov_set(&biov, sv_addr->sa_addr, rsize);

	tree_rec_bundle2iov(&rbund, &riov);

	value_csum = vos_csum_at(ioc->ic_iod_csums, ioc->ic_sgl_at);

	if (value_csum != NULL)
		rbund.rb_csum	= value_csum;
	else
		rbund.rb_csum	= &csum;

	rbund.rb_biov		= &biov;
	rbund.rb_rsize		= rsize;
	rbund.rb_gsize		= gsize;
	rbund.rb_off		= sv_addr->sa_umoff;
	rbund.rb_ver		= pm_ver;

	rc = dbtree_update(toh, &kiov, &riov);
	if (rc != 0)
		D_ERROR("Failed to update subtree: "DF_RC"\n", DP_RC(rc));

	ioc->ic_io_size += rsize;

	return rc;
}

/**
 * Update a record extent.
 * See comment of vos_recx_fetch for explanation of @off_p.
 */
static int
akey_update_recx(daos_handle_t toh, uint32_t pm_ver, daos_recx_t *recx,
		 struct dcs_csum_info *csum, daos_size_t rsize,
		 struct vos_io_context *ioc, uint16_t minor_epc)
{
	struct evt_entry_in	 ent;
	struct bio_iov		*biov;
	daos_epoch_t		 epoch = ioc->ic_epr.epr_hi;
	int rc;

	D_ASSERT(recx->rx_nr > 0);
	memset(&ent, 0, sizeof(ent));
	ent.ei_bound = ioc->ic_bound;
	ent.ei_rect.rc_epc = epoch;
	ent.ei_rect.rc_ex.ex_lo = recx->rx_idx;
	ent.ei_rect.rc_ex.ex_hi = recx->rx_idx + recx->rx_nr - 1;
	ent.ei_rect.rc_minor_epc = minor_epc;
	ent.ei_ver = pm_ver;
	ent.ei_inob = rsize;

	if (csum != NULL)
		ent.ei_csum = *csum;
	ioc->ic_io_size += recx->rx_nr * rsize;
	biov = iod_update_biov(ioc);
	ent.ei_addr = biov->bi_addr;
	/* Don't make this flag persistent */
	BIO_ADDR_CLEAR_DEDUP(&ent.ei_addr);

	if (ioc->ic_remove)
		return evt_remove_all(toh, &ent.ei_rect.rc_ex, &ioc->ic_epr);

	rc = evt_insert(toh, &ent, NULL);

	if (ioc->ic_dedup && !rc && (rsize * recx->rx_nr) >= ioc->ic_dedup_th) {
		daos_size_t csum_len = recx_csum_len(recx, csum, rsize);

		vos_dedup_update(vos_cont2pool(ioc->ic_cont), csum, csum_len,
				 biov, &ioc->ic_dedup_entries);
	}
	return rc;
}

static int
vos_evt_mark_agg(struct umem_instance *umm, struct evt_root *root, daos_epoch_t epoch)
{
	uint64_t	feats;

	feats = evt_feats_get(root);

	vos_feats_agg_time_update(epoch, &feats);

	return evt_feats_set(root, umm, feats);
}

static int
vos_btr_mark_agg(struct umem_instance *umm, struct btr_root *root, daos_epoch_t epoch)
{
	uint64_t	feats;

	feats = dbtree_feats_get(root);

	vos_feats_agg_time_update(epoch, &feats);

	return dbtree_feats_set(root, umm, feats);
}

int
vos_key_mark_agg(struct vos_container *cont, struct vos_krec_df *krec, daos_epoch_t epoch)
{
	struct umem_instance	*umm;

	if ((cont->vc_pool->vp_feats & VOS_POOL_FEAT_AGG_OPT) == 0)
		return 0;

	umm = vos_cont2umm(cont);
	if (krec->kr_bmap & KREC_BF_BTR)
		return vos_btr_mark_agg(umm, &krec->kr_btr, epoch);

	return vos_evt_mark_agg(umm, &krec->kr_evt, epoch);
}

int
vos_mark_agg(struct vos_container *cont, struct btr_root *dkey_root, struct btr_root *obj_root,
	     daos_epoch_t epoch)
{
	struct umem_instance	*umm;
	int			 rc;

	if ((cont->vc_pool->vp_feats & VOS_POOL_FEAT_AGG_OPT) == 0)
		return 0;

	umm = vos_cont2umm(cont);
	rc = vos_btr_mark_agg(umm, dkey_root, epoch);
	if (rc == 0)
		rc = vos_btr_mark_agg(umm, obj_root, epoch);

	return rc;
}

static int
vos_ioc_mark_agg(struct vos_io_context *ioc)
{
	if (!ioc->ic_agg_needed)
		return 0;

	return vos_mark_agg(ioc->ic_cont, &ioc->ic_obj->obj_df->vo_tree,
			    &ioc->ic_cont->vc_cont_df->cd_obj_root, ioc->ic_epr.epr_hi);
}

static int
update_value(struct vos_io_context *ioc, daos_iod_t *iod, struct dcs_csum_info *iod_csums,
	     int pm_ver, daos_handle_t toh, uint16_t minor_epc)
{
	struct dcs_csum_info *recx_csum;
	struct vos_object    *obj = ioc->ic_obj;
	int                   rc  = 0;
	int                   i;

	if (iod->iod_type == DAOS_IOD_SINGLE) {
		uint64_t gsize = iod->iod_size;

		/* See obj_singv_ec_rw_filter. */
		if (ioc->ic_ec && iod->iod_recxs != NULL)
			gsize = (uintptr_t)iod->iod_recxs;

		rc = akey_update_single(toh, pm_ver, iod->iod_size, gsize, ioc, minor_epc);
		if (rc)
			D_ERROR("akey " DF_KEY " update, akey_update_single failed, " DF_RC "\n",
				DP_KEY(&iod->iod_name), DP_RC(rc));
		return rc;
	}

	for (i = 0; i < iod->iod_nr; i++) {
		if (iod->iod_recxs[i].rx_nr == 0) {
			D_DEBUG(DB_IO, "Skip empty write IOD at %d: idx %lu, nr %lu\n", i,
				(unsigned long)iod->iod_recxs[i].rx_idx,
				(unsigned long)iod->iod_recxs[i].rx_nr);
			continue;
		}

		recx_csum = recx_csum_at(iod_csums, i, iod);
		rc = akey_update_recx(toh, pm_ver, &iod->iod_recxs[i], recx_csum, iod->iod_size,
				      ioc, minor_epc);
		if (rc == 1) {
			ioc->ic_agg_needed = 1;
			rc                 = 0;
		}
		if (rc != 0) {
			VOS_TX_LOG_FAIL(rc,
					DF_UOID " akey " DF_KEY " update, akey_update_recx"
						" failed, " DF_RC "\n",
					DP_UOID(obj->obj_id), DP_KEY(&iod->iod_name), DP_RC(rc));
			break;
		}
	}

	return rc;
}

static int
akey_update(struct vos_io_context *ioc, uint32_t pm_ver, daos_handle_t ak_toh,
	    uint16_t minor_epc)
{
	struct vos_object	*obj = ioc->ic_obj;
	struct vos_krec_df	*krec = NULL;
	daos_iod_t		*iod = &ioc->ic_iods[ioc->ic_sgl_at];
	struct dcs_csum_info    *iod_csums   = vos_csum_at(ioc->ic_iod_csums, ioc->ic_sgl_at);
	uint32_t		 update_cond = 0;
	bool			 is_array = (iod->iod_type == DAOS_IOD_ARRAY);
	int			 flags = SUBTR_CREATE;
	daos_handle_t            toh         = DAOS_HDL_INVAL;
	int			 rc = 0;

	D_DEBUG(DB_TRACE, "akey "DF_KEY" update %s value eph "DF_X64"\n",
		DP_KEY(&iod->iod_name), is_array ? "array" : "single",
		ioc->ic_epr.epr_hi);

	if (is_array)
		flags |= SUBTR_EVT;

	rc = key_tree_prepare(obj, ak_toh, VOS_BTR_AKEY,
			      &iod->iod_name, flags, DAOS_INTENT_UPDATE,
			      &krec, &toh, ioc->ic_ts_set);
	if (rc < 0) {
		D_ERROR("akey "DF_KEY" update, key_tree_prepare failed, "DF_RC"\n",
			DP_KEY(&iod->iod_name), DP_RC(rc));
		return rc;
	}

	if (rc == 1) {
		rc = 0;
		ioc->ic_agg_needed = 1;
	}

	if (ioc->ic_ts_set) {
		uint64_t akey_flags;

		if (ioc->ic_ts_set->ts_flags & VOS_OF_COND_PER_AKEY)
			akey_flags = iod->iod_flags;
		else
			akey_flags = ioc->ic_ts_set->ts_flags;

		switch (akey_flags & VOS_COND_AKEY_UPDATE_MASK) {
		case VOS_OF_COND_AKEY_UPDATE:
			update_cond = VOS_ILOG_COND_UPDATE;
			break;
		case VOS_OF_COND_AKEY_INSERT:
			update_cond = VOS_ILOG_COND_INSERT;
			break;
		default:
			break;
		}
	}

	rc = vos_ilog_update(ioc->ic_cont, &krec->kr_ilog, &ioc->ic_epr,
			     ioc->ic_bound, &ioc->ic_dkey_info,
			     &ioc->ic_akey_info, update_cond, ioc->ic_ts_set);
	if (update_cond == VOS_ILOG_COND_UPDATE && rc == -DER_NONEXIST) {
		D_DEBUG(DB_IO, "Conditional update on non-existent akey\n");
		goto out;
	}
	if (update_cond == VOS_ILOG_COND_INSERT && rc == -DER_EXIST) {
		D_DEBUG(DB_IO, "Conditional insert on existent akey\n");
		goto out;
	}

	if (rc != 0) {
		VOS_TX_LOG_FAIL(rc, "Failed to update akey ilog: "DF_RC"\n",
				DP_RC(rc));
		goto out;
	}

	rc = update_value(ioc, iod, iod_csums, pm_ver, toh, minor_epc);
out:
	if (daos_handle_is_valid(toh))
		key_tree_release(toh, is_array);

	if (rc == 0 && ioc->ic_agg_needed)
		rc = vos_key_mark_agg(ioc->ic_cont, krec, ioc->ic_epr.epr_hi);

	return rc;
}

static int
dkey_update(struct vos_io_context *ioc, uint32_t pm_ver, daos_key_t *dkey,
	    uint16_t minor_epc)
{
	struct vos_object	*obj = ioc->ic_obj;
	daos_handle_t		 ak_toh;
	struct vos_krec_df	*krec;
	uint32_t		 update_cond = 0;
	uint32_t                 flags         = SUBTR_CREATE;
	bool			 subtr_created = false;
	int			 i, rc;

	rc = obj_tree_init(obj);
	if (rc != 0)
		return rc;

	if (ioc->ic_skip_akey_support) {
		flags |= SUBTR_FLAT;
		if (ioc->ic_iods[0].iod_type == DAOS_IOD_ARRAY)
			flags |= SUBTR_EVT;
	}

	rc = key_tree_prepare(obj, obj->obj_toh, VOS_BTR_DKEY, dkey, flags, DAOS_INTENT_UPDATE,
			      &krec, &ak_toh, ioc->ic_ts_set);
	if (rc != 0) {
		D_ERROR("Error preparing dkey tree: rc="DF_RC"\n", DP_RC(rc));
		goto out;
	}
	subtr_created = true;

	if (ioc->ic_ts_set) {
		if (ioc->ic_ts_set->ts_flags & VOS_COND_UPDATE_OP_MASK)
			update_cond = VOS_ILOG_COND_UPDATE;
		else if (ioc->ic_ts_set->ts_flags & VOS_OF_COND_DKEY_INSERT)
			update_cond = VOS_ILOG_COND_INSERT;
	}

	rc = vos_ilog_update(ioc->ic_cont, &krec->kr_ilog, &ioc->ic_epr,
			     ioc->ic_bound, &obj->obj_ilog_info,
			     &ioc->ic_dkey_info, update_cond, ioc->ic_ts_set);
	if (update_cond == VOS_ILOG_COND_UPDATE && rc == -DER_NONEXIST) {
		D_DEBUG(DB_IO, "Conditional update on non-existent akey\n");
		goto out;
	}
	if (update_cond == VOS_ILOG_COND_INSERT && rc == -DER_EXIST) {
		D_DEBUG(DB_IO, "Conditional insert on existent akey\n");
		goto out;
	}
	if (rc != 0) {
		VOS_TX_LOG_FAIL(rc, "Failed to update dkey ilog: "DF_RC"\n",
				DP_RC(rc));
		goto out;
	}

	ioc->ic_sv_addr_at = 0;
	if (krec->kr_bmap & KREC_BF_NO_AKEY) {
		struct dcs_csum_info *iod_csums = vos_csum_at(ioc->ic_iod_csums, 0);
		iod_set_cursor(ioc, 0);
		rc = update_value(ioc, &ioc->ic_iods[0], iod_csums, pm_ver, ak_toh, minor_epc);
	} else {
		for (i = 0; i < ioc->ic_iod_nr; i++) {
			iod_set_cursor(ioc, i);

			rc = akey_update(ioc, pm_ver, ak_toh, minor_epc);
			if (rc != 0)
				goto out;
		}
	}

out:
	if (!subtr_created)
		return rc;

	if (rc != 0)
		goto release;

release:
	key_tree_release(ak_toh, (krec->kr_bmap & KREC_BF_EVT) != 0);

	if (rc == 0 && ioc->ic_agg_needed)
		rc = vos_key_mark_agg(ioc->ic_cont, krec, ioc->ic_epr.epr_hi);

	return rc;
}

umem_off_t
vos_reserve_scm(struct vos_container *cont, struct umem_rsrvd_act *rsrvd_scm,
		daos_size_t size, struct vos_object *obj)
{
	umem_off_t		 umoff;
	struct umem_instance	*umm = vos_cont2umm(cont);

	D_ASSERT(size > 0);
	if (umm->umm_ops->mo_reserve != NULL)
		umoff = vos_obj_reserve(umm, obj, rsrvd_scm, size);
	else
		umoff = vos_obj_alloc(umm, obj, size, false);

	return umoff;
}

int
vos_reserve_blocks(struct vos_container *cont, d_list_t *rsrvd_nvme,
		   daos_size_t size, enum vos_io_stream ios, uint64_t *off)
{
	struct vea_space_info	*vsi;
	struct vea_hint_context	*hint_ctxt;
	struct vea_resrvd_ext	*ext;
	uint32_t		 blk_cnt;
	int			 rc;

	vsi = vos_cont2pool(cont)->vp_vea_info;
	D_ASSERT(vsi);

	hint_ctxt = cont->vc_hint_ctxt[ios];
	D_ASSERT(hint_ctxt);

	blk_cnt = vos_byte2blkcnt(size);

	rc = vea_reserve(vsi, blk_cnt, hint_ctxt, rsrvd_nvme);
	if (rc)
		return rc;

	ext = d_list_entry(rsrvd_nvme->prev, struct vea_resrvd_ext, vre_link);
	D_ASSERTF(ext->vre_blk_cnt == blk_cnt, "%u != %u\n",
		  ext->vre_blk_cnt, blk_cnt);
	D_ASSERT(ext->vre_blk_off != 0);

	*off = ext->vre_blk_off << VOS_BLK_SHIFT;
	return 0;
}

static int
reserve_space(struct vos_io_context *ioc, uint16_t media, daos_size_t size,
	      uint64_t *off)
{
	uint64_t	now;
	int		rc;

	if (media == DAOS_MEDIA_SCM) {
		umem_off_t	umoff;

		umoff = vos_reserve_scm(ioc->ic_cont, ioc->ic_rsrvd_scm, size, ioc->ic_obj);
		if (!UMOFF_IS_NULL(umoff)) {
			ioc->ic_umoffs[ioc->ic_umoffs_cnt] = umoff;
			ioc->ic_umoffs_cnt++;
			*off = umoff;
			return 0;
		}

		now = daos_gettime_coarse();
		if (now - ioc->ic_cont->vc_io_nospc_ts > VOS_NOSPC_ERROR_INTVL) {
			D_ERROR("Reserve "DF_U64" from SCM failed\n", size);
			umempobj_log_fraginfo(vos_cont2pool(ioc->ic_cont)->vp_umm.umm_pool);
			ioc->ic_cont->vc_io_nospc_ts = now;
		}
		return -DER_NOSPACE;
	}

	D_ASSERT(media == DAOS_MEDIA_NVME);
	rc = vos_reserve_blocks(ioc->ic_cont, &ioc->ic_blk_exts, size, VOS_IOS_GENERIC, off);
	if (rc == -DER_NOSPACE) {
		now = daos_gettime_coarse();
		if (now - ioc->ic_cont->vc_io_nospc_ts > VOS_NOSPC_ERROR_INTVL) {
			struct vos_pool_space vps = {0};
			int                   qrc;

			qrc = vos_space_query(vos_cont2pool(ioc->ic_cont), &vps, false);
			if (qrc == 0)
				D_ERROR("Reserve " DF_U64 " from NVMe failed (nvme_free:" DF_U64
					" nvme_tot:" DF_U64 " nvme_sys:" DF_U64 "). " DF_RC "\n",
					size, NVME_FREE(&vps), NVME_TOTAL(&vps), NVME_SYS(&vps),
					DP_RC(rc));
			else
				D_ERROR("Reserve " DF_U64 " from NVMe failed. " DF_RC
					" (space query also failed: " DF_RC ")\n",
					size, DP_RC(rc), DP_RC(qrc));
			ioc->ic_cont->vc_io_nospc_ts = now;
		}
	} else if (rc) {
		D_ERROR("Reserve "DF_U64" from NVMe failed. "DF_RC"\n", size, DP_RC(rc));
	}
	return rc;
}

static void
iod_reserve(struct vos_io_context *ioc, struct bio_iov *biov)
{
	struct bio_sglist *bsgl;

	bsgl = bio_iod_sgl(ioc->ic_biod, ioc->ic_sgl_at);
	D_ASSERT(bsgl->bs_nr != 0);
	D_ASSERT(bsgl->bs_nr > bsgl->bs_nr_out);
	D_ASSERT(bsgl->bs_nr > ioc->ic_iov_at);

	bsgl->bs_iovs[ioc->ic_iov_at] = *biov;
	ioc->ic_iov_at++;
	bsgl->bs_nr_out++;

	D_DEBUG(DB_TRACE, "media %d offset "DF_X64" size %zd\n",
		biov->bi_addr.ba_type, biov->bi_addr.ba_off,
		bio_iov2len(biov));
}

static inline void
iod_set_sv_addr(struct vos_io_context *ioc, umem_off_t umoff, bio_addr_t *addr)
{
	struct vos_sv_addr	*sv_addr;

	D_ASSERTF(ioc->ic_sv_addr_at < ioc->ic_sv_addr_cnt, "sv_at:%u >= sv_cnt:%u\n",
		  ioc->ic_sv_addr_at, ioc->ic_sv_addr_cnt);

	sv_addr = &ioc->ic_sv_addrs[ioc->ic_sv_addr_at];
	sv_addr->sa_umoff = umoff;
	sv_addr->sa_addr = *addr;
	ioc->ic_sv_addr_at++;
}

static int
gang_reserve_sv(struct vos_io_context *ioc, uint16_t media, daos_size_t size,
		umem_off_t umoff, unsigned int gang_nr)
{
	struct vos_irec_df	*irec;
	struct bio_iov		 biov = { 0 };
	bio_addr_t		 gaddr = { 0 };
	daos_size_t		 alloc_sz;
	uint64_t		 off;
	char			*gaddr_ptr;
	int			 i, rc;

	D_ASSERT(gang_nr > 1);
	D_ASSERT(size > VOS_GANG_SIZE_THRESH);

	irec = (struct vos_irec_df *)umem_off2ptr(vos_ioc2umm(ioc), umoff);
	gaddr_ptr = vos_irec2data(irec);

	bio_addr_set(&gaddr, DAOS_MEDIA_SCM, umem_ptr2off(vos_ioc2umm(ioc), gaddr_ptr));
	gaddr.ba_gang_nr = gang_nr;
	BIO_ADDR_SET_GANG(&gaddr);

	iod_set_sv_addr(ioc, umoff, &gaddr);

	for (i = 0; i < gang_nr; i++) {
		D_ASSERT(size > 0);
		alloc_sz = min(size, VOS_GANG_SIZE_THRESH);

		rc = reserve_space(ioc, media, alloc_sz, &off);
		if (rc) {
			DL_ERROR(rc, "Reserve SV on %s failed.",
				 media == DAOS_MEDIA_SCM ? "SCM" : "NVMe");
			return rc;
		}

		bio_addr_set(&biov.bi_addr, media, off);
		bio_iov_set_len(&biov, alloc_sz);
		iod_reserve(ioc, &biov);

		/*
		 * Update the SV record metadata on SCM, tx_add_range() will be called by
		 * svt_rec_alloc_common() later.
		 */
		bio_gaddr_set(vos_ioc2umm(ioc), &gaddr, i, media, alloc_sz, off);

		size -= alloc_sz;
	}
	D_ASSERT(size == 0);

	return 0;
}

/* Reserve single value record on specified media */
static int
vos_reserve_single(struct vos_io_context *ioc, uint16_t media, daos_size_t size)
{
	struct vos_irec_df	*irec;
	daos_size_t		 scm_size;
	umem_off_t		 umoff;
	struct bio_iov		 biov;
	uint64_t		 off = 0;
	struct vos_rec_bundle	 rbund = { 0 };
	int			 rc, gang_nr;
	struct dcs_csum_info	*value_csum = vos_csum_at(ioc->ic_iod_csums, ioc->ic_sgl_at);

	gang_nr = vos_irec_gang_nr(ioc->ic_cont->vc_pool, size);
	D_ASSERT(gang_nr <= UINT8_MAX);

	rbund.rb_csum	= value_csum;
	rbund.rb_rsize	= size;
	scm_size = vos_irec_msize(ioc->ic_cont->vc_pool, &rbund);

	/* Payload is allocated along with the SV meta record */
	if (media == DAOS_MEDIA_SCM && gang_nr == 0)
		scm_size += size;

	/* Reserve SCM for SV meta record */
	rc = reserve_space(ioc, DAOS_MEDIA_SCM, scm_size, &off);
	if (rc) {
		DL_ERROR(rc, "Reserve SCM for SV meta failed.");
		return rc;
	}

	D_ASSERT(ioc->ic_umoffs_cnt > 0);
	umoff = ioc->ic_umoffs[ioc->ic_umoffs_cnt - 1];
	irec = (struct vos_irec_df *)umem_off2ptr(vos_ioc2umm(ioc), umoff);
	vos_irec_init_csum(irec, value_csum);

	/* The SV is huge, turn to gang allocation */
	if (gang_nr > 0)
		return gang_reserve_sv(ioc, media, size, umoff, gang_nr);

	memset(&biov, 0, sizeof(biov));
	if (size == 0) { /* punch */
		bio_addr_set_hole(&biov.bi_addr, 1);
	} else if (media == DAOS_MEDIA_SCM) {
		char *payload_addr;

		/* Get the record payload offset */
		payload_addr = vos_irec2data(irec);
		D_ASSERT(payload_addr >= (char *)irec);
		off = umoff + (payload_addr - (char *)irec);
	} else {
		rc = reserve_space(ioc, DAOS_MEDIA_NVME, size, &off);
		if (rc) {
			DL_ERROR(rc, "Reserve SV on NVMe failed.");
			return rc;
		}
	}

	bio_addr_set(&biov.bi_addr, media, off);
	bio_iov_set_len(&biov, size);
	iod_reserve(ioc, &biov);

	iod_set_sv_addr(ioc, umoff, &biov.bi_addr);

	return rc;
}

static int
vos_reserve_recx(struct vos_io_context *ioc, uint16_t media, daos_size_t size,
		 struct dcs_csum_info *csum, daos_size_t csum_len)
{
	struct bio_iov	biov;
	uint64_t	off = 0;
	int		rc = 0;

	memset(&biov, 0, sizeof(biov));
	/* recx punch */
	if (size == 0) {
		bio_addr_set_hole(&biov.bi_addr, 1);
		goto done;
	}

	if (ioc->ic_dedup && size >= ioc->ic_dedup_th &&
	    vos_dedup_lookup(vos_cont2pool(ioc->ic_cont), csum, csum_len, &biov)) {
		if (biov.bi_data_len == size) {
			D_ASSERT(biov.bi_addr.ba_off != 0);
			iod_reserve(ioc, &biov);
			return 0;
		}
		memset(&biov, 0, sizeof(biov));
	}

	rc = reserve_space(ioc, media, size, &off);
	if (rc) {
		D_ERROR("Reserve recx failed. "DF_RC"\n", DP_RC(rc));
		return rc;
	}
done:
	bio_addr_set(&biov.bi_addr, media, off);
	bio_iov_set_len(&biov, size);
	iod_reserve(ioc, &biov);

	return rc;
}

static int
akey_update_begin(struct vos_io_context *ioc)
{
	struct dcs_csum_info	*iod_csums = vos_csum_at(ioc->ic_iod_csums, ioc->ic_sgl_at);
	struct dcs_csum_info	*recx_csum;
	daos_iod_t *iod = &ioc->ic_iods[ioc->ic_sgl_at];
	int i, rc;

	if (iod->iod_type == DAOS_IOD_SINGLE && iod->iod_nr != 1) {
		D_ERROR("Invalid sv iod_nr=%d\n", iod->iod_nr);
		return -DER_IO_INVAL;
	}

	for (i = 0; i < iod->iod_nr; i++) {
		daos_size_t size;
		uint16_t media;

		size = (iod->iod_type == DAOS_IOD_SINGLE) ? iod->iod_size :
				iod->iod_recxs[i].rx_nr * iod->iod_size;

		if (vos_io_scm(vos_cont2pool(ioc->ic_cont), iod->iod_type, size, VOS_IOS_GENERIC))
			media = DAOS_MEDIA_SCM;
		else
			media = DAOS_MEDIA_NVME;

		if (iod->iod_type == DAOS_IOD_SINGLE) {
			rc = vos_reserve_single(ioc, media, size);
		} else {
			daos_size_t csum_len;

			recx_csum = recx_csum_at(iod_csums, i, iod);
			csum_len = recx_csum_len(&iod->iod_recxs[i], recx_csum,
						 iod->iod_size);
			rc = vos_reserve_recx(ioc, media, size, recx_csum,
					      csum_len);
		}
		if (rc)
			return rc;
	}
	return 0;
}

static int
dkey_update_begin(struct vos_io_context *ioc)
{
	int i, rc = 0;

	for (i = 0; i < ioc->ic_iod_nr; i++) {
		iod_set_cursor(ioc, i);
		rc = akey_update_begin(ioc);
		if (rc != 0)
			break;
	}

	return rc;
}

int
vos_publish_scm(struct umem_instance *umm, struct umem_rsrvd_act *rsrvd_scm, bool publish)
{
	int	rc = 0;

	if (publish)
		rc = umem_tx_publish(umm, rsrvd_scm);
	else
		umem_cancel(umm, rsrvd_scm);

	return rc;
}

/* Publish or cancel the NVMe block reservations */
int
vos_publish_blocks(struct vos_container *cont, d_list_t *blk_list, bool publish,
		   enum vos_io_stream ios)
{
	struct vea_space_info	*vsi;
	struct vea_hint_context	*hint_ctxt;
	int			 rc;

	if (d_list_empty(blk_list))
		return 0;

	vsi = cont->vc_pool->vp_vea_info;
	D_ASSERT(vsi);
	hint_ctxt = cont->vc_hint_ctxt[ios];
	D_ASSERT(hint_ctxt);

	rc = publish ? vea_tx_publish(vsi, hint_ctxt, blk_list) :
		       vea_cancel(vsi, hint_ctxt, blk_list);
	if (rc)
		D_ERROR("Error on %s NVMe reservations. "DF_RC"\n",
			publish ? "publish" : "cancel", DP_RC(rc));

	return rc;
}

static void
update_cancel(struct vos_io_context *ioc)
{
	/* Cancel SCM reservations or free persistent allocations */
	if (vos_cont2umm(ioc->ic_cont)->umm_ops->mo_reserve != NULL)
		return;

	if (ioc->ic_umoffs_cnt != 0) {
		struct umem_instance *umem = vos_ioc2umm(ioc);
		int i;

		D_ASSERT(umem->umm_id == UMEM_CLASS_VMEM);

		for (i = 0; i < ioc->ic_umoffs_cnt; i++) {
			if (!UMOFF_IS_NULL(ioc->ic_umoffs[i]))
				/* Ignore umem_free failure. */
				umem_free(umem, ioc->ic_umoffs[i]);
		}
	}

	/* Abort dedup entries */
	vos_dedup_process(vos_cont2pool(ioc->ic_cont), &ioc->ic_dedup_entries,
			  true /* abort */);
}

int
vos_update_end(daos_handle_t ioh, uint32_t pm_ver, daos_key_t *dkey, int err,
	       daos_size_t *size, struct dtx_handle *dth)
{
	struct vos_dtx_act_ent **daes = NULL;
	bool                    *cmts = NULL;
	struct vos_io_context   *ioc  = vos_ioh2ioc(ioh);
	struct umem_instance    *umem;
	uint16_t                 minor_epc;
	uint64_t                 flags      = VOS_OBJ_CREATE | VOS_OBJ_VISIBLE;
	bool                     tx_started = false;

	D_ASSERT(ioc->ic_update);
	vos_dedup_verify_fini(ioh);

	umem = vos_ioc2umm(ioc);

	if (err != 0)
		goto abort;

	if (ioc->ic_obj == NULL) {
		err = vos_obj_acquire(ioc->ic_cont, ioc->ic_oid, true, &ioc->ic_obj);
		if (err != 0)
			goto abort;
	} else if (unlikely(vos_obj_is_evicted(ioc->ic_obj))) {
		D_DEBUG(DB_IO, "Obj " DF_UOID " is evicted during update, need to retry.\n",
			DP_UOID(ioc->ic_oid));

		D_GOTO(abort, err = -DER_AGAIN);
	}

	err = vos_ts_set_add(ioc->ic_ts_set, ioc->ic_cont->vc_ts_idx, NULL, 0);
	D_ASSERT(err == 0);

	err = vos_tx_begin(dth, umem, ioc->ic_cont->vc_pool->vp_sysdb, ioc->ic_obj);
	if (err != 0)
		goto abort;

	tx_started = true;

	/*
	 * Commit the CoS DTXs via the IO PMDK transaction.
	 *
	 * It's guaranteed that no other objects are involved in the CoS DTXs, so we don't
	 * need to pin extra objects here.
	 */
	if (dtx_is_valid_handle(dth) && dth->dth_dti_cos_count > 0 && !dth->dth_cos_done) {
		D_ASSERT(!dth->dth_local);

		D_ALLOC_ARRAY(daes, dth->dth_dti_cos_count);
		if (daes == NULL)
			D_GOTO(abort, err = -DER_NOMEM);

		D_ALLOC_ARRAY(cmts, dth->dth_dti_cos_count);
		if (cmts == NULL)
			D_GOTO(abort, err = -DER_NOMEM);

		err = vos_dtx_commit_internal(ioc->ic_cont, dth->dth_dti_cos,
					      dth->dth_dti_cos_count, 0, false, NULL, daes, cmts);
		if (err < 0)
			goto abort;
		if (err == 0)
			D_FREE(daes);
	}

	err = vos_obj_incarnate(ioc->ic_obj, &ioc->ic_epr, ioc->ic_bound, flags,
				DAOS_INTENT_UPDATE, ioc->ic_ts_set);
	if (err != 0)
		goto abort;

	if (dtx_is_valid_handle(dth))
		minor_epc = dth->dth_op_seq;
	else
		minor_epc = ioc->ic_rebuild ? EVT_REBUILD_MINOR_MIN : VOS_SUB_OP_MAX;

	/* Update tree index */
	err = dkey_update(ioc, pm_ver, dkey, minor_epc);
	if (err) {
		VOS_TX_LOG_FAIL(err, "Failed to update tree index: "DF_RC"\n",
				DP_RC(err));
		goto abort;
	}

	/** Now that we are past the existence checks, ensure there isn't a
	 * read conflict
	 */
	if (vos_ts_set_check_conflict(ioc->ic_ts_set, ioc->ic_epr.epr_hi)) {
		err = -DER_TX_RESTART;
		goto abort;
	}

	err = vos_dtx_record_oid(dth, ioc->ic_cont, ioc->ic_oid);

abort:
	if (err == -DER_NONEXIST || err == -DER_EXIST ||
	    err == -DER_INPROGRESS) {
		if (vos_ts_wcheck(ioc->ic_ts_set, ioc->ic_epr.epr_hi,
				  ioc->ic_bound)) {
			err = -DER_TX_RESTART;
		}
	}

	if (err == 0 && ioc->ic_epr.epr_hi > ioc->ic_obj->obj_df->vo_max_write) {
		err = umem_tx_xadd_ptr(umem, &ioc->ic_obj->obj_df->vo_max_write,
				       sizeof(ioc->ic_obj->obj_df->vo_max_write),
				       UMEM_XADD_NO_SNAPSHOT);
		if (err == 0)
			ioc->ic_obj->obj_df->vo_max_write = ioc->ic_epr.epr_hi;
	}

	if (err == 0)
		err = vos_ioc_mark_agg(ioc);

	if (err == 0)
		vos_ts_set_upgrade(ioc->ic_ts_set);

	if (err == -DER_NONEXIST || err == -DER_EXIST || err == 0) {
		if (!vos_ts_set_update(ioc->ic_ts_set, ioc->ic_epr.epr_hi))
			err = -DER_TX_RESTART;
	}

	if (err == 0)
		vos_ts_set_wupdate(ioc->ic_ts_set, ioc->ic_epr.epr_hi);

	err = vos_tx_end(ioc->ic_cont, dth, &ioc->ic_rsrvd_scm,
			 &ioc->ic_blk_exts, tx_started, ioc->ic_biod, err);
	if (err == 0)
		vos_dedup_process(vos_cont2pool(ioc->ic_cont), &ioc->ic_dedup_entries, false);

	if (dtx_is_valid_handle(dth)) {
		/*
		 * If the DTX is aborted by race after the local TX being committed, then the
		 * DTXs in the CoS list have been committed with such local TX, not rollback.
		 */
		if (err == 0 || dth->dth_delay_aborted)
			dth->dth_cos_done = 1;
		else
			dth->dth_cos_done = 0;

		if (daes != NULL)
			vos_dtx_post_handle(ioc->ic_cont, daes, cmts, dth->dth_dti_cos_count, false,
					    !dth->dth_cos_done, false);
	}

	if (err != 0)
		update_cancel(ioc);

	vos_space_unhold(vos_cont2pool(ioc->ic_cont), &ioc->ic_space_held[0]);

	if (err == 0) {
		err = vos_tgt_health_check(ioc->ic_cont, true);
		if (err)
			DL_ERROR(err, "Fail update due to faulty NVMe.");
	}

	if (size != NULL && err == 0)
		*size = ioc->ic_io_size;
	D_FREE(daes);
	D_FREE(cmts);
	vos_ioc_destroy(ioc, err != 0 && tx_started);

	return err;
}

void
vos_update_renew_epoch(daos_handle_t ioh, struct dtx_handle *dth)
{
	struct vos_io_context	*ioc = vos_ioh2ioc(ioh);

	D_ASSERT(dtx_is_valid_handle(dth));

	ioc->ic_epr.epr_hi = dth->dth_epoch;
	ioc->ic_bound = MAX(dth->dth_epoch_bound, ioc->ic_epr.epr_hi);
}

int
vos_update_begin(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
		 uint64_t flags, daos_key_t *dkey, unsigned int iod_nr,
		 daos_iod_t *iods, struct dcs_iod_csums *iods_csums,
		 uint32_t dedup_th, daos_handle_t *ioh, struct dtx_handle *dth)
{
	struct vos_io_context	*ioc;
	int			 rc;

	if (oid.id_shard % 3 == 1 && DAOS_FAIL_CHECK(DAOS_DTX_FAIL_IO))
		return -DER_IO;

	if (dtx_is_real_handle(dth))
		epoch = dth->dth_epoch;

	if (dth && dth->dth_local)
		++dth->dth_op_seq;

	D_DEBUG(DB_TRACE,
		"Prepare IOC for " DF_UOID ", iod_nr %d, epc " DF_X64 ", flags=" DF_X64 "\n",
		DP_UOID(oid), iod_nr, (dtx_is_real_handle(dth) ? dth->dth_epoch : epoch), flags);

	rc = vos_tgt_health_check(vos_hdl2cont(coh), true);
	if (rc) {
		DL_ERROR(rc, DF_UOID": Reject update due to faulty NVMe.", DP_UOID(oid));
		return rc;
	}

	rc = vos_ioc_create(coh, oid, false, epoch, iod_nr, iods, iods_csums,
			    flags, NULL, dedup_th, dth, &ioc);
	if (rc != 0)
		return rc;

	/* flags may have VOS_OF_CRIT to skip sys/held checks here */
	rc = vos_space_hold(vos_cont2pool(ioc->ic_cont), flags, dkey, iod_nr,
			    iods, iods_csums, &ioc->ic_space_held[0]);
	if (rc != 0) {
		D_ERROR(DF_UOID": Hold space failed. "DF_RC"\n",
			DP_UOID(oid), DP_RC(rc));
		goto error;
	}

	/* Hold the object for the evictable md-on-ssd phase2 pool */
	if (vos_pool_is_evictable(vos_cont2pool(ioc->ic_cont))) {
		rc = vos_obj_acquire(ioc->ic_cont, ioc->ic_oid, true, &ioc->ic_obj);
		if (rc != 0)
			goto error;
	}

	rc = dkey_update_begin(ioc);
	if (rc != 0) {
		D_ERROR(DF_UOID ": dkey update begin failed. " DF_RC "\n", DP_UOID(oid), DP_RC(rc));
		goto error;
	}
	*ioh = vos_ioc2ioh(ioc);
	return 0;
error:
	vos_update_end(vos_ioc2ioh(ioc), 0, dkey, rc, NULL, dth);
	return rc;
}

struct daos_recx_ep_list *
vos_ioh2recx_list(daos_handle_t ioh)
{
	return vos_ioh2ioc(ioh)->ic_recx_lists;
}

struct bio_desc *
vos_ioh2desc(daos_handle_t ioh)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	D_ASSERT(ioc->ic_biod != NULL);
	return ioc->ic_biod;
}

struct dcs_ci_list *
vos_ioh2ci(daos_handle_t ioh)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	return &ioc->ic_csum_list;
}

uint32_t
vos_ioh2ci_nr(daos_handle_t ioh)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	return ioc->ic_csum_list.dcl_csum_infos_nr;
}

daos_epoch_t
vos_ioh2sv_epoch(daos_handle_t ioh)
{
	return vos_ioh2ioc(ioh)->ic_sv_epoch;
}

int
vos_ioh_recx_copy(daos_handle_t ioh, unsigned int idx, d_iov_t *iov_out)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);
	struct vos_ext_addr   *ea;
	struct vos_pool       *pool;
	size_t                 old_len;
	int                    rc;

	if (!ioc->ic_csum_fetch) {
		D_ERROR("The fetch handle was not opened with VOS_OF_FETCH_CSUM\n");
		return -DER_INVAL;
	}

	if (idx >= ioc->ic_ext_addr_nr) {
		D_ERROR("Invalid extent index %u, %u extent(s) listed\n", idx, ioc->ic_ext_addr_nr);
		return -DER_INVAL;
	}

	if (iov_out == NULL || iov_out->iov_buf == NULL) {
		D_ERROR("Invalid destination buffer\n");
		return -DER_INVAL;
	}

	ea = &ioc->ic_ext_addrs[idx];
	if (iov_out->iov_buf_len < ea->ea_len)
		return -DER_OVERFLOW;

	pool    = ioc->ic_cont->vc_pool;
	old_len = iov_out->iov_len;
	/* iov_len is the size of the copy in vos_media_read() */
	iov_out->iov_len = ea->ea_len;
	rc = vos_media_read(vos_data_ioctxt(pool), &pool->vp_umm, ea->ea_addr, iov_out);
	if (rc != 0)
		iov_out->iov_len = old_len;

	return rc;
}

struct bio_sglist *
vos_iod_sgl_at(daos_handle_t ioh, unsigned int idx)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	if (idx > ioc->ic_iod_nr) {
		D_ERROR("Invalid SGL index %d >= %d\n",
			idx, ioc->ic_iod_nr);
		return NULL;
	}

	if (ioc->ic_dedup_verify) {
		D_ASSERT(ioc->ic_dedup_bsgls != NULL);
		return &ioc->ic_dedup_bsgls[idx];
	}

	return bio_iod_sgl(ioc->ic_biod, idx);
}

void *
vos_iod_bulk_at(daos_handle_t ioh, unsigned int sgl_idx, unsigned int iov_idx,
		unsigned int *bulk_off)
{
	struct vos_io_context	*ioc;
	struct bio_desc		*buf;
	struct bio_sglist	*bsgl_dup;
	int			 buf_idx, i;

	if (daos_handle_is_inval(ioh))
		return NULL;

	ioc = vos_ioh2ioc(ioh);
	if (ioc->ic_dedup_verify) {
		D_ASSERT(ioc->ic_dedup_bsgls != NULL);
		D_ASSERT(ioc->ic_dedup_bufs != NULL);

		buf_idx = 0;
		for (i = 0; i < sgl_idx; i++) {
			bsgl_dup = &ioc->ic_dedup_bsgls[i];

			buf_idx += bsgl_dup->bs_nr_out;
		}

		bsgl_dup = &ioc->ic_dedup_bsgls[sgl_idx];
		D_ASSERT(iov_idx < bsgl_dup->bs_nr_out);
		buf_idx += iov_idx;

		buf = ioc->ic_dedup_bufs[buf_idx];
		if (buf != NULL)
			return bio_buf_bulk(buf, bulk_off);
		/* Not deduped data, fallthrough to bio_iod_bulk() */
	}

	return bio_iod_bulk(ioc->ic_biod, sgl_idx, iov_idx, bulk_off);
}

void
vos_set_io_csum(daos_handle_t ioh, struct dcs_iod_csums *csums)
{
	struct vos_io_context *ioc = vos_ioh2ioc(ioh);

	D_ASSERT(ioc != NULL);

	ioc->ic_iod_csums = csums;
}

/*
 * Check if the dedup data is identical to the RDMA data in a temporal
 * allocated DRAM extent, if memcmp fails, allocate a new SCM extent and
 * update it's address in VOS tree, otherwise, keep using the original
 * dedup data address in VOS tree.
 */
int
vos_dedup_verify(daos_handle_t ioh)
{
	struct vos_io_context	*ioc;
	struct bio_sglist	*bsgl, *bsgl_dup;
	int			 i, j, rc;
	umem_off_t		 off;

	D_ASSERT(daos_handle_is_valid(ioh));
	ioc = vos_ioh2ioc(ioh);

	if (!ioc->ic_dedup_verify)
		return 0;

	D_ASSERT(ioc->ic_dedup_bsgls != NULL);
	for (i = 0; i < ioc->ic_iod_nr; i++) {
		bsgl = bio_iod_sgl(ioc->ic_biod, i);
		D_ASSERT(bsgl != NULL);
		bsgl_dup = &ioc->ic_dedup_bsgls[i];
		D_ASSERT(bsgl_dup != NULL);

		D_ASSERT(bsgl->bs_nr_out == bsgl_dup->bs_nr_out);
		for (j = 0; j < bsgl->bs_nr_out; j++) {
			struct bio_iov	*biov = &bsgl->bs_iovs[j];
			struct bio_iov	*biov_dup = &bsgl_dup->bs_iovs[j];
			bio_addr_t	*addr = &biov->bi_addr;
			bio_addr_t	*addr_dup = &biov_dup->bi_addr;

			/* Hole */
			if (bio_iov2buf(biov) == NULL) {
				D_ASSERT(bio_iov2buf(biov_dup) == NULL);
				continue;
			}

			/* Non-deduped extent */
			if (!BIO_ADDR_IS_DEDUP(addr)) {
				D_ASSERT(!BIO_ADDR_IS_DEDUP(addr_dup));
				D_ASSERT(!BIO_ADDR_IS_DEDUP_BUF(addr_dup));
				continue;
			}
			D_ASSERT(BIO_ADDR_IS_DEDUP_BUF(addr_dup));

			D_ASSERT(bio_iov2len(biov) == bio_iov2len(biov_dup));
			rc = memcmp(bio_iov2buf(biov), bio_iov2buf(biov_dup),
				    bio_iov2len(biov));

			if (rc == 0) {	/* verify succeeded */
				D_DEBUG(DB_IO, "Verify dedup succeeded\n");
				continue;
			}

			/*
			 * Allocate new extent and replace the deduped address
			 * with new allocated address, so that the new address
			 * will be updated in VOS tree in later tx commit.
			 *
			 * TODO:
			 * - Support NVMe;
			 * - Deal with SCM leak on tx commit failure or server
			 *   crash;
			 */
			off = umem_atomic_alloc(vos_ioc2umm(ioc),
						bio_iov2len(biov),
						UMEM_TYPE_ANY);
			if (off == UMOFF_NULL) {
				D_ERROR("Failed to alloc "DF_U64" bytes SCM\n",
					bio_iov2len(biov));
				goto error;
			}

			biov->bi_addr.ba_off = off;
			biov->bi_buf = umem_off2ptr(vos_ioc2umm(ioc),
						bio_iov2off(biov));
			BIO_ADDR_CLEAR_DEDUP(&biov->bi_addr);

			umem_atomic_copy(vos_ioc2umm(ioc),
					 biov->bi_buf, biov_dup->bi_buf,
					 bio_iov2len(biov), UMEM_COMMIT_IMMEDIATE);

			/* For error cleanup */
			biov_dup->bi_addr.ba_off = biov->bi_addr.ba_off;

			D_DEBUG(DB_IO, "Verify dedup extents failed, "
				"use newly allocated extent\n");
		}
	}

	return 0;
error:
	for (i = 0; i < ioc->ic_iod_nr; i++) {
		bsgl_dup = &ioc->ic_dedup_bsgls[i];

		for (j = 0; j < bsgl_dup->bs_nr_out; j++) {
			struct bio_iov	*biov_dup = &bsgl_dup->bs_iovs[j];

			if (bio_iov2off(biov_dup) == UMOFF_NULL)
				continue;

			umem_atomic_free(vos_ioc2umm(ioc),
					 bio_iov2off(biov_dup));
			biov_dup->bi_addr.ba_off = UMOFF_NULL;
		}
	}

	return -DER_NOSPACE;
}

/**
 * @defgroup vos_obj_update() & vos_obj_fetch() functions
 * @{
 */

/**
 * vos_obj_update() & vos_obj_fetch() are two helper functions used
 * for inline update and fetch, so far it's used by rdb, rebuild and
 * some test programs (daos_perf, vos tests, etc).
 *
 * Caveat: These two functions may yield, please use with caution.
 */
static int
vos_obj_copy(struct vos_io_context *ioc, d_sg_list_t *sgls,
	     unsigned int sgl_nr)
{
	int rc;

	D_ASSERT(sgl_nr == ioc->ic_iod_nr);
	rc = bio_iod_prep(ioc->ic_biod, BIO_CHK_TYPE_IO, NULL, 0);
	if (rc)
		return rc;

	rc = bio_iod_copy(ioc->ic_biod, sgls, sgl_nr);
	rc = bio_iod_post(ioc->ic_biod, rc);

	return rc;
}

int
vos_obj_update_ex(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
		  uint32_t pm_ver, uint64_t flags, daos_key_t *dkey,
		  unsigned int iod_nr, daos_iod_t *iods,
		  struct dcs_iod_csums *iods_csums, d_sg_list_t *sgls,
		  struct dtx_handle *dth)
{
	daos_handle_t ioh;
	int rc;

	rc = vos_update_begin(coh, oid, epoch, flags, dkey, iod_nr, iods,
			      iods_csums, 0, &ioh, dth);
	if (rc) {
		D_ERROR("Update "DF_UOID" failed "DF_RC"\n", DP_UOID(oid),
			DP_RC(rc));
		return rc;
	}

	if (sgls) {
		rc = vos_obj_copy(vos_ioh2ioc(ioh), sgls, iod_nr);
		if (rc)
			D_ERROR("Copy "DF_UOID" failed "DF_RC"\n", DP_UOID(oid),
				DP_RC(rc));
	}

	rc = vos_update_end(ioh, pm_ver, dkey, rc, NULL, dth);
	return rc;
}

int
vos_obj_update(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
	       uint32_t pm_ver, uint64_t flags, daos_key_t *dkey,
	       unsigned int iod_nr, daos_iod_t *iods,
	       struct dcs_iod_csums *iods_csums, d_sg_list_t *sgls)
{
	return vos_obj_update_ex(coh, oid, epoch, pm_ver, flags, dkey, iod_nr,
				 iods, iods_csums, sgls, NULL);
}

int
vos_obj_array_remove(daos_handle_t coh, daos_unit_oid_t oid,
		     const daos_epoch_range_t *epr, const daos_key_t *dkey,
		     const daos_key_t *akey, const daos_recx_t *recx)
{
	struct vos_io_context	*ioc;
	daos_iod_t		 iod;
	daos_handle_t		 ioh;
	int			 rc;

	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_recxs = (daos_recx_t *)recx;
	iod.iod_nr = 1;
	iod.iod_name = *akey;
	iod.iod_size = 0;

	rc = vos_update_begin(coh, oid, epr->epr_hi, VOS_OF_REMOVE,
			      (daos_key_t *)dkey, 1, &iod, NULL, 0,
			      &ioh, NULL);
	if (rc) {
		D_ERROR("Update "DF_UOID" failed "DF_RC"\n", DP_UOID(oid),
			DP_RC(rc));
		return rc;
	}

	ioc = vos_ioh2ioc(ioh);
	/** Set lower bound of epoch range */
	ioc->ic_epr.epr_lo = epr->epr_lo;

	rc = vos_update_end(ioh, 0 /* don't care */, (daos_key_t *)dkey, rc,
			    NULL, NULL);
	D_DEBUG(DB_IO, DF_UOID" remove "DF_RECX" epr_hi "DF_X64", epr_lo "
		DF_X64", "DF_RC"\n", DP_UOID(oid), DP_RECX(*recx), epr->epr_hi,
		epr->epr_lo, DP_RC(rc));
	return rc;
}

int
vos_obj_fetch_ex(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
		 uint64_t flags, daos_key_t *dkey, unsigned int iod_nr,
		 daos_iod_t *iods, d_sg_list_t *sgls, struct dtx_handle *dth)
{
	daos_handle_t	ioh;
	bool		size_fetch = (sgls == NULL);
	uint32_t	fetch_flags = size_fetch ? VOS_OF_FETCH_SIZE_ONLY : 0;
	uint32_t	vos_flags = flags | fetch_flags;
	int		rc;

	rc = vos_fetch_begin(coh, oid, epoch, dkey, iod_nr, iods,
			     vos_flags, NULL, &ioh, dth);
	if (rc) {
		VOS_TX_TRACE_FAIL(rc, "Cannot fetch "DF_UOID": "DF_RC"\n",
				  DP_UOID(oid), DP_RC(rc));
		return rc;
	}

	if (!size_fetch) {
		struct vos_io_context *ioc = vos_ioh2ioc(ioh);
		int i, j;

		for (i = 0; i < iod_nr; i++) {
			struct bio_sglist *bsgl = bio_iod_sgl(ioc->ic_biod, i);
			d_sg_list_t *sgl = &sgls[i];

			/* Inform caller the nonexistent of object/key */
			if (bsgl->bs_nr_out == 0) {
				for (j = 0; j < sgl->sg_nr; j++)
					sgl->sg_iovs[j].iov_len = 0;
			}
		}

		rc = vos_obj_copy(ioc, sgls, iod_nr);
		if (rc)
			D_ERROR("Copy "DF_UOID" failed "DF_RC"\n",
				DP_UOID(oid), DP_RC(rc));
	}

	rc = vos_fetch_end(ioh, NULL, rc);
	return rc;
}

int
vos_obj_fetch(daos_handle_t coh, daos_unit_oid_t oid, daos_epoch_t epoch,
	      uint64_t flags, daos_key_t *dkey, unsigned int iod_nr,
	      daos_iod_t *iods, d_sg_list_t *sgls)
{
	return vos_obj_fetch_ex(coh, oid, epoch, flags, dkey, iod_nr, iods,
				sgls, NULL);
}

int
vos_obj_layout_upgrade(daos_handle_t coh, daos_unit_oid_t oid, uint32_t layout_ver)
{
	return  vos_oi_upgrade_layout_ver(vos_hdl2cont(coh), oid, layout_ver);
}

/**
 * @} vos_obj_update() & vos_obj_fetch() functions
 */
