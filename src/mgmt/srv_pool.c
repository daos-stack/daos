/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * \file
 *
 * ds_mgmt: Pool Methods
 */

#define D_LOGFAC	DD_FAC(mgmt)

#include <daos_srv/bio.h>
#include <daos_srv/pool.h>
#include <daos_srv/smd.h>
#include <daos/rpc.h>

#include "srv_internal.h"

static size_t
pool_destroy_local_scm_size(uuid_t pool_uuid)
{
	struct smd_pool_info *pool_info     = NULL;
	uint64_t              eng_local_scm = 0;
	int                   rc;

	if (!bio_nvme_configured(SMD_DEV_TYPE_META))
		return 0;

	rc = smd_pool_get_info(pool_uuid, &pool_info);
	if (rc != 0 || pool_info == NULL)
		return 0;

	if (pool_info->spi_scm_sz > 0 && dss_tgt_nr > 0)
		eng_local_scm = pool_info->spi_scm_sz * dss_tgt_nr;

	smd_pool_free_info(pool_info);
	return eng_local_scm;
}

static uint32_t
pool_destroy_rpc_timeout(crt_rpc_t *td_req, uuid_t pool_uuid, uint32_t min_timeout)
{
	uint32_t default_timeout;
	uint32_t timeout;
	size_t   gib;
	size_t   eng_local_scm_size;
	int      rc;

	rc = crt_req_get_timeout(td_req, &default_timeout);
	D_ASSERTF(rc == 0, "crt_req_get_timeout: " DF_RC "\n", DP_RC(rc));

	eng_local_scm_size = pool_destroy_local_scm_size(pool_uuid);
	if (eng_local_scm_size == 0)
		return max(min_timeout, default_timeout);

	gib = eng_local_scm_size / ((size_t)1024 * 1024 * 1024);
	if (gib < 1024)
		timeout = 90;
	else
		timeout = 180;

	timeout = max(timeout, min_timeout);
	return max(timeout, default_timeout);
}

/**
 * Destroy the pool on the specified ranks. The destroy CoRPC timeout is never below
 * \a min_timeout seconds (0 for no minimum).
 */
static int
pool_destroy_ranks(uuid_t pool_uuid, d_rank_list_t *filter_ranks, uint32_t min_timeout, int *rpc_rc)
{
	crt_rpc_t			*td_req;
	struct mgmt_tgt_destroy_in	*td_in;
	struct mgmt_tgt_destroy_out	*td_out;
	unsigned int			opc;
	int				topo;
	int				rc;
	uint32_t                         timeout;
	uint8_t                          mgmt_ver;

	rc = ds_mgmt_rpc_protocol(&mgmt_ver);
	if (rc)
		D_GOTO(fini_ranks, rc);

	/* Collective RPC to destroy the pool on all of targets */
	topo = crt_tree_topo(CRT_TREE_KNOMIAL, 4);
	opc  = DAOS_RPC_OPCODE(MGMT_TGT_DESTROY, DAOS_MGMT_MODULE, mgmt_ver);
	rc = crt_corpc_req_create(dss_get_module_info()->dmi_ctx, NULL, filter_ranks, opc, NULL,
				  NULL, CRT_RPC_FLAG_FILTER_INVERT, topo, &td_req);
	if (rc)
		D_GOTO(fini_ranks, rc);

	td_in = crt_req_get(td_req);
	D_ASSERT(td_in != NULL);
	uuid_copy(td_in->td_pool_uuid, pool_uuid);

	timeout = pool_destroy_rpc_timeout(td_req, pool_uuid, min_timeout);
	crt_req_set_timeout(td_req, timeout);
	D_DEBUG(DB_MGMT, DF_UUID ": setting pool destroy CoRPC timeout: %u sec\n",
		DP_UUID(pool_uuid), timeout);

	rc = dss_rpc_send(td_req);
	if (rpc_rc != NULL)
		*rpc_rc = rc;
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_POOL_DESTROY_FAIL_CORPC))
		rc = -DER_TIMEDOUT;
	if (rc != 0)
		D_GOTO(out_rpc, rc);

	td_out = crt_reply_get(td_req);
	rc = td_out->td_rc;
	if (rc != 0)
		D_ERROR(DF_UUID": failed to destroy pool targets "DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
out_rpc:
	crt_req_decref(td_req);

fini_ranks:
	return rc;
}

/** Destroy the pool on the specified ranks. */
int
ds_mgmt_tgt_pool_destroy_ranks(uuid_t pool_uuid, d_rank_list_t *filter_ranks, int *rpc_rc)
{
	if (rpc_rc != NULL)
		*rpc_rc = 0;
	return pool_destroy_ranks(pool_uuid, filter_ranks, 0, rpc_rc);
}

static uint32_t
pool_create_rpc_timeout(crt_rpc_t *tc_req, size_t scm_size)
{
	uint32_t timeout;
	uint32_t default_timeout;
	int      rc;

	rc = crt_req_get_timeout(tc_req, &default_timeout);
	D_ASSERTF(rc == 0, "crt_req_get_timeout: " DF_RC "\n", DP_RC(rc));

	timeout = dss_vos_create_timeout_by_size(scm_size);

	return max(timeout, default_timeout);
}

static int
ds_mgmt_tgt_pool_create_ranks(uuid_t pool_uuid, d_rank_list_t *rank_list, size_t scm_size,
			      size_t nvme_size, size_t meta_size)
{
	crt_rpc_t			*tc_req;
	crt_opcode_t			opc;
	struct mgmt_tgt_create_in	*tc_in;
	struct mgmt_tgt_create_out	*tc_out = NULL;
	int                              rc;
	uint32_t			timeout;
	uint8_t                          mgmt_ver;

	rc = ds_mgmt_rpc_protocol(&mgmt_ver);
	if (rc)
		return rc;

	opc = DAOS_RPC_OPCODE(MGMT_TGT_CREATE, DAOS_MGMT_MODULE, mgmt_ver);
	/*
	 * Create a CoRPC to rank_list. Use CRT_RPC_FLAG_CO_FAILOUT because any
	 * forwarding error will cause the current function to fail anyway.
	 */
	rc = crt_corpc_req_create(dss_get_module_info()->dmi_ctx, NULL, rank_list, opc, NULL, NULL,
				  CRT_RPC_FLAG_FILTER_INVERT | CRT_RPC_FLAG_CO_FAILOUT,
				  crt_tree_topo(CRT_TREE_KNOMIAL, 4), &tc_req);
	if (rc) {
		D_ERROR(DF_UUID": corpc_req_create failed: rc="DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
		return rc;
	}

	timeout = pool_create_rpc_timeout(tc_req, scm_size);
	crt_req_set_timeout(tc_req, timeout);
	D_DEBUG(DB_MGMT, DF_UUID": pool create RPC timeout: %u\n",
		DP_UUID(pool_uuid), timeout);
	tc_in = crt_req_get(tc_req);
	D_ASSERT(tc_in != NULL);
	uuid_copy(tc_in->tc_pool_uuid, pool_uuid);
	tc_in->tc_scm_size = scm_size;
	tc_in->tc_nvme_size = nvme_size;
	tc_in->tc_meta_size = meta_size;
	rc = dss_rpc_send(tc_req);
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_POOL_CREATE_FAIL_CORPC))
		rc = -DER_TIMEDOUT;
	if (rc != 0) {
		D_ERROR(DF_UUID": dss_rpc_send MGMT_TGT_CREATE: rc="DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
		D_GOTO(decref, rc);
	}

	tc_out = crt_reply_get(tc_req);
	rc = tc_out->tc_rc;
	if (rc != 0) {
		D_ERROR(DF_UUID ": failed to create targets: rc=" DF_RC "\n",
			DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
		D_GOTO(decref, rc);
	}

	D_DEBUG(DB_MGMT, DF_UUID" created pool tgts on %zu ranks\n",
		DP_UUID(pool_uuid), tc_out->tc_ranks.ca_count);

decref:
	if (tc_out)
		D_FREE(tc_out->tc_ranks.ca_arrays);
	crt_req_decref(tc_req);
	return rc;
}

/* Report the addresses of \a target_addrs on \a rank as those the request is rejected for. */
static void
reint_report_rank(struct pool_target_addr_list *target_addrs, d_rank_t rank,
		  struct pool_target_addr_list *inval_addrs)
{
	int i;

	if (inval_addrs == NULL)
		return;

	for (i = 0; i < target_addrs->pta_number; i++) {
		if (target_addrs->pta_addrs[i].pta_rank == rank)
			pool_target_addr_list_append(inval_addrs, &target_addrs->pta_addrs[i]);
	}
}

/* Number of ranks a reintegration creates the pool on at the same time. */
#define REINT_CREATE_RANK_BATCH 32

struct reint_create_req {
	crt_rpc_t   *rcr_rpc;
	ABT_eventual rcr_eventual;
	d_rank_t     rcr_rank;
	bool         rcr_sent;
};

static void
reint_create_req_cb(const struct crt_cb_info *cb_info)
{
	ABT_eventual *eventual = cb_info->cci_arg;

	ABT_eventual_set(*eventual, (void *)&cb_info->cci_rc, sizeof(cb_info->cci_rc));
}

/* Keep in \a rc an error that is not retryable rather than a retryable one. */
static void
reint_merge_rc(int *rc, int rc1)
{
	if (rc1 == 0)
		return;
	if (*rc == 0 || (daos_rpc_retryable_rc(*rc) && !daos_rpc_retryable_rc(rc1)))
		*rc = rc1;
}

/*
 * Create and start the pool on the ranks to reintegrate. Unlike ds_mgmt_tgt_pool_create_ranks(),
 * the request is sent to each rank on its own, up to REINT_CREATE_RANK_BATCH at the same time,
 * so that the ranks which fail it are known from their own replies: they are reported in
 * \a inval_addrs, and the error returned is then one of theirs. If the reply of a rank cannot be
 * obtained, the error is returned without reporting the rank, the failure may be local.
 */
static int
reint_tgt_pool_create_ranks(uuid_t pool_uuid, d_rank_list_t *ranks, size_t scm_size,
			    size_t nvme_size, size_t meta_size,
			    struct pool_target_addr_list *target_addrs,
			    struct pool_target_addr_list *inval_addrs)
{
	struct reint_create_req *reqs;
	crt_opcode_t             opc;
	uint8_t                  mgmt_ver;
	int                      tgt_rc   = 0; /* returned by a rank */
	int                      req_rc   = 0; /* no reply from a rank */
	int                      local_rc = 0;
	int                      next     = 0;
	int                      n;
	int                      i;
	int                      rc;

	rc = ds_mgmt_rpc_protocol(&mgmt_ver);
	if (rc)
		return rc;
	opc = DAOS_RPC_OPCODE(MGMT_TGT_CREATE, DAOS_MGMT_MODULE, mgmt_ver);

	D_ALLOC_ARRAY(reqs, REINT_CREATE_RANK_BATCH);
	if (reqs == NULL)
		return -DER_NOMEM;

	while (next < ranks->rl_nr && local_rc == 0) {
		for (n = 0; n < REINT_CREATE_RANK_BATCH; n++)
			reqs[n].rcr_eventual = ABT_EVENTUAL_NULL;

		for (n = 0; n < REINT_CREATE_RANK_BATCH && next < ranks->rl_nr; n++, next++) {
			struct reint_create_req   *req = &reqs[n];
			struct mgmt_tgt_create_in *tc_in;
			d_rank_list_t one = {.rl_ranks = &ranks->rl_ranks[next], .rl_nr = 1};

			req->rcr_rpc  = NULL;
			req->rcr_sent = false;
			req->rcr_rank = ranks->rl_ranks[next];

			local_rc = crt_corpc_req_create(
			    dss_get_module_info()->dmi_ctx, NULL, &one, opc, NULL, NULL,
			    CRT_RPC_FLAG_FILTER_INVERT | CRT_RPC_FLAG_CO_FAILOUT,
			    crt_tree_topo(CRT_TREE_KNOMIAL, 4), &req->rcr_rpc);
			if (local_rc != 0) {
				n++;
				break;
			}

			crt_req_set_timeout(req->rcr_rpc,
					    pool_create_rpc_timeout(req->rcr_rpc, scm_size));
			tc_in = crt_req_get(req->rcr_rpc);
			uuid_copy(tc_in->tc_pool_uuid, pool_uuid);
			tc_in->tc_scm_size  = scm_size;
			tc_in->tc_nvme_size = nvme_size;
			tc_in->tc_meta_size = meta_size;

			if (ABT_eventual_create(sizeof(int), &req->rcr_eventual) != ABT_SUCCESS) {
				local_rc = -DER_NOMEM;
				n++;
				break;
			}

			/* As dss_rpc_send() does, keep a reference to read the reply. */
			crt_req_addref(req->rcr_rpc);
			local_rc =
			    crt_req_send(req->rcr_rpc, reint_create_req_cb, &req->rcr_eventual);
			if (local_rc != 0) {
				n++;
				break;
			}
			req->rcr_sent = true;
		}

		for (i = 0; i < n; i++) {
			struct reint_create_req *req = &reqs[i];
			int                     *status;
			int                      rc1;

			if (req->rcr_sent) {
				if (ABT_eventual_wait(req->rcr_eventual, (void **)&status) !=
				    ABT_SUCCESS)
					rc1 = -DER_MISC;
				else
					rc1 = *status;
				if (rc1 != 0) {
					DL_ERROR(rc1, DF_UUID ": no MGMT_TGT_CREATE reply, rank %u",
						 DP_UUID(pool_uuid), req->rcr_rank);
					reint_merge_rc(&req_rc, rc1);
				} else {
					struct mgmt_tgt_create_out *tc_out;

					tc_out = crt_reply_get(req->rcr_rpc);
					rc1    = tc_out->tc_rc;
					D_FREE(tc_out->tc_ranks.ca_arrays);
					if (rc1 != 0) {
						DL_ERROR(rc1,
							 DF_UUID ": failed to create pool, rank %u",
							 DP_UUID(pool_uuid), req->rcr_rank);
						reint_report_rank(target_addrs, req->rcr_rank,
								  inval_addrs);
						reint_merge_rc(&tgt_rc, rc1);
					}
				}
			}

			if (req->rcr_eventual != ABT_EVENTUAL_NULL)
				ABT_eventual_free(&req->rcr_eventual);
			if (req->rcr_rpc != NULL)
				crt_req_decref(req->rcr_rpc);
		}
	}

	D_FREE(reqs);

	/* When ranks are reported, the error is one of theirs. */
	if (tgt_rc != 0)
		return tgt_rc;
	if (req_rc != 0)
		return req_rc;
	return local_rc;
}

static int
ds_mgmt_pool_svc_create(uuid_t pool_uuid, const char *group, d_rank_list_t *ranks,
			daos_prop_t *prop, d_rank_list_t *downout_ranks, d_rank_list_t **svc_list,
			size_t domains_nr, uint32_t *domains)
{
	D_DEBUG(DB_MGMT, DF_UUID": all tgts created, setting up pool "
		"svc\n", DP_UUID(pool_uuid));

	return ds_pool_svc_dist_create(pool_uuid, ranks->rl_nr, group, ranks, domains_nr, domains,
				       prop, downout_ranks, svc_list);
}

int
ds_mgmt_create_pool(uuid_t pool_uuid, const char *group, d_rank_list_t *targets,
		    d_rank_list_t *downout_ranks, size_t scm_size, size_t nvme_size,
		    size_t meta_size, daos_prop_t *prop, d_rank_list_t **svcp, int domains_nr,
		    uint32_t *domains)
{
	d_rank_list_t *pg_ranks     = NULL;
	d_rank_list_t *pg_targets   = NULL;
	d_rank_list_t *dummy        = NULL;
	d_rank_list_t *create_ranks = NULL; /* active ranks that receive VOS-create */
	uint32_t       rollback_timeout;
	int            rc;
	int            rc_cleanup;

	D_DEBUG(DB_MGMT, DF_UUID ": create scm/meta/nvme sizes %ld/%ld/%ld downout=%u\n",
		DP_UUID(pool_uuid), scm_size, meta_size, nvme_size,
		downout_ranks != NULL ? downout_ranks->rl_nr : 0);

	/* Sanity check targets versus cart's current primary group members.
	 * If any targets not in PG, flag error before MGMT_TGT_ corpcs fail.
	 */
	rc = crt_group_ranks_get(NULL, &pg_ranks);
	D_ASSERTF(rc == 0, ""DF_RC"\n", DP_RC(rc));

	/*
	 * Build create_ranks from active targets. The control plane should pass
	 * downout_ranks separately for pool-map creation, but filter defensively so
	 * any overlap never receives MGMT_TGT_CREATE.
	 */
	rc = d_rank_list_dup(&create_ranks, targets);
	if (rc != 0)
		D_GOTO(out, rc);
	if (downout_ranks != NULL && downout_ranks->rl_nr > 0)
		d_rank_list_filter(downout_ranks, create_ranks, true /* exclude */);

	rc = d_rank_list_dup(&pg_targets, create_ranks);
	if (rc != 0)
		D_GOTO(out, rc);

	/* The pg_ranks and create_ranks lists should overlap perfectly.
	 * If not, fail early to avoid expensive corpc failures.
	 */
	d_rank_list_filter(pg_ranks, pg_targets, false /* exclude */);
	if (!d_rank_list_identical(pg_targets, create_ranks)) {
		char *pg_str, *tgt_str;

		rc = d_rank_list_to_str(pg_ranks, &pg_str);
		if (rc != 0)
			D_GOTO(out, rc);

		rc = d_rank_list_to_str(create_ranks, &tgt_str);
		if (rc != 0) {
			D_FREE(pg_str);
			D_GOTO(out, rc);
		}

		D_ERROR(DF_UUID ": create_ranks (%s) contains ranks not in pg (%s)\n",
			DP_UUID(pool_uuid), tgt_str, pg_str);

		D_FREE(pg_str);
		D_FREE(tgt_str);
		D_GOTO(out, rc = -DER_OOG);
	}

	/* Extend the create list to simulate orphan pool shard. */
	if (DAOS_FAIL_CHECK(DAOS_CHK_ORPHAN_POOL_SHARD)) {
		d_rank_t rank;
		int      i;

		rank = daos_fail_value_get();
		if (!d_rank_in_rank_list(create_ranks, rank)) {
			dummy = d_rank_list_alloc(create_ranks->rl_nr + 1);
			D_ASSERT(dummy != NULL);

			for (i = 0; i < create_ranks->rl_nr; i++)
				dummy->rl_ranks[i] = create_ranks->rl_ranks[i];
			dummy->rl_ranks[create_ranks->rl_nr] = rank;
		}
	}

	rc = ds_mgmt_tgt_pool_create_ranks(pool_uuid, dummy != NULL ? dummy : create_ranks,
					   scm_size, nvme_size, meta_size);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID ": creating pool on ranks failed", DP_UUID(pool_uuid));
		goto out_ranks;
	}

	D_INFO(DF_UUID ": creating targets on %d ranks succeeded (downout=%u)\n",
	       DP_UUID(pool_uuid), dummy != NULL ? dummy->rl_nr : create_ranks->rl_nr,
	       downout_ranks != NULL ? downout_ranks->rl_nr : 0);

	/*
	 * Pass the active `targets` plus the explicit `downout_ranks`. The pool
	 * service derives the complete initial pool map from the fault-domain tree
	 * and records `downout_ranks` as map-only entries so subsequent
	 * reintegration/exclusion ops can address them. Only active targets receive
	 * VOS/blob-store creation above.
	 */
	rc = ds_mgmt_pool_svc_create(pool_uuid, group, targets, prop, downout_ranks, svcp,
				     domains_nr, domains);
	if (rc) {
		D_ERROR("create pool "DF_UUID" svc failed: rc "DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
		/*
		 * The ds_mgmt_pool_svc_create call doesn't clean up any
		 * successful PS replica creations upon errors; we clean up
		 * those here together with other pool resources to save one
		 * round of RPCs.
		 */
out_ranks:
		/*
		 * The rollback destroy is serialized on each rank behind the MGMT_TGT_CREATE and
		 * RSVC_START handlers of this pool that it cancels or drains, and the SMD record
		 * of the pool may not exist yet, so its size tier is unknown. Grant it at least
		 * the size-tiered timeouts granted to those creates (see
		 * pool_create_rpc_timeout() and ds_pool_svc_dist_create()); a bare crt_timeout of a
		 * few seconds times out the rollback and leaves remnants behind for the retry of
		 * the same pool UUID (DAOS-19608).
		 */
		rollback_timeout = max(dss_vos_create_timeout_by_size(scm_size),
				       dss_vos_create_timeout_by_size(ds_rsvc_get_md_cap()));
		rc_cleanup = pool_destroy_ranks(pool_uuid, dummy != NULL ? dummy : create_ranks,
						rollback_timeout, NULL);
		if (rc_cleanup)
			D_ERROR(DF_UUID": failed to clean up failed pool: "DF_RC"\n",
				DP_UUID(pool_uuid), DP_RC(rc_cleanup));
		else
			D_DEBUG(DB_MGMT, DF_UUID": cleaned up failed create targets\n",
				DP_UUID(pool_uuid));
	} else {
		D_INFO(DF_UUID": creating svc succeeded\n", DP_UUID(pool_uuid));
	}

out:
	d_rank_list_free(pg_targets);
	d_rank_list_free(pg_ranks);
	d_rank_list_free(create_ranks);
	d_rank_list_free(dummy);
	D_DEBUG(DB_MGMT, "create pool "DF_UUID": "DF_RC"\n", DP_UUID(pool_uuid),
		DP_RC(rc));
	return rc;
}

int
ds_mgmt_destroy_pool(uuid_t pool_uuid, d_rank_list_t *ranks)
{
	int rc;

	D_DEBUG(DB_MGMT, "Destroying pool "DF_UUID"\n", DP_UUID(pool_uuid));

	if (ranks == NULL) {
		D_ERROR("ranks was NULL\n");
		return -DER_INVAL;
	}

	rc = ds_mgmt_tgt_pool_destroy_ranks(pool_uuid, ranks, NULL);
	if (rc != 0) {
		D_ERROR("Destroying pool " DF_UUID " failed, " DF_RC "\n", DP_UUID(pool_uuid),
			DP_RC(rc));
		goto out;
	}

	D_INFO(DF_UUID": destroy succeeded.\n", DP_UUID(pool_uuid));
out:
	return rc;
}

int
ds_mgmt_pool_extend(uuid_t pool_uuid, d_rank_list_t *svc_ranks, d_rank_list_t *rank_list,
		    size_t scm_size, size_t nvme_size, size_t meta_size, size_t domains_nr,
		    uint32_t *domains)
{
	d_rank_list_t		*unique_add_ranks = NULL;
	int			ntargets;
	int			rc;

	D_DEBUG(DB_MGMT, "extend pool "DF_UUID"\n", DP_UUID(pool_uuid));

	rc = d_rank_list_dup_sort_uniq(&unique_add_ranks, rank_list);
	if (rc != 0)
		D_GOTO(out, rc);

	rc = ds_mgmt_tgt_pool_create_ranks(pool_uuid, unique_add_ranks, scm_size, nvme_size,
					   meta_size);
	if (rc != 0) {
		D_ERROR("creating pool on ranks "DF_UUID" failed: rc "DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	}

	/* TODO: Need to make pool service aware of new rank UUIDs */

	ntargets = unique_add_ranks->rl_nr;
	rc = dsc_pool_svc_extend(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), ntargets,
				 unique_add_ranks, domains_nr, domains);
out:
	d_rank_list_free(unique_add_ranks);
	return rc;
}

int
ds_mgmt_evict_pool(uuid_t pool_uuid, d_rank_list_t *svc_ranks, uuid_t *handles, size_t n_handles,
		   uint32_t destroy, uint32_t force_destroy, char *machine, uint32_t *count)
{
	int		 rc;

	D_DEBUG(DB_MGMT, "evict pool "DF_UUID"\n", DP_UUID(pool_uuid));

	/* Evict active pool connections if they exist*/
	rc = dsc_pool_svc_check_evict(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), handles,
				      n_handles, destroy, force_destroy, machine, count);
	if (rc != 0) {
		D_ERROR("Failed to evict pool handles" DF_UUID " rc: " DF_RC "\n",
			DP_UUID(pool_uuid), DP_RC(rc));
		goto out;
	}

	D_INFO(DF_UUID": evict connections succeeded\n", DP_UUID(pool_uuid));
out:
	return rc;
}

/**
 * Change the state of \a target_addrs, which may span multiple ranks, with a single PS request.
 *
 * \param[out]	inval_addrs	optional; addresses the PS rejected the request for (see
 *				dsc_pool_svc_update_target_state())
 */
int
ds_mgmt_pool_target_update_state(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
				 struct pool_target_addr_list *target_addrs,
				 pool_comp_state_t state, size_t scm_size, size_t nvme_size,
				 size_t meta_size, bool skip_rf_check,
				 struct pool_target_addr_list *inval_addrs)
{
	int rc;

	if (state == PO_COMP_ST_UP) {
		/* When doing reintegration, need to make sure the pool is created and started on
		 * all the target ranks. This is done before calling the PS, so that if it fails
		 * on any rank, none of the targets is reintegrated.
		 */
		d_rank_list_t *reint_ranks;
		int            i;

		reint_ranks = d_rank_list_alloc(target_addrs->pta_number);
		if (reint_ranks == NULL)
			return -DER_NOMEM;

		reint_ranks->rl_nr = 0;
		for (i = 0; i < target_addrs->pta_number; i++) {
			d_rank_t rank = target_addrs->pta_addrs[i].pta_rank;

			if (!d_rank_in_rank_list(reint_ranks, rank))
				reint_ranks->rl_ranks[reint_ranks->rl_nr++] = rank;
		}

		rc = reint_tgt_pool_create_ranks(pool_uuid, reint_ranks, scm_size, nvme_size,
						 meta_size, target_addrs, inval_addrs);
		d_rank_list_free(reint_ranks);
		if (rc != 0) {
			D_ERROR("creating pool on ranks " DF_UUID " failed: rc " DF_RC "\n",
				DP_UUID(pool_uuid), DP_RC(rc));
			return rc;
		}
	}

	rc = dsc_pool_svc_update_target_state(pool_uuid, svc_ranks, mgmt_ps_call_deadline(),
					      target_addrs, state, skip_rf_check, inval_addrs);

	return rc;
}

/*
 * Start an admin-initiated discard ("dmg pool discard"): a preparation step
 * that empties DOWN/DOWNOUT ranks and waits out the NVMe GC before their
 * data-sync reintegration. Asynchronous on the involved ranks; progress is
 * polled with ds_mgmt_pool_discard_query(). \a results must have room for
 * \a ranks->rl_nr entries.
 */
int
ds_mgmt_pool_discard(uuid_t pool_uuid, d_rank_list_t *svc_ranks, d_rank_list_t *ranks,
		     uint32_t quiesce_sec, struct pool_discard_rank_result *results,
		     uint32_t *result_nr)
{
	D_DEBUG(DB_MGMT, "Discarding pool " DF_UUID ": nranks %u quiesce %u\n", DP_UUID(pool_uuid),
		ranks->rl_nr, quiesce_sec);

	return dsc_pool_svc_discard(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), ranks,
				    quiesce_sec, results, result_nr);
}

/*
 * Collect the per-rank progress of an admin-initiated discard. \a states
 * must have room for \a ranks->rl_nr entries.
 */
int
ds_mgmt_pool_discard_query(uuid_t pool_uuid, d_rank_list_t *svc_ranks, d_rank_list_t *ranks,
			   struct pool_discard_rank_state *states, uint32_t *states_nr)
{
	D_DEBUG(DB_MGMT, "Querying discard state of pool " DF_UUID ": nranks %u\n",
		DP_UUID(pool_uuid), ranks->rl_nr);

	return dsc_pool_svc_discard_query(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), ranks,
					  states, states_nr);
}

/* Get container list from the pool service for the specified pool */
int
ds_mgmt_pool_list_cont(uuid_t uuid, d_rank_list_t *svc_ranks,
		       struct daos_pool_cont_info **containers,
		       uint64_t *ncontainers)
{
	D_DEBUG(DB_MGMT, "Getting container list for pool "DF_UUID"\n",
		DP_UUID(uuid));

	/* call pool service function to issue CaRT RPC to the pool service */
	return ds_pool_svc_list_cont(uuid, svc_ranks, containers, ncontainers);
}

/**
 * Calls into the pool svc to query a pool by UUID.
 *
 * \param[in]		pool_uuid	   UUID of the pool.
 * \param[in]		svc_ranks	   Ranks of pool svc replicas.
 * \param[out]		enabled_ranks	   Optional, returned storage ranks with enabled targets.
 * \param[out]		disabled_ranks	   Optional, returned storage ranks with disabled targets.
 * \param[out]		dead_ranks	   Optional, returned storage ranks marked DEAD by SWIM.
 * \param[in]		deadline	   Unix time deadline in milliseconds
 * \param[in][out]	pool_info	   Query results
 * \param[in][out]	pool_layout_ver	   Pool global version
 * \param[in][out]	upgrade_layout_ver Latest pool global version this pool might be upgraded
 *
 * \return		0		   Success
 *			-DER_INVAL	   Invalid inputs
 *			Negative value	   Other error
 */
int
ds_mgmt_pool_query(uuid_t pool_uuid, d_rank_list_t *svc_ranks, d_rank_list_t **enabled_ranks,
		   d_rank_list_t **disabled_ranks, d_rank_list_t **dead_ranks, uint64_t deadline,
		   daos_pool_info_t *pool_info, uint32_t *pool_layout_ver,
		   uint32_t *upgrade_layout_ver, uint64_t *mem_file_bytes)
{
	if (pool_info == NULL) {
		D_ERROR("pool_info was NULL\n");
		return -DER_INVAL;
	}

	D_DEBUG(DB_MGMT, "Querying pool "DF_UUID"\n", DP_UUID(pool_uuid));

	return dsc_pool_svc_query(pool_uuid, svc_ranks, deadline, enabled_ranks, disabled_ranks,
				  dead_ranks, pool_info, pool_layout_ver, upgrade_layout_ver,
				  mem_file_bytes);
}

/**
 * Calls into the pool svc to query one or more targets of a pool storage engine.
 *
 * \param[in]		pool_uuid	UUID of the pool.
 * \param[in]		svc_ranks	Ranks of pool svc replicas.
 * \param[in]		rank		Rank of the pool storage engine.
 * \param[in]		tgts		Target indices of the engine.
 * \param[out]		infos		State, storage  capacity/usage per target in \a tgts.
 *					Allocated if returning 0. Caller frees with D_FREE().
 *
 * \return		0		Success
 *			-DER_INVAL	Invalid inputs
 *			Negative value	Other error
 */
int
ds_mgmt_pool_query_targets(uuid_t pool_uuid, d_rank_list_t *svc_ranks, d_rank_t rank,
			   d_rank_list_t *tgts, daos_target_info_t **infos,
			   uint64_t *mem_file_bytes)
{
	int			rc = 0;
	uint32_t		i;
	daos_target_info_t	*out_infos = NULL;

	if (infos == NULL) {
		D_ERROR("infos argument was NULL\n");
		return -DER_INVAL;
	}

	D_ALLOC_ARRAY(out_infos, tgts->rl_nr);
	if (out_infos == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	for (i = 0; i < tgts->rl_nr; i++) {
		uint64_t	mem_bytes = 0;

		D_DEBUG(DB_MGMT, "Querying pool "DF_UUID" rank %u tgt %u\n", DP_UUID(pool_uuid),
			rank, tgts->rl_ranks[i]);
		rc = dsc_pool_svc_query_target(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), rank,
					       tgts->rl_ranks[i], &out_infos[i], &mem_bytes);
		if (rc != 0) {
			D_ERROR(DF_UUID": dsc_pool_svc_query_target() failed rank %u tgt %u\n",
				DP_UUID(pool_uuid), rank, tgts->rl_ranks[i]);
			goto out;
		}
		if (mem_file_bytes) {
			if (*mem_file_bytes == 0) {
				*mem_file_bytes = mem_bytes;
			} else {
				D_ASSERT(mem_bytes == 0 || *mem_file_bytes == mem_bytes);
			}
		}
	}

out:
	if (rc)
		D_FREE(out_infos);
	else
		*infos = out_infos;

	return rc;
}

static int
get_access_props(uuid_t pool_uuid, d_rank_list_t *ranks, daos_prop_t **prop)
{
	static const size_t	ACCESS_PROPS_LEN = 3;
	static const uint32_t	ACCESS_PROPS[] = {DAOS_PROP_PO_ACL,
						  DAOS_PROP_PO_OWNER,
						  DAOS_PROP_PO_OWNER_GROUP};
	size_t			i;
	int			rc;
	daos_prop_t		*new_prop;

	new_prop = daos_prop_alloc(ACCESS_PROPS_LEN);
	if (new_prop == NULL)
		return -DER_NOMEM;

	for (i = 0; i < ACCESS_PROPS_LEN; i++)
		new_prop->dpp_entries[i].dpe_type = ACCESS_PROPS[i];

	rc = dsc_pool_svc_get_prop(pool_uuid, ranks, mgmt_ps_call_deadline(), new_prop);
	if (rc != 0) {
		daos_prop_free(new_prop);
		return rc;
	}

	*prop = new_prop;
	return 0;
}

int
ds_mgmt_pool_get_acl(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
		     daos_prop_t **access_prop)
{
	D_DEBUG(DB_MGMT, "Getting ACL for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	return get_access_props(pool_uuid, svc_ranks, access_prop);
}

int
ds_mgmt_pool_overwrite_acl(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
			   struct daos_acl *acl,
			   daos_prop_t **result)
{
	int			rc;
	daos_prop_t		*prop;

	D_DEBUG(DB_MGMT, "Overwriting ACL for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	prop = daos_prop_alloc(1);
	if (prop == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	prop->dpp_entries[0].dpe_type = DAOS_PROP_PO_ACL;
	prop->dpp_entries[0].dpe_val_ptr = daos_acl_dup(acl);

	rc = dsc_pool_svc_set_prop(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), prop);
	if (rc != 0)
		goto out_prop;

	rc = get_access_props(pool_uuid, svc_ranks, result);
	if (rc != 0)
		goto out_prop;

out_prop:
	daos_prop_free(prop);
out:
	return rc;
}

int
ds_mgmt_pool_update_acl(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
			struct daos_acl *acl, daos_prop_t **result)
{
	int			rc;

	D_DEBUG(DB_MGMT, "Updating ACL for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	rc = dsc_pool_svc_update_acl(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), acl);
	if (rc != 0)
		goto out;

	rc = get_access_props(pool_uuid, svc_ranks, result);
	if (rc != 0)
		goto out;

out:
	return rc;
}

int
ds_mgmt_pool_delete_acl(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
			const char *principal, daos_prop_t **result)
{
	int				rc;
	enum daos_acl_principal_type	type;
	char				*name = NULL;

	D_DEBUG(DB_MGMT, "Deleting ACL entry for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	rc = daos_acl_principal_from_str(principal, &type, &name);
	if (rc != 0)
		goto out;

	rc = dsc_pool_svc_delete_acl(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), type, name);
	if (rc != 0)
		goto out_name;

	rc = get_access_props(pool_uuid, svc_ranks, result);
	if (rc != 0)
		goto out_name;

out_name:
	D_FREE(name);
out:
	return rc;
}

int
ds_mgmt_pool_set_prop(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
		      daos_prop_t *prop)
{
	int              rc;

	if (prop == NULL || prop->dpp_entries == NULL || prop->dpp_nr < 1) {
		D_ERROR("no properties in prop list\n");
		rc = -DER_INVAL;
		goto out;
	}

	if (!daos_prop_valid(prop, true, true)) {
		D_ERROR("invalid properties\n");
		rc = -DER_INVAL;
		goto out;
	}

	D_DEBUG(DB_MGMT, "Setting properties for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	rc = dsc_pool_svc_set_prop(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), prop);

out:
	return rc;
}

int ds_mgmt_pool_upgrade(uuid_t pool_uuid, d_rank_list_t *svc_ranks)
{
	D_DEBUG(DB_MGMT, "Upgrading pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	return dsc_pool_svc_upgrade(pool_uuid, svc_ranks, mgmt_ps_call_deadline());
}

int
ds_mgmt_pool_get_prop(uuid_t pool_uuid, d_rank_list_t *svc_ranks,
		      daos_prop_t *prop)
{
	int              rc;

	if (prop == NULL || prop->dpp_entries == NULL || prop->dpp_nr < 1) {
		D_ERROR("invalid property list\n");
		rc = -DER_INVAL;
		goto out;
	}

	D_DEBUG(DB_MGMT, "Getting properties for pool "DF_UUID"\n",
		DP_UUID(pool_uuid));

	rc = dsc_pool_svc_get_prop(pool_uuid, svc_ranks, mgmt_ps_call_deadline(), prop);

out:
	return rc;
}

/**
 * Calls into the pool svc to request stopping a rebuild.
 *
 * \param[in]		pool_uuid		UUID of the pool.
 * \param[in]		force			boolean. force a rebuild in op:Fail_reclaim to stop.
 * \param[in]		svc_ranks		Ranks of pool svc replicas.
 *
 * \return			0				Success
 *					Negative value	Error
 */
int
ds_mgmt_pool_rebuild_stop(uuid_t pool_uuid, uint32_t force, d_rank_list_t *svc_ranks)
{
	D_DEBUG(DB_MGMT, "Sending request to stop rebuild for pool " DF_UUID "\n",
		DP_UUID(pool_uuid));

	return dsc_pool_svc_rebuild_stop(pool_uuid, force, svc_ranks, mgmt_ps_call_deadline());
}

/**
 * Calls into the pool svc to request start/resume rebuilding.
 *
 * \param[in]		pool_uuid		UUID of the pool.
 * \param[in]		svc_ranks		Ranks of pool svc replicas.
 *
 * \return			0				Success
 *					Negative value	Error
 */
int
ds_mgmt_pool_rebuild_start(uuid_t pool_uuid, d_rank_list_t *svc_ranks)
{
	D_DEBUG(DB_MGMT, "Sending request to start/resume rebuilding for pool " DF_UUID "\n",
		DP_UUID(pool_uuid));

	return dsc_pool_svc_rebuild_start(pool_uuid, svc_ranks, mgmt_ps_call_deadline());
}

/**
 * Calls into the pool svc to request evaluation of self_heal system property.
 *
 * \param[in]		pool_uuid		UUID of the pool.
 * \param[in]		svc_ranks		Ranks of pool svc replicas.
 * \param[in]		sys_self_heal		Value of system property "self_heal"
 *
 * \return			0				Success
 *					Negative value	Error
 */
int
ds_mgmt_pool_self_heal_eval(uuid_t pool_uuid, d_rank_list_t *svc_ranks, uint64_t sys_self_heal)
{
	D_DEBUG(DB_MGMT,
		"Sending request to evaluate self_heal system property for pool " DF_UUID "\n",
		DP_UUID(pool_uuid));

	return dsc_pool_svc_eval_self_heal(pool_uuid, svc_ranks, mgmt_ps_call_deadline(),
					   sys_self_heal);
}

/**
 * Destroy the specified pool shard on the specified storage rank
 */
int
ds_mgmt_tgt_pool_shard_destroy(uuid_t pool_uuid, int shard_idx, d_rank_t rank, int *rpc_rc)
{
	crt_rpc_t				*req = NULL;
	struct mgmt_tgt_shard_destroy_in	*tsdi;
	struct mgmt_tgt_shard_destroy_out	*tsdo;
	crt_endpoint_t				 tgt_ep;
	crt_opcode_t				 opc;
	int					 rc;
	uint8_t                                  mgmt_ver;

	*rpc_rc = 0;
	rc = ds_mgmt_rpc_protocol(&mgmt_ver);
	if (rc)
		goto out;

	tgt_ep.ep_grp = NULL;
	tgt_ep.ep_rank = rank;
	tgt_ep.ep_tag = daos_rpc_tag(DAOS_REQ_TGT, shard_idx);

	opc = DAOS_RPC_OPCODE(MGMT_TGT_SHARD_DESTROY, DAOS_MGMT_MODULE, mgmt_ver);

	rc = crt_req_create(dss_get_module_info()->dmi_ctx, &tgt_ep, opc, &req);
	if (rc != 0)
		goto out;

	tsdi = crt_req_get(req);
	D_ASSERT(tsdi != NULL);

	uuid_copy(tsdi->tsdi_pool_uuid, pool_uuid);
	tsdi->tsdi_shard_idx = shard_idx;

	rc = dss_rpc_send(req);
	*rpc_rc = rc;
	if (rc != 0)
		goto out;

	tsdo = crt_reply_get(req);
	rc = tsdo->tsdo_rc;

out:
	if (req != NULL)
		crt_req_decref(req);

	if (rc != 0)
		D_ERROR("Failed to destroy pool "DF_UUIDF" shard %u on rank %u: "DF_RC"\n",
			DP_UUID(pool_uuid), shard_idx, rank, DP_RC(rc));

	return rc;
}
