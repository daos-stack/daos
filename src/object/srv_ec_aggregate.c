/**
 * Copyright 2020-2024 Intel Corporation.
 * Copyright 2025 Google LLC
 * Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/**
 * DAOS server erasure-coded object aggregation.
 *
 * src/object/srv_ec_aggregate.c
 *
 * Iterates over replica extents for objects with this target a leader.
 *
 * Processes each EC stripe with replica(s) present.
 *
 * If replicas fill the stripe, the parity is regenerated from the local
 * extents.
 *	- The parity for peer parity extents is transferred.
 *	- Replicas for the stripe are removed from parity targets.
 *
 * If replicas are partial, and prior parity exists:
 *	- If less than half cells are updated (have replicas, parity is updated:
 *		- Old data cells for cells with replica data are fetched from
 *		  data targets (old, since fetched at epoch of existing parity).
 *		- Peer parity is fetched.
 *		- Parity is incrementally updated.
 *		- Updated parity is transferred to peer parity target(s).
 *	- If half or more of the cells are update by replicas:
 *		- All cells not filled by local replicas are fetched.
 *		- New parity is generated from entire stripe.
 *		- Updated parity is transferred to peer parity target(s).
 *	- Replicas for the stripe are removed from parity targets.
 *
 * If the stripe contains holes later than the parity:
 *	- Valid ranges in the stripe are pulled from the data targets and
 *	  written to local VOS, and peer parity VOS, as replicas.
 *	- Parity is removed for latest parity epoch in local VOS,
 *	  and from VOS on peer parity targets.
 *
 * If replicas exist that are older than the latest parity, they are removed
 * from parity targets.
 *
 * If checksums are supported for the container, checksums are verified for
 * all read data, and they are calculated for generated parity. Re-replicated
 * data is stored with the checksums from the fetch verification.
 *
 */

#define D_LOGFAC	DD_FAC(object)

#include <stddef.h>
#include <stdio.h>
#include <daos/common.h>
#include <daos_srv/vos.h>
#include <daos_srv/daos_engine.h>
#include <daos_srv/srv_obj_ec.h>
#include "obj_ec.h"
#include "srv_internal.h"
#include "srv_ec_agg_range.h"

#define EC_AGG_ITERATION_MAX	1024
#define EC_AGG_PROCESS_CREDITS  128
#define EC_AGG_FILTER_CREDITS   1
#define EC_AGG_SCAN_CREDITS     20

/* Pool/container info. Shared handle UUIDs, and service list are initialized
 * in system Xstream.
 */
struct ec_agg_pool_info {
	uuid_t		 api_pool_uuid;		/* open pool, check leader    */
	uuid_t		 api_poh_uuid;		/* pool handle uuid           */
	uuid_t		 api_cont_uuid;		/* container uuid             */
	uuid_t		 api_coh_uuid;		/* container handle uuid      */
	daos_handle_t	 api_cont_hdl;		/* container handle, returned by
						 * container open
						 */
	struct cont_props api_props;		/* container properties */
	daos_handle_t	 api_pool_hdl;		/* pool handle */
	d_rank_list_t	*api_svc_list;		/* service list               */
	struct ds_pool	*api_pool;		/* Used for IV fetch          */
};

/* Local parity extent for the stripe undergoing aggregation. Stores the
 * information returned by the iterator.
 */
struct ec_agg_par_extent {
	daos_recx_t	ape_recx;	/* recx for the parity extent */
	daos_epoch_t	ape_epoch;	/* epoch of the parity extent */
};

/* Represents the current stripe undergoing aggregation.
 */
struct ec_agg_stripe {
	daos_off_t	as_stripenum;   /* ordinal of stripe, offset/(k*len) */
	daos_epoch_t	as_hi_epoch;    /* highest epoch  in stripe          */
	daos_epoch_t	as_lo_epoch;    /* lowest epoch  in stripe          */
	d_list_t	as_dextents;    /* list of stripe's data extents     */
	daos_off_t	as_stripe_fill; /* amount of stripe covered by data  */
	uint64_t	as_offset;      /* start offset in stripe            */
	unsigned int	as_extent_cnt;  /* number of replica extents         */
	bool		as_has_holes;   /* stripe includes holes             */
};

/* Aggregation state for an object.
 */
struct ec_agg_entry {
	daos_unit_oid_t		 ae_oid;	 /* OID of iteration entry    */
	struct daos_oclass_attr	 ae_oca;	 /* Object class of object    */
	struct obj_ec_codec	*ae_codec;	 /* Encode/decode for oclass  */
	d_sg_list_t		 ae_sgl;	 /* Mem for entry processing  */
	daos_handle_t		 ae_thdl;	 /* Iterator handle           */
	daos_key_t		 ae_dkey;	 /* Current dkey              */
	uint64_t		 ae_dkey_hash;
	daos_key_t		 ae_akey;	 /* Current akey              */
	daos_size_t		 ae_rsize;	 /* Record size of cur array  */
	struct ec_agg_stripe	 ae_cur_stripe;  /* Struct for current stripe */
	struct ec_agg_par_extent ae_par_extent;	 /* Parity extent             */
	daos_handle_t		 ae_obj_hdl;	 /* Object handle for cur obj */
	struct pl_obj_layout	*ae_obj_layout;
	struct daos_shard_loc    ae_peer_pshards[OBJ_EC_MAX_P];
	uint32_t		 ae_grp_idx;
	uint32_t                 ae_is_leader : 1, ae_process_partial : 1;
	/* A data shard does not have all the records of the stripe, see agg_fetch_cells() */
	uint32_t                 ae_cell_missed   : 1;
	/* The two flags below cache, for the current akey, the result of the scan for updates
	 * newer than this round of aggregation, see agg_stripe_has_newer(). They are reset for
	 * every akey by agg_akey().
	 */
	uint32_t                 ae_newer_checked : 1; /* akey scanned already */
	uint32_t                 ae_no_newer      : 1; /* akey has nothing newer than the round */
};

/* Parameters used to drive iterate all.
 */
struct ec_agg_param {
	struct ec_agg_pool_info	 ap_pool_info;	 /* pool/cont info            */
	struct ec_agg_entry	 ap_agg_entry;	 /* entry used for each OID   */
	daos_epoch_range_t	 ap_epr;	 /* hi/lo extent threshold    */
	struct ec_agg_range      ap_range;       /* Epoch range being processed */
	daos_epoch_t		 ap_min_unagg_eph; /* minimum unaggregate epoch */
	/* HLC when this aggregation was set up, i.e. not older than any rebuild finished before
	 * the engine started, see agg_stripe_has_newer().
	 */
	daos_epoch_t             ap_start_eph;
	daos_handle_t		 ap_cont_handle; /* VOS container handle */
	int			(*ap_yield_func)(void *arg); /* yield function*/
	void			*ap_yield_arg;   /* yield argument            */
	struct ds_cont_child    *ap_cont;
	uint32_t		 ap_credits_max; /* # of tight loops to yield */
	uint32_t		 ap_credits;     /* # of tight loops          */
	uint32_t		 ap_initialized:1; /* initialized flag */
};

/* Struct used to drive offloaded stripe update.
 */
struct ec_agg_stripe_ud {
	struct ec_agg_entry	*asu_agg_entry; /* Associated entry      */
	uint8_t			*asu_bit_map;   /* Bitmap of cells       */
	daos_recx_t		*asu_recxs;     /* For re-replicate      */
	unsigned int		 asu_cell_cnt;  /* Count of cells        */
	bool			 asu_recalc;    /* Should recalc parity  */
	bool                     asu_write_par; /* Should write parity   */
	int                      asu_tgt_id;    /* Originating VOS target, not the IOFW target */
	daos_iod_t		 asu_iod;
	d_iov_t			 asu_csum_iov;
	struct dcs_iod_csums	*asu_iod_csums; /* iod csums */
	ABT_eventual		 asu_eventual;  /* Eventual for offload  */
	bool			 asu_valid_hole; /* with hole epoch >= parity epoch */
};

/* Represents an replicated data extent.
 */
struct ec_agg_extent {
	d_list_t	ae_link;        /* for extents list   */
	daos_recx_t	ae_recx;        /* idx, nr for extent */
	daos_epoch_t	ae_epoch;       /* epoch for extent   */
	bool		ae_hole;        /* extent is a hole   */
};

static inline struct daos_csummer *
ec_agg_param2csummer(struct ec_agg_param *agg_param)
{
	return dsc_cont2csummer(agg_param->ap_pool_info.api_cont_hdl);
}

/* return EC(K) in # records */
static inline unsigned int
ec_age2k(struct ec_agg_entry *age)
{
	return age->ae_oca.u.ec.e_k;
}

/* return EC(P) in # records */
static inline unsigned int
ec_age2p(struct ec_agg_entry *age)
{
	return age->ae_oca.u.ec.e_p;
}

/* return cell size in # records */
static inline unsigned int
ec_age2cs(struct ec_agg_entry *age)
{
	return age->ae_oca.u.ec.e_len;
}

/* return cell size in # bytes */
static inline unsigned int
ec_age2cs_b(struct ec_agg_entry *age)
{
	return ec_age2cs(age) * age->ae_rsize;
}

/* return stripe size in # records */
static inline daos_size_t
ec_age2ss(struct ec_agg_entry *age)
{
	return obj_ec_stripe_rec_nr(&age->ae_oca);
}

static inline uint32_t
ec_age2shard(struct ec_agg_entry *entry)
{
	return entry->ae_oid.id_shard;
}

/* return parity index [0, p - 1] */
static inline uint32_t
ec_age2pidx(struct ec_agg_entry *entry)
{
	uint32_t shard;

	shard = ec_age2shard(entry) % obj_ec_tgt_nr(&entry->ae_oca);

	D_ASSERT(is_ec_parity_shard_by_layout_ver(entry->ae_oid.id_layout_ver, entry->ae_dkey_hash,
						  &entry->ae_oca, shard));
	return (obj_ec_shard_off_by_layout_ver(entry->ae_oid.id_layout_ver, entry->ae_dkey_hash,
					       &entry->ae_oca, shard) -
		obj_ec_data_tgt_nr(&entry->ae_oca));
}

#define EC_AGE_EPOCH_NO_PARITY		((daos_epoch_t)(~(0ULL)))

/* set the aggregate entry as no parity, before vos_iterate the parity space */
static inline void
ec_age_set_no_parity(struct ec_agg_entry *age)
{
	age->ae_par_extent.ape_epoch = EC_AGE_EPOCH_NO_PARITY;
}

/* check if parity ext exist, after vos_iterate the parity space */
static inline bool
ec_age_with_parity(struct ec_agg_entry *age)
{
	return (age->ae_par_extent.ape_epoch != EC_AGE_EPOCH_NO_PARITY);
}

/* check if existed parity's epoch is higher than all replica exts' epoch */
static inline bool
ec_age_parity_higher(struct ec_agg_entry *age)
{
	return (age->ae_par_extent.ape_epoch >= age->ae_cur_stripe.as_hi_epoch);
}

/* check if hole extent exist, after vos_iterate the replica space */
static inline bool
ec_age_with_hole(struct ec_agg_entry *age)
{
	return age->ae_cur_stripe.as_has_holes;
}

/* Determines if the extent carries over into the next stripe.
 */
static uint64_t
agg_carry_over(struct ec_agg_entry *entry, struct ec_agg_extent *agg_extent)
{
	unsigned int	stripe_size = ec_age2ss(entry);
	daos_off_t	start_stripe = agg_extent->ae_recx.rx_idx / stripe_size;
	daos_off_t	end_stripe = (agg_extent->ae_recx.rx_idx +
				agg_extent->ae_recx.rx_nr - 1) / stripe_size;
	uint64_t	tail_size = 0;

	if (end_stripe > start_stripe) {
		D_ASSERTF(end_stripe - start_stripe == 1,
			  DF_UOID ", recx "DF_RECX" SS="DF_U64", ES="DF_U64
			  ", EC_OCA(k=%d, p=%d, cs=%d)\n",
			  DP_UOID(entry->ae_oid), DP_RECX(agg_extent->ae_recx),
			  start_stripe, end_stripe, entry->ae_oca.u.ec.e_k,
			  entry->ae_oca.u.ec.e_p, entry->ae_oca.u.ec.e_len);

		tail_size = DAOS_RECX_END(agg_extent->ae_recx) -
			    end_stripe * stripe_size;
		/* What if an extent carries over, and the tail is the only
		 * extent in the next stripe? (Answer: we retain it, but this
		 * is okay, since in this case the carryover is a valid
		 * replica for the next stripe)
		 */
	}

	D_DEBUG(DB_TRACE, DF_UOID", recx "DF_RECX" tail_size "DF_U64"\n",
		DP_UOID(entry->ae_oid), DP_RECX(agg_extent->ae_recx),
		tail_size);
	return tail_size;
}

/* Clears the extent list of all extents completed for the processed stripe.
 * Extents that carry over to the next stripe have the prior-stripe prefix
 * trimmed.
 */
static void
agg_clear_extents(struct ec_agg_entry *entry)
{
	struct ec_agg_extent	*extent, *ext_tmp;
	uint64_t		 tail;
	bool			 carry_is_hole = false;

	if (entry->ae_cur_stripe.as_extent_cnt == 0)
		return;

	d_list_for_each_entry_safe(extent, ext_tmp,
				   &entry->ae_cur_stripe.as_dextents,
				   ae_link) {
		/* Check for carry-over extent. */
		tail = agg_carry_over(entry, extent);
		if (extent->ae_hole && tail)
			carry_is_hole = true;

		d_list_del(&extent->ae_link);
		D_ASSERT(entry->ae_cur_stripe.as_extent_cnt > 0);
		entry->ae_cur_stripe.as_extent_cnt--;
		D_FREE(extent);
	}

	entry->ae_cur_stripe.as_offset = 0U;
	if (entry->ae_cur_stripe.as_extent_cnt > 0) {
		D_ERROR(DF_UOID" extent cnt %u\n", DP_UOID(entry->ae_oid),
			entry->ae_cur_stripe.as_extent_cnt);
		d_list_for_each_entry(extent, &entry->ae_cur_stripe.as_dextents,
				      ae_link) {
			D_ERROR("recx "DF_RECX" eph "DF_X64"\n", DP_RECX(extent->ae_recx),
				extent->ae_epoch);
		}

		D_ASSERT(entry->ae_cur_stripe.as_extent_cnt == 0);
	}
	entry->ae_cur_stripe.as_hi_epoch = 0UL;
	entry->ae_cur_stripe.as_lo_epoch = 0UL;
	entry->ae_cur_stripe.as_stripe_fill = 0;
	entry->ae_cur_stripe.as_has_holes = carry_is_hole ? true : false;
}

/* Returns the stripe number for the stripe containing ex_lo.
 */
static inline daos_off_t
agg_stripenum(struct ec_agg_entry *entry, daos_off_t ex_lo)
{
	return ex_lo / ec_age2ss(entry);
}

/* Call back for the nested iterator used to find the parity for a stripe.
 */
static int
agg_recx_iter_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry,
		     vos_iter_type_t type, vos_iter_param_t *param,
		     void *cb_arg, unsigned int *acts)
{
	struct ec_agg_entry	*age = (struct ec_agg_entry *)cb_arg;

	D_ASSERT(type == VOS_ITER_RECX);
	D_ASSERT(entry->ie_recx.rx_idx == (PARITY_INDICATOR |
		(age->ae_cur_stripe.as_stripenum * ec_age2cs(age))));
	age->ae_par_extent.ape_recx = entry->ie_recx;
	age->ae_par_extent.ape_epoch = entry->ie_epoch;
	return 0;
}

enum agg_iov_entry {
	AGG_IOV_DATA	= 0,
	AGG_IOV_ODATA,
	AGG_IOV_PARITY,
	AGG_IOV_DIFF,
	AGG_IOV_CNT,
};

/* Allocates an sgl iov_buf at iov_entry offset in the array.
 */
static int
agg_alloc_buf(d_sg_list_t *sgl, size_t ent_buf_len, unsigned int iov_entry,
	      bool align_data)
{
	void	*buf = NULL;
	int	 rc = 0;

	if (align_data) {
		D_ALIGNED_ALLOC_NZ(buf, 32, ent_buf_len);
		if (buf == NULL) {
			rc = -DER_NOMEM;
			goto out;
		}
		D_FREE(sgl->sg_iovs[iov_entry].iov_buf);
		sgl->sg_iovs[iov_entry].iov_buf = buf;
	} else {
		D_REALLOC_NZ(buf, sgl->sg_iovs[iov_entry].iov_buf, ent_buf_len);
		 if (buf == NULL) {
			rc = -DER_NOMEM;
			goto out;
		 }
		sgl->sg_iovs[iov_entry].iov_buf = buf;
	}
	sgl->sg_iovs[iov_entry].iov_len = ent_buf_len;
	sgl->sg_iovs[iov_entry].iov_buf_len = ent_buf_len;
out:
	return rc;
}

/* Prepares the SGL used for VOS I/O and peer target I/O.
 *
 * This function is a no-op if entry's sgl is sufficient for the current
 * object class.
 *
 */
static int
agg_prep_sgl(struct ec_agg_entry *entry)
{
	size_t		 data_buf_len, par_buf_len;
	unsigned int	 len = ec_age2cs(entry);
	unsigned int	 k = ec_age2k(entry);
	unsigned int	 p = ec_age2p(entry);
	int		 rc = 0;

	if (entry->ae_sgl.sg_nr == 0) {
		D_ALLOC_ARRAY(entry->ae_sgl.sg_iovs, AGG_IOV_CNT);
		if (entry->ae_sgl.sg_iovs == NULL) {
			rc = -DER_NOMEM;
			goto out;
		}
		entry->ae_sgl.sg_nr = AGG_IOV_CNT;
	}
	D_ASSERT(entry->ae_sgl.sg_nr == AGG_IOV_CNT);
	data_buf_len = len * k * entry->ae_rsize;
	if (entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_buf_len < data_buf_len) {
		rc = agg_alloc_buf(&entry->ae_sgl, data_buf_len, AGG_IOV_DATA,
				   true);
		if (rc)
			goto out;
	}
	if (entry->ae_sgl.sg_iovs[AGG_IOV_ODATA].iov_buf_len < data_buf_len) {
		rc = agg_alloc_buf(&entry->ae_sgl, data_buf_len, AGG_IOV_ODATA,
				   true);
		if (rc)
			goto out;
	}
	if (entry->ae_sgl.sg_iovs[AGG_IOV_DIFF].iov_buf_len <
						len * entry->ae_rsize) {
		rc = agg_alloc_buf(&entry->ae_sgl, len * entry->ae_rsize,
				   AGG_IOV_DIFF, true);
		if (rc)
			goto out;
	}
	par_buf_len = len * p * entry->ae_rsize;
	if (entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf_len < par_buf_len) {
		rc = agg_alloc_buf(&entry->ae_sgl, par_buf_len, AGG_IOV_PARITY,
				   false);
		if (rc)
			goto out;
	}
	return 0;
out:
	d_sgl_fini(&entry->ae_sgl, true);
	return rc;
}

/* Determines if an extent overlaps a cell.
 */
static bool
agg_overlap(uint64_t estart, uint64_t elen, unsigned int cell_idx,
	    unsigned int k, unsigned int len, uint64_t stripenum)
{
	daos_recx_t	recx, cell_recx;

	recx.rx_idx		= estart + k * len * stripenum;
	recx.rx_nr		= elen;
	cell_recx.rx_idx	= k * len * stripenum + len * cell_idx;
	cell_recx.rx_nr		= len;

	return DAOS_RECX_PTR_OVERLAP(&recx, &cell_recx);
}

static unsigned int
agg_count_cells(uint8_t *fcbit_map, uint8_t *tbit_map, uint64_t estart,
		uint64_t elen, unsigned int k, uint64_t len,
		uint64_t stripenum, unsigned int *full_cell_cnt)
{
	uint64_t	i;
	unsigned int	cell_cnt = 0;

	for (i = 0; i < k; i++) {
		if (i * len >= estart &&  estart + elen >= (i + 1) * len) {
			setbit(tbit_map, i);
			if (full_cell_cnt) {
				setbit(fcbit_map, i);
				(*full_cell_cnt)++;
			}
			cell_cnt++;
		} else if (agg_overlap(estart, elen, i, k, len, stripenum)) {
			if (!isset(tbit_map, i)) {
				setbit(tbit_map, i);
				cell_cnt++;
			}
		}
	}

	return cell_cnt;
}

/* Initializes the object handle of for the object represented by the entry.
 * No way to do this until pool handle uuid and container handle uuid are
 * initialized and share to other servers at higher(pool/container) layer.
 */
static int
agg_get_obj_handle(struct ec_agg_entry *entry, bool reset_peer)
{
	struct ec_agg_param	*agg_param;
	uint32_t		grp_start;
	uint32_t		tgt_ec_idx;
	struct dc_object	*obj;
	int			i;
	int			rc = 0;

	if (daos_handle_is_valid(entry->ae_obj_hdl) && !reset_peer)
		return 0;

	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	if (!daos_handle_is_valid(entry->ae_obj_hdl)) {
		rc = dsc_obj_open(agg_param->ap_pool_info.api_cont_hdl,
				  entry->ae_oid.id_pub, DAOS_OO_RW,
				  &entry->ae_obj_hdl);
		if (rc)
			goto out;
	}

	if (!reset_peer && entry->ae_peer_pshards[0].sd_rank != DAOS_TGT_IGNORE)
		D_GOTO(out, rc = 0);

	grp_start = entry->ae_grp_idx * entry->ae_obj_layout->ol_grp_size;
	obj = obj_hdl2ptr(entry->ae_obj_hdl);
	tgt_ec_idx = obj_ec_parity_start(obj, entry->ae_dkey_hash);
	for (i = 0; i < obj_ec_parity_tgt_nr(&entry->ae_oca); i++,
	     tgt_ec_idx = (tgt_ec_idx + 1) % entry->ae_obj_layout->ol_grp_size) {
		struct pl_obj_shard	*p_shard;
		struct pool_target	*tgt;
		int			shard_idx;

		shard_idx = grp_start + tgt_ec_idx;
		p_shard = &entry->ae_obj_layout->ol_shards[shard_idx];
		rc = pool_map_find_target(agg_param->ap_pool_info.api_pool->sp_map,
					  p_shard->po_target, &tgt);
		if (rc == 1) {
			entry->ae_peer_pshards[i].sd_rank = tgt->ta_comp.co_rank;
			entry->ae_peer_pshards[i].sd_tgt_idx = tgt->ta_comp.co_index;
			rc = 0;
		}
	}
	obj_decref(obj);

out:
	/* NB: entry::ae_obj_hdl will be closed externally */
	return rc;
}

/*
 * Fetch the records of the stripe that are only on the data shards. A stripe with parity has
 * no hole there, unless a data shard lost them (for example it was rebuilt with
 * -DER_DATA_LOSS, which does not fail the rebuild). A hole is not transferred, and the buffer
 * is used for one stripe after another, so the parity would be generated from the data of
 * another stripe, and replace the one that can still recover the records. Clear the buffer,
 * and tell the caller by ae_cell_missed to leave the stripe as it is, also when it cannot be
 * told if all the records were fetched.
 */
static int
agg_fetch_cells(struct ec_agg_entry *entry, daos_epoch_t epoch, daos_iod_t *iod, d_sg_list_t *sgl)
{
	daos_iom_t iom = {0};
	uint64_t   nr  = 0;
	uint64_t   got = 0;
	uint32_t   iom_nr;
	int        retry = 0;
	int        i;
	int        rc;

	for (i = 0; i < iod->iod_nr; i++)
		nr += iod->iod_recxs[i].rx_nr;
	iom.iom_flags = DAOS_IOMF_DETAIL;
again:
	for (i = 0; i < sgl->sg_nr; i++)
		memset(sgl->sg_iovs[i].iov_buf, 0, sgl->sg_iovs[i].iov_buf_len);

	rc = dsc_obj_fetch(entry->ae_obj_hdl, epoch, &entry->ae_dkey, 1, iod, sgl, &iom,
			   DIOF_FOR_EC_AGG | DIOF_EC_NO_DEGRADE, NULL, NULL);
	if (rc) {
		DL_ERROR(rc, DF_UOID " dsc_obj_fetch failed", DP_UOID(entry->ae_oid));
		goto out;
	}

	/* iom_nr_out > iom_nr: the array for the extents of the map was too small, and only
	 * a part of them was returned. Fetch once more with an array of the needed size.
	 */
	if (iom.iom_nr_out > iom.iom_nr && retry++ == 0) {
		iom_nr = iom.iom_nr_out;
		D_FREE(iom.iom_recxs);
		memset(&iom, 0, sizeof(iom));
		D_ALLOC_ARRAY(iom.iom_recxs, iom_nr);
		if (iom.iom_recxs == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
		iom.iom_nr    = iom_nr;
		iom.iom_flags = DAOS_IOMF_DETAIL;
		goto again;
	}
	/* Still too small: the extents changed between the two fetches. The fetched records
	 * cannot be counted then, so it is unknown if some are missed. Do not take the risk,
	 * leave the stripe for the next round of aggregation.
	 */
	if (iom.iom_nr_out > iom.iom_nr) {
		D_INFO(DF_UOID " stripe " DF_U64 ": I/O map of %u extents does not fit in %u, "
			       "leave the stripe\n",
		       DP_UOID(entry->ae_oid), entry->ae_cur_stripe.as_stripenum, iom.iom_nr_out,
		       iom.iom_nr);
		entry->ae_cell_missed = 1;
		goto out;
	}

	for (i = 0; i < iom.iom_nr_out; i++)
		got += iom.iom_recxs[i].rx_nr;
	if (got < nr) {
		static __thread uint64_t last;
		uint64_t                 now = daos_gettime_coarse();

		entry->ae_cell_missed = 1;
		if (now - last >= 60) {
			last = now;
			D_ERROR(DF_UOID " stripe " DF_U64 " epoch " DF_X64 ": " DF_U64 " of " DF_U64
					" records are not on the data shards, leave the stripe\n",
				DP_UOID(entry->ae_oid), entry->ae_cur_stripe.as_stripenum, epoch,
				nr - got, nr);
		}
	}
out:
	D_FREE(iom.iom_recxs);
	return rc;
}

/* Fetches the old data for the cells in the stripe undergoing a partial parity
 * update, or a parity recalculation. For update, the bit_map indicates the
 * cells that are present as replicas. In this case the parity epoch is used
 * for the fetch. For recalc, the bit_map indicates the cells that are not fully
 * populated as replicas. In this case, the highest replica epoch is used.
 */
static int
agg_fetch_odata_cells(struct ec_agg_entry *entry, uint8_t *bit_map,
		      unsigned int cell_cnt, bool is_recalc)
{
	daos_iod_t		 iod = { 0 };
	d_sg_list_t		 sgl = { 0 };
	daos_epoch_t		 epoch = { 0 };	/* epoch used for data fetch */
	daos_recx_t		*recxs = NULL;
	struct ec_agg_stripe	*stripe = &entry->ae_cur_stripe;
	unsigned char		*buf;
	uint64_t		 cell_b = ec_age2cs_b(entry);
	unsigned int		 len = ec_age2cs(entry);
	unsigned int		 k = ec_age2k(entry);
	unsigned int		 i, j;
	int			 rc = 0;

	D_ALLOC_ARRAY(recxs, cell_cnt);
	if (recxs == NULL)
		return -DER_NOMEM;

	for (i = 0, j = 0; i < k; i++) {
		if (!isset(bit_map, i))
			continue;

		recxs[j].rx_idx = stripe->as_stripenum * k * len + i * len;
		recxs[j++].rx_nr = len;
	}
	D_ASSERT(j == cell_cnt);

	iod.iod_name	= entry->ae_akey;
	iod.iod_type	= DAOS_IOD_ARRAY;
	iod.iod_size	= entry->ae_rsize;
	iod.iod_nr	= cell_cnt;
	iod.iod_recxs	= recxs;

	D_ALLOC_ARRAY(sgl.sg_iovs, cell_cnt);
	if (sgl.sg_iovs == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}
	sgl.sg_nr = cell_cnt;
	buf = entry->ae_sgl.sg_iovs[AGG_IOV_ODATA].iov_buf;
	for (i = 0; i < cell_cnt; i++)
		d_iov_set(&sgl.sg_iovs[i], &buf[i * cell_b], cell_b);

	rc = agg_get_obj_handle(entry, false);
	if (rc) {
		D_ERROR("Failed to open object: "DF_RC"\n", DP_RC(rc));
		goto out;
	}
	epoch = is_recalc ? stripe->as_hi_epoch :
		entry->ae_par_extent.ape_epoch;
	rc    = agg_fetch_cells(entry, epoch, &iod, &sgl);

out:
	D_FREE(recxs);
	D_FREE(sgl.sg_iovs);
	return rc;
}

/* Fetches the full data stripe (called when replicas form a full stripe).
 */
static int
agg_fetch_data_stripe(struct ec_agg_entry *entry)
{
	daos_iod_t		 iod = { 0 };
	daos_recx_t		 recx = { 0 };
	struct ec_agg_param	*agg_param;
	unsigned int		 len = ec_age2cs(entry);
	unsigned int		 k = ec_age2k(entry);
	int			 rc = 0;

	rc = agg_prep_sgl(entry);
	if (rc)
		goto out;

	recx.rx_idx = entry->ae_cur_stripe.as_stripenum * k * len;
	recx.rx_nr = k * len;
	iod.iod_name = entry->ae_akey;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = entry->ae_rsize;
	iod.iod_nr = 1;
	iod.iod_recxs = &recx;
	entry->ae_sgl.sg_nr = 1;
	entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_len =
						len * k * entry->ae_rsize;

	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	rc = vos_obj_fetch(agg_param->ap_cont_handle, entry->ae_oid,
			   entry->ae_cur_stripe.as_hi_epoch, 0, &entry->ae_dkey,
			   1, &iod, &entry->ae_sgl);
	if (rc)
		D_ERROR(DF_UOID" vos_obj_fetch "DF_RECX" failed: "DF_RC"\n",
			DP_UOID(entry->ae_oid), DP_RECX(recx), DP_RC(rc));
	entry->ae_sgl.sg_nr = AGG_IOV_CNT;
out:
	return rc;
}

/* Xstream offload function for encoding new parity from full stripe of
 * replicas.
 */
static void
agg_encode_full_stripe_ult(void *arg)
{
	struct ec_agg_stripe_ud	*stripe_ud =
					(struct ec_agg_stripe_ud *)arg;
	struct ec_agg_entry	*entry = stripe_ud->asu_agg_entry;
	unsigned int		 k = ec_age2k(entry);
	unsigned int		 p = ec_age2p(entry);
	unsigned int		 cell_bytes = ec_age2cs_b(entry);
	unsigned char		*data[OBJ_EC_MAX_K];
	unsigned char		*parity_bufs[OBJ_EC_MAX_P];
	unsigned char		*buf;
	int			 i, rc = 0;

	buf = entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_buf;
	for (i = 0; i < k; i++)
		data[i] = &buf[i * cell_bytes];

	buf = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
	for (i = 0; i < p; i++)
		parity_bufs[i] = &buf[i * cell_bytes];

	ec_encode_data(cell_bytes, k, p, entry->ae_codec->ec_gftbls, data,
		       parity_bufs);

	ABT_eventual_set(stripe_ud->asu_eventual, (void *)&rc, sizeof(rc));
}

/* Encodes a full stripe. Called when replicas form a full stripe.
 */
static int
agg_encode_full_stripe(struct ec_agg_entry *entry)
{
	struct ec_agg_stripe_ud		stripe_ud = { 0 };
	int				*status;
	int				tid, rc = 0;

	stripe_ud.asu_agg_entry = entry;
	tid = dss_get_module_info()->dmi_tgt_id;
	rc = ABT_eventual_create(sizeof(*status), &stripe_ud.asu_eventual);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto out;
	}
	rc = dss_ult_create(agg_encode_full_stripe_ult, &stripe_ud,
			    DSS_XS_OFFLOAD, tid, 0, NULL);
	if (rc)
		goto ev_out;

	rc = ABT_eventual_wait(stripe_ud.asu_eventual, (void **)&status);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto ev_out;
	}
	if (*status != 0)
		rc = *status;
	else
		rc = 0;

ev_out:
	ABT_eventual_free(&stripe_ud.asu_eventual);
out:
	return rc;
}

/* Driver function for full_stripe encode. Fetches the data and then invokes
 * second function to encode the parity.
 */
static int
agg_encode_local_parity(struct ec_agg_entry *entry)
{
	int rc = 0;

	rc = agg_fetch_data_stripe(entry);
	if (rc)
		goto out;
	agg_encode_full_stripe(entry);
out:
	return rc;
}

/* True if all extents within the stripe are at a higher epoch than
 * the parity for the stripe.
 */
static bool
ec_age_data_is_newer(struct ec_agg_entry *entry)
{
	struct ec_agg_extent	*agg_extent;

	d_list_for_each_entry(agg_extent, &entry->ae_cur_stripe.as_dextents,
			      ae_link) {
		if (agg_extent->ae_epoch <= entry->ae_par_extent.ape_epoch)
			return false;
	}
	return true;
}

/* Determines if the replicas present for the current stripe of object entry
 * constitute a full stripe. If parity exists for the stripe, the replicas
 * making up the full stripe must be a higher epoch than the parity.
 */
static bool
ec_age_stripe_full(struct ec_agg_entry *entry, bool has_parity)
{
	bool	is_filled;

	D_ASSERT(entry->ae_cur_stripe.as_stripe_fill <= ec_age2ss(entry));
	is_filled = (entry->ae_cur_stripe.as_stripe_fill == ec_age2ss(entry));

	return is_filled && (!has_parity || ec_age_data_is_newer(entry));
}

/* Writes updated parity to VOS, and removes replicas fully contained
 * in the processed stripe.
 */
static int
agg_update_vos(struct ec_agg_param *agg_param, struct ec_agg_entry *entry,
	       bool write_parity)
{
	daos_recx_t		 recx = { 0 };
	daos_epoch_range_t	 epoch_range = { 0 };
	struct ec_agg_param     *ap;
	uint32_t		 len = ec_age2cs(entry);
	uint32_t		 pidx = ec_age2pidx(entry);
	struct daos_csummer	*csummer;
	struct dcs_iod_csums	*iod_csums = NULL;
	int                      err;
	int			 rc = 0;
	uint64_t                 ts = daos_gettime_coarse();

	ap = container_of(entry, struct ec_agg_param, ap_agg_entry);

	if (write_parity) {
		d_sg_list_t	 sgl = { 0 };
		daos_iod_t	 iod = { 0 };
		d_iov_t		 iov;

		csummer = ec_agg_param2csummer(agg_param);
		iov = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY];
		iov.iov_buf += pidx * ec_age2cs_b(entry);
		iov.iov_len = ec_age2cs_b(entry);
		sgl.sg_iovs = &iov;
		sgl.sg_nr = 1;
		iod.iod_nr = 1;
		iod.iod_size = entry->ae_rsize;
		iod.iod_name = entry->ae_akey;
		iod.iod_type = DAOS_IOD_ARRAY;
		iod.iod_recxs = &recx;
		recx.rx_idx = (entry->ae_cur_stripe.as_stripenum * len) |
							PARITY_INDICATOR;
		recx.rx_nr = len;
		if (csummer != NULL) {
			rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL,
						    1, false, NULL, 0,
						    &iod_csums);
			if (rc) {
				D_ERROR("daos_csummer_calc_iods failed: "DF_RC
					"\n", DP_RC(rc));
				goto out;
			}
			D_ASSERT(iod_csums != NULL);
		}

again1:
		rc = vos_obj_update(ap->ap_cont_handle, entry->ae_oid,
				    entry->ae_cur_stripe.as_hi_epoch, 0, VOS_OF_CRIT,
				    &entry->ae_dkey, 1, &iod, iod_csums, &sgl);

		OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update", entry->ae_oid, again1);

		if (csummer != NULL && iod_csums != NULL)
			daos_csummer_free_ic(csummer, &iod_csums);
		if (rc) {
			D_ERROR("vos_obj_update failed: "DF_RC"\n", DP_RC(rc));
			D_GOTO(out, rc);
		}
	}

	recx.rx_idx        = entry->ae_cur_stripe.as_stripenum * ec_age2ss(entry);
	recx.rx_nr         = ec_age2ss(entry);
	epoch_range.epr_lo = ap->ap_epr.epr_lo;
	epoch_range.epr_hi = entry->ae_cur_stripe.as_hi_epoch;

again2:
	err = vos_obj_array_remove(ap->ap_cont_handle, entry->ae_oid, &epoch_range, &entry->ae_dkey,
				   &entry->ae_akey, &recx);

	OBJ_CHECK_EAGAIN(err, ts, "vos_obj_array_remove", entry->ae_oid, again2);

	if (err)
		D_ERROR("array_remove fails: " DF_RC "\n", DP_RC(err));
	if (!rc && err)
		rc = err;
out:
	return rc;
}

/* Retrieves the local replica extents from VOS, for the cells indicated
 * by the bit_map.
 */
static int
agg_fetch_local_extents(struct ec_agg_entry *entry, uint8_t *bit_map,
			unsigned int cell_cnt, bool is_recalc)
{
	daos_iod_t		 iod = { 0 };
	d_sg_list_t		 sgl = { 0 };
	daos_recx_t		*recxs = NULL;
	unsigned char		*buf = NULL;
	struct ec_agg_param	*agg_param;
	uint64_t		 cell_bytes = ec_age2cs_b(entry);
	uint32_t		 len = ec_age2cs(entry);
	uint32_t		 k = ec_age2k(entry);
	uint32_t		 pidx = ec_age2pidx(entry);
	uint32_t		 i, j;
	int			 rc = 0;

	D_ALLOC_ARRAY(recxs, is_recalc ? cell_cnt : cell_cnt + 1);
	if (recxs == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}

	for (i = 0, j = 0; i < k; i++)
		if (isset(bit_map, i)) {
			recxs[j].rx_idx =
			  entry->ae_cur_stripe.as_stripenum * k * len + i * len;
			recxs[j++].rx_nr = len;
		}
	D_ASSERT(j == cell_cnt);

	/* Parity is either updated (existing parity is updated),
	 * or recalculated (generated from the entire stripe.
	 *
	 * Only need to fetch local parity if not recalculating it.
	 */
	if (!is_recalc) {
		recxs[cell_cnt].rx_idx = PARITY_INDICATOR |
				(entry->ae_cur_stripe.as_stripenum * len);
		recxs[cell_cnt].rx_nr = len;
	}

	D_ALLOC_ARRAY(sgl.sg_iovs, cell_cnt + 1);
	if (sgl.sg_iovs == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}

	sgl.sg_nr =  is_recalc ? cell_cnt : cell_cnt + 1;
	buf = entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_buf;
	for (i = 0; i < cell_cnt; i++)
		d_iov_set(&sgl.sg_iovs[i], &buf[i * cell_bytes], cell_bytes);

	/* fetch the local parity */
	if (!is_recalc) {
		buf = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
		d_iov_set(&sgl.sg_iovs[cell_cnt], &buf[pidx * cell_bytes],
			  cell_bytes);
	}

	iod.iod_name = entry->ae_akey;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = entry->ae_rsize;
	iod.iod_nr = is_recalc ? cell_cnt : cell_cnt + 1;
	iod.iod_recxs = recxs;
	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	rc = vos_obj_fetch(agg_param->ap_cont_handle, entry->ae_oid,
			   entry->ae_cur_stripe.as_hi_epoch, 0,
			   &entry->ae_dkey, 1, &iod, &sgl);
	if (rc)
		D_ERROR("vos_obj_fetch failed: "DF_RC"\n", DP_RC(rc));

out:
	D_FREE(recxs);
	D_FREE(sgl.sg_iovs);
	return rc;
}

/* Fetch parity cell for the stripe from the peer parity node.
 */
static int
agg_fetch_remote_parity(struct ec_agg_entry *entry)
{
	daos_iod_t	 iod = { };
	daos_recx_t	 recx = { };
	d_sg_list_t	 sgl = { };
	d_iov_t		 iov = { };
	unsigned char	*buf = NULL;
	uint32_t	 len = ec_age2cs(entry);
	uint64_t	 cell_b = ec_age2cs_b(entry);
	uint32_t	 shard  = ec_age2shard(entry);
	uint32_t	 pidx, peer_shard;
	struct dc_object *obj;
	int		 i, rc = 0;

	/* Only called when p > 1. */
	pidx = ec_age2pidx(entry);

	/* set up the iod */
	recx.rx_idx = (entry->ae_cur_stripe.as_stripenum * len)
							| PARITY_INDICATOR;
	recx.rx_nr = len;
	iod.iod_recxs = &recx;
	iod.iod_name = entry->ae_akey;
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_size = entry->ae_rsize;
	iod.iod_nr = 1;

	buf = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
	sgl.sg_nr = 1;
	sgl.sg_iovs = &iov;
	obj = obj_hdl2ptr(entry->ae_obj_hdl);
	for (i = 0; i < obj_ec_parity_tgt_nr(&entry->ae_oca); i++) {
		if (i == pidx)
			continue;
		d_iov_set(&iov, &buf[i * cell_b], cell_b);
		peer_shard = obj_ec_parity_shard(obj, entry->ae_dkey_hash,
						 shard / obj_ec_tgt_nr(&entry->ae_oca), i);
		rc = dsc_obj_fetch(entry->ae_obj_hdl,
				   entry->ae_par_extent.ape_epoch,
				   &entry->ae_dkey, 1, &iod, &sgl, NULL,
				   DIOF_TO_SPEC_SHARD | DIOF_FOR_EC_AGG,
				   &peer_shard, NULL);
		DL_CDEBUG(rc != 0, DLOG_ERR, DB_TRACE, rc,
			  DF_UOID " fetch parity from peer shard %d", DP_UOID(entry->ae_oid),
			  peer_shard);
		if (rc)
			goto out;
	}

out:
	obj_decref(obj);
	return rc;
}

/** Pre-process the diff data to zero the non-existed replica extends */
static void
agg_diff_preprocess(struct ec_agg_entry *entry, unsigned char *diff,
		    unsigned int cell_idx)
{
	struct ec_agg_extent	*extent;
	unsigned int		 len = ec_age2cs(entry);
	unsigned int		 k = ec_age2k(entry);
	uint64_t		 ss, estart, eend, elen;
	uint64_t		 cell_start, cell_end;
	uint64_t		 rsize = entry->ae_rsize;
	uint64_t		 hole_off, hole_end;

	ss = k * len * entry->ae_cur_stripe.as_stripenum;
	cell_start = (uint64_t)cell_idx * len;
	cell_end = cell_start + len;
	hole_off = 0;
	d_list_for_each_entry(extent, &entry->ae_cur_stripe.as_dextents,
			      ae_link) {
		if (extent->ae_hole) {
			/* valid hole processed by agg_process_holes_ult() */
			D_ASSERTF(extent->ae_epoch < entry->ae_par_extent.ape_epoch,
				  "hole ext epoch " DF_X64 ", parity epoch " DF_X64 "\n",
				  extent->ae_epoch, entry->ae_par_extent.ape_epoch);
			continue;
		}

		if (extent->ae_epoch <= entry->ae_par_extent.ape_epoch)
			continue;
		D_ASSERT(extent->ae_recx.rx_idx >= ss);
		estart = extent->ae_recx.rx_idx - ss;
		elen = extent->ae_recx.rx_nr;
		eend = estart + elen;
		if (estart >= cell_end)
			break;
		if (eend <= cell_start)
			continue;
		hole_end = cell_start + hole_off;
		if (estart > hole_end) {
			memset(diff + hole_off * rsize, 0,
			       (estart - hole_end) * rsize);
			D_DEBUG(DB_TRACE, DF_UOID" zero [off "DF_U64
				", len "DF_U64"]\n", DP_UOID(entry->ae_oid),
				hole_off, estart - hole_end);
		}
		hole_off = eend - cell_start;
	}
	if (hole_off > 0 && hole_off < len) {
		memset(diff + hole_off * rsize, 0,
		       (len - hole_off) * rsize);
		D_DEBUG(DB_TRACE, DF_UOID" zero [off "DF_U64", len"DF_U64"]\n",
			DP_UOID(entry->ae_oid), hole_off, len - hole_off);
	}
}

/* Performs an incremental update of the existing parity for the stripe.
 */
static int
agg_update_parity(struct ec_agg_entry *entry, uint8_t *bit_map,
		  unsigned int cell_cnt)
{
	unsigned int	 k = ec_age2k(entry);
	unsigned int	 p = ec_age2p(entry);
	unsigned int	 cell_bytes = ec_age2cs_b(entry);
	unsigned char	*parity_bufs[OBJ_EC_MAX_P];
	unsigned char	*vects[3];
	unsigned char	*buf;
	unsigned char	*obuf;
	unsigned char	*old;
	unsigned char	*new;
	unsigned char	*diff;
	int		 i, j, rc = 0;

	buf = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
	for (i = 0; i < p; i++)
		parity_bufs[i] = &buf[i * cell_bytes];

	obuf = entry->ae_sgl.sg_iovs[AGG_IOV_ODATA].iov_buf;
	buf  = entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_buf;
	diff = entry->ae_sgl.sg_iovs[AGG_IOV_DIFF].iov_buf;

	for (i = 0, j = 0; i < cell_cnt; i++, j++) {
		old = &obuf[i * cell_bytes];
		new = &buf[i * cell_bytes];
		vects[0] = old;
		vects[1] = new;
		vects[2] = diff;
		rc = xor_gen(3, cell_bytes, (void **)vects);
		if (rc)
			goto out;
		while (!isset(bit_map, j))
			j++;
		D_ASSERTF(j < k, "bad cell_idx %d, number of data shards %d\n", j, k);
		agg_diff_preprocess(entry, diff, j);
		ec_encode_data_update(cell_bytes, k, p, j,
				      entry->ae_codec->ec_gftbls, diff,
				      parity_bufs);
	}
out:
	return rc;
}

/* Recalculates new parity for partial stripe updates. Used when replica
 * fill the majority of the cells.
 */
static void
agg_recalc_parity(struct ec_agg_entry *entry, uint8_t *bit_map,
		  unsigned cell_cnt)
{
	unsigned int	 k = ec_age2k(entry);
	unsigned int	 p = ec_age2p(entry);
	unsigned int	 cell_bytes = ec_age2cs_b(entry);
	unsigned char	*parity_bufs[OBJ_EC_MAX_P];
	unsigned char	*data[OBJ_EC_MAX_K];
	unsigned char	*buf;
	unsigned char	*rbuf = entry->ae_sgl.sg_iovs[AGG_IOV_ODATA].iov_buf;
	unsigned char	*lbuf = entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_buf;
	int		 i, r, l = 0;

	for (i = 0, r = 0; i < k; i++) {
		if (isset(bit_map, i))
			data[i] = &rbuf[r++ * cell_bytes];
		 else
			data[i] = &lbuf[l++ * cell_bytes];
	}
	D_ASSERT(r == cell_cnt);
	buf = entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
	D_ASSERT(p > 0);
	for (i = 0; i < p; i++)
		parity_bufs[i] = &buf[i * cell_bytes];

	ec_encode_data(cell_bytes, k, p, entry->ae_codec->ec_gftbls, data,
		       parity_bufs);
}

/* Xstream offload function for partial stripe update. Fetches the old data
 * from the data target(s) and updates the parity.
 */
static void
agg_process_partial_stripe_ult(void *arg)
{
	struct ec_agg_stripe_ud	*stripe_ud = (struct ec_agg_stripe_ud *)arg;
	struct ec_agg_entry	*entry = stripe_ud->asu_agg_entry;
	uint8_t			*bit_map = stripe_ud->asu_bit_map;
	unsigned int		 p = ec_age2p(entry);
	unsigned int		 cell_cnt = stripe_ud->asu_cell_cnt;
	int			 rc = 0;

	/* Fetch the data cells on other shards. For parity update,
	 * the bitmap is set for the same cells as are replicated.
	 */
	rc = agg_fetch_odata_cells(entry, bit_map, cell_cnt,
				   stripe_ud->asu_recalc);
	if (rc || entry->ae_cell_missed)
		goto out;

	/* Not reached for now, agg_process_partial_stripe() always asks for the recalculation.
	 * Before it is used again: the peer parity is fetched into a buffer used for every
	 * stripe, without checking that it was fetched, see agg_fetch_cells().
	 */
	if (p > 1 && !stripe_ud->asu_recalc) {
		rc = agg_fetch_remote_parity(entry);
		if (rc)
			goto out;
	}

	if (stripe_ud->asu_recalc)
		agg_recalc_parity(entry, bit_map, cell_cnt);
	else
		rc = agg_update_parity(entry, bit_map, cell_cnt);

out:
	ABT_eventual_set(stripe_ud->asu_eventual, (void *)&rc, sizeof(rc));
}

/* Driver function for partial stripe update. Fetches the data and then invokes
 * second function to update the parity.
 */
static int
agg_process_partial_stripe(struct ec_agg_entry *entry)
{
	struct ec_agg_stripe_ud	 stripe_ud = { 0 };
	struct ec_agg_extent	*extent;
	int			*status;
	uint8_t			*bit_map = NULL;
	uint8_t			 fcbit_map[OBJ_TGT_BITMAP_LEN] = {0};
	uint8_t			 tbit_map[OBJ_TGT_BITMAP_LEN] = {0};
	unsigned int		 len = ec_age2cs(entry);
	unsigned int		 k = ec_age2k(entry);
	unsigned int		 i, full_cell_cnt = 0;
	unsigned int		 cell_cnt = 0;
	uint64_t		 ss;
	uint64_t		 estart, elen = 0;
	uint64_t		 eend = 0;
	bool			 has_old_replicas = false;
	int			 tid, rc = 0;

	/* For each contiguous extent, constructable from the extent list,
	 * determine how many full cells, and how many cells overall,
	 * are contained in the constructed extent.
	 */
	ss = k * len * entry->ae_cur_stripe.as_stripenum;
	estart = entry->ae_cur_stripe.as_offset;
	d_list_for_each_entry(extent, &entry->ae_cur_stripe.as_dextents,
			      ae_link) {
		if (extent->ae_hole) {
			/* valid hole processed by agg_process_holes_ult() */
			D_ASSERTF(extent->ae_epoch < entry->ae_par_extent.ape_epoch,
				  "hole ext epoch "DF_X64", parity epoch "DF_X64"\n",
				  extent->ae_epoch, entry->ae_par_extent.ape_epoch);
			continue;
		}
		if (extent->ae_epoch <= entry->ae_par_extent.ape_epoch) {
			has_old_replicas = true;
			continue;
		}
		if (estart == extent->ae_recx.rx_idx - ss) {
			eend = estart + extent->ae_recx.rx_nr;
			elen = extent->ae_recx.rx_nr;
			continue;
		}
		if (extent->ae_recx.rx_idx - ss > eend) {
			cell_cnt += agg_count_cells(fcbit_map, tbit_map, estart,
						    elen, k, len, entry->ae_cur_stripe.as_stripenum,
						    &full_cell_cnt);
			estart = extent->ae_recx.rx_idx - ss;
			elen = 0;
		}
		elen += extent->ae_recx.rx_nr;
		eend += extent->ae_recx.rx_nr;
	}
	cell_cnt += agg_count_cells(fcbit_map, tbit_map, estart, elen, k, len,
				    entry->ae_cur_stripe.as_stripenum,
				    &full_cell_cnt);

	has_old_replicas = true; /* XXX force full recalculation */
	if (full_cell_cnt >= k / 2 || cell_cnt == k || has_old_replicas) {
		stripe_ud.asu_recalc = true;
		cell_cnt = full_cell_cnt;
		bit_map = fcbit_map;
	} else
		bit_map = tbit_map;

	rc = agg_prep_sgl(entry);
	if (rc)
		goto out;
	/* cell_cnt is zero if all cells are partial filled */
	if (cell_cnt)
		rc = agg_fetch_local_extents(entry, bit_map, cell_cnt,
					     stripe_ud.asu_recalc);
	if (rc)
		goto out;

	if (stripe_ud.asu_recalc) {
		for (i = 0; i < k; i++) {
			if (isset(bit_map, i))
				clrbit(bit_map, i);
			else
				setbit(bit_map, i);
		}
		cell_cnt = k - cell_cnt;
	}

	stripe_ud.asu_agg_entry = entry;
	stripe_ud.asu_bit_map = bit_map;
	stripe_ud.asu_cell_cnt = cell_cnt;

	rc = ABT_eventual_create(sizeof(*status), &stripe_ud.asu_eventual);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto out;
	}
	tid = dss_get_module_info()->dmi_tgt_id;
	rc = dss_ult_create(agg_process_partial_stripe_ult, &stripe_ud,
			    DSS_XS_IOFW, tid, 0, NULL);
	if (rc)
		goto ev_out;
	rc = ABT_eventual_wait(stripe_ud.asu_eventual, (void **)&status);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto ev_out;
	}
	if (*status != 0) {
		rc = *status;
		goto ev_out;
	}

ev_out:
	ABT_eventual_free(&stripe_ud.asu_eventual);

out:
	return rc;
}

static bool
agg_peer_failed(struct ec_agg_param *agg_param, struct daos_shard_loc *peer_loc)
{
	struct pool_target *targets         = NULL;
	uint32_t            failed_tgts_cnt = 0;
	int                 i;
	int                 rc;

	rc = pool_map_find_failed_tgts(agg_param->ap_pool_info.api_pool->sp_map, &targets,
				       &failed_tgts_cnt);
	if (rc) {
		DL_ERROR(rc, DF_CONT " pool_map_find_failed_tgts failed.",
			 DP_CONT(agg_param->ap_pool_info.api_pool_uuid,
				 agg_param->ap_pool_info.api_cont_uuid));
		return false;
	}

	if (targets == NULL || failed_tgts_cnt == 0)
		return false;

	for (i = 0; i < failed_tgts_cnt; i++) {
		if (targets[i].ta_comp.co_rank == peer_loc->sd_rank &&
		    targets[i].ta_comp.co_index == peer_loc->sd_tgt_idx) {
			D_DEBUG(DB_EPC, DF_CONT " peer parity tgt failed rank %d, tgt_idx %d.\n",
				DP_CONT(agg_param->ap_pool_info.api_pool_uuid,
					agg_param->ap_pool_info.api_cont_uuid),
				peer_loc->sd_rank, peer_loc->sd_tgt_idx);
			D_FREE(targets);
			return true;
		}
	}

	D_FREE(targets);
	return false;
}

int
agg_peer_check_avail(struct ec_agg_param *agg_param, struct ec_agg_entry *entry)
{
	struct pool_target    *targets = NULL;
	struct daos_shard_loc *peer_loc;
	uint32_t               failed_tgts_cnt = 0;
	uint32_t               p               = ec_age2p(entry);
	uint32_t               pidx            = ec_age2pidx(entry);
	int                    peer;
	int                    i;
	int                    rc;

	if (ds_pool_is_rebuilding(agg_param->ap_cont->sc_pool->spc_pool)) {
		rc = -DER_OP_CANCELED;
		/* We currently pause EC aggregation for rebuild, so just cancel the
		 * aggregation for the current stripe. It means the following peer status
		 * check may not be checked at all, but let's keep the code because it could
		 * be useful in the future.
		 */
		DL_ERROR(rc, DF_UOID " pauses EC aggregation for rebuild", DP_UOID(entry->ae_oid));
		return rc;
	}

	rc = pool_map_find_failed_tgts(agg_param->ap_pool_info.api_pool->sp_map, &targets,
				       &failed_tgts_cnt);
	if (rc) {
		D_ERROR(DF_UOID " pool_map_find_failed_tgts failed: " DF_RC "\n",
			DP_UOID(entry->ae_oid), DP_RC(rc));
		return rc;
	}

	if (targets == NULL)
		return 0;

	for (peer = 0; peer < p; peer++) {
		if (peer == pidx)
			continue;

		peer_loc = &entry->ae_peer_pshards[peer];
		for (i = 0; i < failed_tgts_cnt; i++) {
			if (peer_loc->sd_rank == DAOS_TGT_IGNORE ||
			    (targets[i].ta_comp.co_rank == peer_loc->sd_rank &&
			     targets[i].ta_comp.co_index == peer_loc->sd_tgt_idx)) {
				D_DEBUG(DB_EPC,
					DF_UOID " peer parity tgt failed rank %d, "
						"tgt_idx %d.\n",
					DP_UOID(entry->ae_oid), peer_loc->sd_rank,
					peer_loc->sd_tgt_idx);
				D_GOTO(out, rc = -DER_OP_CANCELED);
			}
		}
	}
out:
	D_FREE(targets);
	return rc;
}

static bool
agg_peer_retryable_err(int err)
{
	return err == -DER_STALE || err == -DER_TIMEDOUT || daos_crt_network_error(err);
}

/* Sends the generated parity and the stripe number to the peer
 * parity target. Handler writes the parity and deletes the replicas
 * for the stripe.
 */
static void
agg_peer_update_ult(void *arg)
{
	struct ec_agg_stripe_ud	*stripe_ud = (struct ec_agg_stripe_ud *)arg;
	struct ec_agg_entry	*entry = stripe_ud->asu_agg_entry;
	unsigned int		 len = ec_age2cs(entry);
	d_iov_t			 iov = { 0 };
	d_sg_list_t		 sgl = { 0 };
	daos_iod_t		 iod = { 0 };
	daos_recx_t		 recx = { 0 };
	crt_endpoint_t		 tgt_ep = { 0 };
	unsigned char		*buf = NULL;
	struct obj_ec_agg_in	*ec_agg_in = NULL;
	struct obj_ec_agg_out   *ec_agg_out = NULL;
	struct ec_agg_param	*agg_param;
	crt_bulk_t		 bulk_hdl = NULL;
	struct daos_csummer	*csummer = NULL;
	struct dcs_iod_csums	*iod_csums;
	uint32_t		 shard  = ec_age2shard(entry);
	uint32_t		 pidx = ec_age2pidx(entry);
	uint64_t		 cell_b = ec_age2cs_b(entry);
	uint32_t		 p = ec_age2p(entry);
	uint32_t		 peer, peer_shard;
	struct dc_object	*obj = NULL;
	crt_rpc_t		*rpc = NULL;
	int                      peer_rc = 0, rc = 0;
	int                      peer_updated = 0;
	uint32_t		 max_delay = 0;

	if (unlikely(DAOS_FAIL_CHECK(DAOS_FORCE_EC_AGG_PEER_FAIL)))
		D_GOTO(out, rc = -DER_TIMEDOUT);

	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	rc        = agg_peer_check_avail(agg_param, entry);
	if (rc != 0)
		D_GOTO(out, rc);

	csummer = ec_agg_param2csummer(agg_param);
	iod.iod_type = DAOS_IOD_ARRAY;
	iod.iod_name = entry->ae_akey;
	iod.iod_size = entry->ae_rsize;
	obj = obj_hdl2ptr(entry->ae_obj_hdl);
	for (peer = 0; peer < p; peer++) {
		uint64_t enqueue_id = 0;
		bool     peer_retry;

		if (peer == pidx)
			continue;
retry:
		D_ASSERT(entry->ae_peer_pshards[peer].sd_rank != DAOS_TGT_IGNORE);
		tgt_ep.ep_rank = entry->ae_peer_pshards[peer].sd_rank;
		tgt_ep.ep_tag  = entry->ae_peer_pshards[peer].sd_tgt_idx;
		peer_retry = false;
		rc = ds_obj_req_create(dss_get_module_info()->dmi_ctx, &tgt_ep,
				       DAOS_OBJ_RPC_EC_AGGREGATE, &rpc);
		if (rc) {
			D_ERROR(DF_UOID
				" pidx %d to peer %d, rank %d tag %d ds_obj_req_create " DF_RC "\n",
				DP_UOID(entry->ae_oid), pidx, peer, tgt_ep.ep_rank, tgt_ep.ep_tag,
				DP_RC(rc));
			goto next;
		}
		ec_agg_in = crt_req_get(rpc);
		uuid_copy(ec_agg_in->ea_pool_uuid,
			  agg_param->ap_pool_info.api_pool_uuid);
		uuid_copy(ec_agg_in->ea_coh_uuid,
			  agg_param->ap_pool_info.api_poh_uuid);
		uuid_copy(ec_agg_in->ea_cont_uuid,
			  agg_param->ap_pool_info.api_cont_uuid);
		uuid_copy(ec_agg_in->ea_coh_uuid,
			  agg_param->ap_pool_info.api_coh_uuid);
		ec_agg_in->ea_oid = entry->ae_oid;
		peer_shard = obj_ec_parity_shard(obj, entry->ae_dkey_hash,
						 shard / obj_ec_tgt_nr(&entry->ae_oca), peer);
		ec_agg_in->ea_comm_in.req_in_enqueue_id = enqueue_id;
		ec_agg_in->ea_oid.id_shard = peer_shard;
		ec_agg_in->ea_dkey = entry->ae_dkey;
		ec_agg_in->ea_epoch_range.epr_lo = agg_param->ap_epr.epr_lo;
		ec_agg_in->ea_epoch_range.epr_hi =
			entry->ae_cur_stripe.as_hi_epoch;
		ec_agg_in->ea_stripenum = entry->ae_cur_stripe.as_stripenum;
		ec_agg_in->ea_map_ver =
			agg_param->ap_pool_info.api_pool->sp_map_version;
		ec_agg_in->ea_src_tgt             = stripe_ud->asu_tgt_id + 1;
		ec_agg_in->ea_iod_csums.ca_arrays = NULL;
		ec_agg_in->ea_iod_csums.ca_count = 0;
		iod_csums = NULL;
		iod.iod_nr = 0;
		if (stripe_ud->asu_write_par) {
			recx.rx_idx = (ec_agg_in->ea_stripenum * len) |
				      PARITY_INDICATOR;
			recx.rx_nr = len;
			iod.iod_nr = 1;
			iod.iod_recxs = &recx;
			buf = (unsigned char *)
				entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf;
			d_iov_set(&iov, &buf[peer * cell_b], cell_b);
			sgl.sg_iovs = &iov;
			sgl.sg_nr = sgl.sg_nr_out = 1;
			rc = crt_bulk_create(dss_get_module_info()->dmi_ctx,
					     &sgl, CRT_BULK_RW, &bulk_hdl);
			if (rc) {
				D_ERROR(DF_UOID " pidx %d to peer %d, crt_bulk_create " DF_RC "\n",
					DP_UOID(entry->ae_oid), pidx, peer, DP_RC(rc));
				goto next;
			}
			ec_agg_in->ea_bulk = bulk_hdl;

			if (csummer != NULL) {
				rc = daos_csummer_calc_iods(csummer, &sgl, &iod, NULL, 1, false,
							    NULL, 0, &iod_csums);
				if (rc) {
					D_ERROR("daos_csummer_calc_iods failed: " DF_RC "\n",
						DP_RC(rc));
					goto next;
				}
				D_ASSERT(iod_csums != NULL);
				ec_agg_in->ea_iod_csums.ca_arrays = iod_csums;
				ec_agg_in->ea_iod_csums.ca_count = 1;
			}
		}
		ec_agg_in->ea_iod = iod;

		rc = dss_rpc_send(rpc);
		if (rc) {
			D_ERROR(DF_UOID " pidx %d to parity[%d], dss_rpc_send " DF_RC "\n",
				DP_UOID(entry->ae_oid), pidx, peer, DP_RC(rc));
		} else {
			crt_req_get_timeout(rpc, &max_delay);
			ec_agg_out = crt_reply_get(rpc);
			rc         = ec_agg_out->ea_status;
			if (rc == -DER_OVERLOAD_RETRY) {
				enqueue_id = ec_agg_out->ea_comm_out.req_out_enqueue_id;
				peer_retry = true;
			}
			D_CDEBUG(rc == 0, DB_TRACE, DLOG_ERR,
				 "update parity[%d] to %d:%d, status = " DF_RC "\n", peer,
				 tgt_ep.ep_rank, tgt_ep.ep_tag, DP_RC(rc));
			peer_updated += rc == 0;
		}
		if (rc != 0 && peer_updated && agg_peer_retryable_err(rc) &&
		    !agg_peer_failed(agg_param, &entry->ae_peer_pshards[peer])) {
			DL_INFO(rc, DF_UOID " pidx %d to parity[%d] will retry.",
				DP_UOID(entry->ae_oid), pidx, peer);
			peer_retry = true;
		}

next:
		if (bulk_hdl)
			crt_bulk_free(bulk_hdl);
		if (rpc)
			crt_req_decref(rpc);
		if (iod_csums != NULL)
			daos_csummer_free_ic(csummer, &iod_csums);
		rpc = NULL;
		bulk_hdl  = NULL;
		iod_csums = NULL;
		if (peer_retry) {
			dss_sleep(daos_rpc_rand_delay(max_delay) << 10);
			goto retry;
		}
		peer_rc = peer_rc ?: rc;
		if (peer_updated == 0 && peer_rc != 0)
			break; /* otherwise continue because no DTX no rollback */
	}
out:
	if (obj)
		obj_decref(obj);
	/* NB: before switching to DTX, any successful parity write is deemed as success
	 * of all parity shards.
	 * NB: it's OK if the only remote parity peer failed.
	 */
	rc = peer_updated > 0 ? 0 : (peer_rc ?: rc);
	ABT_eventual_set(stripe_ud->asu_eventual, (void *)&rc, sizeof(rc));
}

/* Invokes helper function to send the generated parity and the stripe number
 * to the peer parity target.
 */
static int
agg_peer_update(struct ec_agg_entry *entry, bool write_parity)
{
	struct ec_agg_stripe_ud  stripe_ud = {0};
	int			*status;
	int                      tid, rc = 0;

	D_ASSERT(!write_parity || entry->ae_sgl.sg_iovs[AGG_IOV_PARITY].iov_buf);

	rc = agg_get_obj_handle(entry, false);
	if (rc) {
		D_ERROR("Failed to open object: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	stripe_ud.asu_write_par = write_parity;
	stripe_ud.asu_agg_entry = entry;

	rc = ABT_eventual_create(sizeof(*status), &stripe_ud.asu_eventual);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		return rc;
	}
	tid = dss_get_module_info()->dmi_tgt_id;
	stripe_ud.asu_tgt_id = tid;
	rc = dss_ult_create(agg_peer_update_ult, &stripe_ud,
			    DSS_XS_IOFW, tid, 0, NULL);
	if (rc)
		goto out;
	rc = ABT_eventual_wait(stripe_ud.asu_eventual, (void **)&status);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto out;
	}
	if (*status != 0)
		rc = *status;
out:
	ABT_eventual_free(&stripe_ud.asu_eventual);
	return rc;
}

#define EC_CSUM_BUF_SIZE	(256)
static void
agg_process_holes_ult(void *arg)
{
	crt_endpoint_t		 tgt_ep = { 0 };
	struct ec_agg_stripe_ud	*stripe_ud = (struct ec_agg_stripe_ud *)arg;
	daos_iod_t		*iod = &stripe_ud->asu_iod;
	struct ec_agg_entry	*entry = stripe_ud->asu_agg_entry;
	struct ec_agg_extent    *agg_extent;
	struct ec_agg_param	*agg_param;
	struct obj_ec_rep_in	*ec_rep_in = NULL;
	struct obj_ec_rep_out	*ec_rep_out = NULL;
	crt_rpc_t		*rpc = NULL;
	crt_bulk_t		 bulk_hdl = NULL;
	struct dc_object	*obj = NULL;
	uint32_t		 len = ec_age2cs(entry);
	uint64_t		 cell_b = ec_age2cs_b(entry);
	uint64_t		 k = ec_age2k(entry);
	uint32_t		 p = ec_age2p(entry);
	uint64_t		 ss = entry->ae_cur_stripe.as_stripenum *
					k * len;
	uint64_t		 last_ext_end = 0;
	uint64_t		 ext_cnt = 0;
	uint64_t                 ext_tot_len  = 0;
	uint32_t		 pidx = ec_age2pidx(entry);
	uint32_t		 peer;
	int                      rc = 0, peer_rc = 0;
	int                      peer_updated = 0;
	uint32_t                 max_delay    = 0;

	stripe_ud->asu_valid_hole = false;
	/* Process extent list to find what to re-replicate -- build recx array
	 */
	d_list_for_each_entry(agg_extent,
			      &entry->ae_cur_stripe.as_dextents, ae_link) {
		if (agg_extent->ae_epoch < entry->ae_par_extent.ape_epoch)
			continue;
		if (agg_extent->ae_hole)
			stripe_ud->asu_valid_hole = true;
		if (agg_extent->ae_recx.rx_idx - ss > last_ext_end) {
			stripe_ud->asu_recxs[ext_cnt].rx_idx = ss + last_ext_end;
			stripe_ud->asu_recxs[ext_cnt].rx_nr =
			    agg_extent->ae_recx.rx_idx - ss - last_ext_end;
			ext_tot_len += stripe_ud->asu_recxs[ext_cnt++].rx_nr;
		}
		last_ext_end = agg_extent->ae_recx.rx_idx +
			agg_extent->ae_recx.rx_nr - ss;
		if (last_ext_end >= (uint64_t)k * len)
			break;
	}

	if (!stripe_ud->asu_valid_hole)
		goto out;

	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	rc        = agg_peer_check_avail(agg_param, entry);
	if (rc != 0)
		goto out;

	obj = obj_hdl2ptr(entry->ae_obj_hdl);
	if (last_ext_end < k * len) {
		stripe_ud->asu_recxs[ext_cnt].rx_idx = ss + last_ext_end;
		stripe_ud->asu_recxs[ext_cnt].rx_nr = k * len - last_ext_end;
		ext_tot_len += stripe_ud->asu_recxs[ext_cnt++].rx_nr;
	}
	stripe_ud->asu_cell_cnt = ext_cnt;
	iod->iod_name = entry->ae_akey;
	iod->iod_type = DAOS_IOD_ARRAY;
	iod->iod_size = entry->ae_rsize;
	iod->iod_nr = ext_cnt;
	iod->iod_recxs = stripe_ud->asu_recxs;
	entry->ae_sgl.sg_nr = 1;
	entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_len = ext_tot_len *
						      entry->ae_rsize;
	D_ASSERT(entry->ae_sgl.sg_iovs[AGG_IOV_DATA].iov_len <= k * cell_b);
	/* Pull data via dsc_obj_fetch */
	if (ext_cnt) {
		struct daos_csummer	*csummer;

		rc = agg_fetch_cells(entry, entry->ae_cur_stripe.as_hi_epoch, iod, &entry->ae_sgl);
		if (rc || entry->ae_cell_missed)
			goto out;

		csummer = ec_agg_param2csummer(agg_param);
		rc = daos_csummer_calc_iods(csummer, &entry->ae_sgl, iod, NULL, 1, false,
					    NULL, -1, &stripe_ud->asu_iod_csums);
		if (rc != 0) {
			D_ERROR("setting up iods csums failed: "DF_RC"\n", DP_RC(rc));
			D_GOTO(out, rc);
			goto out;
		}
	}

	if (ec_age2p(entry) < 2)
		goto out;

	if (ext_cnt) {
		rc = crt_bulk_create(dss_get_module_info()->dmi_ctx,
				     &entry->ae_sgl, CRT_BULK_RW, &bulk_hdl);
		if (rc) {
			D_ERROR(DF_UOID" crt_bulk_create returned: "DF_RC"\n",
				DP_UOID(entry->ae_oid), DP_RC(rc));
			D_GOTO(out, rc);
			goto out;
		}
	}

	/* Invoke peer re-replicate */
	for (peer = 0; peer < p; peer++) {
		uint64_t enqueue_id = 0;
		uint32_t peer_shard;
		bool     peer_retry;

		if (pidx == peer)
			continue;

retry:
		peer_retry = false;
		D_ASSERT(entry->ae_peer_pshards[peer].sd_rank != DAOS_TGT_IGNORE);
		tgt_ep.ep_rank = entry->ae_peer_pshards[peer].sd_rank;
		tgt_ep.ep_tag = entry->ae_peer_pshards[peer].sd_tgt_idx;
		rc             = ds_obj_req_create(dss_get_module_info()->dmi_ctx, &tgt_ep,
						   DAOS_OBJ_RPC_EC_REPLICATE, &rpc);
		if (rc) {
			D_ERROR(DF_UOID " ds_obj_req_create failed: " DF_RC "\n",
				DP_UOID(entry->ae_oid), DP_RC(rc));
			peer_rc = peer_rc ?: rc;
			if (peer_updated == 0)
				break;
			else
				continue;
		}
		ec_rep_in = crt_req_get(rpc);
		uuid_copy(ec_rep_in->er_pool_uuid,
			  agg_param->ap_pool_info.api_pool_uuid);
		uuid_copy(ec_rep_in->er_coh_uuid,
			  agg_param->ap_pool_info.api_poh_uuid);
		uuid_copy(ec_rep_in->er_cont_uuid,
			  agg_param->ap_pool_info.api_cont_uuid);
		uuid_copy(ec_rep_in->er_coh_uuid,
			  agg_param->ap_pool_info.api_coh_uuid);
		ec_rep_in->er_oid = entry->ae_oid;
		peer_shard = obj_ec_parity_shard(obj, entry->ae_dkey_hash,
				entry->ae_oid.id_shard / obj_ec_tgt_nr(&entry->ae_oca), peer);
		ec_rep_in->er_oid.id_shard = peer_shard;
		ec_rep_in->er_dkey = entry->ae_dkey;
		ec_rep_in->er_iod = *iod;
		ec_rep_in->er_iod_csums.ca_arrays = stripe_ud->asu_iod_csums;
		ec_rep_in->er_iod_csums.ca_count = stripe_ud->asu_iod_csums == NULL ? 0 : 1;
		ec_rep_in->er_stripenum = entry->ae_cur_stripe.as_stripenum;
		ec_rep_in->er_epoch_range.epr_lo = agg_param->ap_epr.epr_lo;
		ec_rep_in->er_epoch_range.epr_hi = entry->ae_cur_stripe.as_hi_epoch;
		ec_rep_in->er_map_ver = agg_param->ap_pool_info.api_pool->sp_map_version;
		ec_rep_in->er_src_tgt             = stripe_ud->asu_tgt_id + 1;
		ec_rep_in->er_bulk = bulk_hdl;
		ec_rep_in->er_comm_in.req_in_enqueue_id = enqueue_id;
		rc = dss_rpc_send(rpc);
		if (rc) {
			D_ERROR(DF_UOID" peer %d dss_rpc_send failed "DF_RC"\n",
				DP_UOID(entry->ae_oid), peer, DP_RC(rc));
		} else {
			crt_req_get_timeout(rpc, &max_delay);
			ec_rep_out = crt_reply_get(rpc);
			rc         = ec_rep_out->er_status;
			if (rc == -DER_OVERLOAD_RETRY) {
				enqueue_id = ec_rep_out->er_comm_out.req_out_enqueue_id;
				peer_retry = true;
			}
			D_CDEBUG(rc == 0, DB_TRACE, DLOG_ERR,
				 DF_UOID " parity[%d] er_status = " DF_RC "\n",
				 DP_UOID(entry->ae_oid), peer, DP_RC(rc));
			peer_updated += rc == 0;
		}
		crt_req_decref(rpc);
		rpc = NULL;
		if (rc != 0 && peer_updated && agg_peer_retryable_err(rc) &&
		    !agg_peer_failed(agg_param, &entry->ae_peer_pshards[peer])) {
			DL_INFO(rc, DF_UOID " pidx %d to parity[%d] will retry.",
				DP_UOID(entry->ae_oid), pidx, peer);
			peer_retry = true;
		}
		if (peer_retry) {
			dss_sleep(daos_rpc_rand_delay(max_delay) << 10);
			goto retry;
		}
		peer_rc = peer_rc ?: rc;
		if (peer_updated == 0 && peer_rc != 0)
			break; /* otherwise continue because no DTX no rollback */
	}
out:
	if (bulk_hdl)
		crt_bulk_free(bulk_hdl);
	if (obj)
		obj_decref(obj);
	entry->ae_sgl.sg_nr = AGG_IOV_CNT;
	/* NB: before switching to DTX, any successful parity write is deemed as success
	 * of all parity shards.
	 */
	rc = peer_updated > 0 ? 0 : (peer_rc ?: rc);
	ABT_eventual_set(stripe_ud->asu_eventual, (void *)&rc, sizeof(rc));
}

static int
agg_process_holes(struct ec_agg_entry *entry)
{
	struct ec_agg_stripe_ud	 stripe_ud = { 0 };
	daos_iod_t		*iod = &stripe_ud.asu_iod;
	daos_recx_t		 recx = { 0 };
	daos_epoch_range_t	 epoch_range = { 0 };
	struct ec_agg_param	*agg_param;
	int			 tid, rc = 0;
	int			*status;
	uint64_t                 ts = daos_gettime_coarse();

	agg_param = container_of(entry, struct ec_agg_param, ap_agg_entry);
	/* If rebuild started, abort it before sending RPC to save conflict window with rebuild
	 * (see obj_inflight_io_check()).
	 */
	D_ALLOC_ARRAY(stripe_ud.asu_recxs,
		      entry->ae_cur_stripe.as_extent_cnt + 1);
	if (stripe_ud.asu_recxs == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}

	stripe_ud.asu_agg_entry = entry;
	rc = agg_get_obj_handle(entry, false);
	if (rc) {
		D_ERROR("Failed to open object: "DF_RC"\n", DP_RC(rc));
		goto out;
	}
	rc = agg_prep_sgl(entry);
	if (rc)
		goto out;

	rc = ABT_eventual_create(sizeof(*status), &stripe_ud.asu_eventual);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto out;
	}
	tid = dss_get_module_info()->dmi_tgt_id;
	stripe_ud.asu_tgt_id = tid;

	rc = dss_ult_create(agg_process_holes_ult, &stripe_ud,
			    DSS_XS_IOFW, tid, 0, NULL);
	if (rc)
		goto ev_out;
	rc = ABT_eventual_wait(stripe_ud.asu_eventual, (void **)&status);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto ev_out;
	}
	if (*status != 0)
		D_GOTO(ev_out, rc = *status);
	if (entry->ae_cell_missed)
		goto ev_out;

	/* If with valid hole (hole epoch >= parity epoch), update local vos with replicas
	 * and delete parity.
	 * For the case without valid hole, the only possibility is with partial replica epoch >
	 * parity epoch, and all hole epoch < parity epoch, this case set ae_process_partial
	 * flag and will call agg_process_partial_stripe() later.
	 */
	if (stripe_ud.asu_valid_hole) {
		if (iod->iod_nr) {
			/* write the reps to vos */
			entry->ae_sgl.sg_nr = 1;

again1:
			rc = vos_obj_update(agg_param->ap_cont_handle, entry->ae_oid,
					    entry->ae_cur_stripe.as_hi_epoch, 0, VOS_OF_CRIT,
					    &entry->ae_dkey, 1, iod, stripe_ud.asu_iod_csums,
					    &entry->ae_sgl);

			OBJ_CHECK_EAGAIN(rc, ts, "vos_obj_update", entry->ae_oid, again1);

			if (rc) {
				DL_ERROR(rc, "vos_obj_update failed");
				goto ev_out;
			}
		}

		/* Delete parity even when nothing to replicate */
		epoch_range.epr_lo = agg_param->ap_epr.epr_lo;
		epoch_range.epr_hi = entry->ae_cur_stripe.as_hi_epoch;
		recx.rx_nr = ec_age2cs(entry);
		recx.rx_idx = (entry->ae_cur_stripe.as_stripenum * recx.rx_nr) |
			      PARITY_INDICATOR;

again2:
		rc = vos_obj_array_remove(agg_param->ap_cont_handle,
					  entry->ae_oid, &epoch_range,
					  &entry->ae_dkey, &entry->ae_akey,
					  &recx);
		OBJ_CHECK_EAGAIN(rc, rc, "vos_obj_array_remove", entry->ae_oid, again2);
	} else {
		D_DEBUG(DB_EPC, "no valid hole, set ae_process_partial flag\n");
		entry->ae_process_partial = 1;
	}

ev_out:
	entry->ae_sgl.sg_nr = AGG_IOV_CNT;
	ABT_eventual_free(&stripe_ud.asu_eventual);

out:
	daos_csummer_free_ic(ec_agg_param2csummer(agg_param), &stripe_ud.asu_iod_csums);
	D_FREE(stripe_ud.asu_csum_iov.iov_buf);
	D_FREE(stripe_ud.asu_recxs);
	return rc;
}

/* vos_iterate() callback of agg_newer_scan(): one extent is enough, stop the iteration */
static int
agg_stripe_newer_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
		    vos_iter_param_t *param, void *cb_arg, unsigned int *acts)
{
	*(bool *)cb_arg = true;
	return 1;
}

/*
 * Scan @recx of the current akey (the whole akey if rx_nr is 0) for any extent, visible or not,
 * with an epoch higher than the upper bound of this round of aggregation. An update which is
 * still in-flight is counted as well.
 *
 * This is a standalone iteration: the iterator driving the aggregation is limited to the epoch
 * range of the round and cannot see those extents.
 */
static int
agg_newer_scan(struct ec_agg_param *agg_param, struct ec_agg_entry *entry, daos_recx_t *recx,
	       bool *newer)
{
	vos_iter_param_t        iter_param = {0};
	struct vos_iter_anchors anchors    = {0};
	int                     rc;

	iter_param.ip_hdl        = agg_param->ap_cont_handle;
	iter_param.ip_oid        = entry->ae_oid;
	iter_param.ip_dkey       = entry->ae_dkey;
	iter_param.ip_akey       = entry->ae_akey;
	iter_param.ip_epr.epr_lo = agg_param->ap_epr.epr_hi + 1;
	iter_param.ip_epr.epr_hi = DAOS_EPOCH_MAX;
	iter_param.ip_epc_expr   = VOS_IT_EPC_RE;
	iter_param.ip_recx       = *recx;
	rc = vos_iterate(&iter_param, VOS_ITER_RECX, false, &anchors, agg_stripe_newer_cb, NULL,
			 newer, NULL);
	if (rc == -DER_INPROGRESS)
		*newer = true;
	else if (rc < 0 && rc != -DER_NONEXIST)
		return rc;

	return 0;
}

/*
 * Check whether the current stripe has any update (partial or full stripe) newer than the upper
 * bound of this round of aggregation, in which case its parity must not be generated now.
 *
 * Parity generated at epoch E requires every data shard to still hold its part of the stripe as
 * it was at E. Normally that is guaranteed because VOS aggregation is capped by the EC
 * aggregation boundary, but rebuild only migrates the visible extents: if part of the stripe was
 * overwritten at T (> E) and the data shard of that part was rebuilt after T, that shard only
 * holds the data at T. Generating the parity at E afterwards, from the old replicas still kept
 * on the parity shard, would make any later degraded fetch or rebuild based on that parity read
 * nothing at E from the rebuilt shard: wrong data is reconstructed silently, or the migration
 * fails with -DER_DATA_LOSS.
 *
 * The check is not needed, and not done, in the cases below. Skipping it matters: a skipped
 * stripe holds back the EC aggregation boundary, which caps VOS aggregation of the container.
 */
static int
agg_stripe_has_newer(struct ec_agg_param *agg_param, struct ec_agg_entry *entry, bool *newer)
{
	daos_recx_t recx = {0};
	int         i;
	int         rc;

	*newer = false;
	/* nothing can be newer, and epr_hi + 1 would overflow */
	if (agg_param->ap_epr.epr_hi >= DAOS_EPOCH_MAX - 1)
		return 0;

	/* 1. The round reaches the stable epoch of the last rebuild.
	 *
	 * Rebuild only drops the versions which were covered at its stable epoch: updates newer
	 * than that epoch are applied to the rebuilt shard directly, and updates at or below it
	 * are rejected once it is known (see check_update_rebuild_race()). Such a round sees all
	 * the updates that covered the dropped versions, so the parity it generates matches the
	 * data shards even if the stripe is updated again later. Without this, a stripe
	 * overwritten more often than the aggregation gap would never be aggregated.
	 *
	 * ds_pool::sp_rebuild_epoch is not set for the rebuilds finished before this engine
	 * (re)started, the time when the aggregation was set up covers them.
	 */
	if (agg_param->ap_epr.epr_hi >=
	    max(agg_param->ap_pool_info.api_pool->sp_rebuild_epoch, agg_param->ap_start_eph))
		return 0;

	/* 2. The round is bounded by a snapshot epoch.
	 *
	 * Rebuild migrates the view of every snapshot, so the content of the stripe at a
	 * snapshot epoch is always preserved on the data shards.
	 */
	for (i = 0; i < agg_param->ap_cont->sc_snapshots_nr; i++) {
		if (agg_param->ap_cont->sc_snapshots[i] == agg_param->ap_epr.epr_hi)
			return 0;
	}

	/* 3. The akey has nothing newer than the round at all, which is the common case: scan
	 * the whole akey once, so that its stripes do not need to be scanned one by one.
	 */
	if (!entry->ae_newer_checked) {
		rc = agg_newer_scan(agg_param, entry, &recx, newer);
		if (rc != 0)
			return rc;
		entry->ae_newer_checked = 1;
		entry->ae_no_newer      = !*newer;
		*newer                  = false;
	}
	if (entry->ae_no_newer)
		return 0;

	/* The akey has something newer, check this stripe. A partial update is kept as replica
	 * extent on the parity shard, a full stripe update only as parity extent, so scan both
	 * the replica range and the parity range of the stripe.
	 */
	recx.rx_nr  = ec_age2ss(entry);
	recx.rx_idx = entry->ae_cur_stripe.as_stripenum * ec_age2ss(entry);
	rc          = agg_newer_scan(agg_param, entry, &recx, newer);
	if (rc != 0 || *newer)
		return rc;

	recx.rx_nr  = ec_age2cs(entry);
	recx.rx_idx = PARITY_INDICATOR | (entry->ae_cur_stripe.as_stripenum * ec_age2cs(entry));
	return agg_newer_scan(agg_param, entry, &recx, newer);
}

/*
 * Called by the parity leader right before it generates or updates the parity of the current
 * stripe, to decide whether the stripe has to be skipped in this round because of a newer update,
 * see agg_stripe_has_newer().
 *
 * A skipped stripe is left untouched: no parity is written and no replica is removed. Its lowest
 * epoch is recorded in ap_min_unagg_eph, so that the EC aggregation epoch (and the boundary
 * derived from it) does not pass its replicas and a later round aggregates it at its latest
 * content.
 */
static int
agg_stripe_skip_newer(struct ec_agg_param *agg_param, struct ec_agg_entry *entry, bool *skip)
{
	int rc;

	rc = agg_stripe_has_newer(agg_param, entry, skip);
	if (rc != 0 || !*skip)
		return rc;

	D_DEBUG(DB_EPC, DF_UOID " stripe %lu has update newer than " DF_X64 ", skip\n",
		DP_UOID(entry->ae_oid), entry->ae_cur_stripe.as_stripenum,
		agg_param->ap_epr.epr_hi);
	agg_param->ap_min_unagg_eph =
	    min(agg_param->ap_min_unagg_eph, entry->ae_cur_stripe.as_lo_epoch);
	return 0;
}

/* Process the prior stripe. Invoked when the iterator has moved to the first
 * extent in the subsequent.
 */
static int
agg_process_stripe(struct ec_agg_param *agg_param, struct ec_agg_entry *entry)
{
	vos_iter_param_t	iter_param = { 0 };
	struct vos_iter_anchors	anchors = { 0 };
	bool			update_vos = true;
	bool			write_parity = true;
	bool                    skip         = false;
	int			rc = 0;

	entry->ae_cell_missed = 0;
	/* avoid race between EC aggregation and rebuild scanner */
	agg_param->ap_cont->sc_ec_agg_updates++;
	if (ds_pool_is_rebuilding(agg_param->ap_cont->sc_pool->spc_pool)) {
		rc = -DER_OP_CANCELED;
		DL_INFO(rc, DF_UOID " abort as rebuild started", DP_UOID(entry->ae_oid));
		update_vos = false;
		goto out;
	}

	if (DAOS_FAIL_CHECK(DAOS_FORCE_EC_AGG_FAIL))
		D_GOTO(out, rc = -DER_DATA_LOSS);

	/* Query the parity, entry->ae_par_extent.ape_epoch will be set to
	 * parity ext epoch if exist.
	 */
	iter_param.ip_hdl		= agg_param->ap_cont_handle;
	/* set epr_lo as zero to pass-through possibly existed snapshot
	 * between agg_param->ap_epr.epr_lo and .epr_hi.
	 */
	iter_param.ip_epr.epr_lo	= 0;
	iter_param.ip_epr.epr_hi	= agg_param->ap_epr.epr_hi;
	iter_param.ip_ih		= entry->ae_thdl;
	iter_param.ip_flags		= VOS_IT_RECX_VISIBLE;
	iter_param.ip_recx.rx_nr	= ec_age2cs(entry);
	iter_param.ip_recx.rx_idx	= PARITY_INDICATOR |
					  (entry->ae_cur_stripe.as_stripenum *
					   iter_param.ip_recx.rx_nr);
	ec_age_set_no_parity(entry);
	rc = vos_iterate(&iter_param, VOS_ITER_RECX, false, &anchors,
			 agg_recx_iter_pre_cb, NULL, entry, NULL);
	D_DEBUG(DB_EPC, "Querying parity for stripe: %lu, offset: "DF_X64
		", "DF_RC"\n", entry->ae_cur_stripe.as_stripenum,
		iter_param.ip_recx.rx_idx, DP_RC(rc));
	if (rc != 0)
		goto out;

	/* with parity and higher than replicas, delete the old replica */
	if (ec_age_with_parity(entry) && ec_age_parity_higher(entry)) {
		update_vos = true;
		write_parity = false;
		D_DEBUG(DB_EPC, "delete replica for stripe: %lu,"
			DF_U64"/"DF_U64" eph "DF_X64" >= "DF_X64"\n",
			entry->ae_cur_stripe.as_stripenum,
			iter_param.ip_recx.rx_idx,
			iter_param.ip_recx.rx_nr,
			entry->ae_par_extent.ape_epoch,
			entry->ae_cur_stripe.as_hi_epoch);
		goto out;
	}

	/* Replicas constitute a full stripe, 1) no parity, or 2) with parity
	 * and all replica extents are newer than parity.
	 */
	if (ec_age_stripe_full(entry, ec_age_with_parity(entry))) {
		if (entry->ae_is_leader) {
			/* no parity below a newer update of the stripe */
			rc = agg_stripe_skip_newer(agg_param, entry, &skip);
			if (rc == 0 && !skip)
				rc = agg_encode_local_parity(entry);
			else
				update_vos = false;
		} else {
			update_vos = false;
			agg_param->ap_min_unagg_eph = min(agg_param->ap_min_unagg_eph,
							  entry->ae_cur_stripe.as_lo_epoch);
		}
		goto out;
	}

	/* No parity, partial-stripe worth of replica, nothing to do */
	if (!ec_age_with_parity(entry)) {
		update_vos = false;
		goto out;
	}

	if (!entry->ae_is_leader) {
		update_vos = false;
		agg_param->ap_min_unagg_eph = min(agg_param->ap_min_unagg_eph,
						  entry->ae_cur_stripe.as_lo_epoch);
		goto out;
	}

	/* The parity is going to be updated for the newer partial replicas or holes: same as
	 * above, not below a newer update of the stripe.
	 */
	rc = agg_stripe_skip_newer(agg_param, entry, &skip);
	if (rc != 0 || skip) {
		update_vos = false;
		goto out;
	}

	/* With parity and some newer partial replicas, possibly holes.
	 * Case 1: with valid hole (hole epoch >= parity epoch), can be handled by
	 *         agg_process_holes().
	 * Case 2: without valid hole, must with partial replica, should be handled by
	 *         agg_process_partial_stripe().
	 */
	if (ec_age_with_hole(entry)) {
		entry->ae_process_partial = 0;
		rc = agg_process_holes(entry);
		if (rc != 0 || !entry->ae_process_partial || entry->ae_cell_missed) {
			update_vos = false;
			goto out;
		}
	}

	rc = agg_process_partial_stripe(entry);
out:
	if (entry->ae_cell_missed) {
		/* The replicas and the parity can still recover the records, keep them, and
		 * the boundary below them, see agg_fetch_cells().
		 */
		update_vos = false;
		agg_param->ap_min_unagg_eph =
		    min(agg_param->ap_min_unagg_eph, entry->ae_cur_stripe.as_lo_epoch);
	}
	if (update_vos && rc == 0) {
		if (ec_age2p(entry) > 1)  {
			/* offload of ds_obj_update to push remote parity */
			rc = agg_peer_update(entry, write_parity);
			if (rc)
				DL_ERROR(rc, "agg_peer_update failed, write_parity %d",
					 write_parity);
		}

		if (rc == 0) {
			rc = agg_update_vos(agg_param, entry, write_parity);
			if (rc)
				DL_ERROR(rc, "agg_update_vos failed, write_parity %d",
					 write_parity);
		}
	}
	agg_param->ap_cont->sc_ec_agg_updates--;
	agg_clear_extents(entry);
	return rc;
}

/* Returns the subrange of the RECX iterator's returned recx that lies within
 * the current stripe.
 */
static daos_off_t
agg_in_stripe(struct ec_agg_entry *entry, daos_recx_t *recx)
{
	unsigned int		len = ec_age2cs(entry);
	unsigned int		k = ec_age2k(entry);
	daos_off_t		stripe = recx->rx_idx / (len * k);
	daos_off_t		stripe_end = (stripe + 1) * len * k;

	if (recx->rx_idx + recx->rx_nr > stripe_end)
		return stripe_end - recx->rx_idx;
	else
		return recx->rx_nr;
}

static int
agg_extent_add(struct ec_agg_entry *agg_entry, vos_iter_entry_t *entry,
	       daos_recx_t *recx)
{
	struct ec_agg_extent	*extent = NULL;
	int			rc = 0;

	/* Add the extent to the entry, for the current stripe */
	D_ALLOC_PTR(extent);
	if (extent == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	extent->ae_recx = *recx;
	extent->ae_epoch = entry->ie_epoch;
	agg_entry->ae_rsize = entry->ie_rsize;

	d_list_add_tail(&extent->ae_link,
			&agg_entry->ae_cur_stripe.as_dextents);

	if (!agg_entry->ae_cur_stripe.as_extent_cnt) {
		/* first extent in stripe: save the start offset */
		agg_entry->ae_cur_stripe.as_offset =  extent->ae_recx.rx_idx -
			rounddown(extent->ae_recx.rx_idx, ec_age2ss(agg_entry));
		agg_entry->ae_cur_stripe.as_stripenum =
				agg_stripenum(agg_entry, recx->rx_idx);
	}

	agg_entry->ae_cur_stripe.as_extent_cnt++;
	if (BIO_ADDR_IS_HOLE(&entry->ie_biov.bi_addr)) {
		extent->ae_hole = true;
		agg_entry->ae_cur_stripe.as_has_holes = true;
	} else {
		agg_entry->ae_cur_stripe.as_stripe_fill +=
			agg_in_stripe(agg_entry, recx);
	}

	if (agg_entry->ae_cur_stripe.as_lo_epoch == 0 ||
	    extent->ae_epoch < agg_entry->ae_cur_stripe.as_lo_epoch)
		agg_entry->ae_cur_stripe.as_lo_epoch = extent->ae_epoch;

	if (extent->ae_epoch > agg_entry->ae_cur_stripe.as_hi_epoch)
		agg_entry->ae_cur_stripe.as_hi_epoch = extent->ae_epoch;

	D_DEBUG(DB_TRACE, "adding extent "DF_RECX", to stripe %lu, shard: %u"
		"max/min "DF_X64"/"DF_X64"\n",
		DP_RECX(extent->ae_recx),
		agg_stripenum(agg_entry, extent->ae_recx.rx_idx),
		agg_entry->ae_oid.id_shard, agg_entry->ae_cur_stripe.as_hi_epoch,
		agg_entry->ae_cur_stripe.as_lo_epoch);
out:
	return rc;
}

/* Iterator call back sub-function for handling data extents. */
static int
agg_data_extent(struct ec_agg_param *agg_param, vos_iter_entry_t *entry,
		struct ec_agg_entry *agg_entry, unsigned int *acts)
{
	daos_off_t	offset = entry->ie_recx.rx_idx;
	daos_off_t	end = DAOS_RECX_END(entry->ie_recx);
	int		rc = 0;

	D_ASSERT(!(entry->ie_recx.rx_idx & PARITY_INDICATOR));

	D_DEBUG(DB_IO, DF_UOID" get recx "DF_RECX", "DF_X64"/%u leader %s\n",
		DP_UOID(agg_entry->ae_oid), DP_RECX(entry->ie_recx),
		entry->ie_epoch, entry->ie_minor_epc, agg_entry->ae_is_leader ? "yes" : "no");

	while (offset < end) {
		daos_off_t this_stripenum;
		daos_off_t this_end_stripenum;
		daos_recx_t new_recx;
		daos_off_t  min_end = min(roundup(offset + 1,
						  ec_age2ss(agg_entry)), end);

		new_recx.rx_idx = offset;
		new_recx.rx_nr = min_end - offset;

		this_stripenum = agg_stripenum(agg_entry, new_recx.rx_idx);
		this_end_stripenum = agg_stripenum(agg_entry,
						   DAOS_RECX_END(new_recx));

		/* If it can be added to the current stripe */
		if (agg_entry->ae_cur_stripe.as_extent_cnt == 0 ||
		    this_stripenum == agg_entry->ae_cur_stripe.as_stripenum) {
			rc = agg_extent_add(agg_entry, entry, &new_recx);
			if (rc)
				D_GOTO(out, rc);
			offset += new_recx.rx_nr;
		}

		/* If it reaches to the end of the stripe, let's process it */
		if ((this_stripenum > agg_entry->ae_cur_stripe.as_stripenum ||
		     this_end_stripenum >
		     agg_entry->ae_cur_stripe.as_stripenum) &&
		     agg_entry->ae_cur_stripe.as_extent_cnt > 0) {
			rc = agg_process_stripe(agg_param, agg_entry);
			if (rc) {
				D_ERROR(DF_UOID" stripe "DF_U64":"DF_RC"\n",
					DP_UOID(agg_entry->ae_oid),
					agg_entry->ae_cur_stripe.as_stripenum,
					DP_RC(rc));
				D_GOTO(out, rc);
			}
			agg_param->ap_credits += EC_AGG_PROCESS_CREDITS;
			D_ASSERT(agg_entry->ae_cur_stripe.as_extent_cnt == 0);
		}
	}
out:
	return rc;
}

/* Post iteration call back for akey.  */
static int
agg_akey_post(daos_handle_t ih, struct ec_agg_param *agg_param,
	      vos_iter_entry_t *entry, struct ec_agg_entry *agg_entry,
	      unsigned int *acts)
{
	int	   rc = 0;

	if (agg_entry->ae_cur_stripe.as_extent_cnt) {
		rc = agg_process_stripe(agg_param, agg_entry);
		if (rc) {
			D_ERROR("Process stripe returned "DF_RC"\n",
				DP_RC(rc));
			return rc;
		}
		agg_param->ap_credits += EC_AGG_PROCESS_CREDITS;

		agg_entry->ae_cur_stripe.as_stripenum	= 0UL;
		agg_entry->ae_cur_stripe.as_hi_epoch	= 0UL;
		agg_entry->ae_cur_stripe.as_lo_epoch	= 0UL;
		agg_entry->ae_cur_stripe.as_stripe_fill = 0UL;
		agg_entry->ae_cur_stripe.as_offset	= 0U;
	}

	return rc;
}

/* Compare function for keys.  Used to reset iterator position.  */
static inline int
agg_key_compare(daos_key_t key1, daos_key_t key2)
{
	if (key1.iov_len != key2.iov_len)
		return 1;

	return memcmp(key1.iov_buf, key2.iov_buf, key1.iov_len);
}

static inline void
agg_reset_pos(vos_iter_type_t type, struct ec_agg_entry *agg_entry)
{
	switch (type) {
	case VOS_ITER_OBJ:
		memset(&agg_entry->ae_oid, 0, sizeof(agg_entry->ae_oid));
		break;
	case VOS_ITER_DKEY:
		memset(&agg_entry->ae_dkey, 0, sizeof(agg_entry->ae_dkey));
		break;
	case VOS_ITER_AKEY:
		memset(&agg_entry->ae_akey, 0, sizeof(agg_entry->ae_akey));
		break;
	default:
		break;
	}
}

static bool
agg_shard_is_parity(struct ds_pool *pool, struct ec_agg_entry *agg_entry)
{
	struct daos_oclass_attr *oca;
	uint32_t		grp_idx;
	uint32_t		grp_start;
	uint32_t		min_fseq = -1;
	int			leader_shard = -1;
	int			i;

	oca = &agg_entry->ae_oca;
	if (is_ec_data_shard_by_layout_ver(agg_entry->ae_oid.id_layout_ver,
					   agg_entry->ae_dkey_hash, oca,
					   agg_entry->ae_oid.id_shard)) {
		agg_entry->ae_is_leader = 0;
		return false;
	}

	grp_idx = agg_entry->ae_oid.id_shard / daos_oclass_grp_size(oca);
	grp_start = grp_idx * agg_entry->ae_obj_layout->ol_grp_size;
	for (i = 0; i < obj_ec_parity_tgt_nr(oca); i++) {
		uint32_t ec_tgt_idx;
		uint32_t shard_idx;
		struct pl_obj_shard *shard;

		if (unlikely(DAOS_FAIL_CHECK(DAOS_OBJ_EC_AGG_LEADER_DIFF) &&
			     agg_entry->ae_dkey_hash % obj_ec_parity_tgt_nr(oca) == 0))
			ec_tgt_idx = obj_ec_shard_idx_by_layout_ver(agg_entry->ae_oid.id_layout_ver,
								    agg_entry->ae_dkey_hash, oca,
								    obj_ec_data_tgt_nr(oca) + i);
		else
			ec_tgt_idx = obj_ec_shard_idx_by_layout_ver(agg_entry->ae_oid.id_layout_ver,
								    agg_entry->ae_dkey_hash, oca,
								    daos_oclass_grp_size(oca)
								    - i - 1);

		shard_idx = grp_start + ec_tgt_idx;
		shard = pl_obj_get_shard(agg_entry->ae_obj_layout, shard_idx);

		if (shard->po_target == -1 || shard->po_shard == -1 || shard->po_rebuilding)
			continue;

		if (min_fseq == -1 || min_fseq > shard->po_fseq) {
			leader_shard = shard_idx;
			min_fseq = shard->po_fseq;
		}
	}

	/* No parity shard is available */
	if (leader_shard == -1)
		return false;

	if (agg_entry->ae_oid.id_shard == leader_shard)
		agg_entry->ae_is_leader = 1;
	else
		agg_entry->ae_is_leader = 0;

	return true;
}

/* Initializes the struct holding the iteration state (ec_agg_entry). */
static void
agg_reset_dkey_entry(struct ec_agg_entry *agg_entry)
{
	agg_clear_extents(agg_entry);
	agg_reset_pos(VOS_ITER_AKEY, agg_entry);

	agg_entry->ae_cur_stripe.as_stripenum	= 0UL;
	agg_entry->ae_cur_stripe.as_hi_epoch	= 0UL;
	agg_entry->ae_cur_stripe.as_stripe_fill = 0UL;
	agg_entry->ae_cur_stripe.as_has_holes = false;
	agg_entry->ae_cur_stripe.as_extent_cnt	= 0U;
	agg_entry->ae_cur_stripe.as_offset	= 0U;
}

/* Handles dkeys returned by the per-object nested iterator. */
static int
agg_dkey(daos_handle_t ih, vos_iter_entry_t *entry,
	 struct ec_agg_param *agg_param, struct ec_agg_entry *agg_entry,
	 unsigned int *acts)
{
	int	rc = 0;

	if (!agg_key_compare(agg_entry->ae_dkey, entry->ie_key)) {
		D_DEBUG(DB_EPC, "Skip dkey: "DF_KEY" ec agg on re-probe\n",
			DP_KEY(&entry->ie_key));
		*acts |= VOS_ITER_CB_SKIP;
		return 0;
	}

	agg_entry->ae_dkey = entry->ie_key;
	agg_entry->ae_grp_idx = agg_entry->ae_oid.id_shard /
				daos_oclass_grp_size(&agg_entry->ae_oca);
	agg_entry->ae_dkey_hash = obj_dkey2hash(agg_entry->ae_oid.id_pub,
						&agg_entry->ae_dkey);
	agg_reset_pos(VOS_ITER_AKEY, agg_entry);
	if(agg_shard_is_parity(agg_param->ap_pool_info.api_pool, agg_entry)) {
		D_DEBUG(DB_EPC, "oid:"DF_UOID":"DF_KEY" ec agg starting leader %s\n",
			DP_UOID(agg_entry->ae_oid), DP_KEY(&agg_entry->ae_dkey),
			agg_entry->ae_is_leader ? "yes" : "no");
		agg_reset_dkey_entry(&agg_param->ap_agg_entry);
		rc = agg_get_obj_handle(agg_entry, true);
	} else {
		*acts |= VOS_ITER_CB_SKIP;
	}

	return rc;
}

/* Handles akeys returned by the iterator. */
static int
agg_akey(daos_handle_t ih, vos_iter_entry_t *entry,
	 struct ec_agg_entry *agg_entry, unsigned int *acts)
{
	if (entry->ie_child_type == VOS_ITER_SINGLE) {
		*acts |= VOS_ITER_CB_SKIP;
		return 0;
	}
	agg_entry->ae_akey = entry->ie_key;
	agg_entry->ae_thdl = ih;
	agg_entry->ae_newer_checked = 0;
	agg_entry->ae_no_newer      = 0;

	return 0;
}

/* Invokes the yield function pointer. */
static inline bool
ec_aggregate_yield(struct ec_agg_param *agg_param)
{
	int	rc;

	if (ds_pool_is_rebuilding(agg_param->ap_pool_info.api_pool)) {
		D_INFO(DF_UUID ": abort ec aggregation, sp_rebuilding %d\n",
		       DP_UUID(agg_param->ap_pool_info.api_pool->sp_uuid),
		       atomic_load(&agg_param->ap_pool_info.api_pool->sp_rebuilding));
		return true;
	}

	D_ASSERT(agg_param->ap_yield_func != NULL);
	rc = agg_param->ap_yield_func(agg_param->ap_yield_arg);
	if (rc < 0) /* Abort */
		return true;

	/*
	 * FIXME: Implement fine credits for various operations and adjust
	 *	  the credits according to the 'rc'.
	 */
	return false;
}

/* Post iteration call back for outer iterator */
static int
agg_iterate_post_cb(daos_handle_t ih, vos_iter_entry_t *entry,
		    vos_iter_type_t type, vos_iter_param_t *param,
		    void *cb_arg, unsigned int *acts)
{
	struct ec_agg_param	*agg_param = (struct ec_agg_param *)cb_arg;
	struct ec_agg_entry	*agg_entry = &agg_param->ap_agg_entry;
	int			 rc = 0;

	switch (type) {
	case VOS_ITER_OBJ:
		if (agg_entry->ae_obj_layout) {
			pl_obj_layout_free(agg_entry->ae_obj_layout);
			agg_entry->ae_obj_layout = NULL;
		}
		break;
	case VOS_ITER_DKEY:
		agg_reset_pos(VOS_ITER_DKEY, agg_entry);
		break;
	case VOS_ITER_AKEY:
		rc = agg_akey_post(ih, agg_param, entry, agg_entry, acts);
		break;
	case VOS_ITER_RECX:
		break;
	default:
		break;
	}

	return rc;
}

static void
agg_reset_entry(struct ec_agg_entry *agg_entry, vos_iter_entry_t *entry,
		struct daos_oclass_attr *oca)
{
	int i;

	agg_entry->ae_rsize	= 0UL;
	if (entry) {
		agg_entry->ae_oid   = entry->ie_oid;
		agg_entry->ae_codec = obj_id2ec_codec(entry->ie_oid.id_pub);
		D_ASSERT(agg_entry->ae_codec);
	} else {
		agg_entry->ae_codec = NULL;
	}
	if (oca)
		agg_entry->ae_oca	= *oca;

	if (agg_entry->ae_obj_layout) {
		pl_obj_layout_free(agg_entry->ae_obj_layout);
		agg_entry->ae_obj_layout = NULL;
	}

	if (daos_handle_is_valid(agg_entry->ae_obj_hdl)) {
		dsc_obj_close(agg_entry->ae_obj_hdl);
		agg_entry->ae_obj_hdl = DAOS_HDL_INVAL;
	}

	for (i = 0; i < OBJ_EC_MAX_P; i++) {
		agg_entry->ae_peer_pshards[i].sd_rank    = DAOS_TGT_IGNORE;
		agg_entry->ae_peer_pshards[i].sd_tgt_idx = DAOS_TGT_IGNORE;
	}

	agg_reset_pos(VOS_ITER_DKEY, agg_entry);
	agg_reset_dkey_entry(agg_entry);
}

static int
agg_filter(daos_handle_t ih, vos_iter_desc_t *desc, void *cb_arg, unsigned int *acts)
{
	struct ec_agg_param	*agg_param = (struct ec_agg_param *)cb_arg;
	struct ec_agg_pool_info	*info = &agg_param->ap_pool_info;
	struct daos_oclass_attr  oca;
	int			 rc = 0;

	if (desc->id_type != VOS_ITER_OBJ)
		goto check;

	rc = dsc_obj_id2oc_attr(desc->id_oid.id_pub, &info->api_props, &oca);
	if (rc) {
		D_ERROR("Skip object("DF_OID") with unknown class(%u)\n",
			DP_OID(desc->id_oid.id_pub),
			daos_obj_id2class(desc->id_oid.id_pub));
		*acts = VOS_ITER_CB_SKIP;
		agg_param->ap_credits += EC_AGG_FILTER_CREDITS;
		goto done;
	}

	if (!daos_oclass_is_ec(&oca)) { /* Skip non-EC object */
		D_DEBUG(DB_EPC, "Skip oid:"DF_UOID" non-ec obj\n",
			DP_UOID(desc->id_oid));
		agg_param->ap_credits += EC_AGG_FILTER_CREDITS;
		*acts = VOS_ITER_CB_SKIP;
		goto done;
	}

check:
	/* An object is left out by the epoch of its latest write, a key of an object which passed
	 * by the write timestamp cache if that can be relied on, see VOS_IT_AGG_LAST_WRITE.
	 */
	if (desc->id_type == VOS_ITER_OBJ
		? ec_agg_range_skip_obj(&agg_param->ap_range, desc->id_agg_write)
		: ec_agg_range_skip_key(&agg_param->ap_range, desc->id_agg_write)) {
		if (desc->id_type == VOS_ITER_OBJ)
			D_DEBUG(DB_EPC,
				"Skip oid:" DF_UOID " last write=" DF_X64 " filter=" DF_X64 "\n",
				DP_UOID(desc->id_oid), desc->id_agg_write,
				agg_param->ap_range.ar_filter_eph);
		else
			D_DEBUG(DB_EPC,
				"Skip key:" DF_KEY " last write=" DF_X64 " filter=" DF_X64 "\n",
				DP_KEY(&desc->id_key), desc->id_agg_write,
				agg_param->ap_range.ar_filter_eph);
		agg_param->ap_credits += EC_AGG_FILTER_CREDITS;
		*acts = VOS_ITER_CB_SKIP;
		goto done;
	}

	/* This MUST be the last check */
	if (desc->id_type == VOS_ITER_OBJ && vos_bkt_iter_skip(ih, desc)) {
		agg_param->ap_credits += EC_AGG_FILTER_CREDITS;
		*acts |= VOS_ITER_CB_SKIP;
		goto done;
	}
done:
	if (agg_param->ap_credits > agg_param->ap_credits_max) {
		agg_param->ap_credits = 0;
		D_DEBUG(DB_EPC, "EC aggregation yield type %d. acts %u\n",
			desc->id_type, *acts);
		if (ec_aggregate_yield(agg_param)) {
			D_DEBUG(DB_EPC, "EC aggregation quit\n");
			*acts |= VOS_ITER_CB_EXIT;
		}
	}

	return rc;
}

/* Iterator pre-callback for objects. Determines if object is subject
 * to aggregation. Skips objects that are not EC, or are not led by
 * this target.
 */
static int
ec_agg_object(daos_handle_t ih, vos_iter_entry_t *entry, struct ec_agg_param *agg_param,
	      unsigned int *acts)
{
	struct ec_agg_pool_info *info = &agg_param->ap_pool_info;
	struct ec_agg_entry	*agg_entry = &agg_param->ap_agg_entry;
	struct daos_obj_md	 md = { 0 };
	struct pl_map		*map;
	struct daos_oclass_attr  oca;
	struct cont_props	 props;
	struct pl_obj_shard     *shard;
	uint32_t                 shard_nr;
	int			 rc = 0;

	/** We should have filtered it if it isn't EC */
	rc = dsc_obj_id2oc_attr(entry->ie_oid.id_pub, &info->api_props, &oca);
	D_ASSERT(rc == 0 && daos_oclass_is_ec(&oca));
	agg_reset_entry(&agg_param->ap_agg_entry, entry, &oca);
	map = pl_map_find(agg_param->ap_pool_info.api_pool_uuid, entry->ie_oid.id_pub);
	if (map == NULL) {
		D_ERROR("Failed to find pool map to check leader for "DF_UOID"\n",
			DP_UOID(entry->ie_oid));
		D_GOTO(out, rc = -DER_INVAL);
	}

	props = dc_cont_hdl2props(info->api_cont_hdl);
	md.omd_id = entry->ie_oid.id_pub;
	md.omd_grp_spec = entry->ie_oid.id_shard / daos_oclass_grp_size(&oca);
	md.omd_flags    = PL_FL_GRP_SPEC;
	md.omd_ver = agg_param->ap_pool_info.api_pool->sp_map_version;
	md.omd_fdom_lvl = props.dcp_redun_lvl;
	md.omd_pdom_lvl = props.dcp_perf_domain;
	md.omd_pda = props.dcp_ec_pda;
	shard_nr        = daos_oclass_grp_size(&oca) * daos_obj_id2grp_nr(md.omd_id);
	agg_param->ap_credits += min(512, roundup(shard_nr, 32) / 32);
	rc = pl_obj_place(map, agg_entry->ae_oid.id_layout_ver, &md, DAOS_OO_RO, NULL,
			  &agg_entry->ae_obj_layout);
	if (rc != 0)
		goto out;

	/*
	 * Skip a stale shard, i.e. not placed on this target:
	 * - during reintegration, peer updates still go to the old shard, newer than the reclaim
	 *   epoch, so reclaim leaves them;
	 * - the leader never aggregates the old shard, so its replicas are found unaggregated in
	 *   every round and keep ap_min_unagg_eph, i.e. the EC aggregation epoch, below them.
	 */
	shard = pl_obj_get_shard(agg_entry->ae_obj_layout, entry->ie_oid.id_shard);
	if (shard->po_target == -1 || shard->po_shard != entry->ie_oid.id_shard ||
	    shard->po_rank != dss_self_rank() ||
	    shard->po_index != dss_get_module_info()->dmi_tgt_id) {
		D_DEBUG(DB_EPC, "Skip oid:" DF_UOID " stale shard not in layout\n",
			DP_UOID(entry->ie_oid));
		*acts |= VOS_ITER_CB_SKIP;
	}

out:
	if (map != NULL)
		pl_map_decref(map);

	return rc;
}

/* Call-back function for full VOS iteration outer iterator.
*/
static int
agg_iterate_pre_cb(daos_handle_t ih, vos_iter_entry_t *entry,
		   vos_iter_type_t type, vos_iter_param_t *param,
		   void *cb_arg, unsigned int *acts)
{
	struct ec_agg_param	*agg_param = (struct ec_agg_param *)cb_arg;
	struct ec_agg_entry	*agg_entry = &agg_param->ap_agg_entry;
	int			 rc = 0;

	D_ASSERT(agg_param->ap_initialized);

	/* If rebuild started, abort it to save conflict window with rebuild
	 * (see obj_inflight_io_check()).
	 */
	if (ds_pool_is_rebuilding(agg_param->ap_pool_info.api_pool)) {
		rc = -DER_OP_CANCELED;
		DL_INFO(rc, DF_CONT " abort as rebuild started, sp_rebuilding %d.",
			DP_CONT(agg_param->ap_pool_info.api_pool_uuid,
				agg_param->ap_pool_info.api_cont_uuid),
			atomic_load(&agg_param->ap_pool_info.api_pool->sp_rebuilding));
		return rc;
	}

	switch (type) {
	case VOS_ITER_OBJ:
		agg_param->ap_epr = param->ip_epr;
		rc = ec_agg_object(ih, entry, agg_param, acts);
		break;
	case VOS_ITER_DKEY:
		rc = agg_dkey(ih, entry, agg_param, agg_entry, acts);
		break;
	case VOS_ITER_AKEY:
		rc = agg_akey(ih, entry, agg_entry, acts);
		break;
	case VOS_ITER_RECX:
		rc = agg_data_extent(agg_param, entry, agg_entry, acts);
		break;
	default:
		/* Verify that single values are always skipped */
		D_ASSERT(0);
		break;
	}

	if (rc < 0) {
		DL_ERROR(rc, DF_UUID " EC aggregation (rebuilding %d) failed",
			 DP_UUID(agg_param->ap_pool_info.api_pool->sp_uuid),
			 atomic_load(&agg_param->ap_pool_info.api_pool->sp_rebuilding));
		return rc;
	}

	agg_param->ap_credits += EC_AGG_SCAN_CREDITS;
	if (agg_param->ap_credits > agg_param->ap_credits_max) {
		agg_param->ap_credits = 0;
		D_DEBUG(DB_EPC, "EC aggregation yield type %d. acts %u\n",
			type, *acts);
		if (ec_aggregate_yield(agg_param)) {
			D_DEBUG(DB_EPC, "EC aggregation quit\n");
			*acts |= VOS_ITER_CB_EXIT;
		}
	}

	return rc;
}

/* Captures the IV values need for pool and container open. Runs in
 * system xstream.
 */
static	int
ec_agg_init_ult(void *arg)
{
	struct ec_agg_param	*agg_param = arg;
	struct ds_pool		*pool = agg_param->ap_pool_info.api_pool;
	struct daos_prop_entry	*entry = NULL;
	daos_prop_t		*prop = NULL;
	int			 rc;

	rc = ds_pool_iv_srv_hdl_fetch(pool, &agg_param->ap_pool_info.api_poh_uuid,
				      &agg_param->ap_pool_info.api_coh_uuid);
	if (rc)
		D_GOTO(out, rc);

	prop = daos_prop_alloc(0);
	if (prop == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	rc = ds_pool_iv_prop_fetch(pool, prop);
	if (rc) {
		D_ERROR("ds_pool_iv_prop_fetch failed: "DF_RC"\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_PO_SVC_LIST);
	D_ASSERT(entry != NULL);
	rc = d_rank_list_dup(&agg_param->ap_pool_info.api_svc_list,
			     (d_rank_list_t *)entry->dpe_val_ptr);
	if (rc)
		D_GOTO(out, rc);

out:
	if (prop)
		daos_prop_free(prop);

	D_DEBUG(DB_EPC, DF_UUID" get iv for agg: %d\n",
		DP_UUID(agg_param->ap_pool_info.api_cont_uuid), rc);

	return rc;
}

static void
ec_agg_param_fini(struct ds_cont_child *cont, struct ec_agg_param *agg_param)
{
	struct ec_agg_entry	*agg_entry = &agg_param->ap_agg_entry;

	if (daos_handle_is_valid(agg_param->ap_pool_info.api_cont_hdl))
		dsc_cont_close(agg_param->ap_pool_info.api_pool_hdl,
			       agg_param->ap_pool_info.api_cont_hdl);

	D_ASSERT(agg_entry->ae_sgl.sg_nr == AGG_IOV_CNT || agg_entry->ae_sgl.sg_nr == 0);
	d_sgl_fini(&agg_entry->ae_sgl, true);
	if (daos_handle_is_valid(agg_param->ap_pool_info.api_pool_hdl))
		dsc_pool_close(agg_param->ap_pool_info.api_pool_hdl);

	if (agg_param->ap_pool_info.api_svc_list)
		d_rank_list_free(agg_param->ap_pool_info.api_svc_list);

	memset(agg_param, 0, sizeof(*agg_param));
}

static int
ec_agg_param_init(struct ds_cont_child *cont, struct agg_param *param)
{
	struct ec_agg_param	*agg_param = param->ap_data;
	struct ec_agg_pool_info *info = &agg_param->ap_pool_info;
	int			rc;

	D_ASSERT(agg_param->ap_initialized == 0);
	uuid_copy(info->api_pool_uuid, cont->sc_pool->spc_uuid);
	uuid_copy(info->api_cont_uuid, cont->sc_uuid);
	info->api_pool = cont->sc_pool->spc_pool;

	agg_param->ap_cont              = cont;
	agg_param->ap_start_eph         = d_hlc_get();
	agg_param->ap_cont_handle	= cont->sc_hdl;
	agg_param->ap_yield_func	= agg_rate_ctl;
	agg_param->ap_yield_arg		= param;
	agg_param->ap_credits_max	= EC_AGG_ITERATION_MAX;
	D_INIT_LIST_HEAD(&agg_param->ap_agg_entry.ae_cur_stripe.as_dextents);

	rc = dss_ult_execute(ec_agg_init_ult, agg_param, NULL, NULL, DSS_XS_SYS, 0,
			     DSS_DEEP_STACK_SZ);
	if (rc != 0)
		D_GOTO(out, rc);

	rc = dsc_pool_open(info->api_pool_uuid,
			   info->api_poh_uuid, DAOS_PC_RW,
			   NULL, info->api_pool->sp_map,
			   info->api_svc_list, &info->api_pool_hdl);
	if (rc) {
		D_ERROR("dsc_pool_open failed: "DF_RC"\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	rc = dsc_cont_open(info->api_pool_hdl, info->api_cont_uuid,
			   info->api_coh_uuid, DAOS_COO_RW,
			   &info->api_cont_hdl);
	if (rc) {
		D_ERROR("dsc_cont_open failed: "DF_RC"\n", DP_RC(rc));
		D_GOTO(out, rc);
	}

	rc = dsc_cont_get_props(info->api_cont_hdl, &info->api_props);
	D_ASSERT(rc == 0);
out:
	if (rc) {
		D_DEBUG(DB_EPC, "aggregate param init failed: %d\n", rc);
		ec_agg_param_fini(cont, agg_param);
	} else {
		agg_param->ap_initialized = 1;
	}

	return rc;
}

/* Iterates entire VOS. Invokes nested iterator to recurse through trees
 * for all objects meeting the criteria: object is EC, and this target is
 * leader.
 */
static int
cont_ec_aggregate_cb(struct ds_cont_child *cont, daos_epoch_range_t *epr,
		     uint32_t flags, struct agg_param *agg_param)
{
	struct obj_pool_metrics  *opm;
	struct ec_agg_param	 *ec_agg_param = agg_param->ap_data;
	vos_iter_param_t	 iter_param = { 0 };
	struct vos_iter_anchors  anchors = { 0 };
	struct dtx_handle	*dth = NULL;
	struct dtx_share_peer	*dsp;
	struct dtx_id		 dti = { 0 };
	struct dtx_epoch	 epoch = { 0 };
	daos_unit_oid_t		 oid = { 0 };
	struct ec_agg_range      *range = &ec_agg_param->ap_range;
	daos_epoch_t              report;
	int			 blocks = 0;
	int			 rc = 0;

	/*
	 * Avoid calling into vos_aggregate() when aborting aggregation
	 * on ds_cont_child purging.
	 */
	D_ASSERT(cont->sc_ec_agg_req != NULL);
	if (dss_ult_exiting(cont->sc_ec_agg_req))
		return 1;

	if (!ec_agg_param->ap_initialized) {
		rc = ec_agg_param_init(cont, agg_param);
		if (rc)
			return rc;
	}

	if (!cont->sc_ec_agg_eph_valid) {
		D_DEBUG(DB_EPC, DF_CONT ": pause EC aggregation for sc_ec_agg_eph_boundary.\n",
			DP_CONT(cont->sc_pool->spc_uuid, cont->sc_uuid));
		return ec_agg_range_no_boundary(flags & VOS_AGG_FL_FORCE_SCAN);
	}

	if (cont->sc_ec_agg_eph == 0) {
		D_INFO(DF_CONT ": update cont->sc_ec_agg_eph to " DF_X64,
		       DP_CONT(cont->sc_pool->spc_uuid, cont->sc_uuid),
		       cont->sc_ec_agg_eph_boundary);
		cont->sc_ec_agg_eph = cont->sc_ec_agg_eph_boundary;
	}

	/* The timestamp which VOS stores for the writes which need aggregation is not used: it is
	 * not maintained for every write, and zero does not mean "nothing to aggregate".
	 */
	ec_agg_param->ap_min_unagg_eph = DAOS_EPOCH_MAX;
	switch (ec_agg_range_begin(range, epr, flags & VOS_AGG_FL_FORCE_SCAN, cont->sc_ec_agg_eph,
				   cont->sc_pool->spc_map_version, cont->sc_ec_nontx_timestamp,
				   cont->sc_ec_update_timestamp)) {
	case EC_AGG_RANGE_SKIP:
		D_DEBUG(DB_EPC,
			DF_CONT " range " DF_X64 "-" DF_X64 " does not continue " DF_X64 "\n",
			DP_CONT(cont->sc_pool_uuid, cont->sc_uuid), epr->epr_lo, epr->epr_hi,
			cont->sc_ec_agg_eph);
		return 0;
	case EC_AGG_RANGE_IDLE:
		D_DEBUG(DB_EPC, DF_CONT " skip EC agg " DF_U64 ">= " DF_U64 "\n",
			DP_CONT(cont->sc_pool_uuid, cont->sc_uuid), range->ar_filter_eph,
			cont->sc_ec_update_timestamp);
		goto update_hae;
	default:
		break;
	}

	iter_param.ip_hdl		= cont->sc_hdl;
	iter_param.ip_epr.epr_lo	= epr->epr_lo;
	iter_param.ip_epr.epr_hi	= epr->epr_hi;
	iter_param.ip_epc_expr		= VOS_IT_EPC_RR;
	iter_param.ip_flags = VOS_IT_RECX_VISIBLE | VOS_IT_FOR_AGG | VOS_IT_AGG_LAST_WRITE;
	iter_param.ip_recx.rx_idx	= 0ULL;
	iter_param.ip_recx.rx_nr	= ~PARITY_INDICATOR;
	iter_param.ip_filter_cb		= agg_filter;
	iter_param.ip_filter_arg	= ec_agg_param;

	agg_reset_entry(&ec_agg_param->ap_agg_entry, NULL, NULL);

retry:
	epoch.oe_value = epr->epr_hi;
	rc = dtx_begin(cont->sc_hdl, &dti, &epoch, 0, cont->sc_pool->spc_map_version, &oid,
		       NULL, 0, 0, NULL, &dth);
	if (rc != 0)
		goto update_hae;

	rc = vos_iterate_obj(&iter_param, &anchors, agg_iterate_pre_cb, agg_iterate_post_cb,
			     ec_agg_param, dth);
	if (rc == -DER_INPROGRESS && !d_list_empty(&dth->dth_share_tbd_list)) {
		uint64_t	now = daos_gettime_coarse();

		/* Report warning per each 10 seconds to avoid log flood. */
		if (now - cont->sc_ec_agg_busy_ts > 10) {
			while ((dsp = d_list_pop_entry(&dth->dth_share_tbd_list,
						       struct dtx_share_peer, dsp_link)) != NULL) {
				D_WARN(DF_CONT ": EC aggregate hit non-committed DTX " DF_DTI "\n",
				       DP_CONT(cont->sc_pool->spc_uuid, cont->sc_uuid),
				       DP_DTI(&dsp->dsp_xid));
				dtx_dsp_free(dsp);
			}

			cont->sc_ec_agg_busy_ts = now;
		}
	}

	dtx_end(dth, cont, rc);

	/* Post_cb may not being executed in some cases */
	agg_clear_extents(&ec_agg_param->ap_agg_entry);
	agg_reset_entry(&ec_agg_param->ap_agg_entry, NULL, NULL);

	if (rc == -DER_BUSY && !ds_pool_is_rebuilding(cont->sc_pool->spc_pool)) {
		/** Hit an object conflict VOS aggregation or discard.   Rather than exiting, let's
		 * yield and try again.
		 */
		opm = cont->sc_pool->spc_metrics[DAOS_OBJ_MODULE];
		d_tm_inc_counter(opm->opm_ec_agg_blocked, 1);
		blocks++;
		/** Warn once if it goes over 20 times */
		D_CDEBUG(blocks == 20, DLOG_WARN, DB_EPC,
			 "EC agg hit conflict with VOS agg or discard (nr=%d), retrying...\n",
			 blocks);
		ec_aggregate_yield(ec_agg_param);
		goto retry;
	}

update_hae:
	/* clear the flag before next turn's cont_aggregate_runnable(), to save conflict
	 * window with rebuild (see obj_inflight_io_check()).
	 */
	if (ds_pool_is_rebuilding(cont->sc_pool->spc_pool))
		cont->sc_ec_agg_active = 0;

	if (rc == 0) {
		/* If pool map updated during this round of aggregation, the sc_ec_agg_eph
		 * possibly be reset by ds_cont_child_reset_ec_agg_eph_all().
		 * For that case should not bump local sc_ec_agg_eph and rescan from the reset
		 * value (sc_ec_agg_eph_boundary): end the round, the next one selects its ranges
		 * by the new epoch.
		 */
		rc =
		    ec_agg_range_end(range, cont->sc_pool->spc_map_version,
				     ec_agg_param->ap_min_unagg_eph, &cont->sc_ec_agg_eph, &report);
		if (rc == EC_AGG_RANGE_VOID) {
			D_INFO(
			    DF_CONT " sc_ec_agg_eph " DF_X64 " -> " DF_X64 ", map version %u -> %u,"
				    " don't bump EC aggregation epoch",
			    DP_CONT(cont->sc_pool_uuid, cont->sc_uuid), range->ar_agg_eph,
			    cont->sc_ec_agg_eph, range->ar_map_ver, cont->sc_pool->spc_map_version);
			return rc;
		}

		if (!cont->sc_stopping && cont->sc_query_ec_agg_eph) {
			uint64_t orig, cur;

			orig = d_hlc2sec(*cont->sc_query_ec_agg_eph);
			cur  = d_hlc2sec(report);
			/* a forced scan reports its ranges one by one, from the snapshots */
			if (orig && cur > orig && (cur - orig) >= 600 &&
			    !(flags & VOS_AGG_FL_FORCE_SCAN))
				D_WARN(DF_CONT" Sluggish EC boundary bumping: "
				       ""DF_U64" -> "DF_U64", gap:"DF_U64"\n",
				       DP_CONT(cont->sc_pool_uuid, cont->sc_uuid),
				       orig, cur, cur - orig);

			*cont->sc_query_ec_agg_eph = report;
		}
	}

	return rc;
}

void
ds_obj_ec_aggregate(void *arg)
{
	struct ds_cont_child	*cont = arg;
	struct ec_agg_param	agg_param = { 0 };
	struct agg_param	param = { 0 };
	int			rc;

	D_DEBUG(DB_EPC, "start EC aggregation "DF_UUID"\n",
		DP_UUID(cont->sc_uuid));
	param.ap_data = &agg_param;
	param.ap_cont = cont;
	rc = ec_agg_param_init(cont, &param);
	if (rc) {
		/* To make sure the EC aggregation can be run on this xstream, let's do not exit
		 * here, and in cont_ec_aggregate_cb(), it will keep retrying parameter init.
		 */
		DL_CDEBUG(rc == -DER_NOTLEADER, DB_EPC, DLOG_ERR, rc,
			  DF_UUID " EC aggregation failed", DP_UUID(cont->sc_uuid));
	}

	cont_aggregate_interval(cont, cont_ec_aggregate_cb, &param);

	ec_agg_param_fini(cont, &agg_param);
}
