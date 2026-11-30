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
#include "native/cart_bulk.h"

struct native_remote_wrapper {
	struct crt_bulk               bulk;
	struct crt_native_cart_remote remote;
};

int
crt_native_cart_wrap_remote(struct crt_native_cart_bulk    *binding,
			    struct crt_native_bulk_session *session, uint64_t id,
			    const struct crt_native_bulk_remote *descriptor, crt_bulk_t *out)
{
	struct native_remote_wrapper *wrapper;
	if (binding == NULL || session == NULL || descriptor == NULL || out == NULL ||
	    descriptor->lease_id != id)
		return -DER_INVAL;
	D_ALLOC_PTR(wrapper);
	if (wrapper == NULL)
		return -DER_NOMEM;
	wrapper->bulk.refcount      = 1;
	wrapper->bulk.native_remote = &wrapper->remote;
	wrapper->remote             = (struct crt_native_cart_remote){.binding    = binding,
								      .session    = session,
								      .descriptor = descriptor,
								      .handle     = &wrapper->bulk};
	crt_native_cart_remote_acquire(&wrapper->remote);
	*out = &wrapper->bulk;
	return 0;
}

void
crt_native_cart_destroy_remote(struct crt_native_cart_remote *remote)
{
	/* The worker already dropped the last wrapper reference; only the owner
	 * consumes this deferred destruction after releasing its import pin.
	 */
	struct native_remote_wrapper *wrapper =
	    container_of(remote, struct native_remote_wrapper, remote);
	D_FREE(wrapper);
}

int
crt_native_cart_remote_info(crt_bulk_t handle, struct crt_native_cart_bulk **binding,
			    struct crt_native_bulk_session      **session,
			    const struct crt_native_bulk_remote **descriptor)
{
	struct crt_bulk *bulk = handle;
	if (bulk == NULL || bulk->native_remote == NULL)
		return -DER_INVAL;
	if (binding)
		*binding = bulk->native_remote->binding;
	if (session)
		*session = bulk->native_remote->session;
	if (descriptor)
		*descriptor = bulk->native_remote->descriptor;
	return 0;
}

int
crt_native_cart_bulk_permission(crt_bulk_t handle, crt_bulk_perm_t *permission)
{
	struct crt_bulk *bulk = handle;
	if (bulk == NULL || permission == NULL || bulk->native_remote != NULL ||
	    !bulk->native_local)
		return -DER_INVAL;
	*permission = bulk->bulk_perm;
	return 0;
}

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
crt_bulk_create(crt_context_t crt_ctx, d_sg_list_t *sgl,
		crt_bulk_perm_t bulk_perm, crt_bulk_t *bulk_hdl)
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

	D_ALLOC_PTR(ret_hdl);
	if (ret_hdl == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	ret_hdl->refcount = 1;
	ret_hdl->bulk_perm = bulk_perm;

	quota_rc = get_quota_resource(crt_ctx, CRT_QUOTA_BULKS);
	if (crt_provider_is_native(ctx->cc_hg_ctx.chc_provider)) {
		D_ALLOC_ARRAY(ret_hdl->iovs, sgl->sg_nr);
		if (ret_hdl->iovs == NULL) {
			if (quota_rc == 0)
				put_quota_resource(ctx, CRT_QUOTA_BULKS);
			D_FREE(ret_hdl);
			D_GOTO(out, rc = -DER_NOMEM);
		}
		memcpy(ret_hdl->iovs, sgl->sg_iovs, sgl->sg_nr * sizeof(*ret_hdl->iovs));
		ret_hdl->sgl          = *sgl;
		ret_hdl->sgl.sg_iovs  = ret_hdl->iovs;
		ret_hdl->crt_ctx      = ctx;
		ret_hdl->native_local = true;
		ret_hdl->deferred     = quota_rc == -DER_QUOTA_LIMIT;
		rc                    = crt_native_bulk_context_hold(ctx);
		if (rc != 0) {
			if (quota_rc == 0)
				put_quota_resource(ctx, CRT_QUOTA_BULKS);
			D_FREE(ret_hdl->iovs);
			D_FREE(ret_hdl);
			D_GOTO(out, rc);
		}
		CRT_METRIC_INC(ctx, CM_BULK_CREATE);
		D_GOTO(out, rc = 0);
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

	rc = crt_hg_bulk_create(&ctx->cc_hg_ctx, sgl, bulk_perm, &ret_hdl->hg_bulk_hdl);
	if (rc != 0) {
		CRT_METRIC_INC(ctx, CM_BULK_CREATE_FAILED);
		D_ERROR("crt_hg_bulk_create() failed, rc: " DF_RC "\n", DP_RC(rc));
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
crt_bulk_bind(crt_bulk_t crt_bulk, crt_context_t crt_ctx)
{
	struct crt_context *ctx  = crt_ctx;
	struct crt_bulk    *bulk = crt_bulk;
	int                 rc   = 0;

	if (ctx == NULL || bulk == NULL) {
		D_ERROR("invalid parameter, NULL crt_ctx or crt_bulk.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}
	if (bulk->native_remote != NULL)
		D_GOTO(out, rc = -DER_NOTSUPPORTED);
	if (bulk->native_local)
		D_GOTO(out, rc = -DER_NOTSUPPORTED);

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
	if (bulk->native_remote != NULL) {
		crt_native_cart_remote_release(bulk->native_remote);
		return;
	}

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
	if (bulk->native_local)
		crt_native_bulk_context_drop(ctx);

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

bool
crt_native_cart_bulk_expired(struct crt_bulk_desc *desc)
{
	return crt_bulk_desc_expired(desc);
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
	if (((struct crt_bulk *)bulk_desc->bd_remote_hdl)->native_remote != NULL) {
		struct crt_native_cart_bulk *binding =
		    ((struct crt_bulk *)bulk_desc->bd_remote_hdl)->native_remote->binding;
		return crt_native_cart_bulk_transfer(binding, bulk_desc, verify_complete_cb,
						     complete_cb, arg, opid);
	}
	if (((struct crt_bulk *)bulk_desc->bd_local_hdl)->native_local ||
	    crt_provider_is_native(((struct crt_context *)bulk_desc->bd_rpc->cr_ctx)->cc_hg_ctx.chc_provider))
		D_GOTO(out, rc = -DER_NOTSUPPORTED);

	rc = crt_hg_bulk_transfer(bulk_desc, verify_complete_cb, complete_cb, arg, opid, false);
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
	int rc = 0;

	if (!crt_bulk_desc_valid(bulk_desc)) {
		D_ERROR("invalid parameter, bulk_desc not valid.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (crt_bulk_desc_expired(bulk_desc))
		D_GOTO(out, rc = -DER_TIMEDOUT);
	if (((struct crt_bulk *)bulk_desc->bd_remote_hdl)->native_remote != NULL ||
	    ((struct crt_bulk *)bulk_desc->bd_local_hdl)->native_local ||
	    crt_provider_is_native(((struct crt_context *)bulk_desc->bd_rpc->cr_ctx)->cc_hg_ctx.chc_provider))
		D_GOTO(out, rc = -DER_NOTSUPPORTED);

	rc = crt_hg_bulk_transfer(bulk_desc, verify_complete_cb, complete_cb, arg, opid, true);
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
	if (bulk->native_local) {
		*bulk_len = 0;
		for (unsigned i = 0; i < bulk->sgl.sg_nr; i++) {
			if (bulk->sgl.sg_iovs[i].iov_buf_len > SIZE_MAX - *bulk_len)
				return -DER_OVERFLOW;
			*bulk_len += bulk->sgl.sg_iovs[i].iov_buf_len;
		}
		return 0;
	}

	if (bulk->deferred)
		return -DER_NOTSUPPORTED;

	if (bulk->native_remote != NULL) {
		uint64_t length = bulk->native_remote->descriptor->length;
		if (length > SIZE_MAX)
			return -DER_OVERFLOW;
		*bulk_len = length;
	} else
		*bulk_len = crt_hg_bulk_get_len(bulk->hg_bulk_hdl);
	return 0;
}

int
crt_bulk_get_sgnum(crt_bulk_t crt_bulk, unsigned int *bulk_sgnum)
{
	struct crt_bulk *bulk = crt_bulk;

	D_ASSERT(bulk_sgnum != NULL);
	D_ASSERT(bulk != NULL);
	if (bulk->native_local) {
		*bulk_sgnum = bulk->sgl.sg_nr;
		return 0;
	}

	if (bulk->deferred)
		return -DER_NOTSUPPORTED;

	*bulk_sgnum = bulk->native_remote != NULL ? bulk->native_remote->descriptor->count
						  : crt_hg_bulk_get_sgnum(bulk->hg_bulk_hdl);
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

	if (bulk->native_remote != NULL)
		D_GOTO(out, rc = -DER_NOTSUPPORTED);
	if (bulk->deferred || bulk->native_local)
		*sgl = bulk->sgl;
	else
		rc = crt_hg_bulk_access(bulk->hg_bulk_hdl, sgl);

out:
	return rc;
}

int
crt_bulk_abort(crt_context_t crt_ctx, crt_bulk_opid_t opid)
{
	int rc;
	if (crt_native_cart_bulk_try_abort(crt_ctx, opid, &rc))
		return rc;
	return HG_Bulk_cancel(opid);
}
