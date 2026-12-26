/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#define D_LOGFAC	DD_FAC(chk)

#include <abt.h>
#include <cart/api.h>
#include <daos/btree.h>
#include <daos/btree_class.h>
#include <daos_srv/daos_chk.h>
#include <daos_srv/iv.h>
#include <daos_srv/daos_mgmt_srv.h>

#include "chk.pb-c.h"
#include "chk_internal.h"

struct chk_pool_bundle {
	d_list_t             *cpb_head;
	uuid_t                cpb_uuid;
	uint32_t             *cpb_shard_nr;
	d_rank_t              cpb_rank;
	uint32_t              cpb_status;
	struct chk_instance  *cpb_ins;
	/* Pointer to the pool bookmark. */
	struct chk_bookmark  *cpb_bk;
	void                 *cpb_data;
	chk_pool_free_data_t  cpb_free_cb;
	chk_pool_renew_data_t cpb_renew_cb;
};

/* Do not adjust the members' order. */
static const int chk_pool_status_order[] = {
    [CHK__CHECK_POOL_STATUS__CPS_UNCHECKED] = 0,  [CHK__CHECK_POOL_STATUS__CPS_CHECKED] = 1,
    [CHK__CHECK_POOL_STATUS__CPS_IMPLICATED] = 2, [CHK__CHECK_POOL_STATUS__CPS_PAUSED] = 3,
    [CHK__CHECK_POOL_STATUS__CPS_STOPPED] = 4,    [CHK__CHECK_POOL_STATUS__CPS_FAILED] = 5,
    [CHK__CHECK_POOL_STATUS__CPS_CHECKING] = 6,   [CHK__CHECK_POOL_STATUS__CPS_PENDING] = 7,
};

static int
chk_pool_hkey_size(void)
{
	return sizeof(uuid_t);
}

static void
chk_pool_hkey_gen(struct btr_instance *tins, d_iov_t *key_iov, void *hkey)
{
	D_ASSERT(key_iov->iov_len == sizeof(uuid_t));

	memcpy(hkey, key_iov->iov_buf, key_iov->iov_len);
}

static int
chk_pool_alloc(struct btr_instance *tins, d_iov_t *key_iov, d_iov_t *val_iov,
	       struct btr_record *rec, d_iov_t *val_out)
{
	struct chk_pool_bundle	*cpb = val_iov->iov_buf;
	struct chk_pool_rec	*cpr = NULL;
	struct chk_pool_shard	*cps = NULL;
	int			 rc = 0;

	D_ASSERT(cpb != NULL);

	D_ALLOC_PTR(cpr);
	if (cpr == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	if (cpb->cpb_data != NULL) {
		D_ALLOC_PTR(cps);
		if (cps == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
	}

	rc = ABT_mutex_create(&cpr->cpr_mutex);
	if (rc != 0)
		D_GOTO(out, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&cpr->cpr_cond);
	if (rc != 0)
		D_GOTO(out, rc = dss_abterr2der(rc));

	D_INIT_LIST_HEAD(&cpr->cpr_shutdown_link);
	D_INIT_LIST_HEAD(&cpr->cpr_shard_list);
	D_INIT_LIST_HEAD(&cpr->cpr_pending_list);
	D_INIT_LIST_HEAD(&cpr->cpr_ult_list);
	cpr->cpr_refs = 1;
	uuid_copy(cpr->cpr_uuid, cpb->cpb_uuid);
	cpr->cpr_thread = ABT_THREAD_NULL;
	if (cpb->cpb_bk != NULL)
		memcpy(&cpr->cpr_bk, cpb->cpb_bk, sizeof(cpr->cpr_bk));
	cpr->cpr_ins          = cpb->cpb_ins;
	cpr->cpr_query_status = cpb->cpb_status;

	rec->rec_off = umem_ptr2off(&tins->ti_umm, cpr);
	d_list_add_tail(&cpr->cpr_link, cpb->cpb_head);

	if (cps != NULL) {
		cps->cps_rank    = cpb->cpb_rank;
		cps->cps_status  = cpb->cpb_status;
		cps->cps_data    = cpb->cpb_data;
		cps->cps_free_cb = cpb->cpb_free_cb;

		d_list_add_tail(&cps->cps_link, &cpr->cpr_shard_list);
		cpr->cpr_shard_nr++;
		if (cpb->cpb_shard_nr != NULL)
			(*cpb->cpb_shard_nr)++;
	}

	cpr->cpr_ps_leader = CRT_NO_RANK;
	cpr->cpr_rank_hdl  = DAOS_HDL_INVAL;
	D_INIT_LIST_HEAD(&cpr->cpr_rank_list);

	d_iov_set(val_out, cpr, sizeof(*cpr));

out:
	if (rc != 0 && cpr != NULL) {
		if (cpr->cpr_mutex != ABT_MUTEX_NULL)
			ABT_mutex_free(&cpr->cpr_mutex);
		if (cpr->cpr_cond != ABT_COND_NULL)
			ABT_cond_free(&cpr->cpr_cond);
		D_FREE(cps);
		D_FREE(cpr);
	}

	return rc;
}

static int
chk_pool_free(struct btr_instance *tins, struct btr_record *rec, void *args)
{
	struct chk_pool_rec	*cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	d_iov_t			*val_iov = args;

	rec->rec_off = UMOFF_NULL;
	if (val_iov != 0)
		d_iov_set(val_iov, cpr, sizeof(*cpr));
	else
		chk_pool_put(cpr);

	return 0;
}

static int
chk_pool_fetch(struct btr_instance *tins, struct btr_record *rec,
	       d_iov_t *key_iov, d_iov_t *val_iov)
{
	struct chk_pool_rec	*cpr;

	D_ASSERT(val_iov != NULL);

	cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	d_iov_set(val_iov, cpr, sizeof(*cpr));

	return 0;
}

static int
chk_pool_update(struct btr_instance *tins, struct btr_record *rec,
		d_iov_t *key, d_iov_t *val, d_iov_t *val_out)
{
	struct chk_pool_bundle	*cpb = val->iov_buf;
	struct chk_pool_rec	*cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	struct chk_pool_shard	*cps;
	int			 rc = 0;

	D_ASSERT(cpb != NULL);
	D_ASSERT(cpb->cpb_data != NULL);

	D_ALLOC_PTR(cps);
	if (cps == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	cps->cps_rank    = cpb->cpb_rank;
	cps->cps_status  = cpb->cpb_status;
	cps->cps_data    = cpb->cpb_data;
	cps->cps_free_cb = cpb->cpb_free_cb;

	/*
	 * It is expected that control plane can scan every pool shard's check status one by one
	 * in the check query result and get the summary about the pool check status to be shown
	 * to the user. Before control plane can support that, temporarily merge the status from
	 * other pool shards and return it via leader information - that is always the first one
	 * in check query result.
	 */
	if (chk_pool_status_order[cpr->cpr_query_status] < chk_pool_status_order[cpb->cpb_status])
		cpr->cpr_query_status = cpb->cpb_status;

	/* For query case, the first shard is always fake one for leader information. */
	if (cpb->cpb_rank == CHK_LEADER_RANK) {
		if (cps->cps_status != cpr->cpr_query_status && cpb->cpb_renew_cb != NULL)
			cpb->cpb_renew_cb(cpb->cpb_data, cpr->cpr_query_status);
		d_list_add(&cps->cps_link, &cpr->cpr_shard_list);
	} else {
		d_list_add_tail(&cps->cps_link, &cpr->cpr_shard_list);
	}

	cpr->cpr_shard_nr++;
	if (cpb->cpb_shard_nr != NULL)
		(*cpb->cpb_shard_nr)++;

	d_iov_set(val_out, cpr, sizeof(*cpr));

out:
	return rc;
}

btr_ops_t chk_pool_ops = {
	.to_hkey_size	= chk_pool_hkey_size,
	.to_hkey_gen	= chk_pool_hkey_gen,
	.to_rec_alloc	= chk_pool_alloc,
	.to_rec_free	= chk_pool_free,
	.to_rec_fetch	= chk_pool_fetch,
	.to_rec_update  = chk_pool_update,
};

struct chk_pending_bundle {
	struct chk_instance *cpb_ins;
	d_list_t            *cpb_pool_head;
	uuid_t               cpb_uuid;
	d_rank_t             cpb_rank;
	uint32_t             cpb_class;
	uint64_t             cpb_seq;
	uint32_t             cpb_option_nr;
	uint32_t            *cpb_options;
};

static int
chk_pending_hkey_size(void)
{
	return sizeof(uint64_t);
}

static void
chk_pending_hkey_gen(struct btr_instance *tins, d_iov_t *key_iov, void *hkey)
{
	D_ASSERT(key_iov->iov_len == sizeof(uint64_t));

	memcpy(hkey, key_iov->iov_buf, key_iov->iov_len);
}

static int
chk_pending_alloc(struct btr_instance *tins, d_iov_t *key_iov, d_iov_t *val_iov,
		  struct btr_record *rec, d_iov_t *val_out)
{
	struct chk_pending_bundle	*cpb = val_iov->iov_buf;
	struct chk_pending_rec		*cpr = NULL;
	int				 rc = 0;
	int                              i;

	D_ASSERT(cpb != NULL);
	D_ASSERT(val_out != NULL);

	D_ALLOC_PTR(cpr);
	if (cpr == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	rc = ABT_mutex_create(&cpr->cpr_mutex);
	if (rc != 0)
		D_GOTO(out, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&cpr->cpr_cond);
	if (rc != 0)
		D_GOTO(out, rc = dss_abterr2der(rc));

	uuid_copy(cpr->cpr_uuid, cpb->cpb_uuid);
	cpr->cpr_seq = cpb->cpb_seq;
	cpr->cpr_rank = cpb->cpb_rank;
	cpr->cpr_class = cpb->cpb_class;
	cpr->cpr_action = CHK__CHECK_INCONSIST_ACTION__CIA_INTERACT;

	D_ASSERTF(cpb->cpb_option_nr <= CHK_INTERACT_OPTION_MAX, "Too many options: %u > %u(max)\n",
		  cpb->cpb_option_nr, CHK_INTERACT_OPTION_MAX);
	cpr->cpr_option_nr = cpb->cpb_option_nr;

	for (i = 0; i < cpb->cpb_option_nr; i++)
		cpr->cpr_options[i] = cpb->cpb_options[i];

	d_list_add_tail(&cpr->cpr_ins_link, &cpb->cpb_ins->ci_pending_list);

	rec->rec_off = umem_ptr2off(&tins->ti_umm, cpr);
	d_list_add_tail(&cpr->cpr_pool_link, cpb->cpb_pool_head);

	d_iov_set(val_out, cpr, sizeof(*cpr));

out:
	if (rc != 0) {
		if (cpr != NULL) {
			if (cpr->cpr_mutex != ABT_MUTEX_NULL)
				ABT_mutex_free(&cpr->cpr_mutex);
			if (cpr->cpr_cond != ABT_COND_NULL)
				ABT_cond_free(&cpr->cpr_cond);
			D_FREE(cpr);
		}
	}

	return rc;
}

static int
chk_pending_free(struct btr_instance *tins, struct btr_record *rec, void *args)
{
	struct chk_pending_rec	*cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	d_iov_t			*val_iov = args;

	rec->rec_off = UMOFF_NULL;
	d_list_del_init(&cpr->cpr_pool_link);
	d_list_del_init(&cpr->cpr_ins_link);

	if (val_iov != NULL) {
		d_iov_set(val_iov, cpr, sizeof(*cpr));
	} else {
		ABT_mutex_lock(cpr->cpr_mutex);
		if (cpr->cpr_busy) {
			cpr->cpr_exiting = 1;
			ABT_cond_broadcast(cpr->cpr_cond);
			ABT_mutex_unlock(cpr->cpr_mutex);
		} else {
			ABT_mutex_unlock(cpr->cpr_mutex);
			chk_pending_destroy(NULL, cpr);
		}
	}

	return 0;
}

static int
chk_pending_fetch(struct btr_instance *tins, struct btr_record *rec,
		  d_iov_t *key_iov, d_iov_t *val_iov)
{
	struct chk_pending_rec	*cpr;

	D_ASSERT(val_iov != NULL);

	cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	d_iov_set(val_iov, cpr, sizeof(*cpr));

	return 0;
}

static int
chk_pending_update(struct btr_instance *tins, struct btr_record *rec,
		   d_iov_t *key, d_iov_t *val, d_iov_t *val_out)
{
	struct chk_pending_rec	*cpr = umem_off2ptr(&tins->ti_umm, rec->rec_off);

	D_WARN("The interaction for pool "DF_UUIDF" with inconsistency %u hit sequence conflict "
	       DF_X64", need retry\n", DP_UUID(cpr->cpr_uuid), cpr->cpr_class, cpr->cpr_seq);

	return -DER_AGAIN;
}

btr_ops_t chk_pending_ops = {
	.to_hkey_size	= chk_pending_hkey_size,
	.to_hkey_gen	= chk_pending_hkey_gen,
	.to_rec_alloc	= chk_pending_alloc,
	.to_rec_free	= chk_pending_free,
	.to_rec_fetch	= chk_pending_fetch,
	.to_rec_update  = chk_pending_update,
};

static int
chk_rank_hkey_size(void)
{
	return sizeof(d_rank_t);
}

static void
chk_rank_hkey_gen(struct btr_instance *tins, d_iov_t *key_iov, void *hkey)
{
	D_ASSERT(key_iov->iov_len == sizeof(d_rank_t));

	memcpy(hkey, key_iov->iov_buf, key_iov->iov_len);
}

static void
chk_rank_set_done(struct chk_rank_rec *crr, struct chk_rank_bundle *crb)
{
	bool *done;
	int  *result;

	switch (crb->crb_flag) {
	case CRBF_DTX_RESYNC:
		done   = &crr->crr_dtx_resync_done;
		result = &crr->crr_dtx_resync_result;
		break;
	case CRBF_DTX_CLEANUP:
		done   = &crr->crr_dtx_cleanup_done;
		result = &crr->crr_dtx_cleanup_result;
		break;
	case CRBF_DATA_VERIFY:
		done   = &crr->crr_data_verify_done;
		result = &crr->crr_data_verify_result;
		break;
	default:
		return;
	}

	if (!*done) {
		D_ASSERT(crb->crb_cnt != NULL);

		*done   = true;
		*result = crb->crb_result;
		(*crb->crb_cnt)++;
	}
}

static int
chk_rank_alloc(struct btr_instance *tins, d_iov_t *key_iov, d_iov_t *val_iov,
	       struct btr_record *rec, d_iov_t *val_out)
{
	struct chk_rank_rec    *crr;
	struct chk_rank_bundle *crb = val_iov->iov_buf;
	int                     rc  = 0;

	D_ASSERT(crb != NULL);

	D_ALLOC_PTR(crr);
	if (crr == NULL) {
		rc = -DER_NOMEM;
	} else {
		crr->crr_rank  = crb->crb_rank;
		crr->crr_phase = crb->crb_phase;

		chk_rank_set_done(crr, crb);

		rec->rec_off = umem_ptr2off(&tins->ti_umm, crr);
		d_list_add_tail(&crr->crr_link, crb->crb_list);
	}

	return rc;
}

static int
chk_rank_free(struct btr_instance *tins, struct btr_record *rec, void *args)
{
	d_iov_t             *val_iov = args;
	struct chk_rank_rec *crr;

	crr = (struct chk_rank_rec *)umem_off2ptr(&tins->ti_umm, rec->rec_off);

	rec->rec_off = UMOFF_NULL;
	d_list_del_init(&crr->crr_link);

	if (val_iov != NULL)
		d_iov_set(val_iov, crr, sizeof(*crr));
	else
		D_FREE(crr);

	return 0;
}

static int
chk_rank_fetch(struct btr_instance *tins, struct btr_record *rec, d_iov_t *key_iov,
	       d_iov_t *val_iov)
{
	struct chk_rank_rec *crr;

	D_ASSERT(val_iov != NULL);

	crr = umem_off2ptr(&tins->ti_umm, rec->rec_off);
	d_iov_set(val_iov, crr, sizeof(*crr));

	return 0;
}

static int
chk_rank_update(struct btr_instance *tins, struct btr_record *rec, d_iov_t *key, d_iov_t *val,
		d_iov_t *val_out)
{
	struct chk_rank_bundle *crb = val->iov_buf;
	struct chk_rank_rec    *crr;

	crr = (struct chk_rank_rec *)umem_off2ptr(&tins->ti_umm, rec->rec_off);

	if (crr->crr_phase < crb->crb_phase)
		crr->crr_phase = crb->crb_phase;

	chk_rank_set_done(crr, crb);

	return 0;
}

btr_ops_t chk_rank_ops = {
    .to_hkey_size  = chk_rank_hkey_size,
    .to_hkey_gen   = chk_rank_hkey_gen,
    .to_rec_alloc  = chk_rank_alloc,
    .to_rec_free   = chk_rank_free,
    .to_rec_fetch  = chk_rank_fetch,
    .to_rec_update = chk_rank_update,
};

void
chk_ranks_dump(uint32_t rank_nr, d_rank_t *ranks)
{
	char	 buf[80];
	char	*ptr = buf;
	int	 rc;
	int	 i;

	if (unlikely(rank_nr == 0))
		return;

	D_INFO("Ranks List:\n");

	while (rank_nr >= 8) {
		D_INFO("%8u%8u%8u%8u%8u%8u%8u%8u\n", ranks[0], ranks[1], ranks[2], ranks[3],
		       ranks[4], ranks[5], ranks[6], ranks[7]);
		rank_nr -= 8;
		ranks += 8;
	}

	if (rank_nr > 0) {
		for (i = 0; i < rank_nr; i++) {
			rc = snprintf(ptr, 79 - 8 * i, "%8u", ranks[i]);
			D_ASSERT(rc > 0);
			ptr += rc;
		}

		D_INFO("%s\n", buf);
	}
}

void
chk_pools_dump(d_list_t *head, int pool_nr, uuid_t pools[])
{
	struct chk_pool_rec	*cpr;
	int			 i = 0;

	if (head != NULL && !d_list_empty(head)) {
		D_INFO("Pools List:\n");
		d_list_for_each_entry(cpr, head, cpr_link) {
			if (cpr->cpr_for_orphan)
				D_INFO(DF_UUIDF" (for orphan/dangling)\n", DP_UUID(cpr->cpr_uuid));
			else
				D_INFO(DF_UUIDF"\n", DP_UUID(cpr->cpr_uuid));
		}
	} else if (pool_nr > 0) {
		D_INFO("Pools List:\n");
		do {
			D_INFO(DF_UUIDF"\n", DP_UUID(pools[i++]));
		} while (i < pool_nr);
	} else {
		D_INFO("Pools List: all\n");
	}
}

void
chk_pool_put(struct chk_pool_rec *cpr)
{
	struct chk_pool_shard *cps;
	int                    i;

	/* NOTE: Before being destroyed, keep it in the list. */
	D_ASSERT(!d_list_empty(&cpr->cpr_link));

	D_DEBUG(DB_TRACE, "Put ref on pool rec %p for " DF_UUIDF ", ref %d\n", cpr,
		DP_UUID(cpr->cpr_uuid), cpr->cpr_refs);

	if (--(cpr->cpr_refs) == 0) {
		d_list_del(&cpr->cpr_link);
		D_ASSERT(cpr->cpr_thread == ABT_THREAD_NULL);
		D_ASSERT(d_list_empty(&cpr->cpr_pending_list));
		D_ASSERT(d_list_empty(&cpr->cpr_shutdown_link));
		D_ASSERT(d_list_empty(&cpr->cpr_ult_list));

		while ((cps = d_list_pop_entry(&cpr->cpr_shard_list, struct chk_pool_shard,
					       cps_link)) != NULL) {
			if (cps->cps_free_cb != NULL)
				cps->cps_free_cb(cps->cps_data);
			else
				D_FREE(cps->cps_data);
			D_FREE(cps);
		}
		D_FREE(cpr->cpr_clues.pcs_array);

		chk_destroy_tree(&cpr->cpr_rank_hdl, &cpr->cpr_rank_btr);
		D_ASSERT(d_list_empty(&cpr->cpr_rank_list));

		if (cpr->cpr_mutex != ABT_MUTEX_NULL)
			ABT_mutex_free(&cpr->cpr_mutex);
		if (cpr->cpr_cond != ABT_COND_NULL)
			ABT_cond_free(&cpr->cpr_cond);

		if (!cpr->cpr_ins->ci_is_leader && cpr->cpr_mbs != NULL) {
			for (i = 0; i < cpr->cpr_shard_nr; i++)
				D_FREE(cpr->cpr_mbs[i].cpm_tgt_status);
		}

		D_DEBUG(DB_TRACE, "Destroy pool rec %p for " DF_UUIDF "\n", cpr,
			DP_UUID(cpr->cpr_uuid));

		D_FREE(cpr->cpr_mbs);
		D_FREE(cpr->cpr_label);
		D_FREE(cpr);
	}
}

void
chk_pool_remove_nowait(struct chk_pool_rec *cpr)
{
	d_iov_t		kiov;
	int		rc;

	cpr->cpr_skip = 1;
	d_iov_set(&kiov, cpr->cpr_uuid, sizeof(uuid_t));
	rc = dbtree_delete(cpr->cpr_ins->ci_pool_hdl, BTR_PROBE_EQ, &kiov, NULL);
	if (rc != 0 && rc != -DER_NONEXIST && rc != -DER_NO_HDL)
		D_WARN("Failed to delete pool record: "DF_RC"\n", DP_RC(rc));
}

int
chk_pool_restart_svc(struct chk_pool_rec *cpr)
{
	int	rc = 0;

	/* Stop the pool, then restart it with full pool service. */

	ABT_mutex_lock(cpr->cpr_mutex);
	if (!cpr->cpr_start_post) {
		if (cpr->cpr_started)
			chk_pool_shutdown(cpr, true);

		rc = ds_pool_start_after_check(cpr->cpr_uuid, cpr->cpr_immutable);
		if (rc != 0) {
			D_WARN("Cannot start full PS for "DF_UUIDF" after CR check: "DF_RC"\n",
			       DP_UUID(cpr->cpr_uuid), DP_RC(rc));
		} else {
			cpr->cpr_started = 1;
			cpr->cpr_start_post = 1;
		}
	}
	ABT_mutex_unlock(cpr->cpr_mutex);

	return rc;
}

static void
chk_pool_wait(struct chk_pool_rec *cpr)
{
	struct chk_instance    *ins = cpr->cpr_ins;
	struct chk_pending_rec *pending;

	D_ASSERT(cpr->cpr_refs > 0);
	/*
	 * The caller chk_pool_stop_one() must firstly delete the cpr from the pool
	 * tree, then stop it here. So chk_pool_wait() will not be called repeatedly.
	 */
	D_ASSERT(cpr->cpr_stop == 0);

	ABT_mutex_lock(cpr->cpr_mutex);
	if (cpr->cpr_thread != ABT_THREAD_NULL) {
		cpr->cpr_stop = 1;
		ABT_cond_broadcast(cpr->cpr_cond);
		ABT_mutex_unlock(cpr->cpr_mutex);

		/* Cleanup all pending records belong to this pool. */
		ABT_rwlock_wrlock(ins->ci_abt_lock);
		while ((pending = d_list_pop_entry(&cpr->cpr_pending_list, struct chk_pending_rec,
						   cpr_pool_link)) != NULL)
			chk_pending_wakeup(ins, pending);
		ABT_rwlock_unlock(ins->ci_abt_lock);

		/* Wait for related pool ULT to exit. */
		ABT_thread_free(&cpr->cpr_thread);
	} else {
		ABT_mutex_unlock(cpr->cpr_mutex);
	}
}

void
chk_pool_stop_one(struct chk_instance *ins, uuid_t uuid, uint32_t status, uint32_t phase, int *ret)
{
	struct chk_bookmark	*cbk;
	struct chk_pool_rec	*cpr;
	d_iov_t			 kiov;
	d_iov_t			 riov;
	char			 uuid_str[DAOS_UUID_STR_SIZE];
	int			 rc = 0;

	/*
	 * Remove the pool record from the tree firstly, that will cause related scan ULT
	 * for such pool to exit, and then can update the pool's bookmark without race.
	 */

	d_iov_set(&riov, NULL, 0);
	d_iov_set(&kiov, uuid, sizeof(uuid_t));
	rc = dbtree_delete(ins->ci_pool_hdl, BTR_PROBE_EQ, &kiov, &riov);
	if (rc != 0) {
		if (rc == -DER_NONEXIST || rc == -DER_NO_HDL)
			rc = 0;
		else
			D_ERROR("%s on rank %u failed to delete pool record "
				DF_UUIDF" with status %u, phase %u: "DF_RC"\n",
				ins->ci_is_leader ? "leader" : "engine", dss_self_rank(),
				DP_UUID(uuid), status, phase, DP_RC(rc));
	} else {
		cpr = (struct chk_pool_rec *)riov.iov_buf;
		cbk = &cpr->cpr_bk;

		chk_pool_wait(cpr);

		if (chk_pool_check_in_progress(cbk->cb_pool_status) &&
		    !DAOS_FAIL_CHECK(DAOS_CHK_ENGINE_DEATH)) {
			if (phase != CHK_INVAL_PHASE && phase > cbk->cb_phase)
				cbk->cb_phase = phase;
			cbk->cb_pool_status = status;
			if (status == CHK__CHECK_POOL_STATUS__CPS_STOPPED)
				ins->ci_pool_stopped = 1;
			cbk->cb_time.ct_stop_time = time(NULL);
			chk_uuid_unparse(ins, uuid, uuid_str);
			rc = chk_bk_update_pool(cbk, uuid_str);
		}

		if (!ins->ci_is_leader &&
		    (cpr->cpr_bk.cb_pool_status != CHK__CHECK_POOL_STATUS__CPS_CHECKED ||
		     cpr->cpr_not_export_ps || DAOS_FAIL_CHECK(DAOS_CHK_ENGINE_DEATH)))
			chk_pool_shutdown(cpr, false);

		/* Drop the reference that is held when create in chk_pool_alloc(). */
		chk_pool_put(cpr);
	}

	if (ret != NULL && *ret == 0)
		*ret = rc;
}

void
chk_pool_stop_all(struct chk_instance *ins, uint32_t status, int *ret)
{
	struct chk_pool_rec	*cpr;
	struct chk_pool_rec	*tmp;

	/*
	 * Hold reference on each before stop one to guarantee that the next
	 * 'tmp' will not be unlinked from the list during stop current cpr.
	 */
	d_list_for_each_entry(cpr, &ins->ci_pool_list, cpr_link)
		chk_pool_get(cpr);

	d_list_for_each_entry_safe(cpr, tmp, &ins->ci_pool_list, cpr_link) {
		chk_pool_stop_one(ins, cpr->cpr_uuid, status, CHK_INVAL_PHASE, ret);
		chk_pool_put(cpr);
	}
}

int
chk_pools_pause_cb(struct sys_db *db, char *table, d_iov_t *key, void *args, unsigned *acts)
{
	struct chk_traverse_pools_args	*ctpa = args;
	char				*uuid_str = key->iov_buf;
	struct chk_bookmark		 cbk;
	int				 rc = 0;

	if (!chk_is_valid_uuid_iov(ctpa->ctpa_ins, key))
		D_GOTO(out, rc = 0);

	rc = chk_bk_fetch_pool(&cbk, uuid_str);
	if (rc != 0)
		goto out;

	if (cbk.cb_magic != CHK_BK_MAGIC_POOL || cbk.cb_gen != ctpa->ctpa_gen)
		goto out;

	if (!chk_pool_check_in_progress(cbk.cb_pool_status))
		goto out;

	cbk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_PAUSED;
	cbk.cb_time.ct_stop_time = time(NULL);
	rc = chk_bk_update_pool(&cbk, uuid_str);

out:
	return rc == -DER_NONEXIST ? 0 : rc;
}

int
chk_pools_cleanup_cb(struct sys_db *db, char *table, d_iov_t *key, void *args, unsigned *acts)
{
	struct chk_traverse_pools_args *ctpa     = args;
	char                           *uuid_str = key->iov_buf;
	struct chk_bookmark             cbk;
	int                             rc = 0;

	if (!chk_is_valid_uuid_iov(ctpa->ctpa_ins, key))
		D_GOTO(out, rc = 0);

	rc = chk_bk_fetch_pool(&cbk, uuid_str);
	if (rc == 0) {
		rc = chk_bk_delete_pool(uuid_str);
		if (rc == 0)
			*acts |= VOS_ITER_CB_DELETE;
	}

out:
	return rc == -DER_NONEXIST ? 0 : rc;
}

int
chk_pool_start_one(struct chk_instance *ins, uuid_t uuid, uint64_t gen)
{
	struct chk_bookmark	cbk = { 0 };
	char			uuid_str[DAOS_UUID_STR_SIZE];
	int			rc;
	uint8_t                 chk_ver;

	rc = chk_rpc_protocol(&chk_ver);
	if (rc)
		return rc;

	chk_uuid_unparse(ins, uuid, uuid_str);
	rc = chk_bk_fetch_pool(&cbk, uuid_str);
	if (rc != 0 && rc != -DER_NONEXIST)
		goto out;

	if (cbk.cb_magic != CHK_BK_MAGIC_POOL) {
		memset(&cbk, 0, sizeof(cbk));
		cbk.cb_magic = CHK_BK_MAGIC_POOL;
		cbk.cb_version = chk_ver;
		cbk.cb_phase = CHK__CHECK_SCAN_PHASE__CSP_PREPARE;
	}

	cbk.cb_gen = gen;

	rc = chk_pool_add_shard(ins->ci_pool_hdl, &ins->ci_pool_list, uuid, dss_self_rank(),
				0 /* status */, &cbk, ins, NULL, NULL, NULL, NULL, NULL);

out:
	return rc;
}

int
chk_pools_load_list(struct chk_instance *ins, uint64_t gen, uint32_t flags,
		    int pool_nr, uuid_t pools[], uint32_t *phase)
{
	struct chk_bookmark	cbk;
	char			uuid_str[DAOS_UUID_STR_SIZE];
	d_rank_t		myrank = dss_self_rank();
	d_iov_t                 kiov;
	d_iov_t                 riov;
	int			i;
	int			rc = 0;
	uint8_t                 chk_ver;

	rc = chk_rpc_protocol(&chk_ver);
	if (rc)
		return rc;

	for (i = 0; i < pool_nr; i++) {
		if (!ins->ci_is_leader) {
			rc = ds_mgmt_pool_exist(pools[i]);
			/* "rc == 0" means non-exist, skip it. */
			if (rc == 0)
				continue;
			if (rc < 0)
				break;
		}

		chk_uuid_unparse(ins, pools[i], uuid_str);
		rc = chk_bk_fetch_pool(&cbk, uuid_str);
		if (rc != 0 && rc != -DER_NONEXIST)
			break;

		if (rc == -DER_NONEXIST || flags & CHK__CHECK_FLAG__CF_RESET) {
			memset(&cbk, 0, sizeof(cbk));
			cbk.cb_magic = CHK_BK_MAGIC_POOL;
			cbk.cb_version     = chk_ver;
			cbk.cb_phase = CHK__CHECK_SCAN_PHASE__CSP_PREPARE;
			cbk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_UNCHECKED;
		}

		/*
		 * For dryrun mode, restart from the scratch since we did not trace and repair
		 * former inconsistency.
		 */
		if (rc == 0 && ins->ci_start_flags & CSF_RESET_NONCOMP &&
		    cbk.cb_phase != CHK__CHECK_SCAN_PHASE__CSP_DONE) {
			memset(&cbk, 0, sizeof(cbk));
			cbk.cb_magic = CHK_BK_MAGIC_POOL;
			cbk.cb_version     = chk_ver;
			cbk.cb_phase = CHK__CHECK_SCAN_PHASE__CSP_PREPARE;
			cbk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_UNCHECKED;
		}

		/*
		 * NOTE: For check leader, if the specified pool has been checked, then do not load
		 *	 it for current check instance. But for check engine, if the pool is in the
		 *	 check list, then load it even if its former check has completed, otherwise,
		 *	 it may be handled as dangling pool.
		 */

		if (rc == 0 && cbk.cb_phase == CHK__CHECK_SCAN_PHASE__CSP_DONE && ins->ci_is_leader)
			continue;

		/* There may be repeated pool(s) in the list, filter out. */
		d_iov_set(&kiov, pools[i], sizeof(uuid_t));
		d_iov_set(&riov, NULL, 0);
		rc = dbtree_lookup(ins->ci_pool_hdl, &kiov, &riov);
		if (unlikely(rc == 0))
			continue;

		if (unlikely(rc != -DER_NONEXIST))
			break;

		/*
		 * Here, we only update the pool bookmark in DRAM, the caller will store the update
		 * persistently sometime later.
		 */
		cbk.cb_gen = gen;

		rc = chk_pool_add_shard(ins->ci_pool_hdl, &ins->ci_pool_list, pools[i], myrank,
					0 /* status */, &cbk, ins, NULL, NULL, NULL, NULL, NULL);
		if (rc != 0)
			break;

		if (phase != NULL && cbk.cb_phase < *phase)
			*phase = cbk.cb_phase;
	}

	return rc;
}

int
chk_pools_load_from_db(struct sys_db *db, char *table, d_iov_t *key, void *args, unsigned *acts)
{
	struct chk_traverse_pools_args	*ctpa = args;
	struct chk_instance		*ins = ctpa->ctpa_ins;
	char				*uuid_str = key->iov_buf;
	uuid_t				 uuid;
	struct chk_bookmark		 cbk;
	int				 rc = 0;
	uint8_t                          chk_ver;

	if (!chk_is_valid_uuid_iov(ins, key))
		D_GOTO(out, rc = 0);

	rc = chk_rpc_protocol(&chk_ver);
	if (rc)
		D_GOTO(out, rc);

	rc = chk_bk_fetch_pool(&cbk, uuid_str);
	if (rc != 0)
		goto out;

	if (cbk.cb_phase == CHK__CHECK_SCAN_PHASE__CSP_DONE)
		goto out;

	uuid_parse(uuid_str, uuid);

	if (!ins->ci_is_leader) {
		rc = ds_mgmt_pool_exist(uuid);
		/* "rc == 0" means non-exist, skip it. */
		if (rc <= 0)
			goto out;
	}

	/*
	 * For dryrun mode, restart from the scratch since we did not trace and repair
	 * former inconsistency.
	 */
	if (ins->ci_start_flags & CSF_RESET_NONCOMP) {
		memset(&cbk, 0, sizeof(cbk));
		cbk.cb_magic = CHK_BK_MAGIC_POOL;
		cbk.cb_version     = chk_ver;
		cbk.cb_phase = CHK__CHECK_SCAN_PHASE__CSP_PREPARE;
		cbk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_UNCHECKED;
	}

	/*
	 * Here, we only update the pool bookmark in DRAM, the caller will store the update
	 * persistently sometime later.
	 */
	cbk.cb_gen = ctpa->ctpa_gen;

	rc = chk_pool_add_shard(ins->ci_pool_hdl, &ins->ci_pool_list, uuid, dss_self_rank(),
				0 /* status */, &cbk, ins, NULL, NULL, NULL, NULL, NULL);
	if (rc == 0 && ctpa->ctpa_phase > cbk.cb_phase)
		ctpa->ctpa_phase = cbk.cb_phase;

out:
	return rc;
}

int
chk_pools_update_bk(struct chk_instance *ins, uint32_t phase)
{
	struct chk_bookmark	*cbk;
	struct chk_pool_rec	*cpr;
	struct chk_pool_rec	*tmp;
	char			 uuid_str[DAOS_UUID_STR_SIZE];
	int			 rc = 0;
	int			 rc1;

	/*
	 * Hold reference on each before update to guarantee that the next 'tmp'
	 * will not be unlinked from the list during current 'cpr' update.
	 */
	d_list_for_each_entry(cpr, &ins->ci_pool_list, cpr_link)
		chk_pool_get(cpr);

	d_list_for_each_entry_safe(cpr, tmp, &ins->ci_pool_list, cpr_link) {
		cbk = &cpr->cpr_bk;
		if (cbk->cb_phase < phase &&
		    cbk->cb_pool_status == CHK__CHECK_POOL_STATUS__CPS_CHECKING) {
			cbk->cb_phase = phase;
			chk_uuid_unparse(ins, cpr->cpr_uuid, uuid_str);
			rc1 = chk_bk_update_pool(cbk, uuid_str);
			if (rc1 != 0)
				rc = rc1;
		}
		chk_pool_put(cpr);
	}

	return rc;
}

int
chk_pool_handle_notify(struct chk_instance *ins, struct chk_iv *iv)
{
	struct chk_pool_rec	*cpr = NULL;
	struct chk_bookmark	*cbk;
	d_iov_t			 kiov;
	d_iov_t			 riov;
	char			 uuid_str[DAOS_UUID_STR_SIZE];
	int			 rc = 0;

	d_iov_set(&riov, NULL, 0);
	d_iov_set(&kiov, iv->ci_uuid, sizeof(uuid_t));
	rc = dbtree_lookup(ins->ci_pool_hdl, &kiov, &riov);
	if (rc != 0) {
		if (rc == -DER_NONEXIST || rc == -DER_NO_HDL)
			rc = -DER_NOTAPPLICABLE;

		D_GOTO(out, rc);
	}

	cpr = (struct chk_pool_rec *)riov.iov_buf;
	chk_pool_get(cpr);
	cbk = &cpr->cpr_bk;

	if (cpr->cpr_stop || unlikely(iv->ci_phase < cbk->cb_phase))
		D_GOTO(out, rc = -DER_NOTAPPLICABLE);

	if (cpr->cpr_done)
		goto out;

	if (iv->ci_pool_status == CHK__CHECK_POOL_STATUS__CPS_CHECKED) {
		cpr->cpr_done = 1;
	} else if (iv->ci_pool_status == CHK__CHECK_POOL_STATUS__CPS_FAILED ||
		   iv->ci_pool_status == CHK__CHECK_POOL_STATUS__CPS_IMPLICATED) {
		cpr->cpr_skip = 1;
		if (cpr->cpr_thread == ABT_THREAD_NULL)
			cpr->cpr_done = 1;
	} else if (iv->ci_pool_status != CHK__CHECK_POOL_STATUS__CPS_CHECKING) {
		D_GOTO(out, rc = -DER_NOTAPPLICABLE);
	}

	if (iv->ci_phase != cbk->cb_phase || iv->ci_pool_status != cbk->cb_pool_status) {
		if (iv->ci_pool_status != CHK__CHECK_POOL_STATUS__CPS_CHECKING &&
		    cbk->cb_pool_status == CHK__CHECK_POOL_STATUS__CPS_CHECKING)
			cbk->cb_time.ct_stop_time = time(NULL);

		cbk->cb_phase = iv->ci_phase;
		cbk->cb_pool_status = iv->ci_pool_status;
		chk_uuid_unparse(ins, cpr->cpr_uuid, uuid_str);
		rc = chk_bk_update_pool(cbk, uuid_str);
	}

	if (rc == 0 && !ins->ci_is_leader && cpr->cpr_done) {
		if (iv->ci_pool_status == CHK__CHECK_POOL_STATUS__CPS_CHECKED &&
		    !cpr->cpr_not_export_ps) {
			rc = chk_pool_restart_svc(cpr);
		} else if (ins->ci_sched_running && !ins->ci_sched_exiting) {
			chk_pool_get(cpr);
			d_list_add_tail(&cpr->cpr_shutdown_link, &ins->ci_pool_shutdown_list);
		}
	}

out:
	if (cpr != NULL)
		chk_pool_put(cpr);

	return rc;
}

int
chk_pool_add_shard(daos_handle_t hdl, d_list_t *head, uuid_t uuid, d_rank_t rank, uint32_t status,
		   struct chk_bookmark *bk, struct chk_instance *ins, uint32_t *shard_nr,
		   void *data, chk_pool_free_data_t free_cb, chk_pool_renew_data_t renew_cb,
		   struct chk_pool_rec **cpr)
{
	struct chk_pool_bundle	rbund;
	d_iov_t			kiov;
	d_iov_t			riov;
	d_iov_t			viov;
	int			rc;

	rbund.cpb_head = head;
	rbund.cpb_shard_nr = shard_nr;
	uuid_copy(rbund.cpb_uuid, uuid);
	rbund.cpb_rank     = rank;
	rbund.cpb_status   = status;
	rbund.cpb_bk       = bk;
	rbund.cpb_ins      = ins;
	rbund.cpb_data     = data;
	rbund.cpb_free_cb  = free_cb;
	rbund.cpb_renew_cb = renew_cb;

	d_iov_set(&riov, &rbund, sizeof(rbund));
	d_iov_set(&kiov, uuid, sizeof(uuid_t));
	d_iov_set(&viov, NULL, 0);
	rc = dbtree_upsert(hdl, BTR_PROBE_EQ, DAOS_INTENT_UPDATE, &kiov, &riov, &viov);
	if (rc == 0 && cpr != NULL)
		*cpr = (struct chk_pool_rec *)viov.iov_buf;

	D_CDEBUG(rc != 0, DLOG_ERR, DLOG_DBG,
		 "Add pool shard "DF_UUIDF" for rank %u: "DF_RC"\n",
		 DP_UUID(uuid), rank, DP_RC(rc));

	return rc;
}

void
chk_pool_shard_cleanup(struct chk_instance *ins)
{
	struct chk_pool_rec	*cpr;
	struct chk_pool_shard	*cps;

	d_list_for_each_entry(cpr, &ins->ci_pool_list, cpr_link) {
		D_ASSERT(cpr->cpr_thread == ABT_THREAD_NULL);
		D_ASSERT(d_list_empty(&cpr->cpr_pending_list));
		D_ASSERT(cpr->cpr_mbs == NULL);

		while ((cps = d_list_pop_entry(&cpr->cpr_shard_list, struct chk_pool_shard,
					       cps_link)) != NULL) {
			if (cps->cps_free_cb != NULL)
				cps->cps_free_cb(cps->cps_data);
			else
				D_FREE(cps->cps_data);
			D_FREE(cps);
		}

		cpr->cpr_shard_nr = 0;
	}
}

static int
chk_pending_add(struct chk_instance *ins, d_list_t *pool_head, uuid_t uuid, uint64_t seq,
		uint32_t rank, uint32_t cla, uint32_t option_nr, uint32_t *options,
		struct chk_pending_rec **cpr)
{
	struct chk_pending_bundle	rbund;
	d_iov_t				kiov;
	d_iov_t				riov;
	d_iov_t				viov;
	int				rc;

	D_ASSERT(cpr != NULL);

	uuid_copy(rbund.cpb_uuid, uuid);
	rbund.cpb_pool_head = pool_head;
	rbund.cpb_ins       = ins;
	rbund.cpb_seq       = seq;
	rbund.cpb_rank      = rank;
	rbund.cpb_class     = cla;
	rbund.cpb_option_nr = option_nr;
	rbund.cpb_options   = options;

	d_iov_set(&viov, NULL, 0);
	d_iov_set(&riov, &rbund, sizeof(rbund));
	d_iov_set(&kiov, &seq, sizeof(seq));

	/* The access may from multiple XS (on check engine), so taking the lock firstly. */
	ABT_rwlock_wrlock(ins->ci_abt_lock);
	rc = dbtree_upsert(ins->ci_pending_hdl, BTR_PROBE_EQ, DAOS_INTENT_UPDATE,
			   &kiov, &riov, &viov);
	if (rc == 0) {
		*cpr = (struct chk_pending_rec *)viov.iov_buf;
		(*cpr)->cpr_busy = 1;
	}
	ABT_rwlock_unlock(ins->ci_abt_lock);

	D_CDEBUG(rc != 0, DLOG_ERR, DLOG_DBG,
		 "Add pending record with gen "DF_X64", seq "DF_X64", rank %u, class %u: "DF_RC"\n",
		 ins->ci_bk.cb_gen, seq, rank, cla, DP_RC(rc));

	return rc;
}

int
chk_pending_del(struct chk_instance *ins, uint64_t seq, struct chk_pending_rec **cpr)
{
	d_iov_t		kiov;
	d_iov_t		riov;
	int		rc;

	d_iov_set(&riov, NULL, 0);
	d_iov_set(&kiov, &seq, sizeof(seq));

	ABT_rwlock_wrlock(ins->ci_abt_lock);
	rc = dbtree_delete(ins->ci_pending_hdl, BTR_PROBE_EQ, &kiov, cpr == NULL ? NULL : &riov);
	ABT_rwlock_unlock(ins->ci_abt_lock);
	if (cpr != NULL) {
		if (rc == 0)
			*cpr = (struct chk_pending_rec *)riov.iov_buf;
		else
			*cpr = NULL;
	}

	D_CDEBUG(rc != 0, DLOG_ERR, DLOG_DBG,
		 "Del pending record with gen "DF_X64", seq "DF_X64": "DF_RC"\n",
		 ins->ci_bk.cb_gen, seq, DP_RC(rc));

	return rc;
}

int
chk_pending_wakeup(struct chk_instance *ins, struct chk_pending_rec *cpr)
{
	d_iov_t		kiov;
	d_iov_t		riov;
	int		rc = 0;

	d_iov_set(&riov, NULL, 0);
	d_iov_set(&kiov, &cpr->cpr_seq, sizeof(cpr->cpr_seq));
	rc = dbtree_delete(ins->ci_pending_hdl, BTR_PROBE_EQ, &kiov, &riov);
	if (rc != 0) {
		D_ASSERT(rc != -DER_NONEXIST);

		D_ERROR("Failed to remove pending rec for seq "DF_X64": "DF_RC"\n",
			cpr->cpr_seq, DP_RC(rc));
	} else {
		D_ASSERT(cpr == riov.iov_buf);

		ABT_mutex_lock(cpr->cpr_mutex);
		if (cpr->cpr_busy) {
			/*
			 * Notify the owner who is blocked on the pending record
			 * and will release the pending record after using it.
			 */
			cpr->cpr_exiting = 1;
			ABT_cond_broadcast(cpr->cpr_cond);
			ABT_mutex_unlock(cpr->cpr_mutex);
		} else {
			ABT_mutex_unlock(cpr->cpr_mutex);
			chk_pending_destroy(ins, cpr);
		}
	}

	return rc;
}

int
chk_report(struct chk_instance *ins, struct chk_report_unit *cru, uint64_t *seq, int *decision)
{
	struct chk_pending_rec *cpr  = NULL;
	struct chk_pool_rec    *pool = NULL;
	char                    uuid_str[DAOS_UUID_STR_SIZE];
	d_iov_t                 kiov;
	d_iov_t                 riov;
	int                     rc;

	CHK_IS_READY(ins);

	if (cru->cru_result == 0 && ins->ci_prop.cp_flags & CHK__CHECK_FLAG__CF_DRYRUN)
		cru->cru_result = CHK__CHECK_RESULT__DRY_RUN;

	if (*seq == 0) {
new_seq:
		*seq = chk_report_seq_gen(ins);
	}

	D_INFO("Report on %u (%s) with seq " DF_X64 " class %u, action %u, %s, result %d\n",
	       cru->cru_rank, ins->ci_is_leader ? "leader" : "engine", *seq, cru->cru_cla,
	       cru->cru_act, cru->cru_msg, cru->cru_result);

	if (cru->cru_act == CHK__CHECK_INCONSIST_ACTION__CIA_INTERACT) {
		if (cru->cru_pool == NULL)
			D_GOTO(log, rc = -DER_INVAL);

		d_iov_set(&riov, NULL, 0);
		d_iov_set(&kiov, cru->cru_pool, sizeof(uuid_t));
		rc = dbtree_lookup(ins->ci_pool_hdl, &kiov, &riov);
		if (rc != 0)
			goto log;

		pool = (struct chk_pool_rec *)riov.iov_buf;

		rc = chk_pending_add(ins, &pool->cpr_pending_list, *cru->cru_pool, *seq,
				     cru->cru_rank, cru->cru_cla, cru->cru_option_nr,
				     cru->cru_options, &cpr);
		if (unlikely(rc == -DER_AGAIN))
			goto new_seq;

		if (rc != 0)
			goto log;
	}

	rc = chk_report_upcall(cru->cru_gen, *seq, cru->cru_cla, cru->cru_act, cru->cru_result,
			       cru->cru_rank, cru->cru_target, cru->cru_pool, cru->cru_pool_label,
			       cru->cru_cont, cru->cru_cont_label, cru->cru_obj, cru->cru_dkey,
			       cru->cru_akey, cru->cru_msg, cru->cru_option_nr, cru->cru_options,
			       cru->cru_detail_nr, cru->cru_details);
	/* Check cpr->cpr_action for the case of "dmg check repair" by race. */
	if (rc == 0 && pool != NULL &&
	    likely(cpr->cpr_action == CHK__CHECK_INCONSIST_ACTION__CIA_INTERACT)) {
		pool->cpr_bk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_PENDING;
		chk_uuid_unparse(ins, *cru->cru_pool, uuid_str);
		rc = chk_bk_update_pool(&pool->cpr_bk, uuid_str);
	}

log:
	if (rc != 0) {
		D_ERROR("Failed to handle report from rank %u (%s) with seq " DF_X64 ", class %u, "
			"action %u, handle_rc %d, report_rc %d\n",
			cru->cru_rank, ins->ci_is_leader ? "leader" : "engine", *seq, cru->cru_cla,
			cru->cru_act, cru->cru_result, rc);
		goto out;
	}

	if (decision == NULL || cpr == NULL)
		goto out;

	D_ASSERT(cpr->cpr_busy);

	D_INFO("Need interaction for class %u with seq " DF_X64 "\n", cru->cru_cla, *seq);

	ABT_mutex_lock(cpr->cpr_mutex);

again:
	if (cpr->cpr_action != CHK__CHECK_INCONSIST_ACTION__CIA_INTERACT) {
		*decision = cpr->cpr_action;
		ABT_mutex_unlock(cpr->cpr_mutex);
		goto out;
	}

	if (!ins->ci_sched_running || ins->ci_sched_exiting || cpr->cpr_exiting) {
		rc = 1;
		ABT_mutex_unlock(cpr->cpr_mutex);
		goto out;
	}

	ABT_cond_wait(cpr->cpr_cond, cpr->cpr_mutex);

	goto again;

out:
	if ((rc != 0 || decision != NULL) && cpr != NULL)
		chk_pending_destroy(ins, cpr);

	if (pool != NULL && pool->cpr_bk.cb_pool_status == CHK__CHECK_POOL_STATUS__CPS_PENDING &&
	    d_list_empty(&pool->cpr_pending_list)) {
		pool->cpr_bk.cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_CHECKING;
		chk_uuid_unparse(ins, *cru->cru_pool, uuid_str);
		chk_bk_update_pool(&pool->cpr_bk, uuid_str);
	}

	return rc;
}

int
chk_act_internal(struct chk_instance *ins, uint64_t seq, uint32_t act)
{
	struct chk_pending_rec *cpr = NULL;
	int                     rc;

	CHK_IS_READY(ins);

	rc = chk_pending_del(ins, seq, &cpr);
	if (rc == 0) {
		/* The cpr will be destroyed by the waiter via chk_engine_report(). */
		D_ASSERT(cpr->cpr_busy);

		ABT_mutex_lock(cpr->cpr_mutex);
		/*
		 * It is the control plane's duty to guarantee that the decision is a valid
		 * action from the report options. Otherwise, related inconsistency will be
		 * ignored.
		 */
		cpr->cpr_action = act;
		ABT_cond_broadcast(cpr->cpr_cond);
		ABT_mutex_unlock(cpr->cpr_mutex);
	}

	return rc;
}

int
chk_act(uint64_t seq, uint32_t act)
{
	int rc = -DER_INVAL;

	if (likely(act != CHK__CHECK_INCONSIST_ACTION__CIA_INTERACT)) {
		if (chk_report_seq_leader(seq))
			rc = chk_leader_act(seq, act);
		else
			rc = chk_engine_act(seq, act);
	}

	D_CDEBUG(rc != 0 && rc != -DER_NONEXIST && rc != -DER_NO_HDL, DLOG_ERR, DLOG_INFO,
		 "CHK repair on rank %u, act %u, seq " DF_X64 ": " DF_RC "\n", dss_self_rank(), act,
		 seq, DP_RC(rc));

	if (rc == -DER_NONEXIST || rc == -DER_NO_HDL)
		rc = 0;

	return rc;
}

static int
chk_policy_refresh(uint32_t policy_nr, struct chk_policy *policies, struct chk_property *prop)
{
	int changed;
	int i;

	for (i = 0, changed = 0; i < policy_nr; i++) {
		if (unlikely(policies[i].cp_class >= CHK_POLICY_MAX)) {
			D_ERROR("Invalid DAOS inconsistency class %u\n", policies[i].cp_class);
			return -DER_INVAL;
		}

		if (prop->cp_policies[policies[i].cp_class] != policies[i].cp_action) {
			prop->cp_policies[policies[i].cp_class] = policies[i].cp_action;
			changed++;
		}
	}

	return changed;
}

int
chk_set_policy(struct chk_instance *ins, uint64_t gen, uint32_t policy_nr,
	       struct chk_policy *policies)
{
	struct chk_bookmark    *cbk  = &ins->ci_bk;
	struct chk_property    *prop = &ins->ci_prop;
	struct chk_pending_rec *pending;
	struct chk_pending_rec *tmp;
	int                     rc;

	CHK_IS_READY(ins);

	/* Do nothing if no check instance is running. */
	if ((ins->ci_is_leader && cbk->cb_magic != CHK_BK_MAGIC_LEADER) ||
	    (!ins->ci_is_leader && cbk->cb_magic != CHK_BK_MAGIC_ENGINE) ||
	    cbk->cb_ins_status != CHK__CHECK_INST_STATUS__CIS_RUNNING || cbk->cb_gen != gen)
		D_GOTO(out, rc = -DER_NOTAPPLICABLE);

	rc = chk_policy_refresh(policy_nr, policies, prop);
	if (rc <= 0)
		goto out;

	if (ins->ci_is_leader) {
		rc = chk_set_policy_remote(ins->ci_ranks, cbk->cb_gen, policy_nr, policies);
		if (rc != 0)
			goto out;
	}

	rc = chk_prop_update(prop, NULL);
	if (rc != 0)
		goto out;

	d_list_for_each_entry_safe(pending, tmp, &ins->ci_pending_list, cpr_ins_link) {
		if (chk_is_valid_action(pending, ins->ci_prop.cp_policies[pending->cpr_class])) {
			d_list_del(&pending->cpr_ins_link);
			d_list_add_tail(&pending->cpr_ins_link, &ins->ci_interaction_filter_list);
		}
	}

out:
	DL_CDEBUG(rc != 0, DLOG_ERR, DLOG_INFO, rc, "set policy on rank %d (%s) with gen " DF_U64,
		  dss_self_rank(), ins->ci_is_leader ? "leader" : "engine", gen);

	return rc == -DER_NOTAPPLICABLE ? 0 : rc;
}

int
chk_prop_prepare(d_rank_t leader, uint32_t flags, uint32_t policy_nr, struct chk_policy *policies,
		 d_rank_list_t *ranks, struct chk_property *prop)
{
	int rc = 0;

	prop->cp_leader = leader;
	if (!(flags & CHK__CHECK_FLAG__CF_DRYRUN))
		prop->cp_flags &= ~CHK__CHECK_FLAG__CF_DRYRUN;
	if (flags & CHK__CHECK_FLAG__CF_NO_FAILOUT)
		prop->cp_flags &= ~CHK__CHECK_FLAG__CF_FAILOUT;
	if (flags & CHK__CHECK_FLAG__CF_NO_AUTO)
		prop->cp_flags &= ~CHK__CHECK_FLAG__CF_AUTO;
	prop->cp_flags |= flags & ~(CHK__CHECK_FLAG__CF_RESET | CHK__CHECK_FLAG__CF_ORPHAN_POOL |
				    CHK__CHECK_FLAG__CF_NO_FAILOUT | CHK__CHECK_FLAG__CF_NO_AUTO);
	if (ranks != NULL)
		prop->cp_rank_nr = ranks->rl_nr;

	/* Reuse former policies if "policy_nr == 0". */
	if (policy_nr > 0) {
		memset(prop->cp_policies, 0, sizeof(Chk__CheckInconsistAction) * CHK_POLICY_MAX);
		rc = chk_policy_refresh(policy_nr, policies, prop);
	}

	if (rc >= 0)
		rc = chk_prop_update(prop, ranks);

	return rc;
}

struct chk_lost_rank *
chk_lost_rank_find(struct chk_instance *ins, d_rank_t rank)
{
	struct chk_lost_rank *clr;

	d_list_for_each_entry(clr, &ins->ci_lost_ranks, clr_link) {
		if (clr->clr_rank == rank)
			return clr;
	}

	return NULL;
}

int
chk_lost_rank_add(struct chk_instance *ins, d_rank_t rank, struct chk_lost_rank **p_clr)
{
	struct chk_lost_rank *clr;

	clr = chk_lost_rank_find(ins, rank);
	if (clr == NULL) {
		D_ALLOC_PTR(clr);
		if (clr == NULL)
			return -DER_NOMEM;

		clr->clr_rank = rank;
		d_list_add_tail(&clr->clr_link, &ins->ci_lost_ranks);
	}

	if (p_clr != NULL)
		*p_clr = clr;

	return 0;
}

/* Match the actual RPC recipients, not all shards belonging to the pool. */
static d_rank_t
chk_lost_recipient(struct chk_pool_rec *cpr, d_rank_list_t *ranks, struct ds_pool *pool)
{
	struct chk_instance  *ins = cpr->cpr_ins;
	struct chk_lost_rank *clr;
	struct pool_domain   *dom;
	d_rank_t              rank = CRT_NO_RANK;
	uint32_t              i;

	if (d_list_empty(&ins->ci_lost_ranks))
		return rank;

	if (ranks != NULL) {
		d_list_for_each_entry(clr, &ins->ci_lost_ranks, clr_link) {
			if (!d_rank_list_find(ranks, clr->clr_rank, NULL))
				continue;
			if (!ins->ci_is_leader)
				return clr->clr_rank;
			/* The leader records only pools assigned WAIT for this loss. */
			for (i = 0; i < clr->clr_report_nr; i++)
				if (uuid_compare(clr->clr_reports[i].clp_pool, cpr->cpr_uuid) == 0)
					return clr->clr_rank;
		}
		return rank;
	}

	/* Mirror the exclusions in ds_pool_bcast_create(). */
	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL) {
		d_list_for_each_entry(clr, &ins->ci_lost_ranks, clr_link) {
			dom = pool_map_find_dom_by_rank(pool->sp_map, clr->clr_rank);
			if (dom != NULL && dom->do_comp.co_status != PO_COMP_ST_DOWN &&
			    dom->do_comp.co_status != PO_COMP_ST_DOWNOUT) {
				rank = clr->clr_rank;
				break;
			}
		}
	}
	ABT_rwlock_unlock(pool->sp_lock);
	return rank;
}

/* Retry only a failed RPC to a missing recipient, never a local repair or reply error. */
bool
chk_wait_lost(struct chk_pool_rec *cpr, d_rank_list_t *ranks, struct ds_pool *pool, int rc)
{
	struct chk_instance *ins = cpr->cpr_ins;
	struct chk_bookmark *cbk = &cpr->cpr_bk;
	char                 uuid_str[DAOS_UUID_STR_SIZE];
	d_rank_t             rank;
	bool                 pending;

	if (rc != -DER_OOG && rc != -DER_GRPVER && rc != -DER_EXCLUDED && rc != -DER_UNREACH &&
	    rc != -DER_TIMEDOUT)
		return false;

	D_ASSERT((ranks == NULL) != (pool == NULL));
	if (ins->ci_prop.cp_policies[CHK__CHECK_INCONSIST_CLASS__CIC_ENGINE_LOST] ==
	    CHK__CHECK_INCONSIST_ACTION__CIA_ABORT)
		return false;
	rank = chk_lost_recipient(cpr, ranks, pool);
	if (rank == CRT_NO_RANK || cpr->cpr_stop || cpr->cpr_skip || !ins->ci_sched_running ||
	    ins->ci_sched_exiting)
		return false;

	D_WARN("Check for pool " DF_UUIDF " at phase %u waiting for rank %u: " DF_RC "\n",
	       DP_UUID(cpr->cpr_uuid), cbk->cb_phase, rank, DP_RC(rc));
	pending = !ins->ci_is_leader && cbk->cb_pool_status == CHK__CHECK_POOL_STATUS__CPS_CHECKING;
	if (pending) {
		chk_uuid_unparse(ins, cpr->cpr_uuid, uuid_str);
		cbk->cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_PENDING;
		chk_bk_update_pool(cbk, uuid_str);
	}

	while (!cpr->cpr_stop && !cpr->cpr_skip && ins->ci_sched_running &&
	       !ins->ci_sched_exiting) {
		if (!chk_rank_is_lost(ins, rank)) {
			if (pending && cbk->cb_pool_status == CHK__CHECK_POOL_STATUS__CPS_PENDING &&
			    d_list_empty(&cpr->cpr_pending_list)) {
				cbk->cb_pool_status = CHK__CHECK_POOL_STATUS__CPS_CHECKING;
				chk_bk_update_pool(cbk, uuid_str);
			}
			return true;
		}
		dss_sleep(500);
	}
	return false;
}

void
chk_lost_ranks_fini(struct chk_instance *ins)
{
	struct chk_lost_rank *clr;

	while ((clr = d_list_pop_entry(&ins->ci_lost_ranks, struct chk_lost_rank, clr_link)) !=
	       NULL) {
		/* Someone is reporting the lost rank, it will not access the @clr after that. */
		while (clr->clr_busy)
			dss_sleep(100);

		D_FREE(clr->clr_reports);
		D_FREE(clr);
	}
}

/* Add the rank into the sorted rank list. */
int
chk_ranks_add(d_rank_list_t *rlist, d_rank_t rank)
{
	int rc;

	if (chk_rank_in_list(rlist, rank))
		return 0;

	rc = d_rank_list_append(rlist, rank);
	if (rc == 0)
		d_rank_list_sort(rlist);

	return rc;
}

/*
 * Store the check ranks persistently. The lost ranks are not in ins->ci_ranks, but they are still
 * part of the check ranks: if they are back, the check can go ahead; otherwise, the rank list from
 * control plane for next check start will be different from the stored one, that will cause the
 * check to be reset.
 */
int
chk_prop_update_ranks(struct chk_instance *ins)
{
	struct chk_property  *prop = &ins->ci_prop;
	struct chk_lost_rank *clr;
	d_rank_list_t        *ranks = NULL;
	int                   rc;

	if (d_list_empty(&ins->ci_lost_ranks)) {
		prop->cp_rank_nr = ins->ci_ranks->rl_nr;
		return chk_prop_update(prop, ins->ci_ranks);
	}

	rc = d_rank_list_dup(&ranks, ins->ci_ranks);
	if (rc != 0)
		goto out;

	d_list_for_each_entry(clr, &ins->ci_lost_ranks, clr_link) {
		rc = d_rank_list_append(ranks, clr->clr_rank);
		if (rc != 0)
			goto out;
	}

	d_rank_list_sort(ranks);
	prop->cp_rank_nr = ranks->rl_nr;
	rc               = chk_prop_update(prop, ranks);

out:
	d_rank_list_free(ranks);

	return rc;
}

void
chk_ins_merge_info(uint32_t *status_dst, uint32_t status_src, uint32_t *phase_dst,
		   uint32_t phase_src, uint64_t *gen_dst, uint64_t gen_src)
{
	/*
	 * Current leader may be not the latest check instance leader, some engine(s) may not take
	 * part in related old check at that time. Here, we want to query the latest check status,
	 * so we always trust the latest generation unless the old instance is still running.
	 */

	if (*gen_dst < gen_src) {
		if (*status_dst == CHK__CHECK_INST_STATUS__CIS_RUNNING)
			return;
		goto trust_all;
	}


	if (*gen_dst > gen_src) {
		if (status_src == CHK__CHECK_INST_STATUS__CIS_RUNNING)
			goto trust_all;
		return;
	}

	if (*phase_dst > phase_src)
		*phase_dst = phase_src;

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_RUNNING)
		return;

	if (status_src == CHK__CHECK_INST_STATUS__CIS_RUNNING)
		goto trust_status;

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_FAILED)
		return;

	if (status_src == CHK__CHECK_INST_STATUS__CIS_FAILED)
		goto trust_status;

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_STOPPED)
		return;

	if (status_src == CHK__CHECK_INST_STATUS__CIS_STOPPED)
		goto trust_status;

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_IMPLICATED)
		return;

	if (status_src == CHK__CHECK_INST_STATUS__CIS_IMPLICATED)
		goto trust_status;

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_COMPLETED) {
		/*
		 * There is race with check query when set 'COMPLETED' status on multiple check
		 * engines. Under such case, set phase in check query result as 'DONE' to avoid
		 * confused 'non-DONE' phase + 'COMPLETED' status.
		 */
		*phase_dst = CHK__CHECK_SCAN_PHASE__CSP_DONE;
		return;
	}

	if (status_src == CHK__CHECK_INST_STATUS__CIS_COMPLETED) {
		/*
		 * There is race with check query when set 'COMPLETED' status on multiple check
		 * engines. Under such case, set phase in check query result as 'DONE' to avoid
		 * confused 'non-DONE' phase + 'COMPLETED' status.
		 */
		*phase_dst = CHK__CHECK_SCAN_PHASE__CSP_DONE;
		goto trust_status;
	}

	if (*status_dst == CHK__CHECK_INST_STATUS__CIS_PAUSED)
		return;

	if (status_src == CHK__CHECK_INST_STATUS__CIS_PAUSED)
		goto trust_status;

	D_ASSERTF(*status_dst == CHK__CHECK_INST_STATUS__CIS_INIT &&
		  status_src == CHK__CHECK_INST_STATUS__CIS_INIT,
		  "Invalid ins status: %u/%u\n", *status_dst, status_src);

	return;

trust_all:
	*phase_dst = phase_src;
	*gen_dst = gen_src;

trust_status:
	*status_dst = status_src;
}

void
chk_ins_cleanup(struct chk_instance *ins)
{
	chk_stop_sched(ins);
	ins->ci_inited = 0;
	chk_lost_ranks_fini(ins);

	chk_iv_ns_destroy(ins);
}

int
chk_ins_init(struct chk_instance **p_ins)
{
	struct chk_instance	*ins = NULL;
	int			 rc = 0;

	D_ASSERT(p_ins != NULL);

	D_ALLOC_PTR(ins);
	if (ins == NULL)
		D_GOTO(out_init, rc = -DER_NOMEM);

	ins->ci_sched         = ABT_THREAD_NULL;
	ins->ci_dead_rank_ult = ABT_THREAD_NULL;

	ins->ci_rank_hdl = DAOS_HDL_INVAL;
	D_INIT_LIST_HEAD(&ins->ci_rank_list);

	ins->ci_pool_hdl = DAOS_HDL_INVAL;
	D_INIT_LIST_HEAD(&ins->ci_pool_list);

	ins->ci_pending_hdl = DAOS_HDL_INVAL;
	D_INIT_LIST_HEAD(&ins->ci_pending_list);

	D_INIT_LIST_HEAD(&ins->ci_interaction_filter_list);
	D_INIT_LIST_HEAD(&ins->ci_pool_shutdown_list);

	rc = ABT_rwlock_create(&ins->ci_abt_lock);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_init, rc = dss_abterr2der(rc));

	rc = ABT_mutex_create(&ins->ci_abt_mutex);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_lock, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&ins->ci_abt_cond);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_mutex, rc = dss_abterr2der(rc));

	D_INIT_LIST_HEAD(&ins->ci_dead_ranks);
	D_INIT_LIST_HEAD(&ins->ci_lost_ranks);

	D_GOTO(out_init, rc = 0);

out_mutex:
	ABT_mutex_free(&ins->ci_abt_mutex);
out_lock:
	ABT_rwlock_free(&ins->ci_abt_lock);
out_init:
	if (rc == 0)
		*p_ins = ins;
	else
		D_FREE(ins);

	return rc;
}

void
chk_ins_fini(struct chk_instance **p_ins)
{
	struct chk_instance	*ins;

	D_ASSERT(p_ins != NULL);

	ins = *p_ins;
	if (ins == NULL)
		return;

	D_ASSERT(ins->ci_iv_ns == NULL);
	D_ASSERT(ins->ci_iv_group == NULL);

	d_rank_list_free(ins->ci_ranks);
	D_ASSERT(d_list_empty(&ins->ci_dead_ranks));
	D_ASSERT(d_list_empty(&ins->ci_lost_ranks));

	D_ASSERT(daos_handle_is_inval(ins->ci_rank_hdl));
	D_ASSERT(d_list_empty(&ins->ci_rank_list));

	D_ASSERT(daos_handle_is_inval(ins->ci_pool_hdl));
	D_ASSERT(d_list_empty(&ins->ci_pool_list));

	D_ASSERT(daos_handle_is_inval(ins->ci_pending_hdl));
	D_ASSERT(d_list_empty(&ins->ci_pending_list));

	D_ASSERT(d_list_empty(&ins->ci_interaction_filter_list));
	D_ASSERT(d_list_empty(&ins->ci_pool_shutdown_list));

	D_ASSERT(ins->ci_dead_rank_ult == ABT_THREAD_NULL);

	if (ins->ci_sched != ABT_THREAD_NULL)
		ABT_thread_free(&ins->ci_sched);

	if (ins->ci_abt_cond != ABT_COND_NULL)
		ABT_cond_free(&ins->ci_abt_cond);

	if (ins->ci_abt_mutex != ABT_MUTEX_NULL)
		ABT_mutex_free(&ins->ci_abt_mutex);

	if (ins->ci_abt_lock != ABT_RWLOCK_NULL)
		ABT_rwlock_free(&ins->ci_abt_lock);

	D_FREE(ins);
	*p_ins = NULL;
}
