/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This file is part of CaRT. It implements the main interfaces to mercury.
 */
#define D_LOGFAC	DD_FAC(hg)

#include "crt_internal.h"

#include <sys/epoll.h>

static inline int
crt_epoll_wait(int fd, struct epoll_event *events, int maxevents, const struct timespec *timeout);

/*
 * List of supported CaRT providers. The table is terminated with the last entry
 * having nad_str = NULL.
 */
struct crt_na_dict crt_na_dict[] = {{
					.nad_type       = CRT_PROV_SM,
					.nad_str        = "sm",
					.nad_contig_eps = false,
					.nad_port_bind  = false,
				    },
				    {
					.nad_type       = CRT_PROV_OFI_VERBS_RXM,
					.nad_str        = "ofi+verbs;ofi_rxm",
					.nad_alt_str    = "ofi+verbs",
					.nad_contig_eps = true,
					.nad_port_bind  = true,
				    },
				    {
					.nad_type       = CRT_PROV_OFI_TCP,
					.nad_str        = "ofi+tcp",
					.nad_contig_eps = true,
					.nad_port_bind  = true,
				    },
				    {
					.nad_type       = CRT_PROV_OFI_TCP_RXM,
					.nad_str        = "ofi+tcp;ofi_rxm",
					.nad_contig_eps = true,
					.nad_port_bind  = true,
				    },
				    {
					.nad_type       = CRT_PROV_OFI_CXI,
					.nad_str        = "ofi+cxi",
					.nad_contig_eps = true,
					.nad_port_bind  = false,
				    },
				    {
					.nad_type       = CRT_PROV_OFI_OPX,
					.nad_str        = "ofi+opx",
					.nad_contig_eps = false,
					.nad_port_bind  = true,
				    },
				    {
					.nad_type       = CRT_PROV_UCX,
					.nad_str        = "ucx+ud_x",
					.nad_contig_eps = true,
					.nad_port_bind  = true,
				    },
				    {
					.nad_type       = CRT_PROV_DOCA_RC,
					.nad_native     = true,
					.nad_str        = "doca+rc",
					.nad_contig_eps = true,
					.nad_port_bind  = true,
				    },
				    {
					.nad_str = NULL,
				    }};

const char *
crt_native_provider_name(crt_provider_t provider)
{
	for (unsigned i = 0; crt_na_dict[i].nad_str; i++)
		if (crt_na_dict[i].nad_type == provider && crt_na_dict[i].nad_native)
			return crt_na_dict[i].nad_str;
	return NULL;
}
bool
crt_provider_is_native(crt_provider_t provider)
{
	return crt_native_provider_name(provider) != NULL;
}

int
crt_hg_parse_uri(const char *uri, crt_provider_t *prov, char *addr)
{
	char	copy_uri[CRT_ADDR_STR_MAX_LEN];
	char	*provider_str;
	char	*addr_str;
	char	*track;

	strncpy(copy_uri, uri, CRT_ADDR_STR_MAX_LEN - 1);

	/*
	 * Addresses have a form of "provider://[address]
	 * For auto_sm feature address will be "provider://[address] na+sm://[sm_addr]"
	 * We only care about parsing out main provider address for now
	 */
	provider_str = strtok_r(copy_uri, "://", &track);
	if (!provider_str) {
		D_ERROR("Failed to parse provider string from uri=%s\n", uri);
		return -DER_INVAL;
	}

	addr_str = strtok_r(NULL, " ", &track);
	if (!addr_str) {
		D_ERROR("Failed to parse address string from uri=%s\n", uri);
		return -DER_INVAL;
	}

	if (prov)
		*prov = crt_prov_str_to_prov(provider_str);

	if (addr)
		strncpy(addr, addr_str + 2, CRT_ADDR_STR_MAX_LEN - 1);

	return 0;
}

crt_provider_t
crt_prov_str_to_prov(const char *prov_str)
{
	int i = 0;

	while (crt_na_dict[i].nad_str) {
		if (strcmp(prov_str, crt_na_dict[i].nad_str) == 0 ||
		    (crt_na_dict[i].nad_alt_str &&
		     strcmp(prov_str, crt_na_dict[i].nad_alt_str) == 0))
			return crt_na_dict[i].nad_type;
		i++;
	}

	return CRT_PROV_UNKNOWN;
}

/**
 * Enable the HG handle pool, can change/tune the max_num and prepost_num.
 * This allows the pool be enabled/re-enabled and be tunable at runtime
 * automatically based on workload or manually by cart_ctl.
 */
static inline int
crt_hg_pool_enable(struct crt_hg_context *hg_ctx, int32_t max_num,
		   int32_t prepost_num)
{
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;
	struct crt_hg_hdl	*hdl;
	bool			 prepost;
	hg_return_t		 hg_ret = HG_SUCCESS;
	int			 rc = 0;

	if (hg_ctx == NULL || max_num <= 0 || prepost_num < 0 ||
	    prepost_num > max_num) {
		D_ERROR("Invalid parameter of crt_hg_pool_enable, hg_ctx %p, "
			"max_bum %d, prepost_num %d.\n", hg_ctx, max_num,
			prepost_num);
		D_GOTO(out, rc = -DER_INVAL);
	}

	D_SPIN_LOCK(&hg_pool->chp_lock);
	hg_pool->chp_max_num = max_num;
	hg_pool->chp_enabled = true;
	prepost = hg_pool->chp_num < prepost_num;
	D_SPIN_UNLOCK(&hg_pool->chp_lock);

	while (prepost) {
		D_ALLOC_PTR(hdl);
		if (hdl == NULL) {
			rc = -DER_NOMEM;
			break;
		}
		D_INIT_LIST_HEAD(&hdl->chh_link);

		hg_ret = HG_Create(hg_ctx->chc_hgctx, NULL, CRT_HG_RPCID, &hdl->chh_hdl);
		if (hg_ret != HG_SUCCESS) {
			D_FREE(hdl);
			D_ERROR("HG_Create() failed, hg_ret: %d.\n", hg_ret);
			rc = crt_hgret_2_der(hg_ret);
			break;
		}

		D_SPIN_LOCK(&hg_pool->chp_lock);
		d_list_add_tail(&hdl->chh_link, &hg_pool->chp_list);
		hg_pool->chp_num++;
		D_DEBUG(DB_NET, "hg_pool %p, add, chp_num %d.\n",
			hg_pool, hg_pool->chp_num);
		if (hg_pool->chp_num >= prepost_num)
			prepost = false;
		D_SPIN_UNLOCK(&hg_pool->chp_lock);
	}

out:
	return rc;
}

static inline void
crt_hg_pool_disable(struct crt_hg_context *hg_ctx)
{
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;
	struct crt_hg_hdl	*hdl;
	d_list_t		 destroy_list;
	hg_return_t		 hg_ret = HG_SUCCESS;

	D_INIT_LIST_HEAD(&destroy_list);

	D_SPIN_LOCK(&hg_pool->chp_lock);
	hg_pool->chp_num = 0;
	hg_pool->chp_max_num = 0;
	hg_pool->chp_enabled = false;
	d_list_splice_init(&hg_pool->chp_list, &destroy_list);
	D_DEBUG(DB_NET, "hg_pool %p disabled and become empty (chp_num 0).\n",
		hg_pool);
	D_SPIN_UNLOCK(&hg_pool->chp_lock);

	while ((hdl = d_list_pop_entry(&destroy_list,
				       struct crt_hg_hdl,
				       chh_link))) {
		D_ASSERT(hdl->chh_hdl != HG_HANDLE_NULL);
		hg_ret = HG_Destroy(hdl->chh_hdl);
		if (hg_ret != HG_SUCCESS)
			D_ERROR("HG_Destroy() failed, hg_hdl %p, hg_ret: %d.\n",
				hdl->chh_hdl, hg_ret);
		else
			D_DEBUG(DB_NET, "hg_hdl %p destroyed.\n", hdl->chh_hdl);
		D_FREE(hdl);
	}
}

static inline int
crt_hg_pool_init(struct crt_hg_context *hg_ctx)
{
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;
	int			 rc = 0;

	rc = D_SPIN_INIT(&hg_pool->chp_lock, PTHREAD_PROCESS_PRIVATE);
	if (rc != 0)
		D_GOTO(exit, rc);

	hg_pool->chp_num = 0;
	hg_pool->chp_max_num = 0;
	hg_pool->chp_enabled = false;
	D_INIT_LIST_HEAD(&hg_pool->chp_list);

	rc = crt_hg_pool_enable(hg_ctx, CRT_HG_POOL_MAX_NUM,
				CRT_HG_POOL_PREPOST_NUM);
	if (rc != 0)
		D_ERROR("crt_hg_pool_enable() hg_ctx %p, failed, " DF_RC "\n",
			hg_ctx, DP_RC(rc));

exit:
	return rc;
}

static inline void
crt_hg_pool_fini(struct crt_hg_context *hg_ctx)
{
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;

	if (hg_pool->chp_enabled) {
		crt_hg_pool_disable(hg_ctx);
		D_SPIN_DESTROY(&hg_pool->chp_lock);
	}
}

static inline struct crt_hg_hdl *
crt_hg_pool_get(struct crt_hg_context *hg_ctx)
{
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;
	struct crt_hg_hdl	*hdl = NULL;

	D_SPIN_LOCK(&hg_pool->chp_lock);
	if (!hg_pool->chp_enabled) {
		D_DEBUG(DB_NET,
			"hg_pool %p is not enabled cannot get.\n", hg_pool);
		D_GOTO(unlock, hdl);
	}
	hdl = d_list_pop_entry(&hg_pool->chp_list,
			       struct crt_hg_hdl,
			       chh_link);
	if (hdl == NULL) {
		D_DEBUG(DB_NET,
			"hg_pool %p is empty, cannot get.\n", hg_pool);
		D_GOTO(unlock, hdl);
	}

	D_ASSERT(hdl->chh_hdl != HG_HANDLE_NULL);
	hg_pool->chp_num--;
	D_ASSERT(hg_pool->chp_num >= 0);
	D_DEBUG(DB_NET, "hg_pool %p, remove, chp_num %d.\n",
		hg_pool, hg_pool->chp_num);

unlock:
	D_SPIN_UNLOCK(&hg_pool->chp_lock);
	return hdl;
}

/* returns true on success */
static inline bool
crt_hg_pool_put(struct crt_rpc_priv *rpc_priv)
{
	struct crt_context	*ctx = rpc_priv->crp_pub.cr_ctx;
	struct crt_hg_context	*hg_ctx = &ctx->cc_hg_ctx;
	struct crt_hg_pool	*hg_pool = &hg_ctx->chc_hg_pool;
	struct crt_hg_hdl	*hdl;
	bool			 rc = false;

	D_ASSERT(rpc_priv->crp_hg_hdl != HG_HANDLE_NULL);

	if (rpc_priv->crp_hdl_reuse == NULL) {
		D_ALLOC_PTR(hdl);
		if (hdl == NULL)
			D_GOTO(out, 0);
		D_INIT_LIST_HEAD(&hdl->chh_link);
		hdl->chh_hdl = rpc_priv->crp_hg_hdl;
	} else {
		hdl = rpc_priv->crp_hdl_reuse;
		rpc_priv->crp_hdl_reuse = NULL;
	}

	D_SPIN_LOCK(&hg_pool->chp_lock);
	if (hg_pool->chp_enabled && hg_pool->chp_num < hg_pool->chp_max_num) {
		d_list_add_tail(&hdl->chh_link, &hg_pool->chp_list);
		hg_pool->chp_num++;
		D_DEBUG(DB_NET, "hg_pool %p, add, chp_num %d.\n",
			hg_pool, hg_pool->chp_num);
		rc = true;
	} else {
		D_FREE(hdl);
		D_DEBUG(DB_NET, "hg_pool %p, chp_num %d, max_num %d, "
			"enabled %d, cannot put.\n", hg_pool, hg_pool->chp_num,
			hg_pool->chp_max_num, hg_pool->chp_enabled);
	}
	D_SPIN_UNLOCK(&hg_pool->chp_lock);

out:
	return rc;
}

int
crt_hg_addr_free(struct crt_hg_context *hg_ctx, hg_addr_t addr)
{
	if (crt_provider_is_native(hg_ctx->chc_provider)) {
		crt_native_addr_free(addr);
		return 0;
	}
	hg_return_t	ret = HG_SUCCESS;

	ret = HG_Addr_free(hg_ctx->chc_hgcla, addr);
	if (ret != HG_SUCCESS) {
		D_ERROR("HG_Addr_free() failed, hg_ret %d.\n", ret);
		return crt_hgret_2_der(ret);
	}

	return 0;
}

int
crt_transport_get_addr(struct crt_hg_context *ctx, char *address, size_t *size)
{
	return crt_provider_is_native(ctx->chc_provider)
		   ? crt_native_ctx_addr(ctx, address, size)
		   : crt_hg_get_addr(ctx->chc_hgcla, address, size);
}

int
crt_hg_get_addr(hg_class_t *hg_class, char *addr_str, size_t *str_size)
{
	hg_addr_t	self_addr;
	hg_return_t	hg_ret;
	int		rc = 0;

	D_ASSERT(hg_class != NULL);
	D_ASSERT(str_size != NULL);

	hg_ret = HG_Addr_self(hg_class, &self_addr);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Addr_self() failed, hg_ret: %d.\n", hg_ret);
		D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
	}

	hg_ret = HG_Addr_to_string(hg_class, addr_str, str_size, self_addr);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Addr_to_string() failed, hg_ret: %d.\n", hg_ret);
		rc = crt_hgret_2_der(hg_ret);
	}
	HG_Addr_free(hg_class, self_addr);

out:
	return rc;
}

/* some simple helper functions */
typedef hg_rpc_cb_t crt_hg_rpc_cb_t;
static inline int
crt_hg_reg(hg_class_t *hg_class, hg_id_t rpcid, crt_proc_cb_t in_proc_cb, crt_proc_cb_t out_proc_cb,
	   crt_hg_rpc_cb_t rpc_cb)
{
	hg_return_t hg_ret;
	int         rc = 0;

	D_ASSERT(hg_class != NULL);

	hg_ret = HG_Register(hg_class, rpcid, (hg_proc_cb_t)in_proc_cb, (hg_proc_cb_t)out_proc_cb,
			     rpc_cb);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Register(rpcid: %#lx) failed, hg_ret: %d.\n", rpcid, hg_ret);
		rc = crt_hgret_2_der(hg_ret);
	}
	return rc;
}

static int
crt_hg_reg_rpcid(hg_class_t *hg_class)
{
	int rc;

	rc = crt_hg_reg(hg_class, CRT_HG_RPCID,
			(crt_proc_cb_t)crt_proc_in_common,
			(crt_proc_cb_t)crt_proc_out_common,
			(crt_hg_rpc_cb_t)crt_rpc_handler_common);
	if (rc != 0) {
		D_ERROR("crt_hg_reg(rpcid: %#x), failed rc: %d.\n",
			CRT_HG_RPCID, rc);
		D_GOTO(out, rc);
	}

	rc = crt_hg_reg(hg_class, CRT_HG_ONEWAY_RPCID,
			(crt_proc_cb_t)crt_proc_in_common,
			(crt_proc_cb_t)crt_proc_out_common,
			(crt_hg_rpc_cb_t)crt_rpc_handler_common);
	if (rc != 0) {
		D_ERROR("crt_hg_reg(rpcid: %#x), failed rc: %d.\n",
			CRT_HG_ONEWAY_RPCID, rc);
		D_GOTO(out, rc);
	}
	rc = HG_Registered_disable_response(hg_class, CRT_HG_ONEWAY_RPCID, HG_TRUE);
	if (rc != 0) {
		D_ERROR("HG_Registered_disable_response(rpcid: %#x), "
			"failed rc: %d.\n", CRT_HG_ONEWAY_RPCID, rc);
		rc = crt_hgret_2_der(rc);
	}

out:
	return rc;
}

/*
 * Helper wrapper functions to return per-provider info.
 * Currently we ignore the provider. Per-provider info will
 * be returned during multi-provider support implementation
 */
struct crt_prov_gdata *
crt_get_prov_gdata(bool primary, crt_provider_t provider)
{
	int	i;

	if (primary)
		return &crt_gdata.cg_prov_gdata_primary;

	for (i = 0; i < crt_gdata.cg_num_secondary_provs; i++) {
		if (provider == crt_gdata.cg_secondary_provs[i])
			return &crt_gdata.cg_prov_gdata_secondary[i];
	}

	D_ASSERTF(0, "Unable to lookup provider %d on primary=%d\n",
		  provider, primary);

	return NULL;
}

static int
crt_provider_ctx0_port_get(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return prov_data->cpg_na_config.noc_port;
}

static struct crt_na_dict *
crt_get_na_dict_entry(crt_provider_t provider)
{
	struct crt_na_dict *entry = &crt_na_dict[0];

	while (entry && entry->nad_str) {
		if (entry->nad_type == provider)
			return entry;
		entry++;
	}

	return NULL;
}

char *
crt_provider_name_get(crt_provider_t provider)
{
	struct crt_na_dict *entry = crt_get_na_dict_entry(provider);

	return entry ? entry->nad_str : NULL;
}

char *
crt_provider_domain_str_get(bool primary, crt_provider_t provider, int idx)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	/* If the domain was not specified, return NULL */
	if (prov_data->cpg_na_config.noc_domain == NULL)
		return NULL;

	D_ASSERTF(idx < prov_data->cpg_na_config.noc_domain_total, "Bad idx=%d\n", idx);
	return prov_data->cpg_na_config.noc_domain_str[idx];
}

char*
crt_provider_iface_str_get(bool primary, crt_provider_t provider, int iface_idx)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	/* If the interface was not specified, return NULL */
	if (prov_data->cpg_na_config.noc_interface == NULL)
		return NULL;

	D_ASSERTF(iface_idx < prov_data->cpg_na_config.noc_iface_total, "Bad iface_idx=%d\n",
		  iface_idx);
	return prov_data->cpg_na_config.noc_iface_str[iface_idx];
}

uint32_t
crt_provider_num_ifaces_get(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return prov_data->cpg_na_config.noc_iface_total;
}

static bool
crt_provider_is_block_mode(crt_provider_t provider)
{
	/* return false for providers that should busy poll */
	if (provider == CRT_PROV_OFI_OPX)
		return false;

	return true;
}

bool
crt_provider_is_contig_ep(crt_provider_t provider)
{
	struct crt_na_dict *entry = crt_get_na_dict_entry(provider);

	return entry ? entry->nad_contig_eps : false;
}

bool
crt_provider_is_port_based(crt_provider_t provider)
{
	struct crt_na_dict *entry = crt_get_na_dict_entry(provider);

	return entry ? entry->nad_port_bind : false;
}

bool
crt_provider_is_sep(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return prov_data->cpg_sep_mode;
}

void
crt_provider_set_sep(bool primary, crt_provider_t provider, bool enable)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	prov_data->cpg_sep_mode = (enable) ? 1 : 0;
}

int
crt_provider_get_cur_ctx_num(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return prov_data->cpg_ctx_num;
}

int
crt_provider_get_max_ctx_num(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return prov_data->cpg_ctx_max_num;
}

struct crt_na_config*
crt_provider_get_na_config(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return &prov_data->cpg_na_config;
}

void
crt_provider_put_ctx_idx(bool primary, crt_provider_t provider, int idx)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	if (prov_data->cpg_used_idx[idx] == false) {
		D_WARN("Put context on free idx=%d:%d\n", provider, idx);
	} else {
		prov_data->cpg_used_idx[idx] = false;
		prov_data->cpg_ctx_num--;
	}
}

int
crt_provider_get_ctx_idx(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata	*prov_data = crt_get_prov_gdata(primary, provider);
	int			i;

	for (i = 0; i < prov_data->cpg_ctx_max_num; i++) {
		if (prov_data->cpg_used_idx[i] == false) {
			prov_data->cpg_used_idx[i] = true;
			prov_data->cpg_ctx_num++;
			return i;
		}
	}

	D_DEBUG(DB_ALL, "provider:%d allowed context limit = %d exceeded\n", provider,
		prov_data->cpg_ctx_max_num);

	return -1;
}

d_list_t
*crt_provider_get_ctx_list(bool primary, crt_provider_t provider)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	return &prov_data->cpg_ctx_list;
}

void
crt_provider_get_ctx_list_and_num(bool primary, crt_provider_t provider, d_list_t **list, int *num)
{
	struct crt_prov_gdata *prov_data = crt_get_prov_gdata(primary, provider);

	*list = &prov_data->cpg_ctx_list;
	*num = prov_data->cpg_ctx_num;
}

static int
crt_get_opx_info_string(char *provider, char *domain, char *ip,
			char **string, int start_port, int ctx_idx)
{
	int	rc = 0;
	int	hfi = -1;
	int	delimiter;
	char	*hfi_str = NULL;
	char	domain_name[10];

	/* Current support for the following domains: ib<hfi> or opx<hfi> */
	if (strncmp(domain, "ib", 2) == 0)
		delimiter = 1;
	else if (strncmp(domain, "opx", 3) == 0)
		delimiter = 2;
	else {
		D_ERROR("Invalid OPX domain name.\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	strncpy(domain_name, domain, sizeof(domain_name) - 1);
	strtok_r(domain_name, &domain[delimiter], &hfi_str);
	hfi = (unsigned int)strtoul(hfi_str, NULL, 10);

	if (ip == NULL)
		D_ASPRINTF(*string, "%s://%s:%d:%d",
			   provider, domain, hfi,
			   start_port + ctx_idx);
	else
		D_ASPRINTF(*string, "%s://%s/%s:%d:%d",
			   provider, domain, ip, hfi,
			   start_port + ctx_idx);

out:
	if (!rc && *string == NULL)
		return -DER_NOMEM;

	return rc;
}

static int
crt_get_info_string(bool primary, crt_provider_t provider, int iface_idx,
		    char **string, int ctx_idx)
{
	char	*provider_str;
	int	 start_port;
	char	*domain_str;
	char	*iface_str;
	char     tmp[255];
	int      size = 0;
	int	rc = 0;

	provider_str = crt_provider_name_get(provider);
	start_port = crt_provider_ctx0_port_get(primary, provider);
	domain_str   = crt_provider_domain_str_get(primary, provider, iface_idx);

	D_ASSERTF(provider_str != NULL, "String for provider=%d not found\n", provider);

	/* CXI provider uses domain names for info string */
	if (provider == CRT_PROV_OFI_CXI)
		iface_str = NULL;
	else
		iface_str = crt_provider_iface_str_get(primary, provider, iface_idx);

	if (provider == CRT_PROV_SM) {
		D_ASPRINTF(*string, "%s://", provider_str);
		D_GOTO(out, rc);
	}

	/* Special case OPX for now */
	if (provider == CRT_PROV_OFI_OPX) {
		rc = crt_get_opx_info_string(provider_str, domain_str, iface_str,
					     string, start_port, ctx_idx);
		D_GOTO(out, rc);
	}

	size = strlen(provider_str);
	if (domain_str)
		size += strlen(domain_str);
	if (iface_str)
		size += strlen(iface_str);

	/* Sanity check to not exceed tmp[] string with strcat()s later on */
	if (size >= 250) {
		D_ERROR("info string too large\n");
		D_GOTO(out, rc = -DER_INVAL);
	}

	/* Format is <provider>://[domain/][interface][:port] */
	memset(tmp, 0x0, sizeof(tmp));
	strcat(tmp, provider_str);
	strcat(tmp, "://");

	if (domain_str && *domain_str) {
		strcat(tmp, domain_str);
		if (iface_str && *iface_str)
			strcat(tmp, "/");
	}

	if (iface_str && *iface_str)
		strcat(tmp, iface_str);

	/* Append port if specified */
	if (crt_provider_is_contig_ep(provider) && start_port != -1)
		D_ASPRINTF(*string, "%s:%d", tmp, start_port + ctx_idx);
	else
		D_ASPRINTF(*string, "%s", tmp);

	if (!*string)
		return -DER_NOMEM;

	D_DEBUG(DB_ALL, "iface_idx:%d context:%d domain_str=%s iface_str=%s info_str=%s\n",
		iface_idx, ctx_idx, domain_str ? domain_str : "none",
		iface_str ? iface_str : "none", *string);
out:

	return rc;
}

static int
crt_hg_log(FILE *stream, const char *fmt, ...)
{
	va_list		ap;
	int		flags;

	flags = d_log_check((intptr_t)stream);
	if (flags == 0)
		return 0;

	va_start(ap, fmt);
	d_vlog(flags, fmt, ap);
	va_end(ap);

	return 0;
}

int
crt_hg_get_protocol_info(const char *info_string, struct na_protocol_info **na_protocol_info_p)
{
	hg_return_t ret = HG_Get_na_protocol_info(info_string, na_protocol_info_p);

	return crt_hgret_2_der(ret);
}

void
crt_hg_free_protocol_info(struct na_protocol_info *na_protocol_info)
{
	HG_Free_na_protocol_info(na_protocol_info);
}

/* to be called only in crt_init */
int
crt_hg_init(void)
{
	int rc = 0;

	if (crt_initialized()) {
		D_ERROR("CaRT already initialized.\n");
		D_GOTO(out, rc = -DER_ALREADY);
	}

	#define EXT_FAC DD_FAC(external)

	if (!d_isenv_def("HG_LOG_SUBSYS")) {
		if (!d_isenv_def("HG_LOG_LEVEL"))
			HG_Set_log_level("warning");
		HG_Set_log_subsys("hg,na");
	}

	/* import HG log */
	HG_Set_log_func(crt_hg_log);
	HG_Set_log_stream("debug", (FILE *)(intptr_t)(EXT_FAC | DLOG_DBG));
	HG_Set_log_stream("warning", (FILE *)(intptr_t)(EXT_FAC | DLOG_WARN));
	HG_Set_log_stream("error", (FILE *)(intptr_t)(EXT_FAC | DLOG_ERR));

	#undef EXT_FAC
out:
	return rc;
}

/* Shared HG class, used in SEP mode */
static hg_class_t *sep_hg_class;

/* be called only in crt_finalize */
int
crt_hg_fini()
{
	hg_return_t ret = HG_SUCCESS;

	if (sep_hg_class)
		ret = HG_Finalize(sep_hg_class);

	return crt_hgret_2_der(ret);
}

/* Currently provider is ignored as we only support 1 provider at a time */
static hg_class_t*
crt_sep_hg_class_get(crt_provider_t provider)
{
	return sep_hg_class;
}

static void
crt_sep_hg_class_set(crt_provider_t provider, hg_class_t *class)
{
	sep_hg_class = class;
}

static int
crt_hg_class_init(crt_provider_t provider, int ctx_idx, bool primary, int iface_idx,
		  bool thread_mode_single, hg_class_t **ret_hg_class)
{
	char			*info_string = NULL;
	struct hg_init_info	init_info = HG_INIT_INFO_INITIALIZER;
	hg_class_t		*hg_class = NULL;
	char			addr_str[CRT_ADDR_STR_MAX_LEN] = {'\0'};
	size_t			str_size = CRT_ADDR_STR_MAX_LEN;
	struct crt_prov_gdata	*prov_data;
	uint32_t                 retry_count = 0;
	int			rc = DER_SUCCESS;

	prov_data = crt_get_prov_gdata(primary, provider);
	rc = crt_get_info_string(primary, provider, iface_idx, &info_string, ctx_idx);
	if (rc != 0)
		D_GOTO(out, rc);

	init_info.na_init_info.auth_key = prov_data->cpg_na_config.noc_auth_key;

	/*
	 * Forward the per-provider address-family preference to Mercury. The
	 * default (CRT_AF_UNSPEC -> NA_ADDR_UNSPEC) preserves the original
	 * behavior: Mercury's na_ofi plugin falls back to its per-provider
	 * preference table (IPv4 for verbs/RoCE). Setting D_ADDR_FORMAT=ipv6
	 * (or cio_addr_format="ipv6") instead steers libfabric's fabric scan
	 * to enumerate IPv6 interfaces, which is required for IPv6-only
	 * fabric NIC deployments. CRT_AF_* values are statically asserted to
	 * match the corresponding NA_ADDR_* values in crt_init.c, so the
	 * direct cast is safe.
	 */
	init_info.na_init_info.addr_format = (enum na_addr_format)prov_data->cpg_addr_format;

	if (crt_provider_is_block_mode(provider) && !crt_gdata.cg_progress_busy)
		init_info.na_init_info.progress_mode = 0;
	else
		init_info.na_init_info.progress_mode = NA_NO_BLOCK;

	if (crt_provider_is_sep(primary, provider))
		init_info.na_init_info.max_contexts =
					crt_provider_get_max_ctx_num(primary, provider);
	else
		init_info.na_init_info.max_contexts = 1;

	if (prov_data->cpg_max_exp_size > 0)
		init_info.na_init_info.max_expected_size =  prov_data->cpg_max_exp_size;

	if (prov_data->cpg_max_unexp_size > 0)
		init_info.na_init_info.max_unexpected_size = prov_data->cpg_max_unexp_size;

	init_info.request_post_init         = crt_gdata.cg_post_init;
	init_info.request_post_incr         = crt_gdata.cg_post_incr;
	init_info.multi_recv_op_max         = crt_gdata.cg_mrecv_buf;
	init_info.multi_recv_copy_threshold = crt_gdata.cg_mrecv_buf_copy;
	/* Separate SWIM traffic in an effort to prevent potential congestion. */
	if (crt_is_service() && ctx_idx == crt_gdata.cg_swim_ctx_idx)
		init_info.traffic_class = (enum na_traffic_class)crt_gdata.cg_swim_tc;
	if (thread_mode_single)
		init_info.na_init_info.thread_mode = NA_THREAD_MODE_SINGLE;
	init_info.na_init_info.request_mem_device = crt_gdata.cg_mem_device;
retry:
	hg_class = HG_Init_opt2(info_string, crt_is_service(), HG_VERSION(2, 4), &init_info);
	if (hg_class == NULL) {
		/** workaround for DAOS-16990, DAOS-17011 - retry a few times on init */
		if (provider == CRT_PROV_OFI_CXI && !crt_is_service() &&
		    retry_count < crt_gdata.cg_hg_init_retry_cnt) {
			retry_count++;
			D_WARN("Could not initialize HG class; retrying (%d)\n", retry_count);
			sleep(retry_count * 5);
			goto retry;
		}
		D_ERROR("Could not initialize HG class.\n");
		D_GOTO(out, rc = -DER_HG);
	}

	rc = crt_hg_get_addr(hg_class, addr_str, &str_size);
	if (rc != 0) {
		D_ERROR("crt_hg_get_addr() failed, rc: %d.\n", rc);
		HG_Finalize(hg_class);
		D_GOTO(out, rc);
	}

	D_DEBUG(DB_NET, "New ctx (idx:%d), address: %s.\n", ctx_idx, addr_str);

	/* If address for this provider isn't filled yet, save it for group usage */
	if (crt_is_service() && prov_data->cpg_addr[0] == '\0')
		strncpy(prov_data->cpg_addr, addr_str, str_size);

	rc = crt_hg_reg_rpcid(hg_class);
	if (rc != 0) {
		D_ERROR("crt_hg_reg_rpcid() for prov=%d idx=%d failed; rc=%d\n",
			provider, ctx_idx, rc);
		HG_Finalize(hg_class);
		D_GOTO(out, rc);
	}

out:
	if (rc == 0)
		*ret_hg_class = hg_class;

	D_FREE(info_string);
	return rc;
}

static void
crt_hg_ctx_init_tm(struct crt_hg_context *hg_ctx, int idx)
{
	struct crt_hg_metrics *metrics;
	char                  *prov;
	int                    rc = 0;

	if (hg_ctx == NULL) {
		D_ERROR("hg_ctx is NULL.\n");
		return;
	}

	if (!crt_gdata.cg_use_sensors)
		return;

	prov    = crt_provider_name_get(hg_ctx->chc_provider);
	metrics = &hg_ctx->chc_metrics;

	rc = d_tm_add_metric(&metrics->chm_bulks, D_TM_COUNTER,
			     "Mercury-layer count of bulk transfers", "bulks",
			     "net/%s/hg/bulks/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg bulk counter");

	rc = d_tm_add_metric(&metrics->chm_mr_copies, D_TM_COUNTER,
			     "Mercury-layer count of multi-recv RPC requests requiring a copy",
			     "rpc", "net/%s/hg/mr_copies/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg multi recv copy counter");

	rc = d_tm_add_metric(&metrics->chm_active_rpcs, D_TM_GAUGE,
			     "Mercury-layer count of active RPCs", "rpcs",
			     "net/%s/hg/active_rpcs/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg active RPC gauge");

	rc = d_tm_add_metric(&metrics->chm_extra_bulk_req, D_TM_COUNTER,
			     "Mercury-layer count of RPCs with extra bulk request", "rpcs",
			     "net/%s/hg/extra_bulk_req/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg extra bulk req counter");

	rc = d_tm_add_metric(&metrics->chm_extra_bulk_resp, D_TM_COUNTER,
			     "Mercury-layer count of RPCs with extra bulk response", "rpcs",
			     "net/%s/hg/extra_bulk_resp/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg extra bulk resp counter");

	rc = d_tm_add_metric(&metrics->chm_req_sent, D_TM_COUNTER,
			     "Mercury-layer count of RPC requests sent", "requests",
			     "net/%s/hg/req_sent/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg req sent counter");

	rc = d_tm_add_metric(&metrics->chm_resp_recv, D_TM_COUNTER,
			     "Mercury-layer count of RPC responses received", "responses",
			     "net/%s/hg/resp_recv/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg resp recv counter");

	rc = d_tm_add_metric(&metrics->chm_req_recv, D_TM_COUNTER,
			     "Mercury-layer count of RPC requests received", "requests",
			     "net/%s/hg/req_recv/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg req recv counter");

	rc = d_tm_add_metric(&metrics->chm_resp_sent, D_TM_COUNTER,
			     "Mercury-layer count of RPC responses sent", "responses",
			     "net/%s/hg/resp_sent/ctx_%u", prov, idx);
	if (rc)
		DL_WARN(rc, "Failed to create hg resp sent counter");
}

int
crt_hg_ctx_init(struct crt_hg_context *hg_ctx, crt_provider_t provider, int idx, bool primary,
		int iface_idx)
{
	hg_ctx->chc_provider = provider;
	if (crt_provider_is_native(provider))
		return crt_native_ctx_init(hg_ctx, idx, primary, iface_idx);
	struct crt_context *crt_ctx;
	hg_return_t         hg_ret;
	int                 wait_fd;
	int                 rc;

	D_ASSERT(hg_ctx != NULL);
	crt_ctx = container_of(hg_ctx, struct crt_context, cc_hg_ctx);

	rc = D_MUTEX_INIT(&hg_ctx->chc_progress_multi.mutex, NULL);
	if (rc != 0)
		return rc;
	rc = D_COND_INIT(&hg_ctx->chc_progress_multi.cond, NULL);
	if (rc != 0) {
		D_MUTEX_DESTROY(&hg_ctx->chc_progress_multi.mutex);
		return rc;
	}
	atomic_init(&hg_ctx->chc_progress_multi.count, 0);

	hg_ctx->chc_spin_deadline = (struct timespec){.tv_sec = 0, .tv_nsec = 0};
	hg_ctx->chc_spindown_ms   = crt_gdata.cg_progress_spindown_ms;
	hg_ctx->chc_spin_flag     = false;

	hg_ctx->chc_diag_pub_ts = 0;
	hg_ctx->chc_provider    = provider;

	hg_ctx->chc_shared_hg_class = crt_provider_is_sep(true, provider);
	hg_ctx->chc_thread_mode_single =
	    (!hg_ctx->chc_shared_hg_class && crt_is_service()) || crt_gdata.cg_thread_mode_single;

	/* In SEP mode all contexts share same hg_class*/
	if (hg_ctx->chc_shared_hg_class) {
		/* Only initialize class for context0 */
		if (idx == 0) {
			rc = crt_hg_class_init(provider, idx, primary, iface_idx,
					       hg_ctx->chc_thread_mode_single, &hg_ctx->chc_hgcla);
			if (rc != 0)
				D_GOTO(error, rc);

			crt_sep_hg_class_set(provider, hg_ctx->chc_hgcla);
		} else
			hg_ctx->chc_hgcla = crt_sep_hg_class_get(provider);
	} else {
		rc = crt_hg_class_init(provider, idx, primary, iface_idx,
				       hg_ctx->chc_thread_mode_single, &hg_ctx->chc_hgcla);
		if (rc != 0)
			D_GOTO(error, rc);
	}
	if (hg_ctx->chc_hgcla == NULL) {
		D_ERROR("Failed to init HG class for prov=%d, idx=%d\n", provider, idx);
		D_GOTO(error, rc = -DER_HG);
	}

	hg_ctx->chc_hgctx = (hg_ctx->chc_shared_hg_class)
				? HG_Context_create_id(hg_ctx->chc_hgcla, idx)
				: HG_Context_create(hg_ctx->chc_hgcla);
	if (hg_ctx->chc_hgctx == NULL) {
		D_ERROR("Could not create HG context\n");
		D_GOTO(error, rc = -DER_HG);
	}

	/* register crt_ctx to get it in crt_rpc_handler_common */
	hg_ret = HG_Context_set_data(hg_ctx->chc_hgctx, crt_ctx, NULL);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Context_set_data() failed, ret: %d.\n", hg_ret);
		D_GOTO(error, rc = crt_hgret_2_der(hg_ret));
	}

	/* cache self address */
	hg_ret = HG_Addr_self(hg_ctx->chc_hgcla, &hg_ctx->chc_self_addr);
	if (hg_ret != HG_SUCCESS) {
		hg_ctx->chc_self_addr = HG_ADDR_NULL;
		D_ERROR("HG_Addr_self() failed; hg_ret: %d\n", hg_ret);
		D_GOTO(error, rc = crt_hgret_2_der(hg_ret));
	}

	rc = crt_hg_pool_init(hg_ctx);
	if (rc != 0) {
		D_ERROR("crt_hg_pool_init() failed, context idx %d hg_ctx %p, "
			"rc: " DF_RC "\n",
			idx, hg_ctx, DP_RC(rc));
		D_GOTO(error, rc);
	}

	wait_fd = HG_Event_get_wait_fd(hg_ctx->chc_hgctx);
	if (wait_fd > 0) {
		struct epoll_event ev = {.events = EPOLLIN, .data.u32 = 0};
		hg_ctx->chc_epfd      = epoll_create1(0);
		if (hg_ctx->chc_epfd < 0) {
			DS_ERROR(errno, "epoll_create1() failed");
			D_GOTO(error, rc = -DER_MISC);
		}

		rc = epoll_ctl(hg_ctx->chc_epfd, EPOLL_CTL_ADD, wait_fd, &ev);
		if (rc != 0) {
			DS_ERROR(errno, "epoll_ctl(EPOLL_CTL_ADD) failed");
			D_GOTO(error, rc = -DER_MISC);
		}
	} else
		D_WARN("HG_Event_get_wait_fd() returned invalid fd %d, progress will busy poll\n",
		       wait_fd);

	crt_hg_ctx_init_tm(hg_ctx, idx);

	return 0;

error:
	(void)crt_hg_ctx_fini(hg_ctx);
	return rc;
}

int
crt_hg_ctx_fini(struct crt_hg_context *hg_ctx)
{
	if (crt_provider_is_native(hg_ctx->chc_provider))
		return crt_native_ctx_fini(hg_ctx);
	hg_return_t hg_ret;
	int         rc = DER_SUCCESS;

	crt_hg_pool_fini(hg_ctx);

	/* Free the cached self address while the HG class is still valid */
	if (hg_ctx->chc_self_addr != HG_ADDR_NULL) {
		D_ASSERT(hg_ctx->chc_hgcla != NULL);

		hg_ret = HG_Addr_free(hg_ctx->chc_hgcla, hg_ctx->chc_self_addr);
		if (hg_ret != HG_SUCCESS)
			D_WARN("HG_Addr_free(self) failed, hg_ret: " DF_HG_RC "\n",
			       DP_HG_RC(hg_ret));
		hg_ctx->chc_self_addr = HG_ADDR_NULL;
	}

	if (hg_ctx->chc_epfd > 0) {
		rc = close(hg_ctx->chc_epfd);
		if (rc != 0) {
			DS_ERROR(errno, "close() failed");
			D_GOTO(out, rc = -DER_MISC);
		}
		hg_ctx->chc_epfd = 0;
	}

	if (hg_ctx->chc_hgctx != NULL) {
		hg_ret = HG_Context_destroy(hg_ctx->chc_hgctx);
		if (hg_ret != HG_SUCCESS) {
			D_ERROR("Could not destroy HG context, hg_ret: " DF_HG_RC "\n",
				DP_HG_RC(hg_ret));

			/* TODO: Fix mercury handle leak under valgrind and remove this */
			if (D_ON_VALGRIND && hg_ret == HG_BUSY) {
				D_ERROR("Ignoring error to allow completion under valgrind\n");
				D_GOTO(out, rc = 0);
			}
			D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
		}
		hg_ctx->chc_hgctx = NULL;
	}

	/* Shared class (sep case) is destroyed at crt_hg_fini time */
	if (hg_ctx->chc_shared_hg_class)
		hg_ctx->chc_hgcla = NULL;
	else if (hg_ctx->chc_hgcla != NULL) {
		hg_ret = HG_Finalize(hg_ctx->chc_hgcla);
		if (hg_ret != HG_SUCCESS)
			D_WARN("Could not finalize HG class, hg_ret: " DF_HG_RC "\n",
			       DP_HG_RC(hg_ret));
		hg_ctx->chc_hgcla = NULL;
	}

	(void)D_MUTEX_DESTROY(&hg_ctx->chc_progress_multi.mutex);
	(void)D_COND_DESTROY(&hg_ctx->chc_progress_multi.cond);

out:
	return rc;
}

void
crt_hg_republish_diags(struct crt_hg_context *hg_ctx)
{
	struct hg_diag_counters diags = {0};
	struct crt_hg_metrics  *metrics;
	int                     rc = 0;

#ifndef HG_HAS_DIAG
	return;
#endif

	if (hg_ctx == NULL) {
		D_ERROR("hg_ctx is NULL.\n");
		return;
	}

	rc = HG_Class_get_counters(hg_ctx->chc_hgcla, &diags);
	if (rc != HG_SUCCESS) {
		D_ERROR("HG_Class_get_counters failed, rc: %d.\n", rc);
		return;
	}

	metrics = &hg_ctx->chc_metrics;
	d_tm_set_counter(metrics->chm_bulks, diags.bulk_count);
	d_tm_set_counter(metrics->chm_mr_copies, diags.rpc_multi_recv_copy_count);
	d_tm_set_gauge(metrics->chm_active_rpcs, diags.rpc_req_recv_active_count);
	d_tm_set_counter(metrics->chm_extra_bulk_resp, diags.rpc_resp_extra_count);
	d_tm_set_counter(metrics->chm_extra_bulk_req, diags.rpc_req_extra_count);
	d_tm_set_counter(metrics->chm_resp_recv, diags.rpc_resp_recv_count);
	d_tm_set_counter(metrics->chm_resp_sent, diags.rpc_resp_sent_count);
	d_tm_set_counter(metrics->chm_req_recv, diags.rpc_req_recv_count);
	d_tm_set_counter(metrics->chm_req_sent, diags.rpc_req_sent_count);
}

int
crt_rpc_handler_common(hg_handle_t hg_hdl)
{
	struct crt_context      *crt_ctx;
	const struct hg_info	*hg_info;
	struct crt_rpc_priv	*rpc_priv;
	crt_rpc_t		*rpc_pub;
	crt_opcode_t		 opc;
	crt_proc_t		 proc = NULL;
	struct crt_opc_info     *opc_info    = NULL;
	bool			 is_coll_req = false;
	int			 rc = 0;
	struct crt_rpc_priv	 rpc_tmp = {0};

	hg_info = HG_Get_info(hg_hdl);
	if (unlikely(hg_info == NULL)) {
		D_ERROR("HG_Get_info failed.\n");
		return HG_PROTOCOL_ERROR;
	}

	crt_ctx = HG_Context_get_data(hg_info->context);
	if (unlikely(crt_ctx == NULL)) {
		D_ERROR("HG_Context_get_data failed.\n");
		return HG_PROTOCOL_ERROR;
	}

	rpc_tmp.crp_hg_addr    = hg_info->addr;
	rpc_tmp.crp_hg_hdl     = hg_hdl;
	rpc_tmp.crp_pub.cr_ctx = crt_ctx;

	CRT_METRIC_INC(crt_ctx, CM_RPC_RECV);

	rc = crt_hg_unpack_header(hg_hdl, &rpc_tmp, &proc);
	if (unlikely(rc != 0)) {
		D_ERROR("crt_hg_unpack_header failed, rc: %d.\n", rc);
		HG_Destroy(rpc_tmp.crp_hg_hdl);
		return HG_PROTOCOL_ERROR;
	}

	D_ASSERT(proc != NULL);
	opc                    = rpc_tmp.crp_req_hdr.crh_opc;
	rpc_tmp.crp_pub.cr_opc = opc;

	/* allocate rpc struct for a given opcode; in/out size will vary per opc */
	rc = crt_rpc_priv_alloc(opc, &rpc_priv, false /* forward */);
	if (unlikely(rc != 0)) {
		/* set client rc to denial of service if server is out of mem */
		if (rc == -DER_NOMEM)
			rc = -DER_DOS; /* don't log as we are oom already */
		else
			DL_ERROR(rc, "crt_rpc_priv_alloc() failed");

		crt_hg_unpack_cleanup(proc);
		D_GOTO(reply_error, rc = -DER_MISC);
	}

	opc_info = rpc_priv->crp_opc_info;
	rpc_pub = &rpc_priv->crp_pub;

	/* Populate RPC state and reject requests whose absolute deadline has expired. */
	rc = crt_hg_process_header(&rpc_tmp, rpc_priv);
	if (unlikely(rc != 0)) {
		RPC_WARN(rpc_priv, "RPC expired. Deadline was " DF_U64 " seconds\n",
			 rpc_priv->crp_deadline_sec);

		crt_hg_unpack_cleanup(proc);
		crt_rpc_priv_free(rpc_priv);
		D_GOTO(reply_error, rc = -DER_TIMEDOUT);
	}

	if (rpc_priv->crp_flags & CRT_RPC_FLAG_COLL) {
		is_coll_req = true;
		rpc_priv->crp_input_got = 1;
	}

	rpc_priv->crp_fail_hlc = rpc_tmp.crp_fail_hlc;
	rpc_pub->cr_ep.ep_rank = crt_req_dst_rank(&rpc_priv->crp_req_hdr);
	rpc_pub->cr_ep.ep_tag  = crt_req_dst_tag(&rpc_priv->crp_req_hdr);

	RPC_TRACE(DB_ALL, rpc_priv, "(opc: %#x rpc_pub: %p) allocated per RPC request received.\n",
		  rpc_priv->crp_opc_info->coi_opc, &rpc_priv->crp_pub);

	crt_rpc_priv_init(rpc_priv, crt_ctx, true /* srv_flag */);

	D_ASSERT(rpc_priv->crp_srv != 0);
	if (rpc_pub->cr_input_size > 0) {
		D_ASSERT(rpc_pub->cr_input != NULL);
		D_ASSERT(opc_info->coi_crf != NULL);
		D_ASSERT(opc_info->coi_crf->crf_size_in == rpc_pub->cr_input_size);
		/* corresponding to HG_Free_input in crt_hg_req_destroy */
		rc = crt_hg_unpack_body(rpc_priv, proc);
		if (rc == 0) {
			rpc_priv->crp_input_got = 1;
			rpc_pub->cr_ep.ep_grp   = NULL;
		} else {
			DHL_ERROR(rpc_priv, rc, "crt_hg_unpack_body failed, opc: %#x",
				  rpc_pub->cr_opc);
			D_GOTO(reply_error_decref, rc = -DER_MISC);
		}
	} else {
		crt_hg_unpack_cleanup(proc);
	}

	if (unlikely(opc_info->coi_rpc_cb == NULL))
		D_GOTO(reply_error_decref, rc = -DER_UNREG);

	if (unlikely(rpc_priv->crp_fail_hlc))
		D_GOTO(reply_error_decref, rc = -DER_HLC_SYNC);

	if (!is_coll_req)
		rc = crt_rpc_common_hdlr(rpc_priv);
	else
		rc = crt_corpc_common_hdlr(rpc_priv);

	if (unlikely(rc != 0)) {
		RPC_INFO(rpc_priv, "failed to invoke RPC handler, rc: " DF_RC "\n", DP_RC(rc));
		D_GOTO(reply_error_decref, rc);
	}

	return HG_SUCCESS;

reply_error_decref:
	crt_hg_reply_error_send(rpc_priv, rc);
	RPC_DECREF(rpc_priv);
	return HG_SUCCESS;

reply_error:
	crt_hg_reply_error_send(&rpc_tmp, rc);
	HG_Destroy(rpc_tmp.crp_hg_hdl);
	return HG_SUCCESS;
}

int
crt_hg_req_create(struct crt_hg_context *hg_ctx, struct crt_rpc_priv *rpc_priv)
{
	if (crt_provider_is_native(hg_ctx->chc_provider))
		return crt_native_req_create(hg_ctx, rpc_priv);
	hg_id_t		rpcid;
	hg_return_t	hg_ret = HG_SUCCESS;
	bool		hg_created = false;
	int		rc = 0;

	D_ASSERT(hg_ctx != NULL && hg_ctx->chc_hgcla != NULL &&
		 hg_ctx->chc_hgctx != NULL);
	D_ASSERT(rpc_priv != NULL);
	D_ASSERT(rpc_priv->crp_opc_info != NULL);

	if (!rpc_priv->crp_opc_info->coi_no_reply) {
		rpcid = CRT_HG_RPCID;
		rpc_priv->crp_hdl_reuse = crt_hg_pool_get(hg_ctx);
	} else {
		rpcid = CRT_HG_ONEWAY_RPCID;
	}

	if (rpc_priv->crp_hdl_reuse == NULL) {
		hg_ret = HG_Create(hg_ctx->chc_hgctx, rpc_priv->crp_hg_addr,
				   rpcid, &rpc_priv->crp_hg_hdl);
		if (hg_ret == HG_SUCCESS) {
			hg_created = true;
		} else {
			RPC_ERROR(rpc_priv, "HG_Create failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
			D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
		}
	} else {
		rpc_priv->crp_hg_hdl = rpc_priv->crp_hdl_reuse->chh_hdl;
		hg_ret = HG_Reset(rpc_priv->crp_hg_hdl, rpc_priv->crp_hg_addr,
				  0 /* reuse original rpcid */);
		if (hg_ret != HG_SUCCESS) {
			RPC_ERROR(rpc_priv, "HG_Reset failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
			D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
		}
	}

	if (crt_provider_is_sep(true, hg_ctx->chc_provider)) {
		hg_ret = HG_Set_target_id(rpc_priv->crp_hg_hdl,
					  rpc_priv->crp_pub.cr_ep.ep_tag);
		if (hg_ret != HG_SUCCESS) {
			if (hg_created)
				HG_Destroy(rpc_priv->crp_hg_hdl);
			RPC_ERROR(rpc_priv, "HG_Set_target_id failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
			D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
		}
	}
out:
	return rc;
}

void
crt_hg_req_destroy(struct crt_rpc_priv *rpc_priv)
{
	if (rpc_priv->crp_native) {
		crt_native_req_destroy(rpc_priv);
		return;
	}
	hg_return_t hg_ret;

	D_ASSERT(rpc_priv != NULL);
	if (rpc_priv->crp_output_got != 0) {
		hg_ret = HG_Free_output(rpc_priv->crp_hg_hdl,
					&rpc_priv->crp_pub.cr_output);
		if (hg_ret != HG_SUCCESS) {
			RPC_ERROR(rpc_priv,
				  "HG_Free_output failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
		}
	}
	if (rpc_priv->crp_input_got != 0) {
		hg_ret = HG_Free_input(rpc_priv->crp_hg_hdl,
				       &rpc_priv->crp_pub.cr_input);
		if (hg_ret != HG_SUCCESS)
			RPC_ERROR(rpc_priv,
				  "HG_Free_input failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
	}

	crt_rpc_priv_fini(rpc_priv);

	if (!rpc_priv->crp_coll && rpc_priv->crp_hg_hdl != NULL &&
		(rpc_priv->crp_input_got == 0)) {
		if (!rpc_priv->crp_srv &&
		    !rpc_priv->crp_opc_info->coi_no_reply) {
			if (crt_hg_pool_put(rpc_priv)) {
				RPC_TRACE(DB_NET, rpc_priv,
					  "hg_hdl %p put to pool.\n",
					  rpc_priv->crp_hg_hdl);
				D_GOTO(mem_free, 0);
			}
		}
		/* HACK alert:  Do we need to provide a low-level interface
		 * for HG_Free_input since we do low level packing.   Without
		 * calling HG_Get_input, we don't take a reference on the
		 * handle calling destroy here can result in the handle
		 * getting freed before mercury is done with it
		 */
		hg_ret = HG_Destroy(rpc_priv->crp_hg_hdl);
		if (hg_ret != HG_SUCCESS) {
			RPC_ERROR(rpc_priv, "HG_Destroy failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
		}
	}

mem_free:

	crt_rpc_priv_free(rpc_priv);
}

/* the common completion callback for sending RPC request */
static hg_return_t
crt_hg_req_send_cb(const struct hg_cb_info *hg_cbinfo)
{
	crt_rpc_t		*rpc_pub;
	struct crt_rpc_priv	*rpc_priv = hg_cbinfo->arg;
	hg_return_t		hg_ret = HG_SUCCESS;
	int			rc = 0;

	D_ASSERT(rpc_priv != NULL);
	D_ASSERT(hg_cbinfo->type == HG_CB_FORWARD);

	crt_rpc_lock(rpc_priv);

	rpc_pub = &rpc_priv->crp_pub;
	if (crt_rpc_completed(rpc_priv)) {
		crt_rpc_unlock(rpc_priv);
		RPC_ERROR(rpc_priv, "already completed, possibly due to duplicated completions.\n");
		return rc;
	}

	RPC_TRACE(DB_TRACE, rpc_priv, "entered, hg_cbinfo->ret %d.\n", hg_cbinfo->ret);
	switch (hg_cbinfo->ret) {
	case HG_SUCCESS:
		rpc_priv->crp_state = RPC_STATE_COMPLETED;
		break;
	case HG_CANCELED:
		if (!CRT_RANK_PRESENT(rpc_pub->cr_ep.ep_grp, rpc_pub->cr_ep.ep_rank)) {
			RPC_TRACE(DB_NET, rpc_priv, "request target excluded\n");
			rc = -DER_EXCLUDED;
		} else if (crt_req_timedout(rpc_priv)) {
			RPC_TRACE(DB_NET, rpc_priv, "request timedout\n");
			rc = -DER_TIMEDOUT;
		} else {
			RPC_TRACE(DB_NET, rpc_priv, "request canceled\n");
			rc = -DER_CANCELED;
		}
		rpc_priv->crp_state = RPC_STATE_CANCELED;
		hg_ret = hg_cbinfo->ret;
		break;
	default:
		rpc_priv->crp_state = RPC_STATE_COMPLETED;
		rc = crt_hgret_2_der(hg_cbinfo->ret);
		hg_ret = hg_cbinfo->ret;
		RPC_TRACE(DB_NET, rpc_priv, "hg_cbinfo->ret: " DF_HG_RC ".\n",
			  DP_HG_RC(hg_cbinfo->ret));
		break;
	}

	if (rpc_priv->crp_complete_cb == NULL)
		D_GOTO(out, hg_ret);

	if (rc == 0) {
		if (rpc_priv->crp_opc_info->coi_no_reply == 0) {
			/* HG_Free_output in crt_hg_req_destroy */
			hg_ret = HG_Get_output(hg_cbinfo->info.forward.handle, &rpc_pub->cr_output);
			if (hg_ret == HG_SUCCESS) {
				rpc_priv->crp_output_got = 1;
				rc                       = rpc_priv->crp_reply_hdr.crh_status;
			} else {
				rc = crt_hgret_2_der(hg_ret);
				RPC_ERROR(rpc_priv, "HG_Get_output failed, hg_ret: " DF_HG_RC "\n",
					  DP_HG_RC(hg_ret));
			}
		}

		/* HLC is checked during unpacking of the response */
		if (rpc_priv->crp_fail_hlc)
			rc = -DER_HLC_SYNC;
	}

out:
	crt_context_req_untrack(rpc_priv);

	crt_rpc_unlock(rpc_priv);

	/* Invoke the completion callback after releasing crp_mutex. */
	if (rpc_priv->crp_complete_cb != NULL) {
		struct crt_cb_info crt_cbinfo;

		crt_cbinfo.cci_rpc = rpc_pub;
		crt_cbinfo.cci_arg = rpc_priv->crp_arg;
		crt_cbinfo.cci_rc = rc;

		if (crt_cbinfo.cci_rc != 0)
			RPC_CWARN(crt_quiet_error(crt_cbinfo.cci_rc), DB_NET, rpc_priv,
				  "RPC failed; rc: " DF_RC "\n", DP_RC(crt_cbinfo.cci_rc));

		RPC_TRACE(DB_TRACE, rpc_priv,
			  "Invoking RPC callback (rank %d tag %d) rc: " DF_RC "\n",
			  rpc_priv->crp_pub.cr_ep.ep_rank,
			  rpc_priv->crp_pub.cr_ep.ep_tag,
			  DP_RC(crt_cbinfo.cci_rc));

		rpc_priv->crp_complete_cb(&crt_cbinfo);
	}

	/* corresponding to the refcount taken in crt_rpc_priv_init(). */
	RPC_DECREF(rpc_priv);

	return hg_ret;
}

void
crt_hg_req_send(struct crt_rpc_priv *rpc_priv)
{
	if (rpc_priv->crp_native) {
		crt_native_req_send(rpc_priv);
		return;
	}
	hg_return_t	hg_ret;

	D_ASSERT(rpc_priv != NULL);

	/* take a ref ahead to make sure rpc_priv be valid even if timeout
	 * happen before HG_Forward returns (it is possible due to blocking
	 * in socket provider now).
	 */
	RPC_ADDREF(rpc_priv);

	hg_ret = HG_Forward(rpc_priv->crp_hg_hdl, crt_hg_req_send_cb, rpc_priv,
			    &rpc_priv->crp_pub.cr_input);
	if (hg_ret != HG_SUCCESS) {
		RPC_ERROR(rpc_priv,
			  "HG_Forward failed, hg_ret: " DF_HG_RC "\n",
			  DP_HG_RC(hg_ret));
	} else {
		RPC_TRACE(DB_TRACE, rpc_priv,
			  "sent to rank %d uri: %s\n",
			  rpc_priv->crp_pub.cr_ep.ep_rank,
			  rpc_priv->crp_tgt_uri);
	}

	/* For any error to be reported via completion callback */
	if (hg_ret != HG_SUCCESS) {
		if (!crt_req_timedout(rpc_priv)) {
			/* error will be reported to the completion callback in
			 * crt_req_timeout_hdlr()
			 */
			crt_req_force_completion(rpc_priv);
		}
		rpc_priv->crp_state = RPC_STATE_FWD_UNREACH;
	} else {
		rpc_priv->crp_state = RPC_STATE_REQ_SENT;
	}

	RPC_DECREF(rpc_priv);
}

int
crt_hg_req_cancel(struct crt_rpc_priv *rpc_priv)
{
	if (rpc_priv->crp_native)
		return crt_native_req_cancel(rpc_priv);
	hg_return_t	hg_ret;
	int		rc = 0;

	D_ASSERT(rpc_priv != NULL);
	if (!rpc_priv->crp_hg_hdl)
		D_GOTO(out, rc = -DER_INVAL);

	hg_ret = HG_Cancel(rpc_priv->crp_hg_hdl);
	if (hg_ret != HG_SUCCESS) {
		RPC_ERROR(rpc_priv, "crt_hg_req_cancel failed, hg_ret: " DF_HG_RC "\n",
			  DP_HG_RC(hg_ret));
		rc = crt_hgret_2_der(hg_ret);
	}

out:
	return rc;
}

/* just to release the reference taken at crt_hg_reply_send */
static hg_return_t
crt_hg_reply_send_cb(const struct hg_cb_info *hg_cbinfo)
{
	struct crt_rpc_priv	*rpc_priv = hg_cbinfo->arg;
	hg_return_t		hg_ret;
	crt_opcode_t		opc;

	D_ASSERT(rpc_priv != NULL);

	opc = rpc_priv->crp_pub.cr_opc;
	hg_ret = hg_cbinfo->ret;
	/* Check for the return code here but it's not automatically an error,
	 * see CART-146 for details
	 */
	if (hg_ret != HG_SUCCESS)
		D_WARN("hg_cbinfo->ret: " DF_HG_RC ", opc: %#x from %s\n", DP_HG_RC(hg_ret), opc,
		       crt_rpc_priv_get_origin_addr(rpc_priv));

	/* corresponding to the crt_req_addref in crt_hg_reply_send */
	RPC_DECREF(rpc_priv);

	return hg_ret;
}

int
crt_hg_reply_send(struct crt_rpc_priv *rpc_priv)
{
	if (rpc_priv->crp_native)
		return crt_native_reply_send(rpc_priv);
	struct crt_context *crt_ctx;
	hg_return_t         hg_ret;
	int                 rc = 0;

	D_ASSERT(rpc_priv != NULL);

	crt_ctx = rpc_priv->crp_pub.cr_ctx;

	/* corresponds to decref in crt_hg_reply_send_cb */
	RPC_ADDREF(rpc_priv);
	hg_ret = HG_Respond(rpc_priv->crp_hg_hdl, crt_hg_reply_send_cb,
			    rpc_priv, &rpc_priv->crp_pub.cr_output);
	if (hg_ret != HG_SUCCESS) {
		CRT_METRIC_INC(crt_ctx, CM_RPC_REPLY_FAILED);
		RPC_ERROR(rpc_priv, "HG_Respond failed, hg_ret: " DF_HG_RC "\n",
			  DP_HG_RC(hg_ret));
		/* should success as addref above */
		RPC_DECREF(rpc_priv);
		D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
	}

	CRT_METRIC_INC(crt_ctx, CM_RPC_REPLIED);

	/* Release input buffer */
	if (rpc_priv->crp_release_input_early && !rpc_priv->crp_forward) {
		hg_ret = HG_Release_input_buf(rpc_priv->crp_hg_hdl);
		if (hg_ret != HG_SUCCESS) {
			RPC_ERROR(rpc_priv, "HG_Release_input_buf failed, hg_ret: " DF_HG_RC "\n",
				  DP_HG_RC(hg_ret));
			/* Fall through */
		}
	}

out:
	return rc;
}

void
crt_hg_reply_error_send(struct crt_rpc_priv *rpc_priv, int error_code)
{
	if (rpc_priv->crp_native) {
		crt_native_reply_error(rpc_priv, error_code);
		return;
	}
	struct crt_context *crt_ctx;
	void               *hg_out_struct;
	int                 hg_ret;

	crt_ctx = rpc_priv->crp_pub.cr_ctx;

	D_ASSERT(rpc_priv != NULL);
	D_ASSERT(error_code != 0);

	hg_out_struct = &rpc_priv->crp_pub.cr_output;
	rpc_priv->crp_reply_hdr.crh_status = error_code;
	hg_ret = HG_Respond(rpc_priv->crp_hg_hdl, NULL, NULL, hg_out_struct);
	if (hg_ret != HG_SUCCESS) {
		CRT_METRIC_INC(crt_ctx, CM_RPC_REPLY_FAILED);
		RPC_ERROR(rpc_priv,
			  "HG_Respond failed, hg_ret: " DF_HG_RC "\n",
			  DP_HG_RC(hg_ret));
	} else {
		CRT_METRIC_INC(crt_ctx, CM_RPC_REPLIED);
		RPC_TRACE(DB_NET, rpc_priv,
			  "Sent CART level error message back to client. error_code: %d\n",
			  error_code);
	}
	rpc_priv->crp_reply_pending = 0;
}

#define CRT_HG_TRIGGER_COUNT (256)
int
crt_hg_progress(struct crt_hg_context *hg_ctx, int64_t timeout)
{
	if (crt_provider_is_native(hg_ctx->chc_provider))
		return crt_native_ctx_progress(hg_ctx);
	hg_context_t *hg_context;
	unsigned int  hg_timeout;
	unsigned int  total = CRT_HG_TRIGGER_COUNT;

	hg_context = hg_ctx->chc_hgctx;

	/**
	 * Mercury only supports milli-second timeout and uses an unsigned int
	 */
	if (timeout < 0)
		hg_timeout = UINT32_MAX;
	else
		hg_timeout = timeout / 1000;

	do {
		hg_return_t  hg_ret = HG_SUCCESS;
		int          rc     = 0;
		unsigned int count  = 0;

		/** progress RPC execution */
		hg_ret = HG_Progress(hg_context, hg_timeout);
		if (hg_ret == HG_TIMEOUT) {
			rc = -DER_TIMEDOUT;
		} else if (hg_ret != HG_SUCCESS) {
			D_ERROR("HG_Progress failed, hg_ret: " DF_HG_RC "\n", DP_HG_RC(hg_ret));
			return crt_hgret_2_der(hg_ret);
		}

		/** some RPCs have progressed, call Trigger */
		hg_ret = HG_Trigger(hg_context, 0, total, &count);
		if (hg_ret == HG_TIMEOUT) {
			/** nothing to trigger */
			return rc;
		} else if (hg_ret != HG_SUCCESS) {
			D_ERROR("HG_Trigger failed, hg_ret: " DF_HG_RC "\n", DP_HG_RC(hg_ret));
			return crt_hgret_2_der(hg_ret);
		}

		if (count == 0 || rc)
			/** nothing to trigger */
			return rc;

		/**
		 * continue network progress and callback processing, but w/o
		 * waiting this time
		 */
		total -= count;
		hg_timeout = 0;
	} while (total > 0);

	return 0;
}

/* 32-bit lock value for serial progress */
#define CRT_HG_PROGRESS_LOCK (0x80000000)
static bool
crt_hg_progress_multi_trylock(struct crt_hg_progress_multi *progress_multi,
			      const struct timespec        *deadline)
{
	atomic_fetch_add(&progress_multi->count, 1);
	for (;;) {
		struct timespec now;
		unsigned int    old, num;
		int             rc;

		old = atomic_load(&progress_multi->count) & (unsigned int)~CRT_HG_PROGRESS_LOCK;
		num = old | (unsigned int)CRT_HG_PROGRESS_LOCK;
		if (atomic_compare_exchange(&progress_multi->count, old, num))
			return true; /* No other thread is progressing */

		rc = (deadline != NULL) ? d_gettime_coarse(&now) : 0;

		/* Exit if deadline is passed */
		if (deadline == NULL || rc != 0 || !d_timeless(&now, deadline)) {
			atomic_fetch_sub(&progress_multi->count, 1);
			return false; /* Could not get lock */
		}

		/* Sleep while waiting for other thread to release lock */
		D_MUTEX_LOCK(&progress_multi->mutex);
		num = atomic_load(&progress_multi->count);
		/* Do not need to enter condition if lock is already released */
		if ((num & (int32_t)CRT_HG_PROGRESS_LOCK) != 0 &&
		    pthread_cond_timedwait(&progress_multi->cond, &progress_multi->mutex,
					   deadline) != 0) {
			/* Timeout occurred so leave */
			atomic_fetch_sub(&progress_multi->count, 1);
			D_MUTEX_UNLOCK(&progress_multi->mutex);
			return false;
		}
		D_MUTEX_UNLOCK(&progress_multi->mutex);
	}
}

static void
crt_hg_progress_multi_unlock(struct crt_hg_progress_multi *progress_multi)
{
	unsigned int old, num;

	do {
		old = atomic_load(&progress_multi->count);
		num = (old - 1) ^ (unsigned int)CRT_HG_PROGRESS_LOCK;
	} while (!atomic_compare_exchange(&progress_multi->count, old, num));

	if (num > 0) {
		/* If there is another processes entered in progress, signal it */
		D_MUTEX_LOCK(&progress_multi->mutex);
		pthread_cond_signal(&progress_multi->cond);
		D_MUTEX_UNLOCK(&progress_multi->mutex);
	}
}

static inline unsigned int
crt_time_to_ms(const struct timespec *tv)
{
	uint64_t ms = (uint64_t)tv->tv_sec * 1000 + ((uint64_t)tv->tv_nsec + 999999) / 1000000;
	return ms > UINT32_MAX ? UINT32_MAX : (unsigned int)ms;
}

static inline int
crt_epoll_wait(int fd, struct epoll_event *events, int maxevents, const struct timespec *timeout)
{
	D_ASSERT(timeout != NULL);
	return epoll_wait(fd, events, maxevents, crt_time_to_ms(timeout));
}

static int
crt_hg_event_progress_serial(struct crt_hg_context *hg_ctx, const struct timespec *deadline,
			     unsigned int *trigger_count_p)
{
	hg_return_t hg_ret;
	int         rc = 0;

	/* Ensure that only one thread enters progress, other threads will wait until deadline or
	 * until the current thread has finished progressing. */
	if (!hg_ctx->chc_thread_mode_single &&
	    !crt_hg_progress_multi_trylock(&hg_ctx->chc_progress_multi, deadline)) {
		*trigger_count_p = CRT_HG_TRIGGER_COUNT;
		return DER_SUCCESS;
	}

	/* Skip epoll_wait() call if either there's no fd to wait on, there's already work to do
	 * (i.e., it is not safe to block), there's no deadline set, we've already reached the
	 * deadline or we have reached the spin deadline */
	if (hg_ctx->chc_epfd > 0 && deadline != NULL) {
		struct timespec now;

		rc = d_gettime_coarse(&now);

		if (rc == 0 && !d_timeless(&now, &hg_ctx->chc_spin_deadline)) {
			/* Reached spin deadline, reset to force re-evaluation */
			hg_ctx->chc_spin_flag     = false;
			hg_ctx->chc_spin_deadline = (struct timespec){.tv_sec = 0, .tv_nsec = 0};
		}

		if (rc == 0 && !hg_ctx->chc_spin_flag && d_timeless(&now, deadline)) {
			if (!HG_Event_ready(hg_ctx->chc_hgctx)) {
				struct epoll_event event;
				struct timespec    timeout;
				int                nfds;

				timeout = d_timediff(&now, deadline);

				nfds = crt_epoll_wait(hg_ctx->chc_epfd, &event, 1, &timeout);
				if (nfds > 0 && hg_ctx->chc_spindown_ms > 0 &&
				    d_gettime_coarse(&now) == 0) {
					/* If we woke up with an event, set spin flag to true to
					 * keep spinning for a while until we reach
					 * spin_deadline or deadline/timeout. */
					hg_ctx->chc_spin_flag = true;
					/* Set new spin deadline to be the current time plus the
					 * spin duration */
					hg_ctx->chc_spin_deadline = now;
					d_timeinc_ms(&hg_ctx->chc_spin_deadline,
						     hg_ctx->chc_spindown_ms);
				} else if (nfds < 0) {
					if (unlikely(errno == EINTR)) {
						errno = 0; /* reset errno */
						rc    = 0;
					} else {
						D_ERROR("epoll_wait() failed, rc: %d (%s)\n", errno,
							strerror(errno));
						D_GOTO(out, rc = -DER_IO);
					}
				}
				/* Try to progress even if timeout was reached */
			} else if (hg_ctx->chc_spindown_ms > 0) {
				/* Set spin flag to true to indicate that we should skip
				 * epoll_wait() in the next iteration */
				hg_ctx->chc_spin_flag = true;
				/* Set new spin deadline to be the current time plus the spin
				 * duration */
				hg_ctx->chc_spin_deadline = now;
				d_timeinc_ms(&hg_ctx->chc_spin_deadline, hg_ctx->chc_spindown_ms);
			}
		}
	}

	hg_ret = HG_Event_progress(hg_ctx->chc_hgctx, trigger_count_p);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Event_progress failed, hg_ret: " DF_HG_RC "\n", DP_HG_RC(hg_ret));
		D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
	}

out:
	if (!hg_ctx->chc_thread_mode_single)
		crt_hg_progress_multi_unlock(&hg_ctx->chc_progress_multi);
	return rc;
}

int
crt_hg_event_progress(struct crt_hg_context *hg_ctx, const struct timespec *deadline)
{
	if (crt_provider_is_native(hg_ctx->chc_provider))
		return crt_native_ctx_progress(hg_ctx);
	struct timespec now;

	do {
		unsigned int count = 0, actual_count = 0;
		hg_return_t  hg_ret;
		int          rc;

		rc = crt_hg_event_progress_serial(hg_ctx, deadline, &count);
		if (rc != 0) {
			DL_ERROR(rc, "crt_hg_event_progress_serial failed");
			return rc;
		}

		if (count == 0)
			continue;

		hg_ret = HG_Event_trigger(hg_ctx->chc_hgctx, count, &actual_count);
		if (hg_ret != HG_SUCCESS) {
			D_ERROR("HG_Event_trigger failed, hg_ret: " DF_HG_RC "\n",
				DP_HG_RC(hg_ret));
			return crt_hgret_2_der(hg_ret);
		}
		if (actual_count > 0)
			return DER_SUCCESS;

	} while (deadline && d_gettime_coarse(&now) == 0 && d_timeless(&now, deadline));

	return -DER_TIMEDOUT;
}

#define CRT_HG_IOVN_STACK	(8)
int
crt_hg_bulk_create(struct crt_hg_context *hg_ctx, d_sg_list_t *sgl, crt_bulk_perm_t bulk_perm,
		   hg_bulk_t *bulk_hdl)
{
	void      **buf_ptrs                           = NULL;
	void       *buf_ptrs_stack[CRT_HG_IOVN_STACK]  = {0};
	hg_size_t  *buf_sizes                          = NULL;
	hg_size_t   buf_sizes_stack[CRT_HG_IOVN_STACK] = {0};
	hg_uint8_t  flags;
	hg_bulk_t   hg_bulk_hdl;
	hg_return_t hg_ret;
	int         rc = 0;
	int         i;
	bool        allocate = false;

	D_ASSERT(hg_ctx != NULL && hg_ctx->chc_hgcla != NULL);
	D_ASSERT(sgl != NULL && bulk_hdl != NULL);

	switch (bulk_perm) {
	case CRT_BULK_RW:
		flags = HG_BULK_READWRITE;
		break;
	case CRT_BULK_WO:
		flags = HG_BULK_WRITE_ONLY;
		break;
	case CRT_BULK_RO:
		flags = HG_BULK_READ_ONLY;
		break;
	default:
		D_ASSERT(bulk_perm == CRT_BULK_RW || bulk_perm == CRT_BULK_RO ||
			 bulk_perm == CRT_BULK_WO);
		rc = -DER_INVAL;
		DL_ERROR(rc, "Invalid permissions");
		return rc;
	}

	if (sgl->sg_nr <= CRT_HG_IOVN_STACK) {
		buf_sizes = buf_sizes_stack;
	} else {
		allocate = true;
		D_ALLOC_ARRAY(buf_sizes, sgl->sg_nr);
		if (buf_sizes == NULL)
			D_GOTO(out, rc = -DER_NOMEM);
	}
	for (i = 0; i < sgl->sg_nr; i++)
		buf_sizes[i] = sgl->sg_iovs[i].iov_buf_len;

	if (sgl->sg_iovs == NULL) {
		buf_ptrs = NULL;
	} else {
		if (allocate) {
			D_ALLOC_ARRAY(buf_ptrs, sgl->sg_nr);
			if (buf_ptrs == NULL)
				D_GOTO(out, rc = -DER_NOMEM);
		} else {
			buf_ptrs = buf_ptrs_stack;
		}

		for (i = 0; i < sgl->sg_nr; i++)
			buf_ptrs[i] = sgl->sg_iovs[i].iov_buf;
	}

	hg_ret =
	    HG_Bulk_create(hg_ctx->chc_hgcla, sgl->sg_nr, buf_ptrs, buf_sizes, flags, &hg_bulk_hdl);
	if (hg_ret == HG_SUCCESS) {
		*bulk_hdl = hg_bulk_hdl;
	} else {
		D_ERROR("HG_Bulk_create failed, hg_ret: " DF_HG_RC "\n",
			DP_HG_RC(hg_ret));
		rc = crt_hgret_2_der(hg_ret);
	}

out:
	/* HG_Bulk_create copied the parameters, can free here */
	if (allocate) {
		D_FREE(buf_ptrs);
		D_FREE(buf_sizes);
	}

	return rc;
}

int
crt_hg_bulk_bind(hg_bulk_t hg_bulk_hdl, struct crt_hg_context *hg_ctx)
{
	hg_return_t	  hg_ret = HG_SUCCESS;

	hg_ret = HG_Bulk_bind(hg_bulk_hdl, hg_ctx->chc_hgctx);
	if (hg_ret != HG_SUCCESS)
		D_ERROR("HG_Bulk_bind failed, hg_ret " DF_HG_RC "\n",
			DP_HG_RC(hg_ret));

	return crt_hgret_2_der(hg_ret);
}

int
crt_hg_bulk_access(hg_bulk_t hg_bulk_hdl, d_sg_list_t *sgl)
{
	unsigned int	  bulk_sgnum;
	unsigned int	  actual_sgnum;
	size_t		  bulk_len;
	void		**buf_ptrs = NULL;
	void		 *buf_ptrs_stack[CRT_HG_IOVN_STACK];
	hg_size_t	 *buf_sizes = NULL;
	hg_size_t         buf_sizes_stack[CRT_HG_IOVN_STACK];
	hg_return_t	  hg_ret = HG_SUCCESS;
	int		  rc = 0, i;
	bool		  allocate = false;

	D_ASSERT(hg_bulk_hdl != HG_BULK_NULL && sgl != NULL);

	bulk_sgnum = crt_hg_bulk_get_sgnum(hg_bulk_hdl);
	bulk_len   = crt_hg_bulk_get_len(hg_bulk_hdl);

	if (sgl->sg_nr < bulk_sgnum) {
		D_DEBUG(DB_NET, "sgl->sg_nr (%d) too small, %d required.\n",
			sgl->sg_nr, bulk_sgnum);
		sgl->sg_nr_out = bulk_sgnum;
		D_GOTO(out, rc = -DER_TRUNC);
	}

	if (bulk_sgnum <= CRT_HG_IOVN_STACK) {
		buf_sizes = buf_sizes_stack;
		buf_ptrs = buf_ptrs_stack;
	} else {
		D_ALLOC_ARRAY(buf_sizes, bulk_sgnum);
		if (buf_sizes == NULL)
			D_GOTO(out, rc = -DER_NOMEM);

		D_ALLOC_ARRAY(buf_ptrs, bulk_sgnum);
		if (buf_ptrs == NULL) {
			D_FREE(buf_sizes);
			D_GOTO(out, rc = -DER_NOMEM);
		}
		allocate = true;
	}

	hg_ret = HG_Bulk_access(hg_bulk_hdl, 0, bulk_len, HG_BULK_READWRITE,
				bulk_sgnum, buf_ptrs, buf_sizes, &actual_sgnum);
	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Bulk_access failed, hg_ret: " DF_HG_RC "\n",
			DP_HG_RC(hg_ret));
		D_GOTO(out, rc = crt_hgret_2_der(hg_ret));
	}
	D_ASSERT(actual_sgnum == bulk_sgnum);

	for (i = 0; i < bulk_sgnum; i++) {
		sgl->sg_iovs[i].iov_buf = buf_ptrs[i];
		sgl->sg_iovs[i].iov_buf_len = buf_sizes[i];
		sgl->sg_iovs[i].iov_len = buf_sizes[i];
	}
	sgl->sg_nr_out = bulk_sgnum;

out:
	if (allocate) {
		D_FREE(buf_sizes);
		D_FREE(buf_ptrs);
	}
	return rc;
}

struct crt_hg_bulk_cbinfo {
	struct crt_bulk_desc	*bci_desc;
	crt_bulk_cb_t            bci_complete_cb;
	crt_bulk_cb_t            bci_verify_cb;
	void			*bci_arg;
};

static hg_return_t
crt_hg_bulk_transfer_cb(const struct hg_cb_info *hg_cbinfo)
{
	struct crt_hg_bulk_cbinfo	*bulk_cbinfo;
	struct crt_bulk_cb_info		crt_bulk_cbinfo;
	struct crt_context		*ctx;
	struct crt_hg_context		*hg_ctx;
	struct crt_bulk_desc		*bulk_desc;
	hg_return_t			hg_ret = HG_SUCCESS;
	int				rc = 0;

	D_ASSERT(hg_cbinfo != NULL);
	bulk_cbinfo = hg_cbinfo->arg;
	D_ASSERT(bulk_cbinfo != NULL);
	bulk_desc = bulk_cbinfo->bci_desc;
	D_ASSERT(bulk_desc != NULL);
	ctx = bulk_desc->bd_rpc->cr_ctx;
	hg_ctx = &ctx->cc_hg_ctx;
	D_ASSERT(hg_ctx != NULL);
	D_ASSERT(hg_cbinfo->type == HG_CB_BULK);

	if (hg_cbinfo->ret != HG_SUCCESS) {
		if (hg_cbinfo->ret == HG_CANCELED) {
			D_DEBUG(DB_NET, "bulk transferring canceled.\n");
			rc = -DER_CANCELED;
		} else {
			D_ERROR("crt_hg_bulk_transfer_cb,hg_cbinfo->ret: " DF_HG_RC "\n",
				DP_HG_RC(hg_cbinfo->ret));
			hg_ret = hg_cbinfo->ret;
			rc     = crt_hgret_2_der(hg_ret);
		}
	}

	if (bulk_cbinfo->bci_verify_cb == NULL || bulk_cbinfo->bci_complete_cb == NULL) {
		D_DEBUG(DB_NET, "No bulk completion callback registered.\n");
		D_GOTO(out, hg_ret);
	}

	crt_bulk_cbinfo.bci_arg = bulk_cbinfo->bci_arg;
	crt_bulk_cbinfo.bci_rc = rc;
	crt_bulk_cbinfo.bci_bulk_desc = bulk_desc;
	crt_bulk_cbinfo.bci_complete_cb = bulk_cbinfo->bci_complete_cb;

	rc = bulk_cbinfo->bci_verify_cb(&crt_bulk_cbinfo);
	if (rc != 0)
		D_ERROR("bulk_cbinfo->bci_verify_cb failed, rc: %d.\n", rc);

out:
	D_FREE(bulk_cbinfo);
	D_FREE(bulk_desc);
	return hg_ret;
}

int
crt_hg_bulk_transfer(struct crt_bulk_desc *bulk_desc, crt_bulk_cb_t verify_cb,
		     crt_bulk_cb_t complete_cb, void *arg, crt_bulk_opid_t *opid, bool bind)
{
	struct crt_context		*ctx;
	struct crt_hg_context		*hg_ctx;
	struct crt_hg_bulk_cbinfo	*bulk_cbinfo;
	hg_bulk_op_t                     hg_bulk_op;
	struct crt_bulk_desc		*bulk_desc_dup;
	struct crt_rpc_priv		*rpc_priv;
	hg_bulk_t                        local_bulk;
	hg_bulk_t                        remote_bulk;
	struct crt_bulk                 *crt_local_bulk;
	struct crt_bulk                 *crt_remote_bulk;
	hg_return_t                      hg_ret = HG_SUCCESS;
	int                              rc     = 0;

	D_ASSERT(bulk_desc != NULL);
	D_ASSERT(bulk_desc->bd_bulk_op == CRT_BULK_PUT ||
		 bulk_desc->bd_bulk_op == CRT_BULK_GET);
	D_ASSERT(bulk_desc->bd_rpc != NULL);

	ctx = bulk_desc->bd_rpc->cr_ctx;
	hg_ctx = &ctx->cc_hg_ctx;

	crt_local_bulk  = ((struct crt_bulk *)(bulk_desc->bd_local_hdl));
	crt_remote_bulk = ((struct crt_bulk *)(bulk_desc->bd_remote_hdl));

	D_ASSERT(crt_local_bulk != NULL);
	D_ASSERT(crt_remote_bulk != NULL);

	local_bulk  = crt_local_bulk->hg_bulk_hdl;
	remote_bulk = crt_remote_bulk->hg_bulk_hdl;

	D_ASSERT(hg_ctx != NULL && hg_ctx->chc_hgctx != NULL);

	D_ALLOC_PTR(bulk_cbinfo);
	if (bulk_cbinfo == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	D_ALLOC_PTR(bulk_desc_dup);
	if (bulk_desc_dup == NULL) {
		D_FREE(bulk_cbinfo);
		D_GOTO(out, rc = -DER_NOMEM);
	}
	crt_bulk_desc_dup(bulk_desc_dup, bulk_desc);

	bulk_cbinfo->bci_desc        = bulk_desc_dup;
	bulk_cbinfo->bci_arg         = arg;
	bulk_cbinfo->bci_verify_cb   = verify_cb;
	bulk_cbinfo->bci_complete_cb = complete_cb;

	hg_bulk_op = (bulk_desc->bd_bulk_op == CRT_BULK_PUT) ?
		     HG_BULK_PUSH : HG_BULK_PULL;
	rpc_priv   = container_of(bulk_desc->bd_rpc, struct crt_rpc_priv, crp_pub);

	if (bind)
		hg_ret = HG_Bulk_bind_transfer(
		    hg_ctx->chc_hgctx, crt_hg_bulk_transfer_cb, bulk_cbinfo, hg_bulk_op,
		    remote_bulk, bulk_desc->bd_remote_off, local_bulk, bulk_desc->bd_local_off,
		    bulk_desc->bd_len, opid != NULL ? (hg_op_id_t *)opid : HG_OP_ID_IGNORE);
	else {
		hg_addr_t remote_addr = rpc_priv->crp_hg_addr;
		int       remote_ctx_idx;

		if (rpc_priv->crp_hg_hdl != HG_HANDLE_NULL) {
			remote_ctx_idx = HG_Get_info(rpc_priv->crp_hg_hdl)->context_id;
			remote_addr    = rpc_priv->crp_hg_addr;
		} else {
			/*
			 * CoRPC executing on the root node (self) does not have a mercury handle.
			 * Use cached self address instead in such cases
			 **/

			/* regular RPCs must have a valid handle */
			if (!rpc_priv->crp_coll) {
				RPC_ERROR(rpc_priv, "Unexpected crp_hg_hdl=NULL\n");
				D_ASSERT(0);
			}

			remote_ctx_idx = ctx->cc_idx;
			remote_addr    = hg_ctx->chc_self_addr;
		}

		hg_ret = HG_Bulk_transfer_id(hg_ctx->chc_hgctx, crt_hg_bulk_transfer_cb,
					     bulk_cbinfo, hg_bulk_op, remote_addr, remote_ctx_idx,
					     remote_bulk, bulk_desc->bd_remote_off, local_bulk,
					     bulk_desc->bd_local_off, bulk_desc->bd_len,
					     opid != NULL ? (hg_op_id_t *)opid : HG_OP_ID_IGNORE);
	}

	if (hg_ret != HG_SUCCESS) {
		D_ERROR("HG_Bulk_(bind)transfer failed, hg_ret: " DF_HG_RC "\n", DP_HG_RC(hg_ret));
		D_FREE(bulk_cbinfo);
		D_FREE(bulk_desc_dup);
		rc = crt_hgret_2_der(hg_ret);
	}

out:
	return rc;
}

char *
crt_rpc_priv_get_origin_addr(struct crt_rpc_priv *rpc_priv)
{
	if (rpc_priv->crp_native)
		return crt_native_origin(rpc_priv);
	const struct hg_info *hg_info;
	char                  addr[48];
	hg_size_t             addr_size = 48;
	int                   rc;

	if (rpc_priv->crp_orig_uri != NULL)
		return rpc_priv->crp_orig_uri;

	hg_info = HG_Get_info(rpc_priv->crp_hg_hdl);
	if (hg_info == NULL)
		return "NOINFO";

	rc = HG_Addr_to_string(hg_info->hg_class, addr, (hg_size_t *)&addr_size, hg_info->addr);
	if (rc != 0)
		return "NONE";

	D_ALLOC(rpc_priv->crp_orig_uri, addr_size);
	if (rpc_priv->crp_orig_uri == NULL)
		return "NOMEM";

	memcpy(rpc_priv->crp_orig_uri, addr, addr_size);

	return rpc_priv->crp_orig_uri;
}

char *
crt_req_origin_addr_get(crt_rpc_t *rpc_pub)
{
	struct crt_rpc_priv *rpc_priv;

	rpc_priv = container_of(rpc_pub, struct crt_rpc_priv, crp_pub);
	return crt_rpc_priv_get_origin_addr(rpc_priv);
}
