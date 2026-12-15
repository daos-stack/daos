/**
 * (C) Copyright 2018-2024 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC	DD_FAC(bio)

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <uuid/uuid.h>
#include <abt.h>
#include <spdk/log.h>
#include <spdk/env.h>
#include <spdk/init.h>
#include <spdk/nvme.h>
#include <spdk/vmd.h>
#include <spdk/thread.h>
#include <spdk/bdev.h>
#include <spdk/blob_bdev.h>
#include <spdk/blob.h>
#include <spdk/rpc.h>
#include <spdk/file.h>
#include <spdk/env_dpdk.h>
#include <spdk/version.h>
#include "bio_internal.h"
#include <daos_srv/smd.h>

#include "smd.pb-c.h"

/* These Macros should be turned into DAOS configuration in the future */
#define DAOS_MSG_RING_SZ	4096
/* Default cluster size in MB */
#define DAOS_DEFAULT_CLUSTER_MB 128
/* DMA buffer parameters */
#define DAOS_DMA_CHUNK_INIT_PCT 50      /* Default per-xstream init chunks, in percentage */
#define DAOS_DMA_CHUNK_CNT_MAX	128	/* Default per-xstream max chunks, 1GB */
#define DAOS_DMA_CHUNK_CNT_MIN	32	/* Per-xstream min chunks, 256MB */

/* Max in-flight blob IOs per io channel */
#define BIO_BS_MAX_CHANNEL_OPS	(4096)
/* Schedule a NVMe poll when so many blob IOs queued for an io channel */
#define BIO_BS_POLL_WATERMARK	(2048)
/* Stop issuing new IO when queued blob IOs reach a threshold */
#define BIO_BS_STOP_WATERMARK	(4000)

/* Chunk size of DMA buffer in pages */
unsigned int bio_chk_sz;
/* Per-xstream maximum DMA buffer size (in chunk count) */
unsigned int bio_chk_cnt_max;
/* NUMA node affinity */
unsigned int bio_numa_node;
/* Per-xstream initial DMA buffer size (in percentage) */
static unsigned int bio_chk_init_pct;
/* Diret RDMA over SCM */
bool bio_scm_rdma;
/* Whether SPDK inited */
bool                bio_spdk_inited;
/* SPDK subsystem fini timeout */
unsigned int bio_spdk_subsys_timeout = 25000;	/* ms */
/* SPDK NVMe power management value, use bits 0-4 as per NVMe spec */
unsigned int        bio_spdk_power_mgmt_val = NVME_POWER_MGMT_UNINIT;
/* How many blob unmap calls can be called in a row */
unsigned int bio_spdk_max_unmap_cnt = 32;
unsigned int bio_max_async_sz = (1UL << 15) /* 32k */;
unsigned int        bio_io_timeout         = 120000000; /* us, 120 seconds */

struct bio_nvme_data {
	ABT_mutex		 bd_mutex;
	ABT_cond		 bd_barrier;
	/* SPDK bdev type */
	int			 bd_bdev_class;
	/* How many xstreams has initialized NVMe context */
	int			 bd_xstream_cnt;
	/* The thread responsible for SPDK bdevs init/fini */
	struct spdk_thread	*bd_init_thread;
	/* The xstream context for init thread */
	struct bio_xs_context   *bd_init_xs;
	/* Default SPDK blobstore options */
	struct spdk_bs_opts	 bd_bs_opts;
	/* All bdevs can be used by DAOS server */
	d_list_t		 bd_bdevs;
	uint64_t		 bd_scan_age;
	/* Path to input SPDK JSON NVMe config file */
	char			*bd_nvme_conf;
	/* When using SPDK primary mode, specifies memory allocation in MB */
	int			 bd_mem_size;
	unsigned int		 bd_nvme_roles;
	bool                     bd_start_on_missing_dev;
	bool			 bd_started;
	bool			 bd_bypass_health_collect;
	/* Setting to enable SPDK JSON-RPC server */
	bool			 bd_enable_rpc_srv;
	const char		*bd_rpc_srv_addr;
};

static struct bio_nvme_data nvme_glb;
struct bio_faulty_criteria  glb_criteria;

static int
bio_spdk_conf_read(struct spdk_env_opts *opts)
{
	bool			enable_rpc_srv = false;
	bool                    vmd_enabled    = false;
	int			roles = 0;
	int                     rc;

	rc = bio_add_allowed_alloc(nvme_glb.bd_nvme_conf, opts, &roles, &vmd_enabled);
	if (rc != 0) {
		DL_ERROR(rc, "Failed to add allowed devices to SPDK env");
		return rc;
	}
	nvme_glb.bd_nvme_roles = roles;

	rc = bio_set_hotplug_filter(nvme_glb.bd_nvme_conf);
	if (rc != 0) {
		DL_ERROR(rc, "Failed to set hotplug filter");
		return rc;
	}

	rc = bio_read_accel_props(nvme_glb.bd_nvme_conf);
	if (rc != 0) {
		DL_ERROR(rc, "Failed to read acceleration properties");
		return rc;
	}

	rc = bio_read_rpc_srv_settings(nvme_glb.bd_nvme_conf, &enable_rpc_srv,
				       &nvme_glb.bd_rpc_srv_addr);
	if (rc != 0) {
		DL_ERROR(rc, "Failed to read SPDK JSON-RPC server settings");
		return rc;
	}
#ifdef DAOS_BUILD_RELEASE
	if (enable_rpc_srv) {
		D_ERROR("SPDK JSON-RPC server may not be enabled for release builds.\n");
		return -DER_INVAL;
	}
#endif
	nvme_glb.bd_enable_rpc_srv = enable_rpc_srv;

	rc = bio_read_auto_faulty_criteria(nvme_glb.bd_nvme_conf, &glb_criteria.fc_enabled,
					   &glb_criteria.fc_max_io_errs,
					   &glb_criteria.fc_max_csum_errs);
	if (rc != 0) {
		DL_ERROR(rc, "Failed to read NVMe auto-faulty criteria");
		return rc;
	}

	return 0;
}

static int
bio_spdk_env_init(void)
{
	struct spdk_env_opts opts;
	const char          *dpdk_opts;
	unsigned int         spdk_level = DAOS_SPDK_LOG_DEFAULT;
	unsigned int         dpdk_level = DAOS_DPDK_LOG_DEFAULT;
	int                  rc;

	/* Check for SPDK log level from environment */
	d_getenv_uint("DAOS_SPDK_LOG_LEVEL", &spdk_level);
	if (spdk_level > DAOS_SPDK_LOG_MAX) {
		D_WARN("Invalid DAOS_DPDK_LOG_LEVEL=%u, using default (%u)\n", dpdk_level,
		       DAOS_SPDK_LOG_DEFAULT);
		spdk_level = DAOS_SPDK_LOG_DEFAULT;
	}

	/* Check for DPDK log level from environment */
	d_getenv_uint("DAOS_DPDK_LOG_LEVEL", &dpdk_level);
	if (dpdk_level < DAOS_DPDK_LOG_MIN || dpdk_level > DAOS_DPDK_LOG_MAX) {
		D_WARN("Invalid DAOS_DPDK_LOG_LEVEL=%u, using default (%u)\n", dpdk_level,
		       DAOS_DPDK_LOG_DEFAULT);
		dpdk_level = DAOS_DPDK_LOG_DEFAULT;
	}

	D_INFO("SPDK log level: %u, DPDK log level: %u\n", spdk_level, dpdk_level);

	/* Set SPDK log print level to configured value */
	spdk_log_set_print_level(spdk_level);

	/* Build DPDK options with specified log level for all DPDK log facilities */
	dpdk_opts = dpdk_cli_build_opts(dpdk_level, dpdk_level);
	if (dpdk_opts == NULL) {
		D_ERROR("Failed to build DPDK options\n");
		rc = -DER_NOMEM;
		goto out;
	}

	opts.opts_size = sizeof(opts);
	spdk_env_opts_init(&opts);
	opts.name = "daos_engine";
	opts.env_context = (char *)dpdk_opts;

	/**
	 * TODO: Set opts.mem_size to nvme_glb.bd_mem_size
	 * Currently we can't guarantee clean shutdown (no hugepages leaked).
	 * Setting mem_size could cause EAL: Not enough memory available error,
	 * and DPDK will fail to initialize.
	 */

	if (bio_nvme_configured(SMD_DEV_TYPE_MAX)) {
		rc = bio_spdk_conf_read(&opts);
		if (rc != 0) {
			DL_ERROR(rc, "Failed to process nvme config");
			goto out;
		}
	}

	if (geteuid() != 0) {
		opts.iova_mode = "va"; // workaround for spdk issue #2683 when running as non-root
	}

	/* Don't pass opt for reinitialization, otherwise it will fail */
	rc = spdk_env_init(spdk_env_dpdk_external_init() ? &opts : NULL);
	if (rc != 0) {
		rc = -DER_INVAL; /* spdk_env_init() returns -1 */
		D_ERROR("Failed to initialize SPDK env, "DF_RC"\n", DP_RC(rc));
		goto out;
	}

	D_INFO("Initialized " SPDK_VERSION_STRING "\n");

	spdk_unaffinitize_thread();

	rc = spdk_thread_lib_init(NULL, 0);
	if (rc != 0) {
		rc = -DER_INVAL;
		D_ERROR("Failed to init SPDK thread lib, "DF_RC"\n", DP_RC(rc));
		spdk_env_fini();
	}
out:
	D_FREE(opts.pci_allowed);
	return rc;
}

bool
bypass_health_collect()
{
	return nvme_glb.bd_bypass_health_collect;
}

static inline unsigned int
init_chk_cnt()
{
	unsigned init_cnt = (bio_chk_cnt_max * bio_chk_init_pct / 100);

	return (init_cnt == 0) ? 1 : init_cnt;
}

int
bio_nvme_init_ext(const char *nvme_conf, int numa_node, unsigned int mem_size,
		  unsigned int hugepage_size, unsigned int tgt_nr, bool bypass_health_collect,
		  bool init_spdk)
{
	char		*env;
	int		 rc, fd;
	unsigned int     size_mb = BIO_DMA_CHUNK_MB, io_timeout_secs = 0;
	unsigned int     cluster_mb = DAOS_DEFAULT_CLUSTER_MB;
	unsigned int     start_on_missing_dev = 0;

	if (tgt_nr <= 0) {
		D_ERROR("tgt_nr: %u should be > 0\n", tgt_nr);
		return -DER_INVAL;
	}

	if (nvme_conf && strlen(nvme_conf) > 0 && mem_size == 0) {
		D_ERROR("Hugepages must be configured when NVMe SSD is configured\n");
		return -DER_INVAL;
	}

	bio_numa_node = 0;
	nvme_glb.bd_xstream_cnt = 0;
	nvme_glb.bd_init_thread = NULL;
	nvme_glb.bd_init_xs               = NULL;
	nvme_glb.bd_nvme_conf = NULL;
	nvme_glb.bd_bypass_health_collect = bypass_health_collect;
	d_getenv_uint("DAOS_START_ON_MISSING_DEV", &start_on_missing_dev);
	nvme_glb.bd_start_on_missing_dev = start_on_missing_dev == 1;
	nvme_glb.bd_enable_rpc_srv = false;
	nvme_glb.bd_rpc_srv_addr = NULL;
	D_INIT_LIST_HEAD(&nvme_glb.bd_bdevs);

	rc = ABT_mutex_create(&nvme_glb.bd_mutex);
	if (rc != ABT_SUCCESS) {
		return dss_abterr2der(rc);
	}

	rc = ABT_cond_create(&nvme_glb.bd_barrier);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto free_mutex;
	}

	glb_criteria.fc_enabled     = true;
	glb_criteria.fc_max_io_errs = 10;
	/*
	 * FIXME: Don't enable csum error criterion by default otherwise targets will be
	 *	  unexpectedly down in CSUM tests.
	 */
	glb_criteria.fc_max_csum_errs = UINT32_MAX;

	bio_chk_init_pct = DAOS_DMA_CHUNK_INIT_PCT;
	bio_chk_cnt_max = DAOS_DMA_CHUNK_CNT_MAX;
	bio_chk_sz = ((uint64_t)size_mb << 20) >> BIO_DMA_PAGE_SHIFT;

	d_getenv_bool("DAOS_SCM_RDMA_ENABLED", &bio_scm_rdma);
	D_INFO("RDMA to SCM is %s\n", bio_scm_rdma ? "enabled" : "disabled");

	d_getenv_uint("DAOS_NVME_POWER_MGMT", &bio_spdk_power_mgmt_val);
	if (bio_spdk_power_mgmt_val != NVME_POWER_MGMT_UNINIT)
		D_INFO("NVMe power management setting to be applied is %u\n",
		       bio_spdk_power_mgmt_val);

	d_getenv_uint("DAOS_SPDK_SUBSYS_TIMEOUT", &bio_spdk_subsys_timeout);
	D_INFO("SPDK subsystem fini timeout is %u ms\n", bio_spdk_subsys_timeout);

	d_getenv_uint("DAOS_SPDK_MAX_UNMAP_CNT", &bio_spdk_max_unmap_cnt);
	if (bio_spdk_max_unmap_cnt == 0)
		bio_spdk_max_unmap_cnt = UINT32_MAX;
	D_INFO("SPDK batch blob unmap call count is %u\n", bio_spdk_max_unmap_cnt);

	d_getenv_uint("DAOS_MAX_ASYNC_SZ", &bio_max_async_sz);
	D_INFO("Max async data size is set to %u bytes\n", bio_max_async_sz);

	d_getenv_uint("DAOS_SPDK_IO_TIMEOUT", &io_timeout_secs);
	if (io_timeout_secs > 0) {
		if (io_timeout_secs < 30 || io_timeout_secs > 300)
			D_WARN("DAOS_SPDK_IO_TIMEOUT(%u) is invalid. Min:30,Max:300,Default:120\n",
			       io_timeout_secs);
		else
			bio_io_timeout = io_timeout_secs * 1000000; /* convert to us */
	}
	D_INFO("SPDK IO timeout set to %u us\n", bio_io_timeout);

	/* Hugepages disabled */
	if (mem_size == 0) {
		D_INFO("Set per-xstream DMA buffer upper bound to %u %uMB chunks\n",
			bio_chk_cnt_max, size_mb);
		D_INFO("Hugepages are not specified, skip NVMe setup.\n");
		return 0;
	}

	if (nvme_conf && strlen(nvme_conf) > 0) {
		fd = open(nvme_conf, O_RDONLY);
		if (fd < 0)
			D_WARN("Open %s failed, skip DAOS NVMe setup "DF_RC"\n",
			       nvme_conf, DP_RC(daos_errno2der(errno)));
		else
			close(fd);
	}

	D_ASSERT(hugepage_size > 0);
	bio_chk_cnt_max = (mem_size / tgt_nr) / size_mb;
	if (bio_chk_cnt_max < DAOS_DMA_CHUNK_CNT_MIN) {
		D_ERROR("%uMB hugepages are not enough for %u targets (256MB per target)\n",
			mem_size, tgt_nr);
		return -DER_INVAL;
	}

	d_getenv_uint("DAOS_DMA_INIT_PCT", &bio_chk_init_pct);
	if (bio_chk_init_pct == 0 || bio_chk_init_pct >= 100)
		bio_chk_init_pct = DAOS_DMA_CHUNK_INIT_PCT;

	D_INFO("Set per-xstream DMA buffer upper bound to %u %uMB chunks, prealloc %u chunks\n",
	       bio_chk_cnt_max, size_mb, init_chk_cnt());

	d_getenv_uint("DAOS_BS_CLUSTER_MB", &cluster_mb);
	if (cluster_mb < 32 || cluster_mb > 1024) {
		D_WARN("DAOS_BS_CLUSTER_MB %u is invalid, default %u is used\n", cluster_mb,
		       DAOS_DEFAULT_CLUSTER_MB);
		cluster_mb = DAOS_DEFAULT_CLUSTER_MB;
	}
	spdk_bs_opts_init(&nvme_glb.bd_bs_opts, sizeof(nvme_glb.bd_bs_opts));
	nvme_glb.bd_bs_opts.cluster_sz      = (cluster_mb << 20);
	nvme_glb.bd_bs_opts.max_channel_ops = BIO_BS_MAX_CHANNEL_OPS;

	d_agetenv_str(&env, "VOS_BDEV_CLASS");
	if (env && strcasecmp(env, "AIO") == 0) {
		D_WARN("AIO device(s) will be used!\n");
		nvme_glb.bd_bdev_class = BDEV_CLASS_AIO;
	}
	d_freeenv_str(&env);

	if (numa_node > 0) {
		bio_numa_node = (unsigned int)numa_node;
	} else if (numa_node == -1) {
		D_WARN("DMA buffer will be allocated from any NUMA node available\n");
		bio_numa_node = SPDK_ENV_SOCKET_ID_ANY;
	}

	if (!init_spdk)
		return 0;

	nvme_glb.bd_mem_size = mem_size;
	if (nvme_conf) {
		D_STRNDUP(nvme_glb.bd_nvme_conf, nvme_conf, strlen(nvme_conf));
		if (nvme_glb.bd_nvme_conf == NULL) {
			rc = -DER_NOMEM;
			goto free_cond;
		}
	}

	rc = bio_spdk_env_init();
	if (rc) {
		D_ERROR("Failed to init SPDK environment\n");
		D_FREE(nvme_glb.bd_nvme_conf);
		nvme_glb.bd_nvme_conf = NULL;
		goto free_cond;
	}

	/*
	 * Let's keep using large cluster size(1GB) for pmem mode, the SPDK blobstore
	 * loading time is unexpected long for smaller cluster size(32MB), see DAOS-13694.
	 */
	if (!bio_nvme_configured(SMD_DEV_TYPE_META))
		nvme_glb.bd_bs_opts.cluster_sz = (1UL << 30);	/* 1GB */

	D_INFO("MD on SSD is %s, %u cluster size is used\n",
	       bio_nvme_configured(SMD_DEV_TYPE_META) ? "enabled" : "disabled",
	       nvme_glb.bd_bs_opts.cluster_sz);

	bio_spdk_inited = true;

	return 0;

free_cond:
	ABT_cond_free(&nvme_glb.bd_barrier);
free_mutex:
	ABT_mutex_free(&nvme_glb.bd_mutex);

	return rc;
}

int
bio_nvme_init(const char *nvme_conf, int numa_node, unsigned int mem_size,
	      unsigned int hugepage_size, unsigned int tgt_nr, bool bypass_health_collect)
{
	return bio_nvme_init_ext(nvme_conf, numa_node, mem_size, hugepage_size, tgt_nr,
				 bypass_health_collect, true);
}

static void
bio_spdk_env_fini(void)
{
	if (bio_spdk_inited) {
		spdk_thread_lib_fini();
		spdk_env_fini();
		bio_spdk_inited = false;
	}
}

void
bio_nvme_fini(void)
{
	bio_spdk_env_fini();
	ABT_cond_free(&nvme_glb.bd_barrier);
	ABT_mutex_free(&nvme_glb.bd_mutex);
	D_ASSERT(nvme_glb.bd_xstream_cnt == 0);
	D_ASSERT(nvme_glb.bd_init_thread == NULL);
	D_ASSERT(nvme_glb.bd_init_xs == NULL);
	D_ASSERT(d_list_empty(&nvme_glb.bd_bdevs));
	D_FREE(nvme_glb.bd_nvme_conf);
}

static inline bool
is_bbs_owner(struct bio_xs_context *ctxt, struct bio_blobstore *bbs)
{
	D_ASSERT(ctxt != NULL);
	D_ASSERT(bbs != NULL);
	return bbs->bb_owner_xs == ctxt;
}

inline struct spdk_thread *
init_thread(void)
{
	return nvme_glb.bd_init_thread;
}

inline struct bio_xs_context *
init_xs_context(void)
{
	return nvme_glb.bd_init_xs;
}

inline bool
is_server_started(void)
{
	return nvme_glb.bd_started;
}

inline d_list_t *
bio_bdev_list(void)
{
	return &nvme_glb.bd_bdevs;
}

inline bool
is_init_xstream(struct bio_xs_context *ctxt)
{
	D_ASSERT(ctxt != NULL);
	return ctxt->bxc_thread == nvme_glb.bd_init_thread;
}

inline uint32_t
default_cluster_sz(void)
{
	return nvme_glb.bd_bs_opts.cluster_sz;
}

bool
bio_need_nvme_poll(struct bio_xs_context *ctxt)
{
	enum smd_dev_type	 st;
	struct bio_xs_blobstore	*bxb;

	if (ctxt == NULL)
		return false;

	for (st = SMD_DEV_TYPE_DATA; st < SMD_DEV_TYPE_MAX; st++) {
		bxb = ctxt->bxc_xs_blobstores[st];
		if (bxb && bxb->bxb_blob_rw > BIO_BS_POLL_WATERMARK)
			return true;
	}

	return false;
}

void
drain_inflight_ios(struct bio_xs_context *ctxt, struct bio_xs_blobstore *bxb)
{

	if (ctxt == NULL || bxb == NULL || bxb->bxb_blob_rw <= BIO_BS_POLL_WATERMARK)
		return;

	do {
		if (ctxt->bxc_self_polling)
			spdk_thread_poll(ctxt->bxc_thread, 0, 0);
		else
			bio_yield(NULL);
	} while (bxb->bxb_blob_rw >= BIO_BS_STOP_WATERMARK);
}

struct common_cp_arg {
	unsigned int		 cca_inflights;
	int			 cca_rc;
	struct spdk_blob_store	*cca_bs;
};

static void
common_prep_arg(struct common_cp_arg *arg)
{
	arg->cca_inflights = 1;
	arg->cca_rc = 0;
	arg->cca_bs = NULL;
}

static void
common_init_cb(void *arg, int rc)
{
	struct common_cp_arg *cp_arg = arg;

	D_ASSERT(cp_arg->cca_inflights == 1);
	D_ASSERT(cp_arg->cca_rc == 0);
	cp_arg->cca_inflights--;
	cp_arg->cca_rc = daos_errno2der(-rc);
}

struct subsystem_init_arg {
	struct common_cp_arg *cp_arg;
	void                 *json_data;
	ssize_t               json_data_size;
	struct d_string_buffer_t attach;
};

static void
subsys_init_cb(int rc, void *arg)
{
	struct subsystem_init_arg *init_arg = arg;

	d_free_string(&init_arg->attach);
	if (init_arg->json_data != NULL) {
		free(init_arg->json_data);
		init_arg->json_data = NULL;
	}

	if (rc)
		D_ERROR("subsystem init failed: %d\n", rc);

	common_init_cb(init_arg->cp_arg, rc);

	D_FREE(init_arg);

	return;
}

static void
common_fini_cb(void *arg)
{
	struct common_cp_arg *cp_arg = arg;

	D_ASSERT(cp_arg->cca_inflights == 1);
	cp_arg->cca_inflights--;
}

static void
common_bs_cb(void *arg, struct spdk_blob_store *bs, int rc)
{
	struct common_cp_arg *cp_arg = arg;

	D_ASSERT(cp_arg->cca_inflights == 1);
	D_ASSERT(cp_arg->cca_rc == 0);
	D_ASSERT(cp_arg->cca_bs == NULL);
	cp_arg->cca_inflights--;
	cp_arg->cca_rc = daos_errno2der(-rc);
	cp_arg->cca_bs = bs;
}

int
xs_poll_completion(struct bio_xs_context *ctxt, unsigned int *inflights,
		   uint64_t timeout)
{
	uint64_t	start_time, cur_time;

	D_ASSERT(inflights != NULL);
	D_ASSERT(ctxt != NULL);

	if (timeout != 0)
		start_time = daos_getmtime_coarse();

	/* Wait for the completion callback done or timeout */
	while (*inflights != 0) {
		spdk_thread_poll(ctxt->bxc_thread, 0, 0);

		/* Completion is executed */
		if (*inflights == 0)
			return 0;

		/* Timeout */
		if (timeout != 0) {
			cur_time = daos_getmtime_coarse();

			if (cur_time > (start_time + timeout))
				return -DER_TIMEDOUT;
		}
	}

	return 0;
}

struct spdk_blob_store *
load_blobstore(struct bio_xs_context *ctxt, char *bdev_name, uuid_t *bs_uuid,
	       bool create, bool async,
	       void (*async_cb)(void *arg, struct spdk_blob_store *bs, int rc),
	       void *async_arg)
{
	struct spdk_bs_dev	*bs_dev;
	struct spdk_bs_opts	 bs_opts;
	struct common_cp_arg	 cp_arg;
	int			 rc;

	/*
	 * bdev will be closed and bs_dev will be freed during
	 * spdk_bs_unload(), or in the internal error handling code of
	 * spdk_bs_init/load().
	 */
	rc = spdk_bdev_create_bs_dev_ext(bdev_name, bio_bdev_event_cb, NULL,
					 &bs_dev);
	if (rc != 0) {
		D_ERROR("failed to create bs_dev %s, %d\n", bdev_name, rc);
		return NULL;
	}

	bs_opts = nvme_glb.bd_bs_opts;
	/*
	 * A little hack here, we store a UUID in the 16 bytes 'bstype' and
	 * use it as the block device ID.
	 */
	D_ASSERT(SPDK_BLOBSTORE_TYPE_LENGTH == 16);
	if (bs_uuid == NULL)
		strncpy(bs_opts.bstype.bstype, "", SPDK_BLOBSTORE_TYPE_LENGTH);
	else
		memcpy(bs_opts.bstype.bstype, bs_uuid,
		       SPDK_BLOBSTORE_TYPE_LENGTH);

	if (async) {
		D_ASSERT(async_cb != NULL);

		if (create)
			spdk_bs_init(bs_dev, &bs_opts, async_cb, async_arg);
		else
			spdk_bs_load(bs_dev, &bs_opts, async_cb, async_arg);

		return NULL;
	}

	common_prep_arg(&cp_arg);
	if (create)
		spdk_bs_init(bs_dev, &bs_opts, common_bs_cb, &cp_arg);
	else
		spdk_bs_load(bs_dev, &bs_opts, common_bs_cb, &cp_arg);
	rc = xs_poll_completion(ctxt, &cp_arg.cca_inflights, 0);
	D_ASSERT(rc == 0);

	if (cp_arg.cca_rc != 0) {
		D_CDEBUG(bs_uuid == NULL, DB_IO, DLOG_ERR,
			 "%s blobstore failed %d\n", create ? "init" : "load",
			 cp_arg.cca_rc);
		return NULL;
	}

	D_ASSERT(cp_arg.cca_bs != NULL);
	return cp_arg.cca_bs;
}

int
unload_blobstore(struct bio_xs_context *ctxt, struct spdk_blob_store *bs)
{
	struct common_cp_arg	cp_arg;
	int			rc;

	common_prep_arg(&cp_arg);
	spdk_bs_unload(bs, common_init_cb, &cp_arg);
	rc = xs_poll_completion(ctxt, &cp_arg.cca_inflights, 0);
	D_ASSERT(rc == 0);

	if (cp_arg.cca_rc != 0)
		D_ERROR("failed to unload blobstore %d\n", cp_arg.cca_rc);

	return cp_arg.cca_rc;
}

static void
free_bio_blobstore(struct bio_blobstore *bb)
{
	D_ASSERT(bb->bb_bs == NULL);
	D_ASSERT(bb->bb_ref == 0);

	ABT_cond_free(&bb->bb_barrier);
	ABT_mutex_free(&bb->bb_mutex);
	D_FREE(bb->bb_xs_ctxts);

	D_FREE(bb);
}

void
destroy_bio_bdev(struct bio_bdev *d_bdev)
{
	D_ASSERT(d_list_empty(&d_bdev->bb_link));
	D_ASSERT(!d_bdev->bb_replacing);

	if (d_bdev->bb_desc != NULL) {
		spdk_bdev_close(d_bdev->bb_desc);
		d_bdev->bb_desc = NULL;
	}

	if (d_bdev->bb_blobstore != NULL) {
		free_bio_blobstore(d_bdev->bb_blobstore);
		d_bdev->bb_blobstore = NULL;
	}

	D_FREE(d_bdev->bb_name);

	D_FREE(d_bdev);
}

struct bio_bdev *
lookup_dev_by_id(uuid_t dev_id)
{
	struct bio_bdev	*d_bdev;

	d_list_for_each_entry(d_bdev, &nvme_glb.bd_bdevs, bb_link) {
		if (uuid_compare(d_bdev->bb_uuid, dev_id) == 0)
			return d_bdev;
	}
	return NULL;
}

static struct bio_bdev *
lookup_dev_by_name(const char *bdev_name)
{
	struct bio_bdev	*d_bdev;

	d_list_for_each_entry(d_bdev, &nvme_glb.bd_bdevs, bb_link) {
		if (d_bdev->bb_name && strcmp(d_bdev->bb_name, bdev_name) == 0)
			return d_bdev;
	}
	return NULL;
}

void
bio_release_bdev(void *arg)
{
	struct bio_bdev	*d_bdev = arg;

	if (!is_server_started()) {
		D_INFO("Skip device release on server start/shutdown\n");
		return;
	}

	D_ASSERT(d_bdev != NULL);
	if (d_bdev->bb_desc == NULL)
		return;

	/*
	 * It could be called from faulty device teardown procedure, where
	 * the device is still plugged.
	 */
	if (d_bdev->bb_removed) {
		spdk_bdev_close(d_bdev->bb_desc);
		d_bdev->bb_desc = NULL;
	}
}

static void
teardown_bio_bdev(void *arg)
{
	struct bio_bdev		*d_bdev = arg;
	struct bio_blobstore	*bbs = d_bdev->bb_blobstore;
	int			 rc;

	if (!is_server_started()) {
		D_INFO("Skip device teardown on server start/shutdown\n");
		return;
	}

	switch (bbs->bb_state) {
	case BIO_BS_STATE_NORMAL:
	case BIO_BS_STATE_SETUP:
		rc = bio_bs_state_set(bbs, BIO_BS_STATE_TEARDOWN);
		D_ASSERT(rc == 0);
		break;
	case BIO_BS_STATE_OUT:
		D_ASSERT(init_thread() != NULL);
		spdk_thread_send_msg(init_thread(), bio_release_bdev, bbs->bb_dev);
		/* fallthrough */
	case BIO_BS_STATE_FAULTY:
	case BIO_BS_STATE_TEARDOWN:
		D_DEBUG(DB_MGMT, "Device "DF_UUID"(%s) is already in "
			"%s state\n", DP_UUID(d_bdev->bb_uuid),
			d_bdev->bb_name, bio_state_enum_to_str(bbs->bb_state));
		break;
	default:
		D_ERROR("Invalid BS state %d\n", bbs->bb_state);
		break;
	}
}

void
bio_bdev_event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev,
		  void *event_ctx)
{
	struct bio_bdev		*d_bdev = event_ctx;
	struct bio_blobstore	*bbs;

	if (d_bdev == NULL || type != SPDK_BDEV_EVENT_REMOVE)
		return;

	D_DEBUG(DB_MGMT, "Got SPDK event(%d) for dev %s\n", type,
		spdk_bdev_get_name(bdev));

	if (!is_server_started()) {
		D_INFO("Skip device remove cb on server start/shutdown\n");
		return;
	}

	D_ASSERT(d_bdev->bb_desc != NULL);
	d_bdev->bb_removed = 1;

	ras_notify_eventf(RAS_DEVICE_UNPLUGGED, RAS_TYPE_INFO, RAS_SEV_NOTICE, NULL, NULL, NULL,
			  NULL, NULL, NULL, NULL, NULL, NULL, "Device: " DF_UUID " unplugged",
			  DP_UUID(d_bdev->bb_uuid));

	/* The bio_bdev is still under construction */
	if (d_list_empty(&d_bdev->bb_link)) {
		D_ASSERT(d_bdev->bb_blobstore == NULL);
		D_DEBUG(DB_MGMT, "bio_bdev for "DF_UUID"(%s) is still "
			"under construction\n", DP_UUID(d_bdev->bb_uuid),
			d_bdev->bb_name);
		return;
	}

	bbs = d_bdev->bb_blobstore;
	/* A new device isn't used by DAOS yet */
	if (bbs == NULL && !d_bdev->bb_replacing) {
		D_DEBUG(DB_MGMT, "Removed device "DF_UUID"(%s)\n",
			DP_UUID(d_bdev->bb_uuid), d_bdev->bb_name);

		d_list_del_init(&d_bdev->bb_link);
		destroy_bio_bdev(d_bdev);
		return;
	}

	if (bbs != NULL)
		spdk_thread_send_msg(owner_thread(bbs), teardown_bio_bdev,
				     d_bdev);
}

void
replace_bio_bdev(struct bio_bdev *old_dev, struct bio_bdev *new_dev)
{
	D_ASSERT(old_dev->bb_blobstore != NULL);

	new_dev->bb_blobstore = old_dev->bb_blobstore;
	new_dev->bb_blobstore->bb_dev = new_dev;
	new_dev->bb_roles = old_dev->bb_roles;
	old_dev->bb_blobstore = NULL;

	new_dev->bb_tgt_cnt = old_dev->bb_tgt_cnt;
	old_dev->bb_tgt_cnt = 0;

	if (old_dev->bb_removed) {
		d_list_del_init(&old_dev->bb_link);
		destroy_bio_bdev(old_dev);
	} else {
		old_dev->bb_faulty = 1;
	}
}

int
bdev_name2roles(const char *name)
{
	const char	*dst = strrchr(name, '_');
	char		*ptr_parse_end = NULL;
	unsigned	 int value;

	if (dst == NULL)
		return -DER_NONEXIST;

	dst++;
	value = strtoul(dst, &ptr_parse_end, 0);
	if (ptr_parse_end && *ptr_parse_end != 'n' && *ptr_parse_end != '\0') {
		D_ERROR("invalid numeric value: %s (name %s)\n", dst, name);
		return -DER_INVAL;
	}

	if (value & (~NVME_ROLE_ALL))
		return -DER_INVAL;

	D_INFO("bdev name:%s, bdev role:%u\n", name, value);
	return value;
}

/*
 * Create bio_bdev from SPDK bdev. It checks if the bdev has existing
 * blobstore, if it doesn't have, it'll create one automatically.
 *
 * This function is only called by 'Init' xstream on server start or
 * a device is hot plugged, so it has to do self poll since the poll
 * xstream for this device hasn't been established yet.
 */
static int
create_bio_bdev(struct bio_xs_context *ctxt, const char *bdev_name, unsigned int roles,
		struct bio_bdev **dev_out)
{
	struct bio_bdev			*d_bdev, *old_dev;
	struct spdk_blob_store		*bs = NULL;
	struct spdk_bs_type		 bstype;
	struct spdk_bdev		*bdev;
	uuid_t				 bs_uuid;
	int				 rc;
	bool				 new_bs = false;

	/*
	 * SPDK guarantees uniqueness of bdev name. When a device is hot
	 * removed then plugged back to same slot, a new bdev with different
	 * name will be generated.
	 */
	d_bdev = lookup_dev_by_name(bdev_name);
	if (d_bdev != NULL) {
		D_ERROR("Device %s is already created\n", bdev_name);
		return -DER_EXIST;
	}

	D_ALLOC_PTR(d_bdev);
	if (d_bdev == NULL) {
		return -DER_NOMEM;
	}

	D_INIT_LIST_HEAD(&d_bdev->bb_link);

	d_bdev->bb_roles = roles;
	D_STRNDUP(d_bdev->bb_name, bdev_name, strlen(bdev_name));
	if (d_bdev->bb_name == NULL) {
		D_GOTO(error, rc = -DER_NOMEM);
	}

	bdev = spdk_bdev_get_by_name(d_bdev->bb_name);
	D_ASSERT(bdev != NULL);
	d_bdev->bb_unmap_supported = spdk_bdev_io_type_supported(bdev, SPDK_BDEV_IO_TYPE_UNMAP);

	/*
	 * Hold the SPDK bdev by an open descriptor, otherwise, the bdev
	 * could be deconstructed by SPDK on device hot remove.
	 */
	rc =
	    spdk_bdev_open_ext(d_bdev->bb_name, false, bio_bdev_event_cb, d_bdev, &d_bdev->bb_desc);
	if (rc != 0) {
		D_ERROR("Failed to hold bdev %s, %d\n", d_bdev->bb_name, rc);
		rc = daos_errno2der(-rc);
		goto error;
	}

	D_ASSERT(d_bdev->bb_desc != NULL);

	/* Try to load blobstore without specifying 'bstype' first */
	bs = load_blobstore(ctxt, d_bdev->bb_name, NULL, false, false,
			    NULL, NULL);
	if (bs == NULL) {
		D_DEBUG(DB_MGMT, "Creating bs for %s\n", d_bdev->bb_name);

		/* Create blobstore if it wasn't created before */
		uuid_generate(bs_uuid);
		bs = load_blobstore(ctxt, d_bdev->bb_name, &bs_uuid, true,
				    false, NULL, NULL);
		if (bs == NULL) {
			D_ERROR("Failed to create blobstore on dev: "
				""DF_UUID"\n", DP_UUID(bs_uuid));
			rc = -DER_INVAL;
			goto error;
		}
		new_bs = true;
	}

	/* Get the 'bstype' (device ID) of blobstore */
	bstype = spdk_bs_get_bstype(bs);
	memcpy(bs_uuid, bstype.bstype, sizeof(bs_uuid));
	D_DEBUG(DB_MGMT, "%s :"DF_UUID"\n",
		new_bs ? "Created new blobstore" : "Loaded blobstore",
		DP_UUID(bs_uuid));

	rc = unload_blobstore(ctxt, bs);
	if (rc != 0) {
		D_ERROR("Unable to unload blobstore\n");
		goto error;
	}

	/* Verify if the blobstore was created by DAOS */
	if (uuid_is_null(bs_uuid)) {
		D_ERROR("The bdev has old blobstore not created by DAOS!\n");
		rc = -DER_INVAL;
		goto error;
	}

	uuid_copy(d_bdev->bb_uuid, bs_uuid);
	/* Verify if any duplicated device ID */
	old_dev = lookup_dev_by_id(bs_uuid);
	if (old_dev != NULL) {
		/* If it's in server xstreams start phase, report error */
		if (!is_server_started()) {
			D_ERROR("Dup device "DF_UUID" detected!\n",
				DP_UUID(bs_uuid));
			rc = -DER_EXIST;
			goto error;
		}
		/* Old device is plugged back */
		D_INFO("Device "DF_UUID" is plugged back\n", DP_UUID(bs_uuid));

		/* A device missing at startup has no descriptor even during exclusion. */
		if (old_dev->bb_desc != NULL ||
		    (old_dev->bb_blobstore &&
		     old_dev->bb_blobstore->bb_state != BIO_BS_STATE_OUT)) {
			D_INFO("Device " DF_UUID "(%s) isn't torndown\n", DP_UUID(old_dev->bb_uuid),
			       bdev_name);
			destroy_bio_bdev(d_bdev);
		} else {
			D_ASSERT(old_dev->bb_removed);
			replace_bio_bdev(old_dev, d_bdev);
			d_list_add(&d_bdev->bb_link, &nvme_glb.bd_bdevs);
			/* Inform caller to trigger device setup */
			D_ASSERT(dev_out != NULL);
			*dev_out = d_bdev;
		}

		return 0;
	}

	D_DEBUG(DB_MGMT, "Create DAOS bdev "DF_UUID", role:%u\n",
		DP_UUID(bs_uuid), d_bdev->bb_roles);

	d_list_add_tail(&d_bdev->bb_link, &nvme_glb.bd_bdevs);

	return 0;

error:
	destroy_bio_bdev(d_bdev);
	return rc;
}

static int
init_bio_bdevs(struct bio_xs_context *ctxt)
{
	struct bio_bdev  *d_bdev;
	struct spdk_bdev *bdev;
	const char       *bdev_name;
	int rc = 0;

	D_ASSERT(!is_server_started());
	for (bdev = spdk_bdev_first(); bdev != NULL; bdev = spdk_bdev_next(bdev)) {
		if (nvme_glb.bd_bdev_class != get_bdev_type(bdev))
			continue;

		bdev_name = spdk_bdev_get_name(bdev);

		/* Apply NVMe power management settings */
		rc = bio_set_power_mgmt(ctxt, bdev_name);
		if (rc != 0 && rc != -DER_NOTSUPPORTED)
			D_WARN("Failed to set power management for device %s: " DF_RC "\n",
			       bdev_name, DP_RC(rc));

		rc = bdev_name2roles(bdev_name);
		if (rc < 0) {
			D_ERROR("Failed to get role from bdev name '%s', "DF_RC"\n", bdev_name,
				DP_RC(rc));
			return rc;
		}

		rc = create_bio_bdev(ctxt, bdev_name, rc, NULL);
		if (rc)
			return rc;
	}

	for (bdev = spdk_bdev_first(); bdev != NULL; bdev = spdk_bdev_next(bdev)) {
		if (nvme_glb.bd_bdev_class != get_bdev_type(bdev))
			continue;

		d_bdev = lookup_dev_by_name(spdk_bdev_get_name(bdev));
		if (d_bdev == NULL) {
			D_ERROR("Device %s doesn't exist\n", spdk_bdev_get_name(bdev));
			return -DER_EXIST;
		}

		D_DEBUG(DB_MGMT, "Device " DF_UUID " LED reset on init\n",
			DP_UUID(d_bdev->bb_uuid));

		/* Clear any pre-existing LED state */
		rc = bio_led_manage(ctxt, NULL, d_bdev->bb_uuid,
				    (unsigned int)CTL__LED_ACTION__RESET, NULL, 0);
		if (rc != 0) {
			DL_ERROR(rc, "Reset LED on device:" DF_UUID " failed",
				 DP_UUID(d_bdev->bb_uuid));
			return rc;
		}
	}

	return 0;
}

static void
put_bio_blobstore(struct bio_xs_blobstore *bxb, struct bio_xs_context *ctxt)
{
	struct bio_blobstore	*bbs = bxb->bxb_blobstore;
	struct spdk_blob_store	*bs = NULL;
	struct bio_io_context	*ioc, *tmp;
	int			i, xs_cnt_max = BIO_XS_CNT_MAX;

	d_list_for_each_entry_safe(ioc, tmp, &bxb->bxb_io_ctxts, bic_link) {
		d_list_del_init(&ioc->bic_link);
		if (ioc->bic_blob != NULL)
			D_WARN("Pool isn't closed. tgt:%d\n", ctxt->bxc_tgt_id);
	}

	ABT_mutex_lock(bbs->bb_mutex);
	/* Unload the blobstore in the same xstream where it was loaded. */
	if (is_bbs_owner(ctxt, bbs) && bbs->bb_bs != NULL) {
		if (!bbs->bb_unloading)
			bs = bbs->bb_bs;
		bbs->bb_bs = NULL;
	}

	for (i = 0; i < xs_cnt_max; i++) {
		if (bbs->bb_xs_ctxts[i] == ctxt) {
			bbs->bb_xs_ctxts[i] = NULL;
			break;
		}
	}
	D_ASSERT(i < xs_cnt_max);

	D_ASSERT(bbs->bb_ref > 0);
	bbs->bb_ref--;

	/* Wait for other xstreams to put_bio_blobstore() first */
	if (bs != NULL && bbs->bb_ref)
		ABT_cond_wait(bbs->bb_barrier, bbs->bb_mutex);
	else if (bbs->bb_ref == 0)
		ABT_cond_broadcast(bbs->bb_barrier);

	ABT_mutex_unlock(bbs->bb_mutex);

	if (bs != NULL) {
		D_ASSERT(bbs->bb_holdings == 0);
		unload_blobstore(ctxt, bs);
	}
}

static void
fini_bio_bdevs(struct bio_xs_context *ctxt)
{
	struct bio_bdev *d_bdev, *tmp;

	d_list_for_each_entry_safe(d_bdev, tmp, &nvme_glb.bd_bdevs, bb_link) {
		d_list_del_init(&d_bdev->bb_link);
		destroy_bio_bdev(d_bdev);
	}
}

static struct bio_blobstore *
alloc_bio_blobstore(struct bio_xs_context *ctxt, struct bio_bdev *d_bdev)
{
	struct bio_blobstore	*bb;
	int			 rc, xs_cnt_max = BIO_XS_CNT_MAX;

	D_ASSERT(ctxt != NULL);
	D_ALLOC_PTR(bb);
	if (bb == NULL)
		return NULL;

	D_ALLOC_ARRAY(bb->bb_xs_ctxts, xs_cnt_max);
	if (bb->bb_xs_ctxts == NULL)
		goto out_bb;

	rc = ABT_mutex_create(&bb->bb_mutex);
	if (rc != ABT_SUCCESS)
		goto out_ctxts;

	rc = ABT_cond_create(&bb->bb_barrier);
	if (rc != ABT_SUCCESS)
		goto out_mutex;

	bb->bb_ref = 0;
	bb->bb_owner_xs = ctxt;
	bb->bb_dev = d_bdev;
	return bb;

out_mutex:
	ABT_mutex_free(&bb->bb_mutex);
out_ctxts:
	D_FREE(bb->bb_xs_ctxts);
out_bb:
	D_FREE(bb);
	return NULL;
}

static struct bio_blobstore *
get_bio_blobstore(struct bio_blobstore *bb, struct bio_xs_context *ctxt)
{
	int	i, xs_cnt_max = BIO_XS_CNT_MAX;

	ABT_mutex_lock(bb->bb_mutex);

	for (i = 0; i < xs_cnt_max; i++) {
		if (bb->bb_xs_ctxts[i] == ctxt) {
			D_ERROR("Dup xstream context!\n");
			ABT_mutex_unlock(bb->bb_mutex);
			return NULL;
		} else if (bb->bb_xs_ctxts[i] == NULL) {
			bb->bb_xs_ctxts[i] = ctxt;
			bb->bb_ref++;
			break;
		}
	}

	ABT_mutex_unlock(bb->bb_mutex);

	if (i == xs_cnt_max) {
		D_ERROR("Too many xstreams per device!\n");
		return NULL;
	}
	return bb;
}

static inline bool
is_role_match(unsigned int roles, unsigned int req_role)
{
	if (roles == 0)
		return NVME_ROLE_DATA & req_role;

	return roles & req_role;
}

bool
bio_nvme_configured(enum smd_dev_type type)
{
	if (nvme_glb.bd_nvme_conf == NULL)
		return false;

	if (type >= SMD_DEV_TYPE_MAX)
		return true;

	return is_role_match(nvme_glb.bd_nvme_roles, smd_dev_type2role(type));
}

static struct bio_bdev *
choose_device(int tgt_id, enum smd_dev_type st)
{
	struct bio_bdev		*d_bdev;
	struct bio_bdev		*chosen_bdev = NULL;
	int			 lowest_tgt_cnt = 1 << 30, rc;
	struct smd_dev_info	*dev_info = NULL;

	/*
	 * Traverse the list and return the device with the least amount of
	 * mapped targets.
	 */
	d_list_for_each_entry(d_bdev, &nvme_glb.bd_bdevs, bb_link) {
		if (d_bdev->bb_removed)
			continue;
		/* Find the initial target count per device */
		if (!d_bdev->bb_tgt_cnt_init) {
			rc = smd_dev_get_by_id(d_bdev->bb_uuid, &dev_info);
			if (rc == 0) {
				D_ASSERT(dev_info != NULL && dev_info->sdi_tgt_cnt != 0);
				d_bdev->bb_tgt_cnt = dev_info->sdi_tgt_cnt;
				smd_dev_free_info(dev_info);
			} else if (rc == -DER_NONEXIST) {
				/* Device isn't in SMD, not used by DAOS yet */
				d_bdev->bb_tgt_cnt = 0;
			} else {
				D_ERROR("Unable to get dev info for "DF_UUID"\n",
					DP_UUID(d_bdev->bb_uuid));
				return NULL;
			}
			d_bdev->bb_tgt_cnt_init = 1;
		}
		/* Choose the least used one */
		if (is_role_match(d_bdev->bb_roles, smd_dev_type2role(st)) &&
		    d_bdev->bb_tgt_cnt < lowest_tgt_cnt) {
			lowest_tgt_cnt = d_bdev->bb_tgt_cnt;
			chosen_bdev = d_bdev;
		}
	}

	return chosen_bdev;
}

struct bio_xs_blobstore *
alloc_xs_blobstore(void)
{
	struct bio_xs_blobstore *bxb;

	D_ALLOC_PTR(bxb);
	if (bxb == NULL)
		return NULL;

	D_INIT_LIST_HEAD(&bxb->bxb_pending_ios);
	D_INIT_LIST_HEAD(&bxb->bxb_io_ctxts);

	return bxb;
}

static int
assign_roles(struct bio_bdev *d_bdev, unsigned int tgt_id)
{
	enum smd_dev_type	st, failed_st;
	struct bio_dev_info    *b_info;
	bool			assigned = false;
	int			rc;

	b_info = alloc_dev_info(d_bdev->bb_uuid, d_bdev, NULL);
	if (b_info == NULL) {
		D_ERROR("Failed to alloc bio_dev_info.");
		return -DER_NOMEM;
	}

	for (st = SMD_DEV_TYPE_DATA; st < SMD_DEV_TYPE_MAX; st++) {
		if (!is_role_match(d_bdev->bb_roles, smd_dev_type2role(st)))
			continue;

		rc = smd_dev_add_tgt(d_bdev->bb_uuid, tgt_id, st, b_info->bdi_ctrlr);
		if (rc) {
			D_ERROR("Failed to map dev "DF_UUID" type:%u to tgt %d. "DF_RC"\n",
				DP_UUID(d_bdev->bb_uuid), st, tgt_id, DP_RC(rc));
			failed_st = st;
			goto error;
		}
		assigned = true;
		/*
		 * Now a device will be assigned to SYS_TGT_ID for RDB
		 * (the mapping will be recorded in target table), but we should not
		 * treat the SYS_TGT mapping equally with other VOS targets mappings.
		 *
		 * Let's take an example, if there is a config having 4 meta SSDs and 3 targets,
		 * how should we assign SSDs?
		 *
		 * 1. Assign 3 SSDs to 3 VOS targets and sys target (sys target share SSD with
		 * one of VOS target), leave one SSD unused, or;
		 * 2. Assign 1 SSD to sys target, assign the other 3 SSDs to VOS targets
		 *
		 * We use the 1st policy to assign SSDs and @bb_tgt_cnt won't be increased for
		 * sys tgt id.
		 *
		 */
		if (tgt_id != BIO_SYS_TGT_ID)
			d_bdev->bb_tgt_cnt++;

		D_DEBUG(DB_MGMT, "Successfully mapped dev "DF_UUID"/%d/%u to tgt %d role %u\n",
			DP_UUID(d_bdev->bb_uuid), d_bdev->bb_tgt_cnt, d_bdev->bb_roles,
			tgt_id, smd_dev_type2role(st));

		if (!bio_nvme_configured(SMD_DEV_TYPE_META))
			break;
	}

	bio_free_dev_info(b_info);

	return assigned ? 0 : -DER_INVAL;
error:
	bio_free_dev_info(b_info);
	for (st = SMD_DEV_TYPE_DATA; st < failed_st; st++) {
		if (!is_role_match(d_bdev->bb_roles, smd_dev_type2role(st)))
			continue;
		/* TODO Error cleanup by smd_dev_del_tgt() */
	}
	return rc;
}

/*
 * Count the devices which aren't known to SMD, i.e. aren't assigned to any target, and return the
 * first one in @first.
 */
static int
count_unassigned_bdevs(struct bio_bdev **first)
{
	struct bio_bdev     *d_bdev;
	struct smd_dev_info *dev_info = NULL;
	int                  rc, cnt = 0;

	*first = NULL;
	d_list_for_each_entry(d_bdev, &nvme_glb.bd_bdevs, bb_link) {
		rc = smd_dev_get_by_id(d_bdev->bb_uuid, &dev_info);
		if (rc == 0) {
			smd_dev_free_info(dev_info);
			continue;
		}
		/* Other failures are logged by SMD and don't prove the device is unassigned */
		if (rc != -DER_NONEXIST)
			continue;

		if (*first == NULL)
			*first = d_bdev;
		cnt++;
	}

	return cnt;
}

/*
 * Unassigned devices (see count_unassigned_bdevs()) showing up while the assigned device @dev_info
 * is missing from the bdev list means the SSD was most likely replaced and the SMD entry is stale.
 * Raise the RAS event in that case. The replacement can only be named when there is a single
 * unassigned device, otherwise report how many there are. This is only a guess: any unassigned
 * SSD (e.g. an idle one) matches, even if the assigned SSD was merely unplugged.
 */
static void
notify_smd_stale(struct smd_dev_info *dev_info, int tgt_id, enum smd_dev_type st)
{
	struct bio_bdev *new_bdev;
	int              cnt = count_unassigned_bdevs(&new_bdev);

	if (cnt == 0)
		return;

	if (cnt > 1) {
		ras_notify_eventf(RAS_DEVICE_SMD_STALE, RAS_TYPE_INFO, RAS_SEV_ERROR, NULL, NULL,
				  NULL, NULL, NULL, NULL, NULL, NULL, NULL,
				  "SMD stale: dev " DF_UUIDF
				  " (tgt:%d type:%d), %d unassigned devices present",
				  DP_UUID(dev_info->sdi_id), tgt_id, st, cnt);
		return;
	}

	ras_notify_eventf(RAS_DEVICE_SMD_STALE, RAS_TYPE_INFO, RAS_SEV_ERROR, NULL, NULL, NULL,
			  NULL, NULL, NULL, NULL, NULL, NULL,
			  "SMD stale: dev " DF_UUIDF " (tgt:%d type:%d) replaced by " DF_UUIDF,
			  DP_UUID(dev_info->sdi_id), tgt_id, st, DP_UUID(new_bdev->bb_uuid));
}

/* Recreate the same in-memory device that would remain after an online removal. All
 * xstreams assigned to this UUID must share its blobstore for subsequent replacement.
 */
static int
restore_missing_bdev(struct smd_dev_info *info, int tgt_id, struct bio_bdev **out)
{
	struct bio_bdev *dev;
	int              i, rc;

	/* The system xstream cannot run without its RDB storage. */
	for (i = 0; i < info->sdi_tgt_cnt; i++) {
		if (info->sdi_tgts[i] == BIO_SYS_TGT_ID) {
			D_ERROR("Missing device " DF_UUID " hosts the system target\n",
				DP_UUID(info->sdi_id));
			return -DER_NONEXIST;
		}
	}

	D_ALLOC_PTR(dev);
	if (dev == NULL)
		return -DER_NOMEM;

	rc =
	    smd_dev_prepare_missing(info, tgt_id, nvme_glb.bd_start_on_missing_dev, &dev->bb_roles);
	if (rc) {
		DL_ERROR(rc, "Cannot start with missing %s device " DF_UUID,
			 smd_dev_stat2str(info->sdi_state), DP_UUID(info->sdi_id));
		D_FREE(dev);
		return rc;
	}
	if (info->sdi_state == SMD_DEV_NORMAL)
		ras_notify_eventf(RAS_DEVICE_SET_FAULTY, RAS_TYPE_INFO, RAS_SEV_NOTICE, NULL, NULL,
				  NULL, NULL, NULL, NULL, NULL, NULL, NULL,
				  "Device: " DF_UUID " missing at startup, marked FAULTY",
				  DP_UUID(info->sdi_id));

	if (!bio_nvme_configured(SMD_DEV_TYPE_META))
		dev->bb_roles = 0;
	uuid_copy(dev->bb_uuid, info->sdi_id);
	dev->bb_removed      = 1;
	dev->bb_tgt_cnt      = info->sdi_tgt_cnt;
	dev->bb_tgt_cnt_init = 1;
	d_list_add_tail(&dev->bb_link, &nvme_glb.bd_bdevs);
	*out = dev;
	return 0;
}

static int
assign_xs_bdev(struct bio_xs_context *ctxt, int tgt_id, enum smd_dev_type st, struct bio_bdev **out,
	       unsigned int *dev_state)
{
	struct bio_bdev		*d_bdev;
	struct smd_dev_info	*dev_info = NULL;
	int			 rc;

	*dev_state = SMD_DEV_NORMAL;
	rc = smd_dev_get_by_tgt(tgt_id, st, &dev_info);
	if (rc == -DER_NONEXIST) {
		d_bdev = choose_device(tgt_id, st);
		if (d_bdev == NULL) {
			D_ERROR("Failed to choose bdev for tgt:%u type:%u\n", tgt_id, st);
			return -DER_NONEXIST;
		}

		rc = assign_roles(d_bdev, tgt_id);
		if (rc) {
			D_ERROR("Failed to assign roles. "DF_RC"\n", DP_RC(rc));
			return rc;
		}

		*out = d_bdev;
		return 0;
	} else if (rc) {
		D_ERROR("Failed to get device info for tgt:%u type:%u, "DF_RC"\n",
			tgt_id, st, DP_RC(rc));
		return rc;
	}

	D_ASSERT(dev_info != NULL);
	*dev_state = dev_info->sdi_state;
	/* A replacement and an unplugged SSD are indistinguishable. Never assign a new
	 * device over an existing mapping without an explicit replacement request.
	 */
	d_bdev = lookup_dev_by_id(dev_info->sdi_id);
	if (d_bdev == NULL) {
		ras_notify_eventf(RAS_DEVICE_UNPLUGGED, RAS_TYPE_INFO, RAS_SEV_ERROR, NULL, NULL,
				  NULL, NULL, NULL, NULL, NULL, NULL, NULL,
				  "Device: " DF_UUID " "
				  "[model:%s, serial:%s] for target:%d type:%d is unplugged",
				  DP_UUID(dev_info->sdi_id), dev_info->sdi_model,
				  dev_info->sdi_serial, tgt_id, st);
		notify_smd_stale(dev_info, tgt_id, st);
		if (ctxt->bxc_self_polling)
			rc = -DER_NONEXIST;
		else
			rc = restore_missing_bdev(dev_info, tgt_id, &d_bdev);
		if (rc == 0)
			*dev_state = SMD_DEV_FAULTY;
	}
	smd_dev_free_info(dev_info);

	*out = d_bdev;
	return rc;
}

static int
init_xs_blobstore_ctxt(struct bio_xs_context *ctxt, int tgt_id, enum smd_dev_type st)
{
	struct bio_bdev		*d_bdev;
	struct bio_blobstore	*bbs;
	struct spdk_blob_store	*bs;
	struct bio_xs_blobstore	*bxb;
	unsigned int		 dev_state;
	int			 rc;

	D_ASSERT(ctxt->bxc_xs_blobstores[st] == NULL);

	ctxt->bxc_xs_blobstores[st] = alloc_xs_blobstore();
	if (ctxt->bxc_xs_blobstores[st] == NULL) {
		D_ERROR("Failed to allocate memory for xs blobstore\n");
		return -DER_NOMEM;
	}

	rc = assign_xs_bdev(ctxt, tgt_id, st, &d_bdev, &dev_state);
	if (rc)
		return rc;

	D_ASSERT(d_bdev->bb_name != NULL || d_bdev->bb_removed);
	/*
	 * If no bbs (BIO blobstore) is attached to the device, attach one and
	 * set current xstream as bbs owner.
	 */
	if (d_bdev->bb_blobstore == NULL) {
		d_bdev->bb_blobstore = alloc_bio_blobstore(ctxt, d_bdev);
		if (d_bdev->bb_blobstore == NULL)
			return -DER_NOMEM;
	}

	bxb = ctxt->bxc_xs_blobstores[st];
	/* Hold bbs refcount for current xstream */
	bxb->bxb_blobstore = get_bio_blobstore(d_bdev->bb_blobstore, ctxt);
	if (bxb->bxb_blobstore == NULL)
		return -DER_NOMEM;

	bbs = bxb->bxb_blobstore;

	/*
	 * bbs owner xstream is responsible to initialize monitoring context
	 * and open SPDK blobstore.
	 */
	if (is_bbs_owner(ctxt, bbs)) {
		/* Initialize BS state according to SMD state */
		if (dev_state == SMD_DEV_NORMAL) {
			bbs->bb_state = BIO_BS_STATE_NORMAL;
		} else if (dev_state == SMD_DEV_FAULTY) {
			bbs->bb_state = BIO_BS_STATE_OUT;
		} else {
			D_ERROR("Invalid SMD state:%d\n", dev_state);
			return -DER_INVAL;
		}

		/* Initialize health monitor */
		rc = bio_init_health_monitoring(bbs, d_bdev->bb_name);
		if (rc != 0) {
			D_ERROR("BIO health monitor init failed. "DF_RC"\n",
				DP_RC(rc));
			return rc;
		}

		if (bbs->bb_state == BIO_BS_STATE_OUT) {
			/* Run the usual exclusion reaction once all xstreams have started. */
			if (d_bdev->bb_removed)
				bbs->bb_state = BIO_BS_STATE_FAULTY;
			return 0;
		}

		/* Load blobstore with bstype specified for sanity check */
		bs = load_blobstore(ctxt, d_bdev->bb_name, &d_bdev->bb_uuid,
				    false, false, NULL, NULL);
		if (bs == NULL)
			return -DER_INVAL;
		bbs->bb_bs = bs;

		D_DEBUG(DB_MGMT, "Loaded bs, tgt_id:%d, xs:%p dev:%s\n",
			tgt_id, ctxt, d_bdev->bb_name);
	}

	if (bbs->bb_state != BIO_BS_STATE_NORMAL)
		return 0;

	/* Open IO channel for current xstream */
	bs = bbs->bb_bs;
	D_ASSERT(bs != NULL);
	D_ASSERT(bxb->bxb_io_channel == NULL);
	bxb->bxb_io_channel = spdk_bs_alloc_io_channel(bs);
	if (bxb->bxb_io_channel == NULL) {
		D_ERROR("Failed to create io channel\n");
		return -DER_NOMEM;
	}

	return 0;
}

/*
 * Finalize per-xstream NVMe context and SPDK env.
 *
 * \param[IN] ctxt	Per-xstream NVMe context
 *
 * \returns		N/A
 */
void
bio_xsctxt_free(struct bio_xs_context *ctxt)
{
	int			 rc = 0;
	enum smd_dev_type	 st;
	struct bio_xs_blobstore	*bxb;

	/* NVMe context setup was skipped */
	if (ctxt == NULL)
		return;

	for (st = SMD_DEV_TYPE_DATA; st < SMD_DEV_TYPE_MAX; st++) {
		bxb = ctxt->bxc_xs_blobstores[st];
		if (bxb == NULL)
			continue;

		if (bxb->bxb_io_channel != NULL) {
			spdk_bs_free_io_channel(bxb->bxb_io_channel);
			bxb->bxb_io_channel = NULL;
		}

		ctxt->bxc_xs_blobstores[st] = NULL;

		if (bxb->bxb_blobstore != NULL) {
			put_bio_blobstore(bxb, ctxt);

			if (is_bbs_owner(ctxt, bxb->bxb_blobstore))
				bio_fini_health_monitoring(ctxt, bxb->bxb_blobstore);

			bxb->bxb_blobstore = NULL;
		}
		D_FREE(bxb);
	}

	ABT_mutex_lock(nvme_glb.bd_mutex);
	if (nvme_glb.bd_xstream_cnt > 0)
		nvme_glb.bd_xstream_cnt--;

	if (nvme_glb.bd_init_thread != NULL) {
		if (is_init_xstream(ctxt)) {
			struct common_cp_arg	cp_arg;

			/* Close SPDK JSON-RPC server if it has been enabled. */
			if (nvme_glb.bd_enable_rpc_srv)
				spdk_rpc_finish();

			/*
			 * The xstream initialized SPDK env will have to
			 * wait for all other xstreams finalized first.
			 */
			if (nvme_glb.bd_xstream_cnt != 0) {
				D_DEBUG(DB_MGMT, "Init xs waits\n");
				ABT_cond_wait(nvme_glb.bd_barrier,
					      nvme_glb.bd_mutex);
			}

			fini_bio_bdevs(ctxt);

			common_prep_arg(&cp_arg);
			D_DEBUG(DB_MGMT, "Finalizing SPDK subsystems\n");
			spdk_subsystem_fini(common_fini_cb, &cp_arg);
			/*
			 * spdk_subsystem_fini() won't run to completion if
			 * any bdev is held by open blobs, set a timeout as
			 * temporary workaround.
			 */
			rc = xs_poll_completion(ctxt, &cp_arg.cca_inflights,
						bio_spdk_subsys_timeout);
			DL_CDEBUG(rc == 0, DB_MGMT, DLOG_ERR, rc, "SPDK subsystems finalized");
			if (rc != 0)
				ctxt->bxc_skip_draining = 1;

			nvme_glb.bd_init_thread = NULL;
			nvme_glb.bd_init_xs     = NULL;

		} else if (nvme_glb.bd_xstream_cnt == 0) {
			ABT_cond_broadcast(nvme_glb.bd_barrier);
		}
	}

	ABT_mutex_unlock(nvme_glb.bd_mutex);

	if (ctxt->bxc_thread != NULL) {
		D_DEBUG(DB_MGMT, "Finalizing SPDK thread, tgt_id:%d, skip_draining:%u",
			ctxt->bxc_tgt_id, ctxt->bxc_skip_draining);

		/*
		 * Don't drain events if we are asked to skip this (usually
		 * due to an earlier error).
		 */
		while (!ctxt->bxc_skip_draining && !spdk_thread_is_idle(ctxt->bxc_thread))
			spdk_thread_poll(ctxt->bxc_thread, 0, 0);

		D_DEBUG(DB_MGMT, "SPDK thread finalized, tgt_id:%d",
			ctxt->bxc_tgt_id);

		spdk_thread_exit(ctxt->bxc_thread);
		while (!ctxt->bxc_skip_draining && !spdk_thread_is_exited(ctxt->bxc_thread))
			spdk_thread_poll(ctxt->bxc_thread, 0, 0);
		spdk_thread_destroy(ctxt->bxc_thread);
		ctxt->bxc_thread = NULL;
	}

	if (ctxt->bxc_dma_buf != NULL) {
		dma_buffer_destroy(ctxt->bxc_dma_buf);
		ctxt->bxc_dma_buf = NULL;
	}

	D_FREE(ctxt);
}

static void
load_runtime_config_cb(int rc, void *arg)
{
	struct subsystem_init_arg *init_arg = arg;

	if (rc) {
		subsys_init_cb(rc, arg);
		return;
	}

	spdk_subsystem_load_config(init_arg->json_data, init_arg->json_data_size, subsys_init_cb,
				   init_arg, true);
}

static void
subsystem_init_cb(int rc, void *arg)
{
	struct subsystem_init_arg *init_arg = arg;

	if (rc) {
		subsys_init_cb(rc, arg);
		return;
	}

	spdk_rpc_set_state(SPDK_RPC_RUNTIME);
	if (init_arg->attach.str) {
		/* Try every device before enabling hotplug. SMD checks the resulting UUIDs. */
		spdk_subsystem_load_config(init_arg->attach.str, init_arg->attach.str_size,
					   load_runtime_config_cb, init_arg, false);
		return;
	}
	load_runtime_config_cb(0, arg);
}

static void
load_config_cb(int rc, void *arg)
{
	if (rc) {
		subsys_init_cb(rc, arg);
		return;
	}

	/* init subsystem */
	spdk_subsystem_init(subsystem_init_cb, arg);
}

static int
bio_xsctxt_init_by_config(struct common_cp_arg *cp_arg, bool self_polling)
{
	struct subsystem_init_arg *init_arg;
	struct smd_dev_info       *info, *tmp;
	D_LIST_HEAD(devices);
	bool                       allow_missing = false;
	size_t                     json_data_size;
	int                        count, rc;

	/* Keep initial format and standalone tools strict, even with the opt-in. */
	if (!self_polling) {
		rc = smd_dev_list(&devices, &count);
		if (rc)
			return rc;
		d_list_for_each_entry_safe(info, tmp, &devices, sdi_link) {
			if (info->sdi_state == SMD_DEV_FAULTY || nvme_glb.bd_start_on_missing_dev)
				allow_missing = true;
			d_list_del(&info->sdi_link);
			smd_dev_free_info(info);
		}
	}

	D_ALLOC_PTR(init_arg);
	if (init_arg == NULL)
		return -DER_NOMEM;
	if (allow_missing) {
		rc = bio_read_restart_config(nvme_glb.bd_nvme_conf, &init_arg->json_data,
					     &json_data_size, &init_arg->attach);
		if (rc) {
			D_FREE(init_arg);
			return rc;
		}
	} else {
		init_arg->json_data =
		    spdk_posix_file_load_from_name(nvme_glb.bd_nvme_conf, &json_data_size);
		if (!init_arg->json_data) {
			D_FREE(init_arg);
			return -DER_NOMEM;
		}
	}

	/**
	 * Initially, this was called internally spdk_subsystem_load_config() -> ... ->
	 * spdk_rpc_initialize(). However, since commit
	 * https://github.com/spdk/spdk/commit/fba209c7324a11b9230533144c02e7a66bc738ea (>=v24.01)
	 * SPDK_RPC_STARTUP has become the initial value of the underlying global variable and it
	 * is no longer reset automatically. This makes no difference for applications that
	 * initialize SPDK only once during the lifetime of the process. But some BIO module
	 * consumers—such as DDB—expect to be able to initialize, finalize, and then reinitialize
	 * SPDK multiple times within the same process, for example when inspecting multiple pools
	 * sequentially. For those use cases, the RPC state must now be reset explicitly.
	 */
	spdk_rpc_set_state(SPDK_RPC_STARTUP);

	init_arg->cp_arg         = cp_arg;
	init_arg->json_data_size = (ssize_t)json_data_size;
	spdk_subsystem_load_config(init_arg->json_data, init_arg->json_data_size, load_config_cb,
				   init_arg, true);
	return 0;
}

int
bio_xsctxt_alloc(struct bio_xs_context **pctxt, int tgt_id, bool self_polling)
{
	struct bio_xs_context	*ctxt;
	struct bio_xs_blobstore	*bxb;
	struct bio_blobstore	*bbs;
	struct bio_bdev		*d_bdev;
	char			 th_name[32];
	int			 rc = 0;
	enum smd_dev_type	 st;

	D_ALLOC_PTR(ctxt);
	if (ctxt == NULL)
		return -DER_NOMEM;

	ctxt->bxc_tgt_id = tgt_id;
	ctxt->bxc_self_polling = self_polling;

	/* Skip NVMe context setup if the daos_nvme.conf isn't present */
	if (!bio_nvme_configured(SMD_DEV_TYPE_MAX)) {
		ctxt->bxc_dma_buf = dma_buffer_create(init_chk_cnt(), tgt_id);
		if (ctxt->bxc_dma_buf == NULL) {
			D_FREE(ctxt);
			*pctxt = NULL;
			return -DER_NOMEM;
		}
		*pctxt = ctxt;
		return 0;
	}

	ABT_mutex_lock(nvme_glb.bd_mutex);
	nvme_glb.bd_xstream_cnt++;

	D_INFO("Initialize NVMe context, tgt_id:%d, init_thread:%p\n",
	       tgt_id, nvme_glb.bd_init_thread);

	/*
	 * Register SPDK thread beforehand, it could be used for poll device
	 * admin commands completions and hotplugged events in following
	 * spdk_subsystem_init_from_json_config() call, it also could be used
	 * for blobstore metadata io channel in init_bio_bdevs() call.
	 */
	snprintf(th_name, sizeof(th_name), "daos_spdk_%d", tgt_id);
	ctxt->bxc_thread = spdk_thread_create((const char *)th_name, NULL);
	if (ctxt->bxc_thread == NULL) {
		D_ERROR("failed to alloc SPDK thread\n");
		rc = -DER_NOMEM;
		goto out;
	}
	spdk_set_thread(ctxt->bxc_thread);

	/*
	 * The first started xstream will scan all bdevs and create blobstores,
	 * it's a prerequisite for all per-xstream blobstore initialization.
	 */
	if (nvme_glb.bd_init_thread == NULL) {
		struct common_cp_arg cp_arg;

		D_ASSERTF(nvme_glb.bd_xstream_cnt == 1, "%d",
			  nvme_glb.bd_xstream_cnt);

		/* Initialize all registered subsystems: bdev, vmd, copy. */
		common_prep_arg(&cp_arg);
		rc = bio_xsctxt_init_by_config(&cp_arg, self_polling);
		if (rc != 0) {
			D_ERROR("failed to load nvme conf %s\n", nvme_glb.bd_nvme_conf);
			goto out;
		}

		rc = xs_poll_completion(ctxt, &cp_arg.cca_inflights, 0);
		D_ASSERT(rc == 0);
		if (cp_arg.cca_rc != 0) {
			rc = cp_arg.cca_rc;
			DL_ERROR(rc, "failed to init bdevs");
			/*
			 * We're afraid that draining the thread might never
			 * complete (DAOS-17442).
			 */
			ctxt->bxc_skip_draining = 1;
			goto out;
		}

		/* Continue poll until no more events */
		while (spdk_thread_poll(ctxt->bxc_thread, 0, 0) > 0)
			;
		D_DEBUG(DB_MGMT, "SPDK bdev initialized, tgt_id:%d", tgt_id);

		nvme_glb.bd_init_thread = ctxt->bxc_thread;
		nvme_glb.bd_init_xs     = ctxt;
		rc = init_bio_bdevs(ctxt);
		if (rc != 0) {
			D_ERROR("failed to init bio_bdevs, "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		/* After bio_bdevs are initialized, restart SPDK JSON-RPC server if required. */
		if (nvme_glb.bd_enable_rpc_srv) {
			if ((!nvme_glb.bd_rpc_srv_addr) || (strlen(nvme_glb.bd_rpc_srv_addr) == 0))
				nvme_glb.bd_rpc_srv_addr = SPDK_DEFAULT_RPC_ADDR;

			rc = spdk_rpc_initialize(nvme_glb.bd_rpc_srv_addr, NULL);
			if (rc != 0) {
				D_ERROR("failed to start SPDK JSON-RPC server at %s, "DF_RC"\n",
					nvme_glb.bd_rpc_srv_addr, DP_RC(daos_errno2der(-rc)));
				goto out;
			}

			/* Set SPDK JSON-RPC server state to receive and process RPCs */
			spdk_rpc_set_state(SPDK_RPC_RUNTIME);
			D_DEBUG(DB_MGMT, "SPDK JSON-RPC server listening at %s\n",
				nvme_glb.bd_rpc_srv_addr);
		}
	}

	d_bdev = NULL;
	/* Initialize per-xstream blobstore context */
	for (st = SMD_DEV_TYPE_DATA; st < SMD_DEV_TYPE_MAX; st++) {
		/* No Data blobstore for sys xstream */
		if (st == SMD_DEV_TYPE_DATA && tgt_id == BIO_SYS_TGT_ID)
			continue;
		/* Share the same device/blobstore used by previous type */
		if (d_bdev && is_role_match(d_bdev->bb_roles, smd_dev_type2role(st)))
			continue;
		/* No Meta/WAL blobstore if Metadata on SSD is not configured */
		if (st != SMD_DEV_TYPE_DATA && !bio_nvme_configured(SMD_DEV_TYPE_META))
			break;

		rc = init_xs_blobstore_ctxt(ctxt, tgt_id, st);
		if (rc)
			goto out;

		bxb = ctxt->bxc_xs_blobstores[st];
		D_ASSERT(bxb != NULL);
		bbs = bxb->bxb_blobstore;
		D_ASSERT(bbs != NULL);
		d_bdev = bbs->bb_dev;
		D_ASSERT(d_bdev != NULL);
	}

	/* Sys target only needs very limited DMA buffer for the WAL of RDB */
	ctxt->bxc_dma_buf = dma_buffer_create(tgt_id == BIO_SYS_TGT_ID ? 1 : init_chk_cnt(),
					      tgt_id);
	if (ctxt->bxc_dma_buf == NULL) {
		D_ERROR("failed to initialize dma buffer\n");
		rc = -DER_NOMEM;
		goto out;
	}
out:
	ABT_mutex_unlock(nvme_glb.bd_mutex);
	if (rc != 0)
		bio_xsctxt_free(ctxt);

	*pctxt = (rc != 0) ? NULL : ctxt;
	return rc;
}

int
bio_nvme_ctl(unsigned int cmd, void *arg)
{
	int	rc = 0;

	switch (cmd) {
	case BIO_CTL_NOTIFY_STARTED:
		ABT_mutex_lock(nvme_glb.bd_mutex);
		nvme_glb.bd_started = *((bool *)arg);
		ABT_mutex_unlock(nvme_glb.bd_mutex);
		break;
	default:
		D_ERROR("Invalid ctl cmd %d\n", cmd);
		rc = -DER_INVAL;
		break;
	}
	return rc;
}

static inline void
reset_media_errors(struct bio_blobstore *bbs)
{
	struct bio_dev_health *bdh       = &bbs->bb_dev_health;
	struct nvme_stats     *dev_stats = &bdh->bdh_health_state;

	bdh->bdh_io_stalled       = 0;
	dev_stats->bio_read_errs = 0;
	dev_stats->bio_write_errs = 0;
	dev_stats->bio_unmap_errs = 0;
	dev_stats->checksum_errs = 0;
	bbs->bb_faulty_done = 0;
}

void
setup_bio_bdev(void *arg)
{
	struct smd_dev_info	*dev_info;
	struct bio_bdev		*d_bdev = arg;
	struct bio_blobstore	*bbs = d_bdev->bb_blobstore;
	int			 rc;

	if (!is_server_started()) {
		D_INFO("Skip device setup on server start/shutdown\n");
		return;
	}

	D_ASSERT(bbs->bb_state == BIO_BS_STATE_OUT);

	rc = smd_dev_get_by_id(d_bdev->bb_uuid, &dev_info);
	if (rc != 0) {
		D_ERROR("Original dev "DF_UUID" not in SMD. "DF_RC"\n",
			DP_UUID(d_bdev->bb_uuid), DP_RC(rc));
		return;
	}

	if (dev_info->sdi_state == SMD_DEV_FAULTY) {
		D_INFO("Faulty dev "DF_UUID" is plugged back\n",
		       DP_UUID(d_bdev->bb_uuid));
		goto out;
	} else if (dev_info->sdi_state != SMD_DEV_NORMAL) {
		D_ERROR("Invalid dev state %d\n", dev_info->sdi_state);
		goto out;
	}

	reset_media_errors(bbs);
	rc = bio_bs_state_set(bbs, BIO_BS_STATE_SETUP);
	D_ASSERT(rc == 0);
out:
	smd_dev_free_info(dev_info);
}

/*
 * Scan the SPDK bdev list and compare it with bio_bdev list to see if any
 * device is hot plugged. This function is periodically called by the 'init'
 * xstream, be careful on using mutex or any blocking functions, that could
 * block the NVMe poll and lead to deadlock at the end.
 */
static void
scan_bio_bdevs(struct bio_xs_context *ctxt, uint64_t now)
{
	struct bio_blobstore	*bbs;
	struct bio_bdev		*d_bdev, *tmp;
	struct spdk_bdev	*bdev;
	const char		*bdev_name;
	unsigned int             roles       = 0;
	static uint64_t		 scan_period = NVME_MONITOR_PERIOD;
	int			 rc;

	if (nvme_glb.bd_scan_age + scan_period >= now)
		return;

	/* Iterate SPDK bdevs to detect hot plugged device */
	for (bdev = spdk_bdev_first(); bdev != NULL; bdev = spdk_bdev_next(bdev)) {
		if (nvme_glb.bd_bdev_class != get_bdev_type(bdev))
			continue;

		bdev_name = spdk_bdev_get_name(bdev);

		d_bdev = lookup_dev_by_name(bdev_name);
		if (d_bdev != NULL)
			continue;

		/* Print a console message */
		D_PRINT("Detected hot plugged device %s\n", bdev_name);
		ras_notify_eventf(RAS_DEVICE_PLUGGED, RAS_TYPE_INFO, RAS_SEV_NOTICE, NULL, NULL,
				  NULL, NULL, NULL, NULL, NULL, NULL, NULL,
				  "Detected hot plugged device: %s", bdev_name);

		scan_period = 0;

		/*
		 * Assign default roles based on operating mode (MD-on-SSD or PMem), roles will
		 * subsequently be updated based on "old" device on "replace".
		 */

		if (bio_nvme_configured(SMD_DEV_TYPE_META))
			roles = NVME_ROLE_DATA;

		rc = create_bio_bdev(ctxt, bdev_name, roles, &d_bdev);
		if (rc) {
			D_ERROR("Failed to init hot plugged device %s\n", bdev_name);
			break;
		}

		/*
		 * The plugged device is a new device, or teardown procedure for
		 * old bio_bdev isn't finished.
		 */
		if (d_bdev == NULL)
			continue;

		D_ASSERT(d_bdev->bb_desc != NULL);
		bbs = d_bdev->bb_blobstore;
		/* The device isn't used by DAOS yet */
		if (bbs == NULL) {
			D_INFO("New device "DF_UUID" is plugged back\n",
			       DP_UUID(d_bdev->bb_uuid));
			continue;
		}

		spdk_thread_send_msg(owner_thread(bbs), setup_bio_bdev, d_bdev);
	}

	/* Iterate bio_bdev list to trigger teardown on hot removed device */
	d_list_for_each_entry_safe(d_bdev, tmp, &nvme_glb.bd_bdevs, bb_link) {
		/* Device isn't removed */
		if (!d_bdev->bb_removed)
			continue;

		bbs = d_bdev->bb_blobstore;
		/* Device not used by DAOS */
		if (bbs == NULL && !d_bdev->bb_replacing) {
			D_DEBUG(DB_MGMT, "Removed device "DF_UUID"(%s)\n",
				DP_UUID(d_bdev->bb_uuid), d_bdev->bb_name);
			d_list_del_init(&d_bdev->bb_link);
			destroy_bio_bdev(d_bdev);
			continue;
		}

		/* Device is already torndown */
		if (d_bdev->bb_desc == NULL)
			continue;

		scan_period = 0;
		if (bbs != NULL)
			spdk_thread_send_msg(owner_thread(bbs),
					     teardown_bio_bdev, d_bdev);
	}

	if (scan_period == 0)
		scan_period = NVME_MONITOR_SHORT_PERIOD;
	else
		scan_period = NVME_MONITOR_PERIOD;

	nvme_glb.bd_scan_age = now;
}

void
bio_led_reset_on_timeout(struct bio_xs_context *ctxt, uint64_t now)
{
	struct bio_bdev         *d_bdev;
	int			 rc;

	/* Scan all devices present in bio_bdev list */
	d_list_for_each_entry(d_bdev, bio_bdev_list(), bb_link) {
		if ((d_bdev->bb_led_expiry_time != 0) && (d_bdev->bb_led_expiry_time < now)) {
			D_DEBUG(DB_MGMT, "Clearing LED QUICK_BLINK state for " DF_UUID "\n",
				DP_UUID(d_bdev->bb_uuid));

			/* LED will be reset to faulty or normal state based on SSDs bio_bdevs. */
			rc = bio_led_manage(ctxt, NULL, d_bdev->bb_uuid,
					    (unsigned int)CTL__LED_ACTION__RESET, NULL, 0);
			if (rc != 0) {
				DL_ERROR(rc, "Reset LED on device:" DF_UUID " failed",
					 DP_UUID(d_bdev->bb_uuid));
			}
		}
	}
}

/*
 * Execute the messages on msg ring, call all registered pollers.
 *
 * \param[IN] ctxt	Per-xstream NVMe context
 *
 * \returns		0: If mo work was done
 *			1: If work was done
 *			-1: If thread has exited
 */
int
bio_nvme_poll(struct bio_xs_context *ctxt)
{
	uint64_t		 now = d_timeus_secdiff(0);
	enum smd_dev_type	 st;
	int			 rc;
	struct bio_xs_blobstore	*bxb;

	/* NVMe context setup was skipped */
	if (!bio_nvme_configured(SMD_DEV_TYPE_MAX))
		return 0;

	D_ASSERT(ctxt != NULL && ctxt->bxc_thread != NULL);
	rc = spdk_thread_poll(ctxt->bxc_thread, 0, 0);

	/*
	 * To avoid complicated race handling (init xstream and starting
	 * VOS xstream concurrently access global device list & xstream
	 * context array), we just simply disable faulty device detection
	 * and hot remove/plug processing during server start/shutdown.
	 */
	if (!is_server_started())
		return 0;

	/* Monitor device health on the device owner xstream */
	for (st = SMD_DEV_TYPE_DATA; st < SMD_DEV_TYPE_MAX; st++) {
		bxb = ctxt->bxc_xs_blobstores[st];
		if (bxb && bxb->bxb_blobstore && is_bbs_owner(ctxt, bxb->bxb_blobstore))
			bio_bs_monitor(ctxt, st, now);
	}

	/* Detect new plugged device, manage LED on init xstream */
	if (is_init_xstream(ctxt)) {
		scan_bio_bdevs(ctxt, now);
		bio_led_reset_on_timeout(ctxt, now);
	}

	/* Detect stalled I/Os */
	bio_io_monitor(ctxt, now);

	return rc;
}
