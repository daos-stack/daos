/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of CaRT. It implements the CaRT bulk related APIs.
 */
#define D_LOGFAC	DD_FAC(bulk)

#include "crt_internal.h"

/** Check the validation of the d_sg_list_t parameter */
static inline bool
crt_sgl_valid(d_sg_list_t *sgl)
{
	d_iov_t *iov;
	int      i;

	if (sgl == NULL || sgl->sg_nr == 0) {
		if (sgl == NULL)
			D_ERROR("invalid parameter, NULL sgl.\n");
		else
			D_ERROR("invalid parameter, zero sgl.sg_nr.\n");
		return false;
	}

	/* HG_Bulk_create allows to pass in a NULL but_ptrs in which case HG
	 * will internally allocate memory, temporarily not use this feature.
	 */
	if (sgl->sg_iovs == NULL) {
		D_ERROR("invalid parameter, NULL sgl->sg_iovs.\n");
		return false;
	}
	for (i = 0; i < sgl->sg_nr; i++) {
		iov = &sgl->sg_iovs[i];
		if (iov->iov_buf == NULL || iov->iov_buf_len == 0) {
			if (iov->iov_buf == NULL)
				D_ERROR("invalid parameter, sg_iovs[%d]."
					"iov_buf is NULL.\n", i);
			else
				D_ERROR("invalid parameter, sg_iovs[%d]."
					"iov_buf_len is 0.\n", i);
			return false;
		}
	}
	return true;
}

/** check the validation of bulk descriptor */
static inline bool
crt_bulk_desc_valid(struct crt_bulk_desc *bulk_desc)
{
	if (bulk_desc == NULL || bulk_desc->bd_rpc == NULL ||
	    bulk_desc->bd_rpc->cr_ctx == CRT_CONTEXT_NULL ||
	    bulk_desc->bd_remote_hdl == CRT_BULK_NULL ||
	    bulk_desc->bd_local_hdl == CRT_BULK_NULL ||
	    (bulk_desc->bd_bulk_op != CRT_BULK_PUT &&
	     bulk_desc->bd_bulk_op != CRT_BULK_GET) ||
	    bulk_desc->bd_len == 0) {
		if (bulk_desc == NULL) {
			D_ERROR("invalid parameter, NULL bulk_desc.\n");
			return false;
		}
		if (bulk_desc->bd_rpc == NULL) {
			D_ERROR("invalid parameter, NULL bulk_desc->db_rpc.\n");
			return false;
		}
		if (bulk_desc->bd_rpc->cr_ctx == CRT_CONTEXT_NULL) {
			D_ERROR("invalid parameter, NULL bulk_desc->db_rpc->dr_ctx.\n");
			return false;
		}
		D_ERROR("invalid parameter, bulk_desc remote_hdl:%p,"
			"local_hdl:%p, bulk_op:%d, len: "DF_U64".\n",
			bulk_desc->bd_remote_hdl,
			bulk_desc->bd_local_hdl,
			bulk_desc->bd_bulk_op, bulk_desc->bd_len);
		return false;
	} else {
		return true;
	}
}

int
crt_bulk_create_with_mdev(crt_context_t crt_ctx, d_sg_list_t *sgl, crt_bulk_perm_t bulk_perm,
			  const d_mem_dev_t *mem_dev, crt_bulk_t *bulk_hdl)
{
	struct crt_context *ctx;
	struct crt_bulk    *ret_hdl  = NULL;
	int                 quota_rc = 0;
	int                 rc       = 0;

	if (crt_ctx == CRT_CONTEXT_NULL || !crt_sgl_valid(sgl) ||
	    (bulk_perm != CRT_BULK_RW && bulk_perm != CRT_BULK_RO && bulk_perm != CRT_BULK_WO) ||
	    bulk_hdl == NULL) {
		D_ERROR("invalid parameter, crt_ctx: %p, "
			"crt_sgl_valid: %d, bulk_perm: %d, bulk_hdl: %p.\n",
			crt_ctx, crt_sgl_valid(sgl), bulk_perm, bulk_hdl);
		D_GOTO(out, rc = -DER_INVAL);
	}

	ctx = crt_ctx;

	if (mem_dev != NULL && mem_dev->md_type != D_MEM_TYPE_HOST && !crt_gdata.cg_mem_device) {
		D_ERROR("device memory (type %d) needs memory device support, see D_MEM_DEVICE\n",
			mem_dev->md_type);
		D_GOTO(out, rc = -DER_NOTSUPPORTED);
	}

	D_ALLOC_PTR(ret_hdl);
	if (ret_hdl == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	ret_hdl->refcount = 1;
	/* zeroed by the allocation, which is host memory */
	if (mem_dev != NULL)
		ret_hdl->mem_dev = *mem_dev;

	/* TODO: currently only 1 secondary provider is supported */
	ret_hdl->prov_idx = crt_bulk_provider_index(ctx->cc_primary);

	quota_rc = get_quota_resource(crt_ctx, CRT_QUOTA_BULKS);
	if (quota_rc == -DER_QUOTA_LIMIT && ret_hdl->mem_dev.md_type != D_MEM_TYPE_HOST) {
		/*
		 * Never defer device memory: a deferred handle is created, and the memory
		 * registered, by the thread that encodes the RPC, which may lack what the device
		 * runtime needs of the registering thread (e.g. a current CUDA context). Register
		 * it now on the caller's thread; it still counts towards the quota.
		 */
		record_quota_resource(crt_ctx, CRT_QUOTA_BULKS);
		quota_rc = 0;
	}
	if (quota_rc == -DER_QUOTA_LIMIT) {
		int i;

		D_ALLOC_ARRAY(ret_hdl->iovs, sgl->sg_nr);
		if (ret_hdl->iovs == NULL) {
			D_FREE(ret_hdl);
			D_GOTO(out, rc = -DER_NOMEM);
		}
		for (i = 0; i < sgl->sg_nr; i++)
			ret_hdl->iovs[i] = sgl->sg_iovs[i];
		ret_hdl->sgl.sg_nr     = sgl->sg_nr;
		ret_hdl->sgl.sg_nr_out = sgl->sg_nr_out;
		ret_hdl->sgl.sg_iovs   = ret_hdl->iovs;

		D_DEBUG(DB_ALL, "Exceeded bulk limit, deferring bulk handle %p allocation\n",
			ret_hdl);
		ret_hdl->bound       = false;
		ret_hdl->bulk_perm   = bulk_perm;
		ret_hdl->hg_bulk_hdl = HG_BULK_NULL;
		ret_hdl->crt_ctx     = crt_ctx;
		ret_hdl->deferred    = true;

		D_GOTO(out, rc = DER_SUCCESS);
	}

	ret_hdl->deferred = false;
	ret_hdl->crt_ctx  = crt_ctx;

	rc = crt_hg_bulk_create(&ctx->cc_hg_ctx, sgl, bulk_perm, &ret_hdl->mem_dev,
				&ret_hdl->hg_bulk_hdl);
	if (rc != 0) {
		CRT_METRIC_INC(ctx, CM_BULK_CREATE_FAILED);
		D_ERROR("crt_hg_bulk_create() failed, rc: " DF_RC "\n", DP_RC(rc));
		/* no handle was created, give the quota slot back */
		put_quota_resource(crt_ctx, CRT_QUOTA_BULKS);
		if (ret_hdl->iovs != NULL)
			D_FREE(ret_hdl->iovs);

		D_FREE(ret_hdl);
		D_GOTO(out, rc);
	}

	CRT_METRIC_INC(ctx, CM_BULK_CREATE);

out:
	if (rc == 0 && bulk_hdl)
		*bulk_hdl = ret_hdl;
	return rc;
}

int
crt_bulk_create(crt_context_t crt_ctx, d_sg_list_t *sgl, crt_bulk_perm_t bulk_perm,
		crt_bulk_t *bulk_hdl)
{
	return crt_bulk_create_with_mdev(crt_ctx, sgl, bulk_perm, NULL, bulk_hdl);
}

int
crt_bulk_get_provider_index(crt_bulk_t crt_bulk, uint32_t *ret_idx)
{
	struct crt_bulk *bulk = crt_bulk;
	int              rc   = 0;

	if (bulk == NULL) {
		D_ERROR("bulk is NULL\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (ret_idx == NULL) {
		D_ERROR("ret_idx is NULL\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	*ret_idx = bulk->prov_idx;
out:
	return rc;
}

int
crt_bulk_bind(crt_bulk_t crt_bulk, crt_context_t crt_ctx)
{
	struct crt_context *ctx  = crt_ctx;
	struct crt_bulk    *bulk = crt_bulk;
	int                 rc   = 0;

	if (ctx == NULL || bulk == NULL) {
		D_ERROR("invalid parameter, NULL crt_ctx or crt_bulk.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (bulk->deferred) {
		bulk->bound = true;
		D_GOTO(out, rc = DER_SUCCESS);
	}

	rc = crt_hg_bulk_bind(bulk->hg_bulk_hdl, &ctx->cc_hg_ctx);
	if (rc != 0) {
		D_ERROR("crt_hg_bulk_bind() failed, rc: %d.\n", rc);
		D_GOTO(out, rc);
	}

out:
	if (rc == 0)
		CRT_METRIC_INC(ctx, CM_BULK_BOUND);
	return rc;
}

int
crt_bulk_addref(crt_bulk_t crt_bulk)
{
	struct crt_bulk *bulk = crt_bulk;
	int              rc   = DER_SUCCESS;

	if (bulk == NULL) {
		D_ERROR("invalid parameter, NULL bulk\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	atomic_fetch_add(&bulk->refcount, 1);
out:
	return rc;
}

int
crt_bulk_free(crt_bulk_t crt_bulk)
{
	struct crt_bulk *bulk = crt_bulk;

	if (bulk == NULL) {
		D_ERROR("invalid parameter, NULL bulk\n");
		return -DER_INVAL;
	}

	if (atomic_fetch_sub(&bulk->refcount, 1) > 1)
		return DER_SUCCESS;

	crt_bulk_free_common(bulk);

	return DER_SUCCESS;
}

void
crt_bulk_free_common(struct crt_bulk *bulk)
{
	struct crt_context *ctx;
	hg_return_t         hg_ret;

	D_ASSERT(bulk != NULL);

	if (bulk->hg_bulk_hdl != HG_BULK_NULL) {
		hg_ret = HG_Bulk_free(bulk->hg_bulk_hdl);
		if (hg_ret != HG_SUCCESS) {
			D_ERROR("HG_Bulk_free() failed (%s)\n", HG_Error_to_string(hg_ret));
			/* Ignore the error, as we are already in a cleanup path */
		}
	}

	ctx = bulk->crt_ctx;

	/* bulks that are decoded don't have a cart context associated with them */
	if (ctx)
		CRT_METRIC_INC(ctx, CM_BULK_FREE);

	/* decoded bulks are not counted towards quota; such bulks have crt_ctx set to NULL */
	if (!bulk->deferred && ctx != NULL)
		put_quota_resource(ctx, CRT_QUOTA_BULKS);

	D_FREE(bulk->iovs);
	D_FREE(bulk);
}

/* Helper function to check for bulk expiration */
static inline bool
crt_bulk_desc_expired(struct crt_bulk_desc *bulk_desc)
{
	uint64_t             now_sec;
	struct crt_rpc_priv *rpc_priv;

	now_sec  = d_realtime_sec();
	rpc_priv = container_of(bulk_desc->bd_rpc, struct crt_rpc_priv, crp_pub);

	/* Deadline expired */
	if (now_sec > rpc_priv->crp_deadline_sec) {
		RPC_TRACE(DB_NET, rpc_priv,
			  "Deadline expired for bulk. Deadline=" DF_U64 ", now=" DF_U64
			  " seconds\n",
			  rpc_priv->crp_deadline_sec, now_sec);
		return true;
	}

	return false;
}

int
verify_complete_cb(const struct crt_bulk_cb_info *cb_info)
{
	struct crt_bulk_cb_info actual_info;
	crt_bulk_cb_t           complete_cb;

	actual_info = *cb_info;

	/* If successful transfer, check for expired deadline */
	if (cb_info->bci_rc == 0) {
		if (crt_bulk_desc_expired(cb_info->bci_bulk_desc))
			actual_info.bci_rc = -DER_TIMEDOUT;
	}

	complete_cb = (crt_bulk_cb_t)cb_info->bci_complete_cb;
	D_ASSERT(complete_cb != NULL);

	return complete_cb(&actual_info);
}

int
crt_bulk_transfer(struct crt_bulk_desc *bulk_desc, crt_bulk_cb_t complete_cb,
		  void *arg, crt_bulk_opid_t *opid)
{
	int rc = 0;

	if (!crt_bulk_desc_valid(bulk_desc)) {
		D_ERROR("invalid parameter of bulk_desc.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (crt_bulk_desc_expired(bulk_desc))
		D_GOTO(out, rc = -DER_TIMEDOUT);

	rc = crt_hg_bulk_transfer(bulk_desc->bd_rpc->cr_ctx, bulk_desc, verify_complete_cb,
				  complete_cb, arg, opid, false);
	if (rc != 0)
		DL_ERROR(rc, "crt_hg_bulk_transfer() failed; origin=%s",
			 crt_req_origin_addr_get(bulk_desc->bd_rpc));
out:
	return rc;
}

int
crt_bulk_bind_transfer(struct crt_bulk_desc *bulk_desc, crt_bulk_cb_t complete_cb, void *arg,
		       crt_bulk_opid_t *opid)
{
	if (!crt_bulk_desc_valid(bulk_desc))
		return -DER_INVAL;

	return crt_bulk_bind_transfer_ctx(bulk_desc->bd_rpc->cr_ctx, bulk_desc, complete_cb, arg,
					  opid);
}

int
crt_bulk_bind_transfer_ctx(crt_context_t ctx, struct crt_bulk_desc *bulk_desc,
			   crt_bulk_cb_t complete_cb, void *arg, crt_bulk_opid_t *opid)
{
	int rc = 0;

	if (ctx == CRT_CONTEXT_NULL) {
		D_ERROR("Invalid null bulk transfer context\n");
		return -DER_INVAL;
	}

	if (!crt_bulk_desc_valid(bulk_desc)) {
		D_ERROR("invalid parameter, bulk_desc not valid.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (crt_bulk_desc_expired(bulk_desc))
		D_GOTO(out, rc = -DER_TIMEDOUT);

	rc = crt_hg_bulk_transfer(ctx, bulk_desc, verify_complete_cb, complete_cb, arg, opid, true);
	if (rc != 0)
		DL_ERROR(rc, "crt_hg_bulk_transfer() failed; origin=%s",
			 crt_req_origin_addr_get(bulk_desc->bd_rpc));
out:
	return rc;
}

int
crt_bulk_get_len(crt_bulk_t crt_bulk, size_t *bulk_len)
{
	struct crt_bulk *bulk = crt_bulk;

	if (bulk_len == NULL) {
		D_ERROR("bulk_len is NULL\n");
		return -DER_INVAL;
	}

	if (bulk == NULL) {
		D_ERROR("bulk is NULL\n");
		return -DER_INVAL;
	}

	if (bulk->deferred)
		return -DER_NOTSUPPORTED;

	*bulk_len = crt_hg_bulk_get_len(bulk->hg_bulk_hdl);
	return 0;
}

int
crt_bulk_get_sgnum(crt_bulk_t crt_bulk, unsigned int *bulk_sgnum)
{
	struct crt_bulk *bulk = crt_bulk;

	D_ASSERT(bulk_sgnum != NULL);
	D_ASSERT(bulk != NULL);

	if (bulk->deferred)
		return -DER_NOTSUPPORTED;

	*bulk_sgnum = crt_hg_bulk_get_sgnum(bulk->hg_bulk_hdl);
	return 0;
}

int
crt_bulk_access(crt_bulk_t crt_bulk, d_sg_list_t *sgl)
{
	struct crt_bulk *bulk = crt_bulk;
	int              rc   = 0;

	if (bulk == NULL) {
		D_ERROR("invalid parameter, NULL bulk.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (sgl == NULL) {
		D_ERROR("invalid parameter, NULL sgl pointer.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (bulk->deferred)
		*sgl = bulk->sgl;
	else
		rc = crt_hg_bulk_access(bulk->hg_bulk_hdl, sgl);

out:
	return rc;
}

int
crt_bulk_abort(crt_context_t crt_ctx, crt_bulk_opid_t opid)
{
	return HG_Bulk_cancel(opid);
}
