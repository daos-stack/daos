/*
 * (C) Copyright 2016-2025 Intel Corporation.
 * (C) Copyright 2025 Google LLC
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * \file
 *
 * ds_pool: Target Operations
 *
 * This file contains the server API methods and the RPC handlers that are both
 * related target states.
 *
 * Data structures used here:
 *
 *                 Pool           Container
 *
 *         Global  ds_pool
 *                 ds_pool_hdl
 *
 *   Thread-local  ds_pool_child  ds_cont
 *                                ds_cont_hdl
 */

#define D_LOGFAC	DD_FAC(pool)

#include <daos_srv/pool.h>

#include <sys/stat.h>
#include <gurt/telemetry_producer.h>
#include <daos/pool_map.h>
#include <daos/rpc.h>
#include <daos/pool.h>
#include <daos/btree_class.h>
#include <daos_srv/container.h>
#include <daos_srv/daos_mgmt_srv.h>
#include <daos_srv/object.h>
#include <daos_srv/vos.h>
#include <daos_srv/rebuild.h>
#include <daos_srv/srv_csum.h>
#include "rpc.h"
#include "srv_internal.h"

/* ds_pool_child **************************************************************/

static void
stop_gc_ult(struct ds_pool_child *child)
{
	D_ASSERT(child != NULL);
	/* GC ULT is not started */
	if (child->spc_gc_req == NULL)
		return;

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: Stopping GC ULT\n",
		DP_UUID(child->spc_uuid), dss_get_module_info()->dmi_tgt_id);

	sched_req_wait(child->spc_gc_req, true);
	sched_req_put(child->spc_gc_req);
	child->spc_gc_req = NULL;
}

static void
stop_flush_ult(struct ds_pool_child *child)
{
	D_ASSERT(child != NULL);
	/* Flush ULT is not started */
	if (child->spc_flush_req == NULL)
		return;

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: Stopping Flush ULT\n",
		DP_UUID(child->spc_uuid), dss_get_module_info()->dmi_tgt_id);

	sched_req_wait(child->spc_flush_req, true);
	sched_req_put(child->spc_flush_req);
	child->spc_flush_req = NULL;
}

static struct ds_pool_child *
pool_child_lookup_noref(const uuid_t uuid)
{
	struct ds_pool_child   *child;
	struct pool_tls	       *tls = pool_tls_get();

	d_list_for_each_entry(child, &tls->dt_pool_list, spc_list) {
		if (uuid_compare(uuid, child->spc_uuid) == 0) {
			return child;
		}
	}
	return NULL;
}

struct ds_pool_child *
ds_pool_child_find(const uuid_t uuid)
{
	struct ds_pool_child	*child;

	child = pool_child_lookup_noref(uuid);
	if (child == NULL) {
		D_ERROR(DF_UUID": Pool child isn't found.\n", DP_UUID(uuid));
		return child;
	}

	child->spc_ref++;
	return child;
}

/*
 * Whether the VOS pool of \a child can be used: the child is started, and has storage. A
 * child which is looked up may still be starting, or be started without storage if its VOS
 * shard is missing: neither has a VOS pool handle.
 *
 * \return	0; -DER_AGAIN if it is not started yet; -DER_NONEXIST if it has no storage.
 */
int
ds_pool_child_usable(struct ds_pool_child *child)
{
	if (*child->spc_state != POOL_CHILD_STARTED)
		return -DER_AGAIN;
	if (child->spc_no_storage || DAOS_FAIL_CHECK(DAOS_POOL_CHILD_UNUSABLE))
		return -DER_NONEXIST;
	return 0;
}

/**
 * The generation of the storage of \a child, see ds_pool_child::spc_storage_gen. To be read
 * with a reference on the child, on its xstream.
 */
uint64_t
ds_pool_child_storage_gen(struct ds_pool_child *child)
{
	if (*child->spc_state != POOL_CHILD_STARTED || child->spc_no_storage)
		return 0;
	if (DAOS_FAIL_CHECK(DAOS_POOL_CHILD_REOPENED))
		return d_hlc_get();
	return child->spc_storage_gen;
}

struct ds_pool_child *
ds_pool_child_lookup(const uuid_t uuid)
{
	struct ds_pool_child	*child;

	child = pool_child_lookup_noref(uuid);
	if (child == NULL) {
		D_ERROR(DF_UUID": Pool child isn't found.\n", DP_UUID(uuid));
		return child;
	}

	if (*child->spc_state == POOL_CHILD_NEW || *child->spc_state == POOL_CHILD_STOPPING) {
		D_ERROR(DF_UUID": Pool child isn't ready. (%u)\n",
			DP_UUID(uuid), *child->spc_state);
		return NULL;
	}

	child->spc_ref++;
	return child;
}

void
ds_pool_child_put(struct ds_pool_child *child)
{
	D_ASSERTF(child->spc_ref > 0, "%d\n", child->spc_ref);
	child->spc_ref--;
	if (child->spc_ref == 0 && *child->spc_state == POOL_CHILD_STOPPING)
		ABT_eventual_set(child->spc_ref_eventual, (void *)&child->spc_ref,
				 sizeof(child->spc_ref));
}

static int
gc_rate_ctl(void *arg)
{
	struct ds_pool_child	*child = (struct ds_pool_child *)arg;
	struct ds_pool		*pool = child->spc_pool;
	struct sched_request	*req = child->spc_gc_req;
	uint32_t		 msecs;

	if (dss_ult_exiting(req))
		return -1;

	/* Let GC ULT run in tight mode when system is idle or under space pressure */
	if (!dss_xstream_is_busy() || sched_req_space_check(req) != SCHED_SPACE_PRESS_NONE) {
		sched_req_yield(req);
		return 0;
	}

	msecs = (pool->sp_reclaim == DAOS_RECLAIM_LAZY ||
			pool->sp_reclaim == DAOS_RECLAIM_DISABLED) ? 1000 : 50;
	sched_req_sleep(req, msecs);
	/* Let GC ULT run in slack mode when system is busy and no space pressure */
	return 1;
}

static void
gc_ult(void *arg)
{
	struct ds_pool_child	*child = (struct ds_pool_child *)arg;
	struct dss_module_info	*dmi = dss_get_module_info();
	int			 rc;

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: GC ULT started\n",
		DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);

	if (child->spc_gc_req == NULL)
		goto out;

	while (!dss_ult_exiting(child->spc_gc_req)) {
		rc = vos_gc_pool(child->spc_hdl, -1, gc_rate_ctl, (void *)child);
		if (rc < 0)
			D_ERROR(DF_UUID"[%d]: GC pool run failed. "DF_RC"\n",
				DP_UUID(child->spc_uuid), dmi->dmi_tgt_id,
				DP_RC(rc));

		if (dss_ult_exiting(child->spc_gc_req))
			break;

		/* It'll be woke up by container destroy or aggregation */
		if (rc > 0)
			sched_req_yield(child->spc_gc_req);
		else
			sched_req_sleep(child->spc_gc_req, 10UL * 1000);
	}
out:
	D_DEBUG(DB_MGMT, DF_UUID"[%d]: GC ULT stopped\n",
		DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);
}

static int
start_gc_ult(struct ds_pool_child *child)
{
	struct dss_module_info	*dmi = dss_get_module_info();
	struct sched_req_attr	 attr;

	D_ASSERT(child != NULL);
	D_ASSERT(child->spc_gc_req == NULL);

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: starting GC ULT\n",
		DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);

	sched_req_attr_init(&attr, SCHED_REQ_GC, &child->spc_uuid);
	attr.sra_flags = SCHED_REQ_FL_NO_DELAY;

	child->spc_gc_req = sched_create_ult(&attr, gc_ult, child, DSS_DEEP_STACK_SZ);
	if (child->spc_gc_req == NULL) {
		D_ERROR(DF_UUID"[%d]: Failed to create GC ULT.\n",
			DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);
		return -DER_NOMEM;
	}

	return 0;
}

static void
flush_ult(void *arg)
{
	struct ds_pool_child	*child = (struct ds_pool_child *)arg;
	struct dss_module_info	*dmi = dss_get_module_info();
	uint32_t		 sleep_ms, nr_flushed, nr_flush = 6000;
	int			 rc;

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: Flush ULT started\n",
		DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);

	D_ASSERT(child->spc_flush_req != NULL);

	while (!dss_ult_exiting(child->spc_flush_req)) {
		rc = vos_flush_pool(child->spc_hdl, nr_flush, &nr_flushed);
		if (rc < 0) {
			D_ERROR(DF_UUID"[%d]: Flush pool failed. "DF_RC"\n",
				DP_UUID(child->spc_uuid), dmi->dmi_tgt_id, DP_RC(rc));
			sleep_ms = 2000;
		} else if (rc) {	/* This pool doesn't have NVMe partition */
			sleep_ms = 60000;
		} else if (sched_req_space_check(child->spc_flush_req) == SCHED_SPACE_PRESS_NONE) {
			sleep_ms = 5000;
		} else {
			sleep_ms = (nr_flushed < nr_flush) ? 1000 : 0;
		}

		if (dss_ult_exiting(child->spc_flush_req))
			break;

		if (sleep_ms)
			sched_req_sleep(child->spc_flush_req, sleep_ms);
		else
			sched_req_yield(child->spc_flush_req);
	}

	D_DEBUG(DB_MGMT, DF_UUID"[%d]: Flush ULT stopped\n",
		DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);
}

static int
start_flush_ult(struct ds_pool_child *child)
{
	struct dss_module_info	*dmi = dss_get_module_info();
	struct sched_req_attr	 attr;

	D_ASSERT(child != NULL);
	D_ASSERT(child->spc_flush_req == NULL);

	sched_req_attr_init(&attr, SCHED_REQ_GC, &child->spc_uuid);
	attr.sra_flags = SCHED_REQ_FL_NO_DELAY;

	child->spc_flush_req = sched_create_ult(&attr, flush_ult, child, DSS_DEEP_STACK_SZ);
	if (child->spc_flush_req == NULL) {
		D_ERROR(DF_UUID"[%d]: Failed to create flush ULT.\n",
			DP_UUID(child->spc_uuid), dmi->dmi_tgt_id);
		return -DER_NOMEM;
	}

	return 0;
}

/* This query API could be called from any xstream */
uint32_t
ds_pool_child_state(uuid_t pool_uuid, uint32_t tgt_id)
{
	struct dss_module_info	*info = dss_get_module_info();
	struct ds_pool_child	*child;

	D_ASSERT(info->dmi_tgt_id < dss_tgt_nr);
	child = pool_child_lookup_noref(pool_uuid);
	if (child == NULL) {
		D_ERROR(DF_UUID": Pool child isn't found.\n", DP_UUID(pool_uuid));
		return POOL_CHILD_NEW;
	}

	D_ASSERT(child->spc_pool != NULL);
	return child->spc_pool->sp_states[info->dmi_tgt_id];
}

static void
pool_child_free(struct ds_pool_child *child)
{
	D_ASSERTF(*child->spc_state == POOL_CHILD_NEW, "state:%u", *child->spc_state);
	D_ASSERT(child->spc_ref == 0);

	/* Remove from cache */
	d_list_del_init(&child->spc_list);
	dss_module_fini_metrics(DAOS_TGT_TAG, child->spc_metrics);
	ABT_eventual_free(&child->spc_ref_eventual);
	D_FREE(child);
}

static struct ds_pool_child *
pool_child_create(uuid_t pool_uuid, struct ds_pool *pool, uint32_t pool_map_ver)
{
	struct dss_module_info	*info = dss_get_module_info();
	struct pool_tls		*tls = pool_tls_get();
	struct ds_pool_child	*child;
	int			 rc;

	D_DEBUG(DB_MGMT, DF_UUID": Create pool child\n", DP_UUID(pool_uuid));

	D_ALLOC_PTR(child);
	if (child == NULL)
		return NULL;

	/* initialize metrics on the target xstream for each module */
	rc = dss_module_init_metrics(DAOS_TGT_TAG, child->spc_metrics, pool->sp_path,
				     info->dmi_tgt_id);
	if (rc != 0) {
		D_ERROR(DF_UUID ": failed to initialize module metrics for pool"
			"." DF_RC "\n", DP_UUID(pool_uuid), DP_RC(rc));
		goto out_free;
	}

	rc = ABT_eventual_create(sizeof(child->spc_ref), &child->spc_ref_eventual);
	if (rc != ABT_SUCCESS)
		goto out_metrics;

	uuid_copy(child->spc_uuid, pool_uuid);
	child->spc_map_version = pool_map_ver;
	child->spc_pool = pool;
	D_INIT_LIST_HEAD(&child->spc_list);
	D_INIT_LIST_HEAD(&child->spc_cont_list);
	D_INIT_LIST_HEAD(&child->spc_srv_cont_hdl);

	D_ASSERT(info->dmi_tgt_id < dss_tgt_nr);
	child->spc_state = &pool->sp_states[info->dmi_tgt_id];
	*child->spc_state = POOL_CHILD_NEW;

	/* Add to cache */
	d_list_add(&child->spc_list, &tls->dt_pool_list);

	return child;

out_metrics:
	dss_module_fini_metrics(DAOS_TGT_TAG, child->spc_metrics);
out_free:
	D_FREE(child);
	return NULL;
}

/*
 * Since PMEM_PAGESIZE and PMEM_OBJ_POOL_HEAD_SIZE are not exported,
 * for safety, we will use 64k for now.
 */
#define	POOL_OBJ_HEADER_SIZE	65536

static int
pool_reset_header(const char *path)
{
	int	 rc;
	char	*buf = NULL;
	FILE	*file;
	int	 header_size = 65536;

	/* Skip MD-ON-SSD case */
	if (bio_nvme_configured(SMD_DEV_TYPE_META))
		return 0;

	file = fopen(path, "r+");
	if (file == NULL) {
		D_ERROR("failed to open %s\n", path);
		return daos_errno2der(errno);
	}

	D_ALLOC(buf, header_size);
	if (buf == NULL) {
		rc = -DER_NOMEM;
		goto out;
	}

	rc = fwrite(buf, header_size, 1, file);
	if (rc < 0)
		goto out;
	else if (rc != 1)
		rc = -DER_IO;
	else
		rc = 0;
out:
	D_FREE(buf);
	fclose(file);
	return rc;
}

static int
pool_child_recreate(struct ds_pool_child *child)
{
	struct dss_module_info	*info = dss_get_module_info();
	struct smd_pool_info	*pool_info;
	struct stat		 lstat;
	uint32_t		 vos_df_version;
	char			*path;
	int			 rc;

	vos_df_version = ds_pool_get_vos_df_version(child->spc_pool->sp_global_version);
	if (vos_df_version == 0) {
		rc = -DER_NO_PERM;
		DL_ERROR(rc, DF_UUID ": pool global version %u not supported",
			 DP_UUID(child->spc_uuid), child->spc_pool->sp_global_version);
		return rc;
	}

	rc = ds_mgmt_file(dss_storage_path, child->spc_uuid, VOS_FILE, &info->dmi_tgt_id, &path);
	if (rc != 0)
		return rc;

	rc = stat(path, &lstat);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID": Stat VOS pool file failed.", DP_UUID(child->spc_uuid));
		rc = daos_errno2der(errno);
		goto out;
	}
	if (lstat.st_size == 0) {
		D_ERROR(DF_UUID": VOS pool file isn't fallocated.", DP_UUID(child->spc_uuid));
		goto out;
	}

	rc = smd_pool_get_info(child->spc_uuid, &pool_info);
	if (rc) {
		DL_ERROR(rc, DF_UUID": Get pool info failed.", DP_UUID(child->spc_uuid));
		goto out;
	}

	/* If pool header is nonzero, pmemobj_create() will fail.
	 * Therefore, reset the header in this case.
	 */
	rc = pool_reset_header(path);
	if (rc != 0) {
		DL_ERROR(rc, DF_UUID": Reset VOS pool header failed.", DP_UUID(child->spc_uuid));
		goto pool_info;
	}

	rc = vos_pool_create(path, child->spc_uuid, 0 /* scm_sz */,
			     pool_info->spi_blob_sz[SMD_DEV_TYPE_DATA],
			     pool_info->spi_blob_sz[SMD_DEV_TYPE_META],
			     VOS_POF_FOR_RECREATE /* flags */, vos_df_version, NULL);
	if (rc)
		DL_ERROR(rc, DF_UUID": Create VOS pool failed.", DP_UUID(child->spc_uuid));

pool_info:
	smd_pool_free_info(pool_info);
out:
	D_FREE(path);
	return rc;

}

struct ds_pool_flags_arg {
	struct ds_pool *pool;
	uint32_t        disable_rebuild : 1, disable_dtx_resync : 1, immutable : 1;
};

static void
apply_pool_flags(void *arg)
{
	struct ds_pool_flags_arg *set_arg = arg;

	if (set_arg->disable_rebuild)
		set_arg->pool->sp_disable_rebuild = 1;
	if (set_arg->disable_dtx_resync)
		set_arg->pool->sp_disable_dtx_resync = 1;
	if (set_arg->immutable)
		set_arg->pool->sp_immutable = 1;
}

int
ds_pool_apply_flags(struct ds_pool_flags_arg *args)
{
	ABT_thread thread;
	int        rc;

	if (!args->disable_rebuild && !args->disable_dtx_resync && !args->immutable)
		return 0;

	rc = dss_ult_create(apply_pool_flags, args, DSS_XS_SYS, 0 /* tgt_idx */, 0 /* stack_size */,
			    &thread);
	if (rc != 0) {
		D_ERROR("failed to create apply_pool_flags ULT: " DF_RC "\n", DP_RC(rc));
		return rc;
	}
	ABT_thread_join(thread);
	ABT_thread_free(&thread);
	return 0;
}

/* For the tests, see DAOS_POOL_CHILD_RESTART: the starts of a restart are held. */
static bool pool_child_restart_hold;

static int
pool_child_start(struct ds_pool_child *child, bool recreate)
{
	struct dss_module_info	*info = dss_get_module_info();
	char			*path;
	int			 rc;
	struct ds_pool_flags_arg set_args = {0};
	uint32_t                 flags;

	D_ASSERTF(*child->spc_state == POOL_CHILD_NEW, "state:%u", *child->spc_state);
	D_ASSERT(!d_list_empty(&child->spc_list));

	*child->spc_state = POOL_CHILD_STARTING;

	/* For the tests, see DAOS_POOL_CHILD_RESTART values 5 to 7. */
	if (pool_child_restart_hold) {
		while (daos_fail_value_get() == 5 || daos_fail_value_get() == 6)
			dss_sleep(200);
		if (daos_fail_value_get() == 7) {
			daos_fail_value_set(0);
			D_INFO(DF_UUID ": the start of the pool child fails\n",
			       DP_UUID(child->spc_uuid));
			D_GOTO(out, rc = -DER_IO);
		}
	}

	if (recreate) {
		rc = pool_child_recreate(child);
		if (rc != 0)
			goto out;
	}

	rc = ds_mgmt_file(dss_storage_path, child->spc_uuid, VOS_FILE, &info->dmi_tgt_id, &path);
	if (rc != 0)
		goto out;

	D_ASSERT(child->spc_metrics[DAOS_VOS_MODULE] != NULL);

	flags = VOS_POF_EXCL | VOS_POF_EXTERNAL_FLUSH | VOS_POF_EXTERNAL_CHKPT;
	if (ds_pool_restricted(child->spc_pool, false))
		flags |= VOS_POF_FOR_CHECK;

	rc = vos_pool_open_metrics(path, child->spc_uuid, flags,
				   child->spc_metrics[DAOS_VOS_MODULE], NULL, &child->spc_hdl);

	D_FREE(path);

	if (rc != 0) {
		if (rc != -DER_NONEXIST) {
			DL_CDEBUG(rc == -DER_NVME_IO, DB_MGMT, DLOG_ERR, rc,
				  DF_UUID": Open VOS pool failed.", DP_UUID(child->spc_uuid));
			goto out;
		}

		D_WARN(DF_UUID ": Lost pool shard %u on rank %u.\n", DP_UUID(child->spc_uuid),
		       info->dmi_tgt_id, dss_self_rank());
		/*
		 * Ignore the failure to allow subsequent logic (such as DAOS check)
		 * to handle the trouble.
		 */
		child->spc_no_storage = 1;
		goto done;
	}
	/* The child may have been started without storage before. */
	child->spc_no_storage = 0;

	if (!ds_pool_skip_for_check(child->spc_pool) &&
	    vos_pool_feature_skip_start(child->spc_hdl)) {
		D_INFO(DF_UUID ": skipped to start\n", DP_UUID(child->spc_uuid));
		rc = -DER_SHUTDOWN;
		goto out_close;
	}

	set_args.pool = child->spc_pool;
	if (vos_pool_feature_immutable(child->spc_hdl))
		set_args.immutable = 1;

	/*
	 * Rebuild depends on DTX resync, if DTX resync is skipped,
	 * then rebuild also needs to be skipped.
	 */
	if (vos_pool_feature_skip_rebuild(child->spc_hdl) ||
	    vos_pool_feature_skip_dtx_resync(child->spc_hdl))
		set_args.disable_rebuild = 1;

	if (vos_pool_feature_skip_dtx_resync(child->spc_hdl))
		set_args.disable_dtx_resync = 1;

	rc = ds_pool_apply_flags(&set_args);
	if (rc != 0)
		goto out_close;

	if (!ds_pool_restricted(child->spc_pool, false)) {
		rc = start_gc_ult(child);
		if (rc != 0)
			goto out_close;

		rc = start_flush_ult(child);
		if (rc != 0)
			goto out_gc;

		rc = ds_start_scrubbing_ult(child);
		if (rc != 0)
			goto out_flush;
	}

	rc = ds_start_chkpt_ult(child);
	if (rc != 0)
		goto out_scrub;

	/* Start all containers */
	rc = ds_cont_child_start_all(child);
	if (rc)
		goto out_cont;

done:
	/* Only a start which opened the VOS pool gives a generation. */
	child->spc_storage_gen = child->spc_no_storage ? 0 : d_hlc_get();
	*child->spc_state      = POOL_CHILD_STARTED;
	return 0;

out_cont:
	ds_cont_child_stop_all(child);
	ds_stop_chkpt_ult(child);
out_scrub:
	ds_stop_scrubbing_ult(child);
out_flush:
	stop_flush_ult(child);
out_gc:
	stop_gc_ult(child);
out_close:
	if (likely(!child->spc_no_storage))
		vos_pool_close(child->spc_hdl);
out:
	*child->spc_state = POOL_CHILD_NEW;
	return rc;
}

int
ds_pool_child_start(uuid_t pool_uuid, bool recreate)
{
	struct ds_pool_child	*child;
	int			 rc;

	child = pool_child_lookup_noref(pool_uuid);
	if (child == NULL) {
		D_ERROR(DF_UUID": Pool child not found.\n", DP_UUID(pool_uuid));
		return -DER_NONEXIST;
	}

	if (*child->spc_state == POOL_CHILD_STOPPING) {
		D_ERROR(DF_UUID": Pool is in stopping.\n", DP_UUID(pool_uuid));
		return -DER_BUSY;
	} else if (*child->spc_state == POOL_CHILD_STARTING) {
		D_DEBUG(DB_MGMT, DF_UUID": Pool is already in starting.\n", DP_UUID(pool_uuid));
		return 1;
	} else if (*child->spc_state == POOL_CHILD_STARTED) {
		D_DEBUG(DB_MGMT, DF_UUID": Pool is already started.\n", DP_UUID(pool_uuid));
		return 0;
	}

	rc = pool_child_start(child, recreate);
	if (rc)
		DL_ERROR(rc, DF_UUID": Pool start failed.", DP_UUID(pool_uuid));

	return rc;
}

static int
pool_child_stop(struct ds_pool_child *child)
{
	int	*ref, rc;

	D_ASSERT(!d_list_empty(&child->spc_list));

	if (*child->spc_state == POOL_CHILD_STARTING) {
		D_ERROR(DF_UUID": Pool is in starting.\n", DP_UUID(child->spc_uuid));
		return -DER_BUSY;
	} else if (*child->spc_state == POOL_CHILD_STOPPING) {
		D_DEBUG(DB_MGMT, DF_UUID": Pool is already in stopping.\n",
			DP_UUID(child->spc_uuid));
		return 1;
	} else if (*child->spc_state == POOL_CHILD_NEW) {
		D_DEBUG(DB_MGMT, DF_UUID": Pool isn't started.\n", DP_UUID(child->spc_uuid));
		return 0;
	}

	D_DEBUG(DB_MGMT, DF_UUID ": Stopping pool child.\n", DP_UUID(child->spc_uuid));

	*child->spc_state = POOL_CHILD_STOPPING;
	/* From the first moment of the stop: nothing is of this generation anymore. */
	child->spc_storage_gen = 0;
	/*
	 * If it is started again, it is with the pool map this engine has then, which may
	 * be older than what happened to the target meanwhile, see
	 * ds_pool_child_agg_confirm().
	 */
	child->spc_open_unconfirmed = true;
	child->spc_open_seq++;

	if (unlikely(child->spc_no_storage))
		goto wait;

	/* First stop all the ULTs who might need to hold ds_pool_child (or ds_cont_child) */
	ds_cont_child_stop_all(child);
	D_ASSERT(d_list_empty(&child->spc_cont_list));
	ds_cont_srv_close(child);
	ds_stop_scrubbing_ult(child);

wait:
	/* Wait for all references dropped */
	if (child->spc_ref > 0) {
		D_DEBUG(DB_MGMT, DF_UUID": Wait on pool child refs (%d) dropping.\n",
			DP_UUID(child->spc_uuid), child->spc_ref);
		rc = ABT_eventual_wait(child->spc_ref_eventual, (void **)&ref);
		D_ASSERT(rc == ABT_SUCCESS);
		ABT_eventual_reset(child->spc_ref_eventual);
	}
	D_DEBUG(DB_MGMT, DF_UUID": Pool child refs dropped.\n", DP_UUID(child->spc_uuid));

	if (unlikely(child->spc_no_storage))
		goto done;

	/* Stop all pool child owned ULTs which doesn't hold ds_pool_child reference */
	ds_stop_chkpt_ult(child);
	D_DEBUG(DB_MGMT, DF_UUID": Checkpoint ULT stopped.\n", DP_UUID(child->spc_uuid));

	stop_gc_ult(child);
	stop_flush_ult(child);

	/* Close VOS pool at the end */
	vos_pool_close(child->spc_hdl);
	child->spc_hdl = DAOS_HDL_INVAL;

done:
	D_DEBUG(DB_MGMT, DF_UUID": Pool child stopped.\n", DP_UUID(child->spc_uuid));
	*child->spc_state = POOL_CHILD_NEW;
	return 0;
}

int
ds_pool_child_stop(uuid_t pool_uuid, bool free)
{
	struct ds_pool_child	*child;
	int			 rc;

	child = pool_child_lookup_noref(pool_uuid);
	if (child == NULL) {
		D_ERROR(DF_UUID": Pool child not found.\n", DP_UUID(pool_uuid));
		return -DER_NONEXIST;
	}

	rc = pool_child_stop(child);
	if (rc == 0 && free)
		pool_child_free(child);

	return rc;
}

/* Stop the pool child of this xstream and start it again on its VOS pool. */
static int
pool_child_restart_one(void *arg)
{
	unsigned char        *uuid  = arg;
	struct ds_pool_child *child = pool_child_lookup_noref(uuid);
	uint64_t              gen;
	int                   rc;

	if (child == NULL)
		return 0;
	gen = child->spc_storage_gen;
	rc  = ds_pool_child_stop(uuid, false);
	if (rc == 0)
		rc = ds_pool_child_start(uuid, false);
	if (rc == -DER_IO && pool_child_restart_hold) {
		D_INFO(DF_UUID ": target %d: the pool child is started a second time\n",
		       DP_UUID(uuid), dss_get_module_info()->dmi_tgt_id);
		rc = ds_pool_child_start(uuid, false);
	}
	D_INFO(DF_UUID
	       ": target %d: the pool child was stopped and started: storage generation " DF_X64
	       " then " DF_X64 ": " DF_RC "\n",
	       DP_UUID(uuid), dss_get_module_info()->dmi_tgt_id, gen, child->spc_storage_gen,
	       DP_RC(rc));
	return rc;
}

/**
 * For the tests, see DAOS_POOL_CHILD_RESTART: if the fail value is \a point, stop the pool
 * children of \a pool_uuid on this rank, which waits until nothing uses them, and start
 * them again on the VOS pools they had. With \a self only the one of this xstream.
 */
void
ds_pool_child_restart_test(uuid_t pool_uuid, uint64_t point, bool self)
{
	int rc;

	if (daos_fail_value_get() != point || !DAOS_FAIL_CHECK(DAOS_POOL_CHILD_RESTART))
		return;
	pool_child_restart_hold = point >= 5;
	if (self)
		rc = pool_child_restart_one(pool_uuid);
	else
		rc = dss_thread_collective(pool_child_restart_one, pool_uuid, 0);
	pool_child_restart_hold = false;
	DL_INFO(rc, DF_UUID ": pool children restarted at point " DF_U64, DP_UUID(pool_uuid),
		point);
}

struct pool_child_lookup_arg {
	struct ds_pool *pla_pool;
	void	       *pla_uuid;
	uint32_t	pla_map_version;
};

/*
 * Called via dss_thread_collective() to create and add the ds_pool_child object
 * for one thread. This opens the matching VOS pool.
 */
static int
pool_child_add_one(void *varg)
{
	struct pool_child_lookup_arg	*arg = varg;
	struct ds_pool_child		*child;
	int				 rc;

	child = pool_child_lookup_noref(arg->pla_uuid);
	if (child != NULL)
		return 0;

	child = pool_child_create(arg->pla_uuid, arg->pla_pool, arg->pla_map_version);
	if (child == NULL) {
		D_ERROR(DF_UUID ": Create pool child failed.\n", DP_UUID(child->spc_uuid));
		return -DER_NOMEM;
	}

	rc = pool_child_start(child, false);
	if (rc) {
		DL_CDEBUG(rc == -DER_NVME_IO, DLOG_WARN, DLOG_ERR, rc,
			  DF_UUID": Pool start failed.", DP_UUID(child->spc_uuid));
		if (rc == -DER_NVME_IO)
			rc = 0;
		pool_child_free(child);
	}

	return rc;
}

/*
 * Called via dss_thread_collective() to delete the ds_pool_child object for one
 * thread. If nobody else is referencing this object, then its VOS pool handle
 * is closed and the object itself is freed.
 */
static int
pool_child_delete_one(void *uuid)
{
	struct ds_pool_child	*child;
	int			 rc, retry_cnt = 0;

	child = pool_child_lookup_noref(uuid);
	if (child == NULL)
		return 0;
retry:
	rc = pool_child_stop(child);
	if (rc) {
		D_ASSERT(rc == 1 || rc == -DER_BUSY);
		/* Rare race case, simply retry */
		retry_cnt++;
		if (retry_cnt % 10 == 0)
			D_WARN(DF_UUID": Pool stop race (%d). retry:%d\n",
			       DP_UUID(uuid), rc, retry_cnt);
		dss_sleep(500);
		goto retry;
	}
	pool_child_free(child);

	return 0;
}

static void
pool_child_delete_all(struct ds_pool *pool)
{
	int rc;

	rc = ds_pool_thread_collective(pool->sp_uuid, 0, pool_child_delete_one, pool->sp_uuid, 0);
	if (rc == 0)
		D_INFO(DF_UUID ": deleted\n", DP_UUID(pool->sp_uuid));
	else if (rc == -DER_CANCELED)
		D_INFO(DF_UUID ": no ESs\n", DP_UUID(pool->sp_uuid));
	else
		DL_ERROR(rc, DF_UUID ": failed to delete ES pool caches", DP_UUID(pool->sp_uuid));
}

static int
pool_child_add_all(struct ds_pool *pool)
{
	struct pool_child_lookup_arg collective_arg = {
		.pla_pool		= pool,
		.pla_uuid		= pool->sp_uuid,
		.pla_map_version	= pool->sp_map_version
	};
	int rc;

	rc = ds_pool_thread_collective(pool->sp_uuid, 0, pool_child_add_one, &collective_arg,
				       DSS_ULT_DEEP_STACK);
	if (rc == 0) {
		D_INFO(DF_UUID ": added\n", DP_UUID(pool->sp_uuid));
	} else {
		DL_ERROR(rc, DF_UUID ": failed to add ES pool caches", DP_UUID(pool->sp_uuid));
		pool_child_delete_all(pool);
		return rc;
	}
	return 0;
}

/* ds_pool ********************************************************************/

static struct daos_lru_cache   *pool_cache;

static inline struct ds_pool *
pool_obj(struct daos_llink *llink)
{
	return container_of(llink, struct ds_pool, sp_entry);
}

struct ds_pool_create_arg {
	uint32_t	pca_map_version;
};

static int
pool_alloc_ref(void *key, unsigned int ksize, void *varg,
	       struct daos_llink **link)
{
	struct ds_pool_create_arg      *arg = varg;
	struct ds_pool		       *pool;
	char				group_id[DAOS_UUID_STR_SIZE];
	struct dss_module_info	       *info = dss_get_module_info();
	unsigned int			iv_ns_id;
	int				rc;
	int				rc_tmp;

	if (arg == NULL) {
		/* The caller doesn't want to create a ds_pool object. */
		rc = -DER_NONEXIST;
		goto err;
	}

	D_DEBUG(DB_MGMT, DF_UUID": creating\n", DP_UUID(key));

	D_ALLOC_PTR(pool);
	if (pool == NULL)
		D_GOTO(err, rc = -DER_NOMEM);

	D_ASSERT(dss_tgt_nr > 0);
	D_ALLOC_ARRAY(pool->sp_states, dss_tgt_nr);
	if (pool->sp_states == NULL)
		D_GOTO(err_pool, rc = -DER_NOMEM);

	rc = ABT_rwlock_create(&pool->sp_lock);
	if (rc != ABT_SUCCESS)
		D_GOTO(err_states, rc = dss_abterr2der(rc));

	rc = ABT_mutex_create(&pool->sp_mutex);
	if (rc != ABT_SUCCESS)
		D_GOTO(err_lock, rc = dss_abterr2der(rc));

	rc = ABT_cond_create(&pool->sp_fetch_hdls_cond);
	if (rc != ABT_SUCCESS)
		D_GOTO(err_mutex, rc = dss_abterr2der(rc));

	rc = ABT_rwlock_create(&pool->sp_recov_lock);
	if (rc != ABT_SUCCESS) {
		rc = dss_abterr2der(rc);
		goto err_cond;
	}

	rc = ds_pool_prep_init(pool);
	if (rc != 0)
		goto err_recov_lock;

	D_INIT_LIST_HEAD(&pool->sp_ec_ephs_list);
	uuid_copy(pool->sp_uuid, key);
	D_INIT_LIST_HEAD(&pool->sp_hdls);
	pool->sp_map_version = arg->pca_map_version;
	pool->sp_reclaim = DAOS_RECLAIM_LAZY; /* default reclaim strategy */
	pool->sp_data_thresh = DAOS_PROP_PO_DATA_THRESH_DEFAULT;
	/*
	 * Set proper default chkpt parameters to ensure the checkpoint working
	 * before the pool property being propagated.
	 */
	pool->sp_checkpoint_mode   = DAOS_PROP_PO_CHECKPOINT_MODE_DEFAULT;
	pool->sp_checkpoint_freq   = DAOS_PROP_PO_CHECKPOINT_FREQ_DEFAULT;
	pool->sp_checkpoint_thresh = DAOS_PROP_PO_CHECKPOINT_THRESH_DEFAULT;

	/** set up ds_pool metrics */
	rc = ds_pool_metrics_start(pool);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to set up ds_pool metrics: %d\n",
			DP_UUID(key), rc);
		goto err_prep;
	}

	uuid_unparse_lower(key, group_id);
	rc = crt_group_secondary_create(group_id, NULL /* primary_grp */,
					NULL /* ranks */, &pool->sp_group);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to create pool group: %d\n",
			DP_UUID(key), rc);
		goto err_metrics;
	}

	rc = ds_iv_ns_create(info->dmi_ctx, pool->sp_uuid, pool->sp_group,
			     &iv_ns_id, &pool->sp_iv_ns);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to create pool IV NS: %d\n",
			DP_UUID(key), rc);
		goto err_group;
	}

	*link = &pool->sp_entry;
	return 0;

err_group:
	rc_tmp = crt_group_secondary_destroy(pool->sp_group);
	if (rc_tmp != 0)
		D_ERROR(DF_UUID": failed to destroy pool group: "DF_RC"\n",
			DP_UUID(pool->sp_uuid), DP_RC(rc_tmp));
err_metrics:
	ds_pool_metrics_stop(pool);
err_prep:
	ds_pool_prep_fini(pool);
err_recov_lock:
	ABT_rwlock_free(&pool->sp_recov_lock);
err_cond:
	ABT_cond_free(&pool->sp_fetch_hdls_cond);
err_mutex:
	ABT_mutex_free(&pool->sp_mutex);
err_lock:
	ABT_rwlock_free(&pool->sp_lock);
err_states:
	D_FREE(pool->sp_states);
err_pool:
	D_FREE(pool);
err:
	return rc;
}

static void
pool_free_ref(struct daos_llink *llink)
{
	struct ds_pool *pool = pool_obj(llink);
	int		rc;

	D_DEBUG(DB_MGMT, DF_UUID": freeing\n", DP_UUID(pool->sp_uuid));

	D_ASSERT(d_list_empty(&pool->sp_hdls));

	ds_cont_track_eph_free(pool);

	pl_map_disconnect(pool->sp_uuid);
	if (pool->sp_map != NULL)
		pool_map_decref(pool->sp_map);

	ds_iv_ns_put(pool->sp_iv_ns);

	rc = crt_group_secondary_destroy(pool->sp_group);
	if (rc != 0)
		D_ERROR(DF_UUID": failed to destroy pool group: %d\n",
			DP_UUID(pool->sp_uuid), rc);

	/** release metrics */
	ds_pool_metrics_stop(pool);

	if (pool->sp_map_bc != NULL)
		ds_pool_put_map_bc(pool->sp_map_bc);
	ds_pool_prep_fini(pool);
	ABT_rwlock_free(&pool->sp_recov_lock);
	ABT_cond_free(&pool->sp_fetch_hdls_cond);
	ABT_mutex_free(&pool->sp_mutex);
	ABT_rwlock_free(&pool->sp_lock);
	D_FREE(pool->sp_states);
	D_FREE(pool);
}

static bool
pool_cmp_keys(const void *key, unsigned int ksize, struct daos_llink *llink)
{
	struct ds_pool *pool = pool_obj(llink);

	return uuid_compare(key, pool->sp_uuid) == 0;
}

static uint32_t
pool_rec_hash(struct daos_llink *llink)
{
	struct ds_pool *pool = pool_obj(llink);

	return d_hash_string_u32((const char *)pool->sp_uuid, sizeof(uuid_t));
}

static struct daos_llink_ops pool_cache_ops = {
	.lop_alloc_ref	= pool_alloc_ref,
	.lop_free_ref	= pool_free_ref,
	.lop_cmp_keys	= pool_cmp_keys,
	.lop_rec_hash	= pool_rec_hash,
};

int
ds_pool_cache_init(void)
{
	int rc;

	rc = daos_lru_cache_create(-1 /* bits */, D_HASH_FT_NOLOCK /* feats */,
				   &pool_cache_ops, &pool_cache);
	return rc;
}

void
ds_pool_cache_fini(void)
{
	daos_lru_cache_destroy(pool_cache);
}

int
ds_pool_lookup_internal(const uuid_t uuid, struct ds_pool **pool)
{
	struct daos_llink	*llink;
	int			 rc;

	D_ASSERT(pool != NULL);
	*pool = NULL;
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	rc = daos_lru_ref_hold(pool_cache, (void *)uuid, sizeof(uuid_t),
			       NULL /* create_args */, &llink);
	if (rc != 0)
		return rc;

	*pool = pool_obj(llink);
	return 0;
}

/**
 * If the pool can not be found due to non-existence or it is being stopped, then
 * @pool will be set to NULL and return proper failure code, otherwise return 0 and
 * set @pool.
 */
int
ds_pool_lookup(const uuid_t uuid, struct ds_pool **pool)
{
	int rc;

	rc = ds_pool_lookup_internal(uuid, pool);
	if (rc != 0)
		return rc;

	if ((*pool)->sp_stopping) {
		D_DEBUG(DB_MD, DF_UUID": is in stopping\n", DP_UUID(uuid));
		ds_pool_put(*pool);
		*pool = NULL;
		return -DER_SHUTDOWN;
	}

	return 0;
}

void
ds_pool_get(struct ds_pool *pool)
{
	D_ASSERT(pool != NULL);
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	daos_lru_ref_add(&pool->sp_entry);
}

void
ds_pool_put(struct ds_pool *pool)
{
	D_ASSERT(pool != NULL);
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	daos_lru_ref_release(pool_cache, &pool->sp_entry);
}

struct cont_srv_open_arg {
	uuid_t pool_uuid;
	uuid_t cont_hdl_uuid;
};

static inline int
cont_srv_open_one(void *vin)
{
	struct cont_srv_open_arg *arg = vin;

	return ds_cont_srv_open(arg->pool_uuid, arg->cont_hdl_uuid);
}

int
ds_pool_srv_open(uuid_t pool_uuid, uuid_t cont_hdl_uuid)
{
	struct cont_srv_open_arg arg = {0};

	D_ASSERT(!uuid_is_null(cont_hdl_uuid));
	uuid_copy(arg.pool_uuid, pool_uuid);
	uuid_copy(arg.cont_hdl_uuid, cont_hdl_uuid);

	return ds_pool_task_collective(pool_uuid,
				       PO_COMP_ST_NEW | PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT,
				       cont_srv_open_one, &arg, 0);
}

static inline bool
eph_report_exiting(struct ds_pool *pool)
{
	return pool->sp_stopping || dss_ult_exiting(pool->sp_ec_ephs_req);
}

#define EPH_REPORT_INTVL       5000 /* 5 seconds */
#define EPH_REPORT_RETRY_INTVL 2000 /* 2 seconds */

static void
eph_report_ult(void *data)
{
	struct ds_pool	*pool = data;
	int              rc, sleep_intvl;
	bool             srv_hdl_fetched = false;

	D_DEBUG(DB_MD, DF_UUID " Enter eph report.\n", DP_UUID(pool->sp_uuid));
	D_ASSERT(pool->sp_ec_ephs_req != NULL);

	if (pool->sp_stopping)
		goto out;

	/* sp_map == NULL means the IV ns is not setup yet, i.e.
	 * the pool leader does not broadcast the pool map to the
	 * current node yet, see pool_iv_pre_sync().
	 */
	ABT_mutex_lock(pool->sp_mutex);
	if (pool->sp_map == NULL) {
		D_INFO(DF_UUID ": Wait for pool map.\n", DP_UUID(pool->sp_uuid));
		ABT_cond_wait(pool->sp_fetch_hdls_cond, pool->sp_mutex);
		D_INFO(DF_UUID ": Wait for pool map done.\n", DP_UUID(pool->sp_uuid));
	}
	ABT_mutex_unlock(pool->sp_mutex);

	while (!eph_report_exiting(pool)) {
		sleep_intvl = EPH_REPORT_INTVL;

		/* Fetch pool connection handles */
		if (!pool->sp_hdl_fetched) {
			D_INFO(DF_UUID ": Fetching connection handles.\n", DP_UUID(pool->sp_uuid));
			rc = ds_pool_iv_conn_hdl_fetch(pool);
			if (rc) {
				D_INFO(DF_UUID ": Failed to fetch connection handles. " DF_RC "\n",
				       DP_UUID(pool->sp_uuid), DP_RC(rc));
				sleep_intvl = EPH_REPORT_RETRY_INTVL;
			} else {
				pool->sp_hdl_fetched = true;
			}

			if (eph_report_exiting(pool))
				break;
		}

		/* Fetch server pool/cont open handles */
		if (!srv_hdl_fetched) {
			D_INFO(DF_UUID ": Fetching srv open handles.\n", DP_UUID(pool->sp_uuid));
			rc = ds_pool_iv_srv_hdl_fetch(pool, &pool->sp_srv_pool_hdl,
						      &pool->sp_srv_cont_hdl);
			if (rc) {
				D_INFO(DF_UUID ": Failed to fetch srv open handles. " DF_RC "\n",
				       DP_UUID(pool->sp_uuid), DP_RC(rc));
				sleep_intvl = EPH_REPORT_RETRY_INTVL;
			} else if (uuid_is_null(pool->sp_srv_pool_hdl) ||
				   uuid_is_null(pool->sp_srv_cont_hdl)) {
				/* Feteched NULL server handle ?! */
				D_INFO(DF_UUID ": Got NULL handle, ph=" DF_UUID ", coh=" DF_UUID
					       "\n",
				       DP_UUID(pool->sp_uuid), DP_UUID(pool->sp_srv_pool_hdl),
				       DP_UUID(pool->sp_srv_cont_hdl));
				sleep_intvl = EPH_REPORT_RETRY_INTVL;
			} else {
				rc = ds_pool_srv_open(pool->sp_uuid, pool->sp_srv_cont_hdl);
				if (rc) {
					DL_ERROR(rc, DF_UUID ": Failed to open srv cont hdl.",
						 DP_UUID(pool->sp_uuid));
				} else {
					srv_hdl_fetched = true;
				}
			}

			if (eph_report_exiting(pool))
				break;
		}

		/* Report EC agg epoch boundary */
		rc = ds_cont_eph_report(pool);
		if (rc) {
			DL_CDEBUG(rc == -DER_CONT_NONEXIST || rc == -DER_NONEXIST, DB_MD, DLOG_ERR,
				  rc, "Failed to report EC agg epoch.");
			if (rc != -DER_CONT_NONEXIST && rc != -DER_NONEXIST)
				sleep_intvl = EPH_REPORT_RETRY_INTVL;
		}

		if (eph_report_exiting(pool))
			break;

		sched_req_sleep(pool->sp_ec_ephs_req, sleep_intvl);
	}
out:
	D_DEBUG(DB_MD, DF_UUID " Exit eph report ULT.\n", DP_UUID(pool->sp_uuid));
}

static int
start_eph_report_ult(struct ds_pool *pool)
{
	struct sched_req_attr	attr;
	uuid_t			anonym_uuid;

	D_ASSERT(pool->sp_ec_ephs_req == NULL);
	uuid_clear(anonym_uuid);
	sched_req_attr_init(&attr, SCHED_REQ_ANONYM, &anonym_uuid);
	pool->sp_ec_ephs_req = sched_create_ult(&attr, eph_report_ult, pool, DSS_DEEP_STACK_SZ);
	if (pool->sp_ec_ephs_req == NULL) {
		D_ERROR(DF_UUID ": Failed to create eph report ULT.\n", DP_UUID(pool->sp_uuid));
		return -DER_NOMEM;
	}

	return 0;
}

static void
stop_eph_report_ult(struct ds_pool *pool)
{
	if (pool->sp_ec_ephs_req == NULL)
		goto out;

	D_INFO(DF_UUID ": Stopping eph report ULT.\n", DP_UUID(pool->sp_uuid));
	ABT_mutex_lock(pool->sp_mutex);
	ABT_cond_signal(pool->sp_fetch_hdls_cond);
	ABT_mutex_unlock(pool->sp_mutex);

	sched_req_wait(pool->sp_ec_ephs_req, true);
	sched_req_put(pool->sp_ec_ephs_req);
	pool->sp_ec_ephs_req = NULL;
out:
	D_INFO(DF_UUID ": eph report ULT stopped.\n", DP_UUID(pool->sp_uuid));
}

/*
 * Start a pool. Must be called on the system xstream. Hold the ds_pool object
 * till ds_pool_stop. Only for mgmt and pool modules.
 */
int
ds_pool_start(uuid_t uuid, bool aft_chk, bool immutable)
{
	struct ds_pool			*pool;
	struct daos_llink		*llink;
	struct ds_pool_create_arg	arg = {};
	int				rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);

	/*
	 * Look up the pool without create_args (see pool_alloc_ref) to see if
	 * the pool is started already.
	 */
	rc = daos_lru_ref_hold(pool_cache, (void *)uuid, sizeof(uuid_t),
			       NULL /* create_args */, &llink);
	if (rc == 0) {
		pool = pool_obj(llink);
		if (pool->sp_stopping) {
			D_ERROR(DF_UUID": stopping isn't done yet\n",
				DP_UUID(uuid));
			rc = -DER_BUSY;
		} else if (unlikely(aft_chk)) {
			/*
			 * Someone still references the pool after CR check
			 * that blocks pool (re)start for full pool service.
			 */
			D_ERROR(DF_UUID": someone still references the pool after CR check\n",
				DP_UUID(uuid));
			rc = -DER_BUSY;
		}
		/* Already started; drop our reference. */
		daos_lru_ref_release(pool_cache, &pool->sp_entry);
		return rc;
	} else if (rc != -DER_NONEXIST) {
		D_ERROR(DF_UUID": failed to look up pool: %d\n", DP_UUID(uuid),
			rc);
		if (rc == -DER_EXIST)
			rc = -DER_BUSY;
		return rc;
	}

	/* Start it by creating the ds_pool object and hold the reference. */
	rc = daos_lru_ref_hold(pool_cache, (void *)uuid, sizeof(uuid_t), &arg,
			       &llink);
	if (rc != 0) {
		D_ERROR(DF_UUID": failed to start pool: %d\n", DP_UUID(uuid),
			rc);
		return rc;
	}

	pool = pool_obj(llink);

	if (aft_chk)
		pool->sp_cr_checked = 1;
	else
		pool->sp_cr_checked = 0;

	if (immutable)
		pool->sp_immutable = 1;
	else
		pool->sp_immutable = 0;

	rc = pool_child_add_all(pool);
	if (rc != 0)
		goto failure_pool;

	if (!ds_pool_restricted(pool, false)) {
		rc = start_eph_report_ult(pool);
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": Failed to start eph report ULT.", DP_UUID(uuid));
			D_GOTO(failure_children, rc);
		}
	}

	ds_iv_ns_start(pool->sp_iv_ns);

	/* Ignore errors, for other PS replicas may work. */
	rc = ds_pool_svc_start(uuid);
	if (rc != 0)
		DL_ERROR(rc, DF_UUID": failed to start pool service", DP_UUID(uuid));

	return 0;

failure_children:
	pool_child_delete_all(pool);
failure_pool:
	ds_pool_put(pool);
	return rc;
}

static void ds_pool_hdl_get(struct ds_pool_hdl *hdl);
static void pool_tgt_disconnect(struct ds_pool_hdl *hdl);

static void
pool_tgt_disconnect_all(struct ds_pool *pool)
{
	while (!d_list_empty(&pool->sp_hdls)) {
		struct ds_pool_hdl *hdl;

		/*
		 * The handle will not be freed before we get our reference,
		 * because ds_pool_tgt_connect, ds_pool_tgt_disconnect, and us
		 * all run on the same xstream.
		 */
		hdl = d_list_entry(pool->sp_hdls.next, struct ds_pool_hdl, sph_pool_entry);
		ds_pool_hdl_get(hdl);
		pool_tgt_disconnect(hdl);
		ds_pool_hdl_put(hdl);
	}
}

/*
 * Stop a pool. Must be called on the system xstream. Release the ds_pool
 * object reference held by ds_pool_start. Only for mgmt and pool modules.
 */
int
ds_pool_stop(uuid_t uuid)
{
	struct ds_pool *pool;
	int             rc;

	ds_pool_failed_remove(uuid);

	ds_pool_lookup_internal(uuid, &pool);
	if (pool == NULL) {
		D_INFO(DF_UUID ": not found\n", DP_UUID(uuid));
		return 0;
	}
	if (pool->sp_stopping) {
		rc = -DER_AGAIN;
		DL_INFO(rc, DF_UUID ": already stopping", DP_UUID(uuid));
		ds_pool_put(pool);
		return rc;
	}
	pool->sp_stopping = 1;
	D_INFO(DF_UUID ": stopping\n", DP_UUID(uuid));

	/* An error means the PS is stopping. Ignore it. */
	rc = ds_pool_svc_stop(uuid);
	if (rc != 0)
		DL_INFO(rc, DF_UUID": stop pool service", DP_UUID(uuid));

	pool_tgt_disconnect_all(pool);

	ds_iv_ns_stop(pool->sp_iv_ns, false);
	stop_eph_report_ult(pool);

	dtx_resync_stop(pool, true);

	ds_rebuild_abort(pool->sp_uuid, -1, -1, -1);
	ds_migrate_stop(pool, -1, -1);

	ds_pool_put(pool); /* held by ds_pool_start */

	while (!daos_lru_is_last_user(&pool->sp_entry))
		dss_sleep(1000 /* ms */);
	D_INFO(DF_UUID ": completed reference wait\n", DP_UUID(uuid));

	pool_child_delete_all(pool);

	ds_pool_put(pool);
	D_INFO(DF_UUID ": stopped\n", DP_UUID(uuid));
	return 0;
}

/* ds_pool_hdl ****************************************************************/

static struct d_hash_table *pool_hdl_hash;

static inline struct ds_pool_hdl *
pool_hdl_obj(d_list_t *rlink)
{
	return container_of(rlink, struct ds_pool_hdl, sph_entry);
}

static bool
pool_hdl_key_cmp(struct d_hash_table *htable, d_list_t *rlink,
		 const void *key, unsigned int ksize)
{
	struct ds_pool_hdl *hdl = pool_hdl_obj(rlink);

	D_ASSERTF(ksize == sizeof(uuid_t), "%u\n", ksize);
	return uuid_compare(hdl->sph_uuid, key) == 0;
}

static uint32_t
pool_hdl_key_hash(struct d_hash_table *htable, const void *key,
		  unsigned int ksize)
{
	D_ASSERTF(ksize == sizeof(uuid_t), "%u\n", ksize);
	return *((const uint32_t *)key);
}

static uint32_t
pool_hdl_rec_hash(struct d_hash_table *htable, d_list_t *link)
{
	struct ds_pool_hdl *hdl = pool_hdl_obj(link);
	uint32_t *retp = (uint32_t *)hdl->sph_uuid;

	return *retp;
}

static void
pool_hdl_rec_addref(struct d_hash_table *htable, d_list_t *rlink)
{
	pool_hdl_obj(rlink)->sph_ref++;
}

static bool
pool_hdl_rec_decref(struct d_hash_table *htable, d_list_t *rlink)
{
	struct ds_pool_hdl *hdl = pool_hdl_obj(rlink);

	D_ASSERTF(hdl->sph_ref > 0, "%d\n", hdl->sph_ref);
	hdl->sph_ref--;
	return hdl->sph_ref == 0;
}

static void
pool_hdl_rec_free(struct d_hash_table *htable, d_list_t *rlink)
{
	struct ds_pool_hdl *hdl = pool_hdl_obj(rlink);

	D_DEBUG(DB_MD, DF_UUID": freeing "DF_UUID"\n",
		DP_UUID(hdl->sph_pool->sp_uuid), DP_UUID(hdl->sph_uuid));
	D_ASSERT(d_hash_rec_unlinked(&hdl->sph_entry));
	D_ASSERT(d_list_empty(&hdl->sph_pool_entry));
	D_ASSERTF(hdl->sph_ref == 0, "%d\n", hdl->sph_ref);
	daos_iov_free(&hdl->sph_cred);
	ds_pool_put(hdl->sph_pool);
	D_FREE(hdl);
}

static d_hash_table_ops_t pool_hdl_hash_ops = {
	.hop_key_cmp	= pool_hdl_key_cmp,
	.hop_key_hash	= pool_hdl_key_hash,
	.hop_rec_hash	= pool_hdl_rec_hash,
	.hop_rec_addref	= pool_hdl_rec_addref,
	.hop_rec_decref	= pool_hdl_rec_decref,
	.hop_rec_free	= pool_hdl_rec_free
};

int
ds_pool_hdl_hash_init(void)
{
	return d_hash_table_create(0 /* feats */, 14 /* bits */, NULL /* priv */,
				   &pool_hdl_hash_ops, &pool_hdl_hash);
}

void
ds_pool_hdl_hash_fini(void)
{
	d_hash_table_destroy(pool_hdl_hash, true /* force */);
}

static int
pool_hdl_add(struct ds_pool_hdl *hdl)
{
	if (dss_srv_shutting_down())
		return -DER_CANCELED;

	return d_hash_rec_insert(pool_hdl_hash, hdl->sph_uuid,
				 sizeof(uuid_t), &hdl->sph_entry,
				 true /* exclusive */);
}

static void
pool_hdl_delete(struct ds_pool_hdl *hdl)
{
	bool deleted;

	deleted = d_hash_rec_delete(pool_hdl_hash, hdl->sph_uuid,
				    sizeof(uuid_t));
	D_ASSERT(deleted == true);
}

struct ds_pool_hdl *
ds_pool_hdl_lookup_cached(const uuid_t uuid)
{
	d_list_t *rlink;

	rlink = d_hash_rec_find(pool_hdl_hash, uuid, sizeof(uuid_t));
	if (rlink == NULL)
		return NULL;

	return pool_hdl_obj(rlink);
}

/**
 * Look up pool handle \a hdl_uuid.
 *
 * \param[in]	pool_uuid	pool UUID (may be NULL or null UUID if the
 *				caller is an older-version RPC handler, who do
 *				not have the pool UUID info)
 * \param[in]	hdl_uuid	pool handle UUID
 * \param[out]	hdl_out		pool handle
 *
 * \return	0		success
 * 		-DER_NO_HDL	handle not found
 *		-DER_TIMEDOUT	try again
 */
int
ds_pool_hdl_lookup(const uuid_t pool_uuid, const uuid_t hdl_uuid, struct ds_pool_hdl **hdl_out)
{
	*hdl_out = ds_pool_hdl_lookup_cached(hdl_uuid);
	if (*hdl_out == NULL) {
		struct ds_pool *pool;
		const int       retry_rc = -DER_TIMEDOUT;
		int             rc;

		/*
		 * Has the handle recovery completed? If not, let the caller
		 * (usually, the client) retry.
		 */
		if (pool_uuid == NULL || uuid_is_null(pool_uuid))
			return -DER_NO_HDL;
		rc = ds_pool_lookup(pool_uuid, &pool);
		if (rc == -DER_SHUTDOWN) {
			D_DEBUG(DB_MD,
				DF_UUID ": pool stopping for handle " DF_UUID ": " DF_RC "\n",
				DP_UUID(pool_uuid), DP_UUID(hdl_uuid), DP_RC(rc));
			return retry_rc;
		} else if (rc != 0) {
			D_DEBUG(DB_MD,
				DF_UUID ": pool not found for handle " DF_UUID ": " DF_RC "\n",
				DP_UUID(pool_uuid), DP_UUID(hdl_uuid), DP_RC(rc));
			return -DER_NO_HDL;
		}
		if (pool->sp_hdl_fetched)
			rc = -DER_NO_HDL;
		else
			rc = retry_rc;
		ds_pool_put(pool);
		return rc;
	}
	return 0;
}

static void
ds_pool_hdl_get(struct ds_pool_hdl *hdl)
{
	d_hash_rec_addref(pool_hdl_hash, &hdl->sph_entry);
}

void
ds_pool_hdl_put(struct ds_pool_hdl *hdl)
{
	d_hash_rec_decref(pool_hdl_hash, &hdl->sph_entry);
}

static void
aggregate_pool_space(struct daos_pool_space *agg_ps, uint64_t *agg_mem_bytes,
		     struct daos_pool_space *ps, uint64_t *mem_bytes)
{
	int	i;
	bool	first;

	D_ASSERT(agg_ps && ps);

	if (ps->ps_ntargets == 0) {
		D_DEBUG(DB_TRACE, "Skip empty space info\n");
		return;
	}

	first = (agg_ps->ps_ntargets == 0);
	agg_ps->ps_ntargets += ps->ps_ntargets;

	for (i = DAOS_MEDIA_SCM; i < DAOS_MEDIA_MAX; i++) {
		agg_ps->ps_space.s_total[i] += ps->ps_space.s_total[i];
		agg_ps->ps_space.s_free[i] += ps->ps_space.s_free[i];

		if (agg_ps->ps_free_max[i] < ps->ps_free_max[i])
			agg_ps->ps_free_max[i] = ps->ps_free_max[i];
		if (agg_ps->ps_free_min[i] > ps->ps_free_min[i] || first)
			agg_ps->ps_free_min[i] = ps->ps_free_min[i];

		agg_ps->ps_free_mean[i] = agg_ps->ps_space.s_free[i] /
					  agg_ps->ps_ntargets;
	}
	if (agg_mem_bytes != NULL) {
		D_ASSERT(mem_bytes != NULL);
		*agg_mem_bytes += *mem_bytes;
	}
}

struct pool_query_xs_arg {
	struct ds_pool		*qxa_pool;
	struct daos_pool_space	 qxa_space;
	uint64_t		 qxa_mem_bytes;
};

static void
pool_query_xs_reduce(void *agg_arg, void *xs_arg)
{
	struct pool_query_xs_arg	*a_arg = agg_arg;
	struct pool_query_xs_arg	*x_arg = xs_arg;

	if (x_arg->qxa_space.ps_ntargets == 0)
		return;

	D_ASSERT(x_arg->qxa_space.ps_ntargets == 1);
	aggregate_pool_space(&a_arg->qxa_space, &a_arg->qxa_mem_bytes, &x_arg->qxa_space,
			     &x_arg->qxa_mem_bytes);
}

static int
pool_query_xs_arg_alloc(struct dss_stream_arg_type *xs, void *agg_arg)
{
	struct pool_query_xs_arg	*x_arg, *a_arg = agg_arg;

	D_ALLOC_PTR(x_arg);
	if (x_arg == NULL)
		return -DER_NOMEM;

	xs->st_arg = x_arg;
	x_arg->qxa_pool = a_arg->qxa_pool;
	return 0;
}

static void
pool_query_xs_arg_free(struct dss_stream_arg_type *xs)
{
	D_ASSERT(xs->st_arg != NULL);
	D_FREE(xs->st_arg);
}

static int
pool_query_space(uuid_t pool_uuid, struct daos_pool_space *x_ps, uint64_t *mem_file_bytes)
{
	struct dss_module_info	*info = dss_get_module_info();
	int			 tid = info->dmi_tgt_id;
	struct ds_pool_child	*pool_child;
	vos_pool_info_t		 vos_pool_info = { 0 };
	struct vos_pool_space	*vps = &vos_pool_info.pif_space;
	int			 i, rc;

	pool_child = ds_pool_child_lookup(pool_uuid);
	if (pool_child == NULL)
		return -DER_NO_HDL;

	rc = vos_pool_query(pool_child->spc_hdl, &vos_pool_info);
	if (rc != 0) {
		D_ERROR("Failed to query pool "DF_UUID", tgt_id: %d, "
			"rc: "DF_RC"\n", DP_UUID(pool_uuid), tid,
			DP_RC(rc));
		goto out;
	}

	x_ps->ps_ntargets = 1;
	x_ps->ps_space.s_total[DAOS_MEDIA_SCM] = SCM_TOTAL(vps);
	x_ps->ps_space.s_total[DAOS_MEDIA_NVME] = NVME_TOTAL(vps);
	if (mem_file_bytes != NULL)
		*mem_file_bytes = vps->vps_mem_bytes;

	/* Exclude the sys reserved space before reporting to user */
	if (SCM_FREE(vps) > SCM_SYS(vps))
		x_ps->ps_space.s_free[DAOS_MEDIA_SCM] =
				SCM_FREE(vps) - SCM_SYS(vps);
	else
		x_ps->ps_space.s_free[DAOS_MEDIA_SCM] = 0;

	if (NVME_FREE(vps) > NVME_SYS(vps))
		x_ps->ps_space.s_free[DAOS_MEDIA_NVME] =
				NVME_FREE(vps) - NVME_SYS(vps);
	else
		x_ps->ps_space.s_free[DAOS_MEDIA_NVME] = 0;

	for (i = DAOS_MEDIA_SCM; i < DAOS_MEDIA_MAX; i++) {
		x_ps->ps_free_max[i] = x_ps->ps_space.s_free[i];
		x_ps->ps_free_min[i] = x_ps->ps_space.s_free[i];
	}
out:
	ds_pool_child_put(pool_child);
	return rc;
}

static int
pool_query_one(void *vin)
{
	struct dss_coll_stream_args	*reduce = vin;
	struct dss_stream_arg_type	*streams = reduce->csa_streams;
	struct dss_module_info		*info = dss_get_module_info();
	int				 tid = info->dmi_tgt_id;
	struct pool_query_xs_arg	*x_arg = streams[tid].st_arg;
	struct ds_pool			*pool = x_arg->qxa_pool;

	return pool_query_space(pool->sp_uuid, &x_arg->qxa_space, &x_arg->qxa_mem_bytes);
}

static int
pool_tgt_query(struct ds_pool *pool, struct daos_pool_space *ps, uint64_t *mem_file_bytes)
{
	struct dss_coll_ops		 coll_ops;
	struct dss_coll_args		 coll_args = { 0 };
	struct pool_query_xs_arg	 agg_arg = { 0 };
	int				 rc = 0;

	D_ASSERT(ps != NULL);
	memset(ps, 0, sizeof(*ps));

	/* collective operations */
	coll_ops.co_func		= pool_query_one;
	coll_ops.co_reduce		= pool_query_xs_reduce;
	coll_ops.co_reduce_arg_alloc	= pool_query_xs_arg_alloc;
	coll_ops.co_reduce_arg_free	= pool_query_xs_arg_free;

	/* packing arguments for aggregator args */
	agg_arg.qxa_pool		= pool;

	/* setting aggregator args */
	coll_args.ca_aggregator		= &agg_arg;
	coll_args.ca_func_args		= &coll_args.ca_stream_args;

	rc = ds_pool_thread_collective_reduce(pool->sp_uuid,
					PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_NEW,
					&coll_ops, &coll_args, 0);
	if (rc != 0) {
		D_ERROR("Pool query on pool "DF_UUID" failed, "DF_RC"\n",
			DP_UUID(pool->sp_uuid), DP_RC(rc));
		goto out;
	}

	*ps = agg_arg.qxa_space;
	if (mem_file_bytes != NULL)
		*mem_file_bytes = agg_arg.qxa_mem_bytes;

out:
	return rc;
}

int
ds_pool_tgt_connect(struct ds_pool *pool, struct pool_iv_conn *pic)
{
	struct ds_pool_hdl	*hdl = NULL;
	d_iov_t			cred_iov;
	int			rc;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);

	hdl = ds_pool_hdl_lookup_cached(pic->pic_hdl);
	if (hdl != NULL) {
		if (hdl->sph_sec_capas == pic->pic_capas) {
			D_DEBUG(DB_MD, DF_UUID": found compatible pool "
				"handle: hdl="DF_UUID" capas="DF_U64"\n",
				DP_UUID(pool->sp_uuid), DP_UUID(pic->pic_hdl),
				hdl->sph_sec_capas);
			rc = 0;
		} else {
			D_ERROR(DF_UUID": found conflicting pool handle: hdl="
				DF_UUID" capas="DF_U64"\n",
				DP_UUID(pool->sp_uuid), DP_UUID(pic->pic_hdl),
				hdl->sph_sec_capas);
			rc = -DER_EXIST;
		}
		ds_pool_hdl_put(hdl);
		return 0;
	}

	D_ALLOC_PTR(hdl);
	if (hdl == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	uuid_copy(hdl->sph_uuid, pic->pic_hdl);
	hdl->sph_flags = pic->pic_flags;
	hdl->sph_sec_capas = pic->pic_capas;
	hdl->sph_global_ver = pic->pic_global_ver;
	hdl->sph_obj_ver = pic->pic_obj_ver;
	ds_pool_get(pool);
	hdl->sph_pool = pool;

	cred_iov.iov_len = pic->pic_cred_size;
	cred_iov.iov_buf_len = pic->pic_cred_size;
	cred_iov.iov_buf = &pic->pic_creds[0];
	rc = daos_iov_copy(&hdl->sph_cred, &cred_iov);
	if (rc != 0) {
		ds_pool_put(pool);
		D_GOTO(out, rc);
	}

	if (pool->sp_stopping) {
		daos_iov_free(&hdl->sph_cred);
		ds_pool_put(pool);
		rc = -DER_SHUTDOWN;
		goto out;
	}

	d_list_add(&hdl->sph_pool_entry, &hdl->sph_pool->sp_hdls);

	rc = pool_hdl_add(hdl);
	if (rc != 0) {
		d_list_del_init(&hdl->sph_pool_entry);
		daos_iov_free(&hdl->sph_cred);
		ds_pool_put(pool);
		D_GOTO(out, rc);
	}

out:
	if (rc != 0)
		D_FREE(hdl);

	D_DEBUG(DB_MD, DF_UUID ": connect " DF_UUID " " DF_RC "\n", DP_UUID(pool->sp_uuid),
		DP_UUID(pic->pic_hdl), DP_RC(rc));
	return rc;
}

static void
pool_tgt_disconnect(struct ds_pool_hdl *hdl)
{
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	D_DEBUG(DB_MD, DF_UUID ": hdl=" DF_UUID "\n", DP_UUID(hdl->sph_pool->sp_uuid),
		DP_UUID(hdl->sph_uuid));
	pool_hdl_delete(hdl);
	d_list_del_init(&hdl->sph_pool_entry);
	ds_pool_iv_conn_hdl_invalidate(hdl->sph_pool, hdl->sph_uuid);
}

void
ds_pool_tgt_disconnect(uuid_t uuid)
{
	struct ds_pool_hdl *hdl;

	hdl = ds_pool_hdl_lookup_cached(uuid);
	if (hdl == NULL) {
		D_DEBUG(DB_MD, "handle "DF_UUID" does not exist\n",
			DP_UUID(uuid));
		return;
	}

	pool_tgt_disconnect(hdl);

	ds_pool_hdl_put(hdl);
}

void
ds_pool_tgt_disconnect_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_disconnect_in  *in = crt_req_get(rpc);
	struct pool_tgt_disconnect_out *out = crt_reply_get(rpc);
	uuid_t			       *hdl_uuids = in->tdi_hdls.ca_arrays;
	int				i;
	int				rc = 0;

	if (in->tdi_hdls.ca_count == 0)
		D_GOTO(out, rc = 0);

	if (in->tdi_hdls.ca_arrays == NULL)
		D_GOTO(out, rc = -DER_INVAL);

	D_DEBUG(DB_MD, DF_UUID ": handling rpc: %p hdls[0]=" DF_UUID " nhdls=" DF_U64 "\n",
		DP_UUID(in->tdi_uuid), rpc, DP_UUID(hdl_uuids), in->tdi_hdls.ca_count);

	for (i = 0; i < in->tdi_hdls.ca_count; i++)
		ds_pool_tgt_disconnect(hdl_uuids[i]);
out:
	out->tdo_rc = (rc == 0 ? 0 : 1);
	D_DEBUG(DB_MD, DF_UUID ": replying rpc: %p %d " DF_RC "\n", DP_UUID(in->tdi_uuid), rpc,
		out->tdo_rc, DP_RC(rc));
	crt_reply_send(rpc);
}

int
ds_pool_tgt_disconnect_aggregator(crt_rpc_t *source, crt_rpc_t *result,
				  void *priv)
{
	struct pool_tgt_disconnect_out *out_source = crt_reply_get(source);
	struct pool_tgt_disconnect_out *out_result = crt_reply_get(result);

	out_result->tdo_rc += out_source->tdo_rc;
	return 0;
}

/*
 * A target that fails to prepare for joining the pool must fail the whole request, otherwise the
 * PS would change it to UP together with the others. Keep the first error.
 */
int
ds_pool_recov_cont_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv)
{
	struct pool_recov_cont_out *out_source = crt_reply_get(source);
	struct pool_recov_cont_out *out_result = crt_reply_get(result);

	if (out_source->prco_ret != 0 && out_result->prco_ret == 0)
		out_result->prco_ret = out_source->prco_ret;
	return 0;
}

int
ds_pool_tgt_discard_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv)
{
	struct pool_tgt_discard_out *out_source = crt_reply_get(source);
	struct pool_tgt_discard_out *out_result = crt_reply_get(result);

	/*
	 * Any error, including -DER_BUSY, means that the discard was not started for this
	 * request on some target; the result must not depend on the order of the replies.
	 */
	if (out_source->ptdo_rc != 0 && out_result->ptdo_rc == 0)
		out_result->ptdo_rc = out_source->ptdo_rc;
	return 0;
}

static int
update_pool_group(struct ds_pool *pool, struct pool_map *map)
{
	uint32_t	version;
	d_rank_list_t	ranks;
	int		rc;

	rc = crt_group_version(pool->sp_group, &version);
	D_ASSERTF(rc == 0, "%d\n", rc);
	D_DEBUG(DB_MD, DF_UUID": %u -> %u\n", DP_UUID(pool->sp_uuid), version,
		pool_map_get_version(map));

	rc = map_ranks_init(map, DC_POOL_GROUP_MAP_STATES, &ranks);
	if (rc != 0)
		return rc;

	/* Let secondary rank == primary rank. */
	rc = crt_group_secondary_modify(pool->sp_group, &ranks, &ranks,
					CRT_GROUP_MOD_OP_REPLACE,
					pool_map_get_version(map));
	if (rc != 0) {
		if (rc == -DER_OOG)
			D_DEBUG(DB_MD, DF_UUID": SG and PG out of sync: %d\n",
				DP_UUID(pool->sp_uuid), rc);
		else
			D_ERROR(DF_UUID": failed to update group: %d\n",
				DP_UUID(pool->sp_uuid), rc);
	}

	map_ranks_fini(&ranks);
	return rc;
}

/*
 * Called via dss_collective() to update the pool map version in the
 * ds_pool_child object.
 */
static int
update_child_map(void *data)
{
	struct ds_pool		*pool = (struct ds_pool *)data;
	struct ds_pool_child	*child;

	/* The pool child could be stopped */
	child = ds_pool_child_lookup(pool->sp_uuid);
	if (child == NULL) {
		D_DEBUG(DB_MD, DF_UUID": Pool child isn't found.", DP_UUID(pool->sp_uuid));
		return 0;
	}

	ds_cont_child_reset_ec_agg_eph_all(child);
	child->spc_map_version = pool->sp_map_version;
	ds_pool_child_put(child);
	return 0;
}

static int
map_bc_create(crt_context_t ctx, struct pool_map *map, struct ds_pool_map_bc **map_bc_out)
{
	struct ds_pool_map_bc *map_bc;
	d_iov_t                map_iov;
	d_sg_list_t            map_sgl;
	int                    rc;

	D_ALLOC_PTR(map_bc);
	if (map_bc == NULL) {
		rc = -DER_NOMEM;
		goto err;
	}

	map_bc->pmc_ref = 1;

	rc = pool_buf_extract(map, &map_bc->pmc_buf);
	if (rc != 0) {
		DL_ERROR(rc, "failed to extract pool map buffer");
		goto err_map_bc;
	}

	d_iov_set(&map_iov, map_bc->pmc_buf, pool_buf_size(map_bc->pmc_buf->pb_nr));
	map_sgl.sg_nr     = 1;
	map_sgl.sg_nr_out = 0;
	map_sgl.sg_iovs   = &map_iov;

	rc = crt_bulk_create(ctx, &map_sgl, CRT_BULK_RO, &map_bc->pmc_bulk);
	if (rc != 0)
		goto err_buf;

	*map_bc_out = map_bc;
	return 0;

err_buf:
	D_FREE(map_bc->pmc_buf);
err_map_bc:
	D_FREE(map_bc);
err:
	return rc;
}

static void
map_bc_get(struct ds_pool_map_bc *map_bc)
{
	map_bc->pmc_ref++;
}

static void
map_bc_put(struct ds_pool_map_bc *map_bc)
{
	map_bc->pmc_ref--;
	if (map_bc->pmc_ref == 0) {
		crt_bulk_free(map_bc->pmc_bulk);
		D_FREE(map_bc->pmc_buf);
		D_FREE(map_bc);
	}
}

int
ds_pool_lookup_map_bc(struct ds_pool *pool, crt_context_t ctx, struct ds_pool_map_bc **map_bc_out,
		      uint32_t *map_version_out)
{
	struct ds_pool_map_bc *map_bc;
	uint32_t               map_version;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);

	/* For accessing pool->sp_map, but not really necessary. */
	ABT_rwlock_rdlock(pool->sp_lock);

	if (pool->sp_map == NULL) {
		ABT_rwlock_unlock(pool->sp_lock);
		return -DER_NONEXIST;
	}

	if (pool->sp_map_bc == NULL) {
		int rc;

		rc = map_bc_create(ctx, pool->sp_map, &pool->sp_map_bc);
		if (rc != 0) {
			ABT_rwlock_unlock(pool->sp_lock);
			return rc;
		}
	}

	map_bc_get(pool->sp_map_bc);
	map_bc      = pool->sp_map_bc;
	map_version = pool_map_get_version(pool->sp_map);

	ABT_rwlock_unlock(pool->sp_lock);

	*map_bc_out      = map_bc;
	*map_version_out = map_version;
	return 0;
}

void
ds_pool_put_map_bc(struct ds_pool_map_bc *map_bc)
{
	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	map_bc_put(map_bc);
}

int
ds_pool_tgt_map_update(struct ds_pool *pool, struct pool_buf *buf,
		       unsigned int map_version)
{
	struct pool_map *map = NULL;
	bool		map_updated = false;
	int		rc = 0;

	if (buf != NULL) {
		rc = pool_map_create(buf, map_version, &map);
		if (rc != 0) {
			D_ERROR(DF_UUID" failed to create pool map: "DF_RC"\n",
				DP_UUID(pool->sp_uuid), DP_RC(rc));
			return rc;
		}
	}

	ABT_rwlock_wrlock(pool->sp_lock);
	/* Check if the pool map needs to to update */
	if (map != NULL &&
	    (pool->sp_map == NULL ||
	     pool_map_get_version(pool->sp_map) < map_version)) {
		struct pool_map *tmp = pool->sp_map;

		D_DEBUG(DB_MD, DF_UUID ": updating pool map: version=%u->%u pointer=%p->%p\n",
			DP_UUID(pool->sp_uuid),
			pool->sp_map == NULL ? 0 : pool_map_get_version(pool->sp_map),
			pool_map_get_version(map), pool->sp_map, map);

		rc = update_pool_group(pool, map);
		if (rc != 0) {
			D_ERROR(DF_UUID": Can not update pool group: "DF_RC"\n",
				DP_UUID(pool->sp_uuid), DP_RC(rc));
			D_GOTO(out, rc);
		}

		rc = pl_map_update(pool->sp_uuid, map,
				   pool->sp_map != NULL ? false : true,
				   DEFAULT_PL_TYPE);
		if (rc != 0) {
			D_ERROR(DF_UUID": failed update pl_map: "
				""DF_RC"\n", DP_UUID(pool->sp_uuid), DP_RC(rc));
			D_GOTO(out, rc);
		}

		rc = pool_map_update_failed_cnt(map);
		if (rc != 0) {
			D_ERROR(DF_UUID": failed fail-cnt update pl_map"
				": %d\n", DP_UUID(pool->sp_uuid), rc);
			D_GOTO(out, rc);
		}

		/* Swap pool->sp_map and map. */
		pool->sp_map = map;
		map = tmp;

		/* Invalidate pool->sp_map_bc. */
		if (pool->sp_map_bc != NULL) {
			map_bc_put(pool->sp_map_bc);
			pool->sp_map_bc = NULL;
		}

		map_updated = true;
		D_INFO(DF_UUID ": updated pool map: version=%u->%u pointer=%p->%p\n",
		       DP_UUID(pool->sp_uuid), map == NULL ? 0 : pool_map_get_version(map),
		       pool_map_get_version(pool->sp_map), map, pool->sp_map);
	}

	/* Check if the pool map on each xstream needs to update */
	if (pool->sp_map_version < map_version) {
		unsigned int map_version_before = pool->sp_map_version;

		D_DEBUG(DB_MD, DF_UUID ": updating cached pool map version: %u->%u\n",
			DP_UUID(pool->sp_uuid), map_version_before, map_version);

		pool->sp_map_version = map_version;
		rc = ds_pool_task_collective(pool->sp_uuid, PO_COMP_ST_DOWN |
					     PO_COMP_ST_DOWNOUT | PO_COMP_ST_NEW,
					     update_child_map, pool, 0);
		D_ASSERT(rc == 0);

		map_updated = true;
		D_INFO(DF_UUID ": updated cached pool map version: %u->%u\n",
		       DP_UUID(pool->sp_uuid), map_version_before, map_version);
	}

	if ((map_updated || (pool->sp_map_version == map_version && pool->sp_retry_dtx_resync)) &&
	    !ds_pool_restricted(pool, false)) {
		rc = dtx_resync_start(pool, pool->sp_map_version, 0, false);
		if (rc != 0) {
			pool->sp_retry_dtx_resync = 1;
			D_ERROR("Fail to start DTX resync ULT for " DF_UUID ": version %u, rc %d\n",
				DP_UUID(pool->sp_uuid), pool->sp_map_version, rc);
		} else {
			pool->sp_retry_dtx_resync = 0;
		}
	} else {
		/* This should be a D_DEBUG eventually. */
		D_INFO(DF_UUID ": ignored pool map update: version=%u->%u cached_version=%u\n",
		       DP_UUID(pool->sp_uuid), pool_map_get_version(pool->sp_map), map_version,
		       pool->sp_map_version);
	}
out:
	ABT_rwlock_unlock(pool->sp_lock);
	if (map != NULL)
		pool_map_decref(map);
	return rc;
}

void
ds_pool_tgt_query_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_query_in	*in = crt_req_get(rpc);
	struct pool_tgt_query_out	*out = crt_reply_get(rpc);
	struct ds_pool                  *pool;
	int				 rc;

	/* Single target query */
	if (dss_get_module_info()->dmi_xs_id != 0) {
		rc =
		    pool_query_space(in->tqi_op.pi_uuid, &out->tqo_space, &out->tqo_mem_file_bytes);
		goto out;
	}

	/* Aggregate query over all targets on the node */
	rc = ds_pool_lookup(in->tqi_op.pi_uuid, &pool);
	if (rc) {
		D_ERROR("Failed to find pool "DF_UUID": %d\n",
			DP_UUID(in->tqi_op.pi_uuid), rc);
		D_GOTO(out, rc = -DER_NONEXIST);
	}

	rc = pool_tgt_query(pool, &out->tqo_space, &out->tqo_mem_file_bytes);
	if (rc != 0)
		rc = 1;	/* For query aggregator */
	ds_pool_put(pool);
out:
	out->tqo_rc = rc;
	crt_reply_send(rpc);
}

int
ds_pool_tgt_query_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv)
{
	struct pool_tgt_query_out	*out_source = crt_reply_get(source);
	struct pool_tgt_query_out	*out_result = crt_reply_get(result);

	out_result->tqo_rc += out_source->tqo_rc;
	if (out_source->tqo_rc != 0)
		return 0;

	aggregate_pool_space(&out_result->tqo_space, &out_result->tqo_mem_file_bytes,
			     &out_source->tqo_space, &out_source->tqo_mem_file_bytes);
	return 0;
}

struct update_vos_prop_arg {
	struct ds_pool *uvp_pool;
	bool            uvp_checkpoint_props_changed;
};

static int
update_vos_prop_on_targets(void *in)
{
	struct update_vos_prop_arg *arg   = in;
	struct ds_pool             *pool  = arg->uvp_pool;
	struct ds_pool_child       *child = NULL;
	uint32_t                    df_version;
	int                         ret = 0;

	child = ds_pool_child_lookup(pool->sp_uuid);
	if (child == NULL)
		return -DER_NONEXIST;	/* no child created yet? */

	if (unlikely(child->spc_no_storage))
		D_GOTO(out, ret = 0);

	ret = vos_pool_ctl(child->spc_hdl, VOS_PO_CTL_SET_DATA_THRESH, &pool->sp_data_thresh);
	if (ret)
		goto out;

	ret = vos_pool_ctl(child->spc_hdl, VOS_PO_CTL_SET_SPACE_RB, &pool->sp_space_rb);
	if (ret)
		goto out;

	/** If necessary, upgrade the vos pool format */
	df_version = ds_pool_get_vos_df_version(pool->sp_global_version);
	if (df_version == 0) {
		ret = -DER_NO_PERM;
		DL_ERROR(ret, DF_UUID ": pool global version %u no longer supported",
			 DP_UUID(pool->sp_uuid), pool->sp_global_version);
		D_GOTO(out, ret);
	}
	D_DEBUG(DB_MGMT, DF_UUID ": upgrading VOS pool durable format to %u\n",
		DP_UUID(pool->sp_uuid), df_version);
	ret = vos_pool_upgrade(child->spc_hdl, df_version);

	if (arg->uvp_checkpoint_props_changed) {
		if (child->spc_chkpt_req != NULL)
			sched_req_wakeup(child->spc_chkpt_req);
	}
	child->spc_reint_mode = pool->sp_reint_mode;
out:
	ds_pool_child_put(child);

	return ret;
}

int
ds_pool_tgt_prop_update(struct ds_pool *pool, struct pool_iv_prop *iv_prop)
{
	struct update_vos_prop_arg arg;
	uint64_t                   term = iv_prop->pip_prop_term;
	uint32_t                   seq  = iv_prop->pip_prop_seq;
	int                        ret;

	D_ASSERT(dss_get_module_info()->dmi_xs_id == 0);
	/*
	 * Properties which are older than what this engine has, e.g. of a leader of a term
	 * before, or without a generation once the engine has one, are not applied: they
	 * would take the mode and the other properties back. The same generation, resent or
	 * fetched again, is applied again. Whether the pool is enabled does not go back
	 * whatever arrives, see ds_pool_enabled_merge(). The generation is published here,
	 * before anything yields, so that an older entry which comes meanwhile is refused.
	 *
	 * \return 1: not applied, and not to be cached by the caller.
	 */
	if (ds_pool_prop_gen_old(pool->sp_prop_term, pool->sp_prop_seq, iv_prop->pip_prop_term,
				 iv_prop->pip_prop_seq)) {
		D_INFO(DF_UUID ": properties of generation " DF_U64 "/%u are not applied: the "
			       "engine has " DF_U64 "/%u\n",
		       DP_UUID(pool->sp_uuid), iv_prop->pip_prop_term, iv_prop->pip_prop_seq,
		       pool->sp_prop_term, pool->sp_prop_seq);
		return 1;
	}
	pool->sp_prop_term      = iv_prop->pip_prop_term;
	pool->sp_prop_seq       = iv_prop->pip_prop_seq;
	pool->sp_ec_cell_sz = iv_prop->pip_ec_cell_sz;
	pool->sp_global_version = iv_prop->pip_global_version;
	pool->sp_reclaim = iv_prop->pip_reclaim;
	pool->sp_redun_fac = iv_prop->pip_redun_fac;
	pool->sp_ec_pda = iv_prop->pip_ec_pda;
	pool->sp_rp_pda = iv_prop->pip_rp_pda;
	pool->sp_perf_domain = iv_prop->pip_perf_domain;
	pool->sp_space_rb = iv_prop->pip_space_rb;
	pool->sp_data_thresh = iv_prop->pip_data_thresh;
	pool->sp_self_heal      = iv_prop->pip_self_heal;
	pool->sp_incr_reint     = (iv_prop->pip_reint_mode == DAOS_REINT_MODE_INCREMENTAL);

	D_DEBUG(DB_CSUM, "Updating pool to sched: %lu\n",
		iv_prop->pip_scrub_mode);
	pool->sp_scrub_mode = iv_prop->pip_scrub_mode;
	pool->sp_scrub_freq_sec = iv_prop->pip_scrub_freq;
	pool->sp_scrub_thresh = iv_prop->pip_scrub_thresh;
	pool->sp_reint_mode = iv_prop->pip_reint_mode;
	if (pool->sp_incr_enabled == DS_POOL_ENABLED_YES &&
	    iv_prop->pip_incr_enabled != DS_POOL_ENABLED_YES)
		D_WARN(DF_UUID ": properties which do not say that the pool is enabled for the "
			       "incremental reintegration (%u): it stays enabled\n",
		       DP_UUID(pool->sp_uuid), iv_prop->pip_incr_enabled);
	pool->sp_incr_enabled =
	    ds_pool_enabled_merge(pool->sp_incr_enabled, iv_prop->pip_incr_enabled);
	pool->sp_prop_known = 1;

	arg.uvp_pool                     = pool;
	arg.uvp_checkpoint_props_changed = false;

	if (pool->sp_checkpoint_mode != iv_prop->pip_checkpoint_mode) {
		pool->sp_checkpoint_mode         = iv_prop->pip_checkpoint_mode;
		arg.uvp_checkpoint_props_changed = 1;
	}

	if (pool->sp_checkpoint_freq != iv_prop->pip_checkpoint_freq) {
		pool->sp_checkpoint_freq         = iv_prop->pip_checkpoint_freq;
		arg.uvp_checkpoint_props_changed = 1;
	}

	if (pool->sp_checkpoint_thresh != iv_prop->pip_checkpoint_thresh) {
		pool->sp_checkpoint_thresh       = iv_prop->pip_checkpoint_thresh;
		arg.uvp_checkpoint_props_changed = 1;
	}

	/*
	 * For the tests: the first properties which arrive while this is set wait here. After
	 * every field of the pool is assigned: properties of a newer generation which are
	 * applied meanwhile are not written over when these go on.
	 */
	if (DAOS_FAIL_CHECK(DAOS_POOL_PROP_HOLD) && daos_fail_value_get() == 1) {
		daos_fail_value_set(2);
		D_INFO(DF_UUID ": properties of generation " DF_U64 "/%u are held\n",
		       DP_UUID(pool->sp_uuid), iv_prop->pip_prop_term, iv_prop->pip_prop_seq);
		while (DAOS_FAIL_CHECK(DAOS_POOL_PROP_HOLD) && daos_fail_value_get() == 2)
			dss_sleep(100);
	}

	ret = ds_pool_thread_collective(pool->sp_uuid,
					PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT | PO_COMP_ST_NEW,
					update_vos_prop_on_targets, &arg, DSS_ULT_DEEP_STACK);
	if (ret != 0)
		return ret;

	ret = ds_pool_svc_upgrade_vos_pool(pool);
	if (ret != 0)
		return ret;

	/*
	 * What is above yields. If newer properties were applied meanwhile, they are what
	 * the engine has, and what the cache of the caller has or is going to have: these
	 * are not written over them.
	 */
	if (ds_pool_prop_gen_old(pool->sp_prop_term, pool->sp_prop_seq, term, seq)) {
		D_INFO(DF_UUID ": properties of generation " DF_U64 "/%u were overtaken by " DF_U64
			       "/%u while they were applied: not cached\n",
		       DP_UUID(pool->sp_uuid), term, seq, pool->sp_prop_term, pool->sp_prop_seq);
		return 1;
	}

	return 0;
}

/**
 * Query the cached pool map. If the cached version is <= in->tmi_map_version,
 * the pool map will not be transferred to the client.
 */
void
ds_pool_tgt_query_map_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_query_map_in   *in = crt_req_get(rpc);
	struct pool_tgt_query_map_out  *out = crt_reply_get(rpc);
	struct ds_pool		       *pool;
	struct ds_pool_map_bc          *bc;
	unsigned int			version;
	int				rc;

	D_DEBUG(DB_TRACE, DF_UUID ": handling rpc: %p hdl=" DF_UUID "\n",
		DP_UUID(in->tmi_op.pi_uuid), rpc, DP_UUID(in->tmi_op.pi_hdl));

	/* Validate the pool handle and get the ds_pool object. */
	if (daos_rpc_from_client(rpc)) {
		struct ds_pool_hdl *hdl;

		rc = ds_pool_hdl_lookup(in->tmi_op.pi_uuid, in->tmi_op.pi_hdl, &hdl);
		if (rc != 0) {
			D_ERROR(DF_UUID ": cannot find pool handle " DF_UUID "\n",
				DP_UUID(in->tmi_op.pi_uuid), DP_UUID(in->tmi_op.pi_hdl));
			goto out;
		}
		ds_pool_get(hdl->sph_pool);
		pool = hdl->sph_pool;
		ds_pool_hdl_put(hdl);
	} else {
		/*
		 * See the comment on validating the pool handle in
		 * ds_pool_query_handler.
		 */
		rc = ds_pool_lookup(in->tmi_op.pi_uuid, &pool);
		if (rc) {
			D_ERROR(DF_UUID": failed to look up pool: %d\n",
				DP_UUID(in->tmi_op.pi_uuid), rc);
			rc = -DER_NONEXIST;
			goto out;
		}
		rc = ds_pool_hdl_is_from_srv(pool, in->tmi_op.pi_hdl);
		if (rc < 0) {
			DL_CDEBUG(rc == -DER_NOTLEADER, DLOG_DBG, DLOG_ERR, rc,
				  DF_UUID ": failed to check server pool handle " DF_UUID,
				  DP_UUID(in->tmi_op.pi_uuid), DP_UUID(in->tmi_op.pi_hdl));
			if (rc == -DER_NOTLEADER)
				rc = -DER_AGAIN;
			goto out_pool;
		} else if (!rc) {
			D_ERROR(DF_UUID": cannot find server pool handle "DF_UUID"\n",
				DP_UUID(in->tmi_op.pi_uuid), DP_UUID(in->tmi_op.pi_hdl));
			rc = -DER_NO_HDL;
			goto out_pool;
		}
	}

	/* Inefficient; better invent some zero-copy IV APIs. */
	rc = ds_pool_lookup_map_bc(pool, rpc->cr_ctx, &bc, &version);
	if (rc == -DER_NONEXIST)
		version = 0;
	else if (rc != 0)
		goto out_pool;
	if (version <= in->tmi_map_version) {
		rc = 0;
		goto out_version;
	}

	rc = ds_pool_transfer_map_buf(bc, rpc, in->tmi_map_bulk, &out->tmo_map_buf_size);

	ds_pool_put_map_bc(bc);
out_version:
	out->tmo_op.po_map_version = version;
out_pool:
	ds_pool_put(pool);
out:
	out->tmo_op.po_rc = rc;
	D_DEBUG(DB_TRACE, DF_UUID ": replying rpc: %p " DF_RC "\n", DP_UUID(in->tmi_op.pi_uuid),
		rpc, DP_RC(out->tmo_op.po_rc));
	crt_reply_send(rpc);
}

struct tgt_discard_arg {
	uuid_t			     pool_uuid;
	/*
	 * The pool whose sp_discarding was taken for this discard, with a reference for the
	 * discard ULT: the ULT gives back the guard and publishes a result whatever happens to
	 * the pool before it runs.
	 */
	struct ds_pool              *pool;
	uint64_t		     epoch;
	/*
	 * Seconds to wait after a successful discard for the in-device NVMe
	 * garbage collection triggered by the massive unmaps to settle, with
	 * sp_discarding still held. 0 = no quiesce. Only set by the manual
	 * discard path (ds_pool_tgt_discard_manual_handler()); the
	 * reintegration path (ds_pool_tgt_discard_handler()) keeps it 0.
	 */
	uint32_t                     quiesce_sec;
	/*
	 * Reset the global stable epoch of each container before its objects are discarded.
	 * The discard keeps the object index entries: with a stable epoch left, a later
	 * incremental reintegration takes the container as complete up to that epoch, and
	 * does not pull what was discarded. Only set by the manual discard path for now.
	 */
	bool                         reset_stable;
	/* Optional, called by the discard ULT once the discard is over and published. */
	void (*done_cb)(void *arg, int rc);
	void *done_arg;
	/* Optional, see ds_pool_discard_req::dr_verify_cb. */
	int (*verify_cb)(void *arg);
	void *verify_arg;
	/* Optional, see ds_pool_discard_req::dr_gen. */
	uint64_t (*gen_cb)(void *arg, uint32_t tgt_idx);
	void *gen_arg;
	/* Optional, see ds_pool_discard_req::dr_filter. */
	bool (*filter)(void *arg, uint32_t tgt_idx, uuid_t cont);
	void                        *filter_arg;
	struct pool_target_addr_list tgt_list;
};

struct child_discard_arg {
	uint64_t                ca_epoch;
	uuid_t                  ca_po_uuid;
	uuid_t                  ca_co_uuid;
	bool                    ca_reset_stable;
	struct tgt_discard_arg *ca_tgt_arg;
};

/*
 * Whether the pool of a discard stops: its loops which try again while VOS is busy do not go
 * on then, the stop of the pool waits for them.
 */
static bool
tgt_discard_pool_stopping(struct tgt_discard_arg *arg)
{
	return arg != NULL && arg->pool != NULL && arg->pool->sp_stopping;
}

static struct tgt_discard_arg*
tgt_discard_arg_alloc(struct pool_target_addr_list *tgt_list)
{
	struct tgt_discard_arg	*arg;
	int			i;
	int			rc;

	D_ALLOC_PTR(arg);
	if (arg == NULL)
		return NULL;

	rc = pool_target_addr_list_alloc(tgt_list->pta_number, &arg->tgt_list);
	if (rc != 0) {
		D_FREE(arg);
		return NULL;
	}

	for (i = 0; i < tgt_list->pta_number; i++) {
		arg->tgt_list.pta_addrs[i].pta_rank = tgt_list->pta_addrs[i].pta_rank;
		arg->tgt_list.pta_addrs[i].pta_target = tgt_list->pta_addrs[i].pta_target;
	}

	return arg;
}

/* The discard ULT of \a arg gets its own reference of \a pool, see tgt_discard_arg::pool. */
static void
tgt_discard_arg_set_pool(struct tgt_discard_arg *arg, struct ds_pool *pool)
{
	ds_pool_get(pool);
	arg->pool = pool;
}

static void
tgt_discard_arg_free(struct tgt_discard_arg *arg)
{
	if (arg->pool != NULL)
		ds_pool_put(arg->pool);
	pool_target_addr_list_free(&arg->tgt_list);
	D_FREE(arg);
}

static int
obj_discard_cb(daos_handle_t ch, vos_iter_entry_t *ent,
	       vos_iter_type_t type, vos_iter_param_t *param,
	       void *data, unsigned *acts)
{
	struct child_discard_arg	*arg = data;
	struct d_backoff_seq		backoff_seq;
	daos_epoch_range_t		epr;
	int				rc;

	rc = d_backoff_seq_init(&backoff_seq, 0 /* nzeros */, 16 /* factor */, 8 /* next (ms) */,
				1 << 10 /* max (ms) */);
	D_ASSERTF(rc == 0, "d_backoff_seq_init: "DF_RC"\n", DP_RC(rc));

	epr.epr_hi = arg->ca_epoch;
	epr.epr_lo = 0;
	do {
		/* Inform the iterator and delete the object */
		*acts |= VOS_ITER_CB_DELETE;
		rc = vos_discard(param->ip_hdl, &ent->ie_oid, &epr, NULL, NULL);
		if (rc != -DER_BUSY && rc != -DER_INPROGRESS)
			break;
		/* Not tried again for a pool which stops: the discard fails. */
		if (tgt_discard_pool_stopping(arg->ca_tgt_arg)) {
			rc = -DER_SHUTDOWN;
			break;
		}

		D_DEBUG(DB_REBUILD, "retry by "DF_RC"/"DF_UOID"\n",
			DP_RC(rc), DP_UOID(ent->ie_oid));
		dss_sleep(d_backoff_seq_next(&backoff_seq));
	} while (1);

	d_backoff_seq_fini(&backoff_seq);

	if (rc != 0)
		D_ERROR("discard object pool/object " DF_UUID "/" DF_UOID " rc: " DF_RC "\n",
			DP_UUID(arg->ca_po_uuid), DP_UOID(ent->ie_oid), DP_RC(rc));
	return rc;
}

/** vos_iter_cb_t */
static int
cont_discard_cb(daos_handle_t ih, vos_iter_entry_t *entry,
		vos_iter_type_t type, vos_iter_param_t *iter_param,
		void *cb_arg, unsigned int *acts)
{
	struct child_discard_arg *arg = cb_arg;
	struct ds_cont_child	*cont = NULL;
	vos_iter_param_t	param = { 0 };
	struct vos_iter_anchors   anchor = {0};
	struct d_backoff_seq	backoff_seq;
	int			rc;

	D_ASSERT(type == VOS_ITER_COUUID);
	/*
	 * For INC_REINT49: the test says that the storage is of another generation than the
	 * one the discard was decided for. Nothing of it is looked at, let alone discarded:
	 * a discard which gets here did not check, or checked too late.
	 */
	D_ASSERTF(arg->ca_tgt_arg->gen_cb == NULL || !DAOS_FAIL_CHECK(DAOS_POOL_DISCARD_REOPENED),
		  DF_CONT ": discard of storage of another generation\n",
		  DP_CONT(arg->ca_po_uuid, entry->ie_couuid));
	if (uuid_compare(arg->ca_co_uuid, entry->ie_couuid) == 0) {
		D_DEBUG(DB_REBUILD, DF_UUID " already discard\n", DP_UUID(arg->ca_co_uuid));
		return 0;
	}

	if (arg->ca_tgt_arg->filter != NULL &&
	    !arg->ca_tgt_arg->filter(arg->ca_tgt_arg->filter_arg, dss_get_module_info()->dmi_tgt_id,
				     entry->ie_couuid)) {
		D_DEBUG(DB_REBUILD, DF_CONT ": kept, not discarded\n",
			DP_CONT(arg->ca_po_uuid, entry->ie_couuid));
		return 0;
	}

	rc = ds_cont_child_lookup(arg->ca_po_uuid, entry->ie_couuid, &cont);
	if (rc != DER_SUCCESS) {
		D_ERROR("Lookup container '"DF_UUIDF"' failed: "DF_RC"\n",
			DP_UUID(entry->ie_couuid), DP_RC(rc));
		return rc;
	}

	/* Stored before anything of the container is discarded, see tgt_discard_arg. */
	if (arg->ca_reset_stable) {
		rc = ds_cont_child_reset_stable_eph(cont);
		if (rc != 0) {
			DL_ERROR(rc, DF_CONT ": failed to reset the stable epoch, not discarded",
				 DP_CONT(arg->ca_po_uuid, entry->ie_couuid));
			ds_cont_child_put(cont);
			return rc;
		}
	}

	rc = d_backoff_seq_init(&backoff_seq, 0 /* nzeros */, 16 /* factor */, 8 /* next (ms) */,
				1 << 10 /* max (ms) */);
	D_ASSERTF(rc == 0, "d_backoff_seq_init: "DF_RC"\n", DP_RC(rc));

	param.ip_hdl        = cont->sc_hdl;
	param.ip_epr.epr_lo = 0;
	param.ip_epr.epr_hi = arg->ca_epoch;
	uuid_copy(arg->ca_co_uuid, entry->ie_couuid);
	do {
		/* Inform the iterator and delete the object */
		*acts |= VOS_ITER_CB_DELETE;
		rc = vos_iterate(&param, VOS_ITER_OBJ, false, &anchor, obj_discard_cb, NULL, arg,
				 NULL);
		if (rc != -DER_BUSY && rc != -DER_INPROGRESS)
			break;
		if (tgt_discard_pool_stopping(arg->ca_tgt_arg)) {
			rc = -DER_SHUTDOWN;
			break;
		}

		D_DEBUG(DB_REBUILD, "retry by "DF_RC"/"DF_UUID"\n",
			DP_RC(rc), DP_UUID(entry->ie_couuid));
		dss_sleep(d_backoff_seq_next(&backoff_seq));
	} while (1);

	d_backoff_seq_fini(&backoff_seq);
	D_DEBUG(DB_TRACE, DF_UUID "/" DF_UUID " discard cont done: " DF_RC "\n",
		DP_UUID(arg->ca_po_uuid), DP_UUID(entry->ie_couuid), DP_RC(rc));

	ds_cont_child_put(cont);
	return rc;
}

static int
pool_child_discard(void *data)
{
	struct tgt_discard_arg  *arg = data;
	/*
	 * ca_co_uuid is the container which was discarded last, for an iteration which is
	 * restarted: none yet. Left as it was on the stack it could be the first container,
	 * which would then be skipped as discarded.
	 */
	struct child_discard_arg cont_arg = {0};
	struct ds_pool_child    *child;
	vos_iter_param_t	param = { 0 };
	struct vos_iter_anchors  anchor = {0};
	struct pool_target_addr  addr;
	uint32_t                 myrank;
	struct d_backoff_seq	backoff_seq;
	int			rc;

	myrank          = dss_self_rank();
	addr.pta_rank   = myrank;
	addr.pta_target = dss_get_module_info()->dmi_tgt_id;
	if (!pool_target_addr_found(&arg->tgt_list, &addr)) {
		D_INFO(DF_UUID "discard skipped rank/target=%u/%u.\n", DP_UUID(arg->pool_uuid),
		       addr.pta_rank, addr.pta_target);
		return 0;
	}

	D_INFO(DF_UUID " discard started rank/target=%u/%d\n", DP_UUID(arg->pool_uuid),
	       addr.pta_rank, addr.pta_target);
	if (arg->gen_cb != NULL)
		ds_pool_child_restart_test(arg->pool_uuid, 3, true);

	/**
	 * When a faulty device is replaced with a new one using the
	 * “dmg storage replace nvme” command, the reintegration of
	 * affected pool targets is automatically triggered.
	 * The following steps outline the device replacement process on the engine side:
	 *
	 * 1) Replace the old device with the new device in the SMD.
	 * 2) Setup all SPDK related stuff for the new device.
	 * 3) Start ds_pool_child
	 *
	 * It is important to note that manual reintegration may be initiated
	 * before step 3, in which case, the function should return “DER_AGAIN."
	 */
	child = ds_pool_child_lookup(arg->pool_uuid);
	if (child == NULL)
		D_GOTO(out, rc = -DER_AGAIN);
	/* Looked up again since the discard was asked for: it may have been restarted. */
	rc = ds_pool_child_usable(child);
	if (rc != 0)
		D_GOTO(out, rc);

	/*
	 * And be usable again, with other storage or with what a restart left of it. With
	 * the reference held and before anything is looked at or changed: what the discard
	 * was decided for is not what is there, and nothing of it is discarded.
	 */
	if (arg->gen_cb != NULL) {
		uint64_t expect = arg->gen_cb(arg->gen_arg, addr.pta_target);
		uint64_t now    = ds_pool_child_storage_gen(child);

		if (DAOS_FAIL_CHECK(DAOS_POOL_DISCARD_REOPENED))
			now = expect + 1;
		if (expect == 0 || now != expect) {
			rc = -DER_NO_HDL;
			DL_ERROR(rc,
				 DF_UUID ": rank/target=%u/%d: the discard was decided for "
					 "storage of generation " DF_X64 ", the target has " DF_X64
					 ": nothing is discarded",
				 DP_UUID(arg->pool_uuid), addr.pta_rank, addr.pta_target, expect,
				 now);
			D_GOTO(out, rc);
		}
	}

	cont_arg.ca_epoch        = arg->epoch;
	cont_arg.ca_reset_stable = arg->reset_stable;
	cont_arg.ca_tgt_arg      = arg;
	uuid_copy(cont_arg.ca_po_uuid, arg->pool_uuid);

	rc = d_backoff_seq_init(&backoff_seq, 0 /* nzeros */, 16 /* factor */, 8 /* next (ms) */,
				1 << 10 /* max (ms) */);
	D_ASSERTF(rc == 0, "d_backoff_seq_init: " DF_RC "\n", DP_RC(rc));

	param.ip_hdl = child->spc_hdl;
	do {
		rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchor, cont_discard_cb, NULL,
				 &cont_arg, NULL);
		if (rc != -DER_BUSY && rc != -DER_INPROGRESS)
			break;
		if (tgt_discard_pool_stopping(arg)) {
			rc = -DER_SHUTDOWN;
			break;
		}

		D_DEBUG(DB_REBUILD, "retry by " DF_RC "/" DF_UUID "\n", DP_RC(rc),
			DP_UUID(arg->pool_uuid));
		dss_sleep(d_backoff_seq_next(&backoff_seq));
	} while (1);

	d_backoff_seq_fini(&backoff_seq);
out:
	D_INFO(DF_UUID " discard completed rank/target=%u/%d, rc=%d\n", DP_UUID(arg->pool_uuid),
	       addr.pta_rank, addr.pta_target, rc);
	if (child)
		ds_pool_child_put(child);
	return rc;
}

static int
ds_pool_collective_reduce(uuid_t pool_uuid, uint32_t exclude_status, struct dss_coll_ops *coll_ops,
			  struct dss_coll_args *coll_args, uint32_t flags, bool thread)
{
	int			 *exclude_tgts = NULL;
	uint32_t		 exclude_tgt_nr = 0;
	int			 rc;

	if (exclude_status != 0) {
		rc = ds_pool_get_tgt_idx_by_state(pool_uuid, exclude_status, &exclude_tgts,
						  &exclude_tgt_nr);
		if (rc != 0) {
			D_ERROR(DF_UUID "failed to get index : rc "DF_RC"\n",
				DP_UUID(pool_uuid), DP_RC(rc));
			return rc;
		}

		if (exclude_tgts != NULL) {
			rc = dss_build_coll_bitmap(exclude_tgts, exclude_tgt_nr,
						   &coll_args->ca_tgt_bitmap,
						   &coll_args->ca_tgt_bitmap_sz);
			if (rc != 0)
				goto out;
		}
	}

	if (thread)
		rc = dss_thread_collective_reduce(coll_ops, coll_args, flags);
	else
		rc = dss_task_collective_reduce(coll_ops, coll_args, flags);

	D_DEBUG(DB_MD, DF_UUID " collective: "DF_RC"", DP_UUID(pool_uuid), DP_RC(rc));

out:
	if (coll_args->ca_tgt_bitmap)
		D_FREE(coll_args->ca_tgt_bitmap);
	if (exclude_tgts)
		D_FREE(exclude_tgts);

	return rc;
}

/* collective function over all target xstreams, exclude_status indicate which
 * targets should be excluded during collective.
 */
static int
ds_pool_collective(uuid_t pool_uuid, uint32_t exclude_status, int (*coll_func)(void *),
		   void *arg, uint32_t flags, bool thread)
{
	struct dss_coll_ops	 coll_ops = { 0 };
	struct dss_coll_args	 coll_args = { 0 };

	coll_ops.co_func = coll_func;
	coll_args.ca_func_args	= arg;
	return ds_pool_collective_reduce(pool_uuid, exclude_status, &coll_ops, &coll_args, flags,
					 thread);
}

int
ds_pool_thread_collective_reduce(uuid_t pool_uuid, uint32_t ex_status, struct dss_coll_ops *coll_ops,
				 struct dss_coll_args *coll_args, uint32_t flags)
{
	return ds_pool_collective_reduce(pool_uuid, ex_status, coll_ops, coll_args, flags, true);
}

int
ds_pool_task_collective_reduce(uuid_t pool_uuid, uint32_t ex_status, struct dss_coll_ops *coll_ops,
			       struct dss_coll_args *coll_args, uint32_t flags)
{
	return ds_pool_collective_reduce(pool_uuid, ex_status, coll_ops, coll_args, flags, false);
}

int
ds_pool_thread_collective(uuid_t pool_uuid, uint32_t ex_status, int (*coll_func)(void *),
			  void *arg, uint32_t flags)
{
	return ds_pool_collective(pool_uuid, ex_status, coll_func, arg, flags, true);
}

int
ds_pool_task_collective(uuid_t pool_uuid, uint32_t ex_status, int (*coll_func)(void *),
			void *arg, uint32_t flags)
{
	return ds_pool_collective(pool_uuid, ex_status, coll_func, arg, flags, false);
}

/**
 * Wait until the pool's local pre-discard (sp_discarding) completes.
 *
 * \param[in]  pool		pool to wait on
 * \param[in]  timeout_secs	give up with -DER_TIMEDOUT after this long, 0 for no timeout
 * \param[in]  fail_on_error	return the discard failure status instead of just waiting for
 *				completion
 * \param[in]  should_stop	optional callback polled each iteration; if it returns true,
 *				-DER_SHUTDOWN is returned
 * \param[in]  stop_arg		argument of \a should_stop
 * \param[out] waited_secs	optional, seconds spent waiting
 */
int
ds_pool_wait_discard(struct ds_pool *pool, uint32_t timeout_secs, bool fail_on_error,
		     bool (*should_stop)(void *arg), void *stop_arg, uint32_t *waited_secs)
{
	uint32_t waited = 0;
	int      rc     = 0;

	while (atomic_load(&pool->sp_discarding) != 0) {
		if ((should_stop != NULL && should_stop(stop_arg)) || pool->sp_stopping) {
			rc = -DER_SHUTDOWN;
			break;
		}
		if (timeout_secs != 0 && waited >= timeout_secs) {
			rc = -DER_TIMEDOUT;
			break;
		}
		if (waited % 60 == 0)
			D_INFO(DF_UUID " waiting for pre-discard, waited %u seconds\n",
			       DP_UUID(pool->sp_uuid), waited);

		rc = dss_sleep(1000);
		if (rc != 0)
			break;
		waited++;

		if (fail_on_error) {
			ABT_mutex_lock(pool->sp_mutex);
			rc = pool->sp_discard_status;
			ABT_mutex_unlock(pool->sp_mutex);
			if (rc != 0)
				break;
		}
	}
	if (waited_secs != NULL)
		*waited_secs = waited;
	return rc;
}

/* Discard the objects by epoch in this pool */
static void
ds_pool_tgt_discard_ult(void *data)
{
	struct tgt_discard_arg *arg  = data;
	struct ds_pool         *pool = arg->pool;
	int                     discarding;
	int                     rc;

	/* If discard failed, let's still go ahead, since reintegration might
	 * still succeed, though it might leave some garbage on the reintegration
	 * target, the future scrub tool might fix it. XXX
	 */
	if (pool->sp_stopping || DAOS_FAIL_CHECK(DAOS_POOL_TGT_DISCARD_STOPPING)) {
		/* Nothing is discarded, and that is the result which is published. */
		D_INFO(DF_UUID ": stopping, no discard\n", DP_UUID(arg->pool_uuid));
		D_GOTO(publish, rc = -DER_SHUTDOWN);
	}

	/* Serialize against container recovery (see ds_pool_recov_cont_handler). */
	ABT_rwlock_rdlock(pool->sp_recov_lock);
	/*
	 * arg->tgt_list has already been validated and filtered by the pool service
	 * leader against the authoritative pool map (see pool_discard() in srv_pool.c),
	 * so there is no need to further exclude targets based on this engine's own
	 * (possibly stale) pool map here. pool_child_discard() only discards targets
	 * that are present in arg->tgt_list.
	 */
	rc = ds_pool_thread_collective(arg->pool_uuid, 0 /* exclude_status */, pool_child_discard,
				       arg, DSS_ULT_DEEP_STACK);
	ABT_rwlock_unlock(pool->sp_recov_lock);
	if (rc == 0 && DAOS_FAIL_CHECK(DAOS_POOL_TGT_DISCARD_FAIL))
		rc = -DER_IO;
	/* Before the result is published and the guard sp_discarding is dropped. */
	if (rc == 0 && arg->verify_cb != NULL)
		rc = arg->verify_cb(arg->verify_arg);

	/*
	 * Quiesce (manual discard only): the unmaps above leave the NVMe
	 * devices busy with internal garbage collection well after they have
	 * been acknowledged; reintegrating right away would contend with the
	 * in-device GC and collapse I/O latency. Hold sp_discarding through
	 * the wait so that a premature reintegration keeps being fenced.
	 * Reintegration may skip this optional wait.
	 */
publish:
	ABT_mutex_lock(pool->sp_mutex);
	if (rc == 0 && arg->quiesce_sec > 0 && !pool->sp_discard_skip_quiesce) {
		uint64_t quiesce_end = daos_getmtime_coarse() + (uint64_t)arg->quiesce_sec * 1000;

		pool->sp_discard_phase = DS_POOL_DISCARD_QUIESCING;
		D_INFO(DF_UUID ": discard done, quiesce %u sec for NVMe GC\n",
		       DP_UUID(arg->pool_uuid), arg->quiesce_sec);
		while (daos_getmtime_coarse() < quiesce_end && !pool->sp_discard_skip_quiesce) {
			if (pool->sp_stopping) {
				rc = -DER_SHUTDOWN;
				break;
			}
			ABT_mutex_unlock(pool->sp_mutex);
			dss_sleep(1000);
			ABT_mutex_lock(pool->sp_mutex);
		}
	}

	if (rc == 0 && arg->quiesce_sec > 0 && pool->sp_discard_skip_quiesce)
		D_INFO(DF_UUID ": reintegration requested, skipping remaining NVMe GC quiesce\n",
		       DP_UUID(arg->pool_uuid));
	pool->sp_discard_status = rc;
	pool->sp_discard_phase  = rc == 0 ? DS_POOL_DISCARD_DONE : DS_POOL_DISCARD_FAILED;
	if (rc == 0)
		pool->sp_discard_done_time = daos_getmtime_coarse();
	pool->sp_discard_skip_quiesce = false;
	pool->sp_discard_quiesce_sec  = 0;
	discarding                    = atomic_fetch_sub(&pool->sp_discarding, 1);
	D_ASSERT(discarding == 1);
	ABT_mutex_unlock(pool->sp_mutex);

	D_INFO(DF_UUID ": discard finished: " DF_RC "\n", DP_UUID(arg->pool_uuid), DP_RC(rc));

	if (arg->done_cb != NULL)
		arg->done_cb(arg->done_arg, rc);

	tgt_discard_arg_free(arg);
}

void
ds_pool_tgt_discard_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_discard_in	*in = crt_req_get(rpc);
	struct pool_tgt_discard_out	*out = crt_reply_get(rpc);
	struct pool_target_addr_list	pta_list;
	struct tgt_discard_arg		*arg = NULL;
	struct ds_pool			*pool;
	uint32_t                         map_version = 0;
	int                              discarding = 0;
	int				rc;

	rc = ds_pool_prep_refuse_old(in->ptdi_uuid, "POOL_TGT_DISCARD");
	if (rc != 0)
		goto out;

	pta_list.pta_number = in->ptdi_addrs.ca_count;
	pta_list.pta_addrs = in->ptdi_addrs.ca_arrays;
	arg = tgt_discard_arg_alloc(&pta_list);
	if (arg == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	/* POOL is already started in ds_mgmt_hdlr_tgt_create() during reintegration,
	 * though pool might being stopped for some reason.
	 * Let's do pool lookup to make sure pool child is already created.
	 */
	uuid_copy(arg->pool_uuid, in->ptdi_uuid);
	arg->epoch = DAOS_EPOCH_MAX;
	arg->quiesce_sec = 0;

	rc = ds_pool_lookup(arg->pool_uuid, &pool);
	if (rc) {
		/* Nothing is discarded here, the PS must not take this target as prepared. */
		DL_ERROR(rc, DF_UUID ": pool can not be found", DP_UUID(arg->pool_uuid));
		D_GOTO(out, rc);
	}

	if (ds_pool_is_rebuilding(pool)) {
		int i;

		/* The leader has already deemed the previous rebuild complete (hence this RPC),
		 * but the local target might still be finalizing cleanup (up to 2s lag).
		 * We wait for the local status to sync up.
		 *
		 * TODO: This race should be fixed by making the rebuild leader wait for
		 * all targets to finish before marking the rebuild as globally complete.
		 */
		for (i = 0; i < 40; i++) { /* Wait up to 4 seconds */
			if (!ds_pool_is_rebuilding(pool))
				break;
			dss_sleep(100);
		}
		if (ds_pool_is_rebuilding(pool)) {
			D_INFO(DF_UUID " is already being reintegrated!\n",
			       DP_UUID(arg->pool_uuid));
			D_GOTO(out_put, rc = -DER_BUSY);
		}
	}

	/* The automatic RPC has no leader version; retain the local snapshot, if any. */
	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map != NULL)
		map_version = pool_map_get_version(pool->sp_map);
	ABT_rwlock_unlock(pool->sp_lock);

	ABT_mutex_lock(pool->sp_mutex);
	if (!atomic_compare_exchange(&pool->sp_discarding, discarding, 1)) {
		if (pool->sp_discard_source == DS_POOL_DISCARD_SOURCE_MANUAL) {
			/*
			 * Manual discard covers every local target. Reuse its cleanup,
			 * but do not let its optional quiesce delay reintegration.
			 * Keep the guard held until the original ULT finishes cleanup.
			 */
			pool->sp_discard_skip_quiesce = true;
			ABT_mutex_unlock(pool->sp_mutex);
			D_INFO(DF_UUID ": reintegration reuses active manual discard\n",
			       DP_UUID(arg->pool_uuid));
			rc = ds_iv_ns_reint_prep(pool->sp_iv_ns);
			goto out_put;
		}
		D_INFO(DF_UUID " XXX: discard(%d) is already in progress\n",
		       DP_UUID(arg->pool_uuid), discarding);
		ABT_mutex_unlock(pool->sp_mutex);
		D_GOTO(out_put, rc = -DER_BUSY);
	}
	pool->sp_discard_status       = 0;
	pool->sp_discard_phase        = DS_POOL_DISCARD_DISCARDING;
	pool->sp_discard_map_version  = map_version;
	pool->sp_discard_source       = DS_POOL_DISCARD_SOURCE_AUTOMATIC;
	pool->sp_discard_skip_quiesce = false;
	pool->sp_discard_quiesce_sec  = 0;
	ABT_mutex_unlock(pool->sp_mutex);

	D_INFO(DF_UUID " discard is scheduled\n", DP_UUID(arg->pool_uuid));

	tgt_discard_arg_set_pool(arg, pool);
	rc = dss_ult_create(ds_pool_tgt_discard_ult, arg, DSS_XS_SYS, 0, 0, NULL);
	if (rc == 0) {
		arg = NULL; /* taken over by ds_pool_tgt_discard_ult */
		rc  = ds_iv_ns_reint_prep(pool->sp_iv_ns); /* cleanup IV cache */
	} else {
		ABT_mutex_lock(pool->sp_mutex);
		pool->sp_discard_status       = rc;
		pool->sp_discard_phase        = DS_POOL_DISCARD_FAILED;
		pool->sp_discard_skip_quiesce = false;
		pool->sp_discard_quiesce_sec  = 0;
		atomic_fetch_sub(&pool->sp_discarding, 1);
		ABT_mutex_unlock(pool->sp_mutex);
	}
out_put:
	ds_pool_put(pool);
out:
	out->ptdo_rc = rc;
	DL_CDEBUG(rc != 0, DLOG_ERR, DB_MD, rc, DF_UUID ": rank %u replying discard rpc",
		  DP_UUID(in->ptdi_uuid), dss_self_rank());
	crt_reply_send(rpc);
	if (arg != NULL)
		tgt_discard_arg_free(arg);
}

/*
 * Start the discard ULT for \a req, as ds_pool_tgt_discard_handler() does for its request.
 *
 * \return	0: the ULT runs, and calls dr_done_cb when it is over; -DER_BUSY if a discard
 *		is already running, nothing is changed; another error if the ULT cannot be
 *		created, which is published as the result of the discard.
 */
int
ds_pool_tgt_discard_start(struct ds_pool *pool, struct ds_pool_discard_req *req)
{
	struct tgt_discard_arg *arg;
	int                     discarding = 0;
	int                     rc;

	arg = tgt_discard_arg_alloc(req->dr_tgts);
	if (arg == NULL)
		return -DER_NOMEM;
	uuid_copy(arg->pool_uuid, pool->sp_uuid);
	arg->epoch        = DAOS_EPOCH_MAX;
	arg->quiesce_sec  = req->dr_quiesce_sec;
	arg->reset_stable = req->dr_reset_stable;
	arg->done_cb      = req->dr_done_cb;
	arg->done_arg     = req->dr_done_arg;
	arg->filter       = req->dr_filter;
	arg->filter_arg   = req->dr_filter_arg;
	arg->gen_cb       = req->dr_gen;
	arg->gen_arg      = req->dr_gen_arg;
	arg->verify_cb    = req->dr_verify_cb;
	arg->verify_arg   = req->dr_verify_arg;

	ABT_mutex_lock(pool->sp_mutex);
	if (!atomic_compare_exchange(&pool->sp_discarding, discarding, 1)) {
		ABT_mutex_unlock(pool->sp_mutex);
		tgt_discard_arg_free(arg);
		return -DER_BUSY;
	}
	pool->sp_discard_status       = 0;
	pool->sp_discard_phase        = DS_POOL_DISCARD_DISCARDING;
	pool->sp_discard_map_version  = req->dr_map_version;
	pool->sp_discard_source       = req->dr_source;
	pool->sp_discard_skip_quiesce = false;
	pool->sp_discard_quiesce_sec  = req->dr_quiesce_sec;

	tgt_discard_arg_set_pool(arg, pool);
	rc = dss_ult_create(ds_pool_tgt_discard_ult, arg, DSS_XS_SYS, 0, 0, NULL);
	if (rc != 0) {
		pool->sp_discard_status      = rc;
		pool->sp_discard_phase       = DS_POOL_DISCARD_FAILED;
		pool->sp_discard_quiesce_sec = 0;
		atomic_fetch_sub(&pool->sp_discarding, 1);
	}
	ABT_mutex_unlock(pool->sp_mutex);

	if (rc != 0)
		tgt_discard_arg_free(arg);
	return rc;
}

/*
 * A manual discard failed before its discard ULT ran: publish that as the result of the
 * discard, so that a query does not report the one before it. Not while a discard ULT runs,
 * whose result it is not.
 */
void
ds_pool_tgt_discard_publish_failed(struct ds_pool *pool, int rc, uint32_t map_version)
{
	ABT_mutex_lock(pool->sp_mutex);
	if (atomic_load(&pool->sp_discarding) == 0) {
		pool->sp_discard_status       = rc;
		pool->sp_discard_phase        = DS_POOL_DISCARD_FAILED;
		pool->sp_discard_source       = DS_POOL_DISCARD_SOURCE_MANUAL;
		pool->sp_discard_map_version  = map_version;
		pool->sp_discard_skip_quiesce = false;
		pool->sp_discard_quiesce_sec  = 0;
	}
	ABT_mutex_unlock(pool->sp_mutex);
}

/* The manual discard which is running, if any, shall skip its optional wait. */
void
ds_pool_tgt_discard_skip_quiesce(struct ds_pool *pool)
{
	ABT_mutex_lock(pool->sp_mutex);
	if (atomic_load(&pool->sp_discarding) != 0 &&
	    pool->sp_discard_source == DS_POOL_DISCARD_SOURCE_MANUAL)
		pool->sp_discard_skip_quiesce = true;
	ABT_mutex_unlock(pool->sp_mutex);
}

/*
 * Best-effort refresh of the local pool map view from the IV master (the PS
 * leader), waiting until it lands in pool->sp_map. This only helps a rank
 * whose pool secondary group is still populated from an earlier (now stale)
 * map: the fetch is routed to the master through that stale membership, and
 * the master serves it without checking the requester's membership. A rank
 * that never received a map cannot pull one -- its pool secondary group is
 * empty (gp_self unset), so both crt_group_rank() and the IV fetch fail --
 * which is exactly the state of a rank excluded before its first map push
 * arrived (map distribution is push-based along the group tree, and excluded
 * ranks are outside DC_POOL_GROUP_MAP_STATES). Callers must treat a failure
 * here as "no local view", not as an error.
 */
static int
pool_tgt_discard_map_refresh(struct ds_pool *pool)
{
	struct pool_map_refresh_ult_arg *arg;
	ABT_eventual                     eventual;
	int                             *status;
	int                              rc;

	rc = ABT_eventual_create(sizeof(*status), &eventual);
	if (rc != ABT_SUCCESS)
		return dss_abterr2der(rc);

	D_ALLOC_PTR(arg);
	if (arg == NULL)
		D_GOTO(out_eventual, rc = -DER_NOMEM);

	/* UINT32_MAX defeats the freshness skip in ds_pool_map_refresh_ult(). */
	arg->iua_pool_version = UINT32_MAX;
	uuid_copy(arg->iua_pool_uuid, pool->sp_uuid);
	arg->iua_eventual = eventual;

	/* Pool IV fetches must run on xstream 0. */
	rc = dss_ult_create(ds_pool_map_refresh_ult, arg, DSS_XS_SYS, 0, 0, NULL);
	if (rc != 0) {
		D_FREE(arg);
		D_GOTO(out_eventual, rc);
	}

	rc = ABT_eventual_wait(eventual, (void **)&status);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_eventual, rc = dss_abterr2der(rc));
	if (*status != 0)
		rc = *status;

out_eventual:
	ABT_eventual_free(&eventual);
	return rc;
}

static int
pool_prop_known_ult(void *arg)
{
	return ds_pool_iv_prop_refresh(arg);
}

/*
 * The pool service cannot answer now, and it is asked again later: it is stepping up or
 * down or not known yet (-DER_NOTLEADER), the pool is being stopped on this engine
 * (-DER_SHUTDOWN), or the answer which was asked for is not there yet (-DER_AGAIN). Not
 * worth a warning.
 */
static inline bool
pool_asked_too_early(int rc)
{
	return rc == -DER_NOTLEADER || rc == -DER_SHUTDOWN || rc == -DER_AGAIN;
}

/**
 * ds_pool_incr_state() for a caller which acts on the answer, on any xstream: an engine
 * which does not know asks once for the properties of the pool, see
 * ds_pool_iv_prop_refresh(). May yield. Still DS_POOL_INCR_UNKNOWN if the pool service
 * cannot be asked now: the caller takes the strict side.
 */
enum ds_pool_incr
ds_pool_incr_state_ask(struct ds_pool *pool)
{
	int rc;

	if (ds_pool_incr_state(pool) != DS_POOL_INCR_UNKNOWN)
		return ds_pool_incr_state(pool);
	if (dss_get_module_info()->dmi_xs_id == 0)
		rc = ds_pool_iv_prop_refresh(pool);
	else
		rc = dss_ult_execute(pool_prop_known_ult, pool, NULL, NULL, DSS_XS_SYS, 0,
				     DSS_DEEP_STACK_SZ);
	DL_CDEBUG(rc != 0 && !pool_asked_too_early(rc), DLOG_WARN, DLOG_INFO, rc,
		  DF_UUID ": the properties of the pool were asked for: state %d",
		  DP_UUID(pool->sp_uuid), ds_pool_incr_state(pool));
	return ds_pool_incr_state(pool);
}

/* How often a pool child asks the pool service again, in seconds. */
#define POOL_CHILD_CONFIRM_INTV 5

/**
 * Before the aggregation of the target of \a child asks whether it may run, on the xstream
 * of the target: get from the pool service what the answer must not be given without, see
 * daos_srv/pool_agg_rule.h. May yield.
 *
 * - The properties of the pool, if they did not reach this engine since the pool was started.
 * - The pool map, if the pool child was stopped and started again: the target is not taken
 *   for UPIN by a pool map of before. A map which is the same as before is as good as a
 *   newer one, so a target which was UPIN all the time does not wait for a change of the
 *   pool map which may never come. On the pool service leader its own map is the answer.
 *
 * If the pool service cannot be asked now, it is asked again later.
 *
 * \return	true if both are there.
 */
bool
ds_pool_child_agg_confirm(struct ds_pool_child *child)
{
	struct ds_pool *pool = child->spc_pool;
	uint64_t        now;
	uint32_t        seq;
	int             rc = 0;

	if (ds_pool_incr_state(pool) != DS_POOL_INCR_UNKNOWN && !child->spc_open_unconfirmed)
		return true;
	if (child->spc_confirming)
		return false;
	now = daos_gettime_coarse();
	if (child->spc_confirm_time != 0 && now < child->spc_confirm_time + POOL_CHILD_CONFIRM_INTV)
		return false;

	child->spc_confirming   = true;
	child->spc_confirm_time = now;
	if (ds_pool_incr_state(pool) == DS_POOL_INCR_UNKNOWN) {
		rc = dss_ult_execute(pool_prop_known_ult, pool, NULL, NULL, DSS_XS_SYS, 0,
				     DSS_DEEP_STACK_SZ);
		if (rc == 0 && ds_pool_incr_state(pool) == DS_POOL_INCR_UNKNOWN)
			rc = -DER_AGAIN;
		DL_CDEBUG(rc != 0 && !pool_asked_too_early(rc), DLOG_WARN, DLOG_INFO, rc,
			  DF_UUID ": target %d: the properties of the pool for the aggregation",
			  DP_UUID(pool->sp_uuid), dss_get_module_info()->dmi_tgt_id);
	}
	if (rc == 0 && child->spc_open_unconfirmed) {
		seq = child->spc_open_seq;
		rc  = pool_tgt_discard_map_refresh(pool);
		/* Stopped again meanwhile: the answer is not of this start. */
		if (rc == 0 && child->spc_open_seq != seq)
			rc = -DER_AGAIN;
		if (rc == 0)
			child->spc_open_unconfirmed = false;
		DL_CDEBUG(rc != 0 && !pool_asked_too_early(rc), DLOG_WARN, DLOG_INFO, rc,
			  DF_UUID ": target %d: the pool map for the aggregation of a pool child "
				  "which was started again, version %u",
			  DP_UUID(pool->sp_uuid), dss_get_module_info()->dmi_tgt_id,
			  pool->sp_map_version);
	}
	child->spc_confirming = false;

	return rc == 0 && ds_pool_incr_state(pool) != DS_POOL_INCR_UNKNOWN &&
	       !child->spc_open_unconfirmed;
}

/*
 * Self validation of the manual discard: only proceed when this rank believes
 * itself unavailable (every local target in DOWN or DOWNOUT) in its own pool
 * map view. A working rank by definition believes it is UPIN -- that belief
 * is exactly what makes it accept I/O -- so it can always protect its data
 * here even if the leader is buggy or the RPC is misrouted.
 *
 * When no local map view is available and none can be pulled, the leader's
 * validation is trusted instead: the leader checked the targets against the
 * authoritative rdb map immediately before sending this RPC, while a rank
 * that still holds live data necessarily sits in the pool distribution group
 * and holds a fresh map, so it can never reach this fallback. There is
 * deliberately no way to skip this validation.
 */
int
ds_pool_tgt_discard_self_validate(struct ds_pool *pool, uint32_t leader_map_version)
{
	struct pool_target *tgts = NULL;
	d_rank_t            rank = dss_self_rank();
	int                 tgt_nr;
	int                 i;
	int                 rc;

	/* Best effort only; the map may be unpullable on this rank. */
	rc = pool_tgt_discard_map_refresh(pool);
	if (rc != 0) {
		D_INFO(DF_UUID ": no authoritative map view available: " DF_RC "\n",
		       DP_UUID(pool->sp_uuid), DP_RC(rc));
		rc = 0;
	}

	ABT_rwlock_rdlock(pool->sp_lock);
	if (pool->sp_map == NULL) {
		D_WARN(DF_UUID ": no local pool map view, trusting the leader that "
			       "rank %u is excluded at pool map version %u\n",
		       DP_UUID(pool->sp_uuid), rank, leader_map_version);
		D_GOTO(out_lock, rc = 0);
	}

	tgt_nr = pool_map_find_target_by_rank_idx(pool->sp_map, rank, -1 /* all */, &tgts);
	if (tgt_nr <= 0) {
		D_ERROR(DF_UUID ": rank %u not found in the local pool map, "
				"refusing manual discard\n",
			DP_UUID(pool->sp_uuid), rank);
		D_GOTO(out_lock, rc = -DER_NO_PERM);
	}

	for (i = 0; i < tgt_nr; i++) {
		uint8_t status = tgts[i].ta_comp.co_status;

		if (!(status & (PO_COMP_ST_DOWN | PO_COMP_ST_DOWNOUT))) {
			D_ERROR(DF_UUID ": local target %u of rank %u is in status %u, "
					"not DOWN/DOWNOUT, refusing manual discard\n",
				DP_UUID(pool->sp_uuid), tgts[i].ta_comp.co_index, rank, status);
			D_GOTO(out_lock, rc = -DER_NO_PERM);
		}
	}

out_lock:
	ABT_rwlock_unlock(pool->sp_lock);
	return rc;
}

/*
 * Admin-initiated (manual) discard of the local pool data, unicast from the
 * PS leader; see "dmg pool discard". Differences from the reintegration path
 * (ds_pool_tgt_discard_handler()):
 * - double checks the local pool map view before destroying any data;
 * - always covers all targets of this rank, since it holds the rank-wide
 *   sp_discarding (see pool_discard_leader_validate());
 * - quiesces for in->ptdmi_quiesce_sec after the discard (NVMe GC settling),
 *   with sp_discarding held through the wait unless reintegration skips it;
 * - being a unicast reply, the returned rc is reliable (the CoRPC of the
 *   reintegration path aggregates no reply without co_ops);
 * - no ds_iv_ns_reint_prep(): purging the stale container IV cache is a
 *   reintegration preparation, not part of the discard itself, and a manual
 *   discard may happen long before the reintegration; the follow-up
 *   reintegration sends POOL_TGT_DISCARD again, whose handler does the IV
 *   cleanup at the right moment.
 */
void
ds_pool_tgt_discard_manual_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_discard_manual_in  *in   = crt_req_get(rpc);
	struct pool_tgt_discard_manual_out *out  = crt_reply_get(rpc);
	struct pool_target_addr             addr = {.pta_rank = dss_self_rank(), .pta_target = -1};
	struct pool_target_addr_list        pta_list = {.pta_number = 1, .pta_addrs = &addr};
	struct tgt_discard_arg             *arg      = NULL;
	struct ds_pool                     *pool;
	int                                 discarding = 0;
	uint32_t                            reused     = 0;
	int                                 rc;

	rc = ds_pool_prep_refuse_old(in->ptdmi_uuid, "POOL_TGT_DISCARD_MANUAL");
	if (rc != 0)
		goto out;

	if (in->ptdmi_rank != dss_self_rank()) {
		D_ERROR(DF_UUID ": misdispatched: request rank %u != self rank %u\n",
			DP_UUID(in->ptdmi_uuid), in->ptdmi_rank, dss_self_rank());
		D_GOTO(out, rc = -DER_INVAL);
	}

	if (in->ptdmi_quiesce_sec > DAOS_POOL_DISCARD_QUIESCE_MAX_SEC)
		D_GOTO(out, rc = -DER_INVAL);

	/* Build the local wildcard list to reuse the reintegration discard ULT. */
	arg = tgt_discard_arg_alloc(&pta_list);
	if (arg == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	uuid_copy(arg->pool_uuid, in->ptdmi_uuid);
	arg->epoch        = DAOS_EPOCH_MAX;
	arg->quiesce_sec  = in->ptdmi_quiesce_sec;
	arg->reset_stable = true;

	D_INFO(DF_UUID ": manual discard request: rank %u all targets quiesce %u sec\n",
	       DP_UUID(arg->pool_uuid), in->ptdmi_rank, arg->quiesce_sec);

	/* Unlike the reintegration path, report a not-started pool as an
	 * error instead of a silent no-op success.
	 */
	rc = ds_pool_lookup(arg->pool_uuid, &pool);
	if (rc) {
		D_ERROR(DF_UUID ": pool not started locally, cannot discard: %d\n",
			DP_UUID(arg->pool_uuid), rc);
		D_GOTO(out, rc);
	}

	rc = ds_pool_tgt_discard_self_validate(pool, in->ptdmi_map_version);
	if (rc != 0)
		goto out_put;

	if (ds_pool_is_rebuilding(pool)) {
		D_INFO(DF_UUID " is rebuilding, refusing manual discard\n",
		       DP_UUID(arg->pool_uuid));
		D_GOTO(out_put, rc = -DER_BUSY);
	}

	ABT_mutex_lock(pool->sp_mutex);
	if (!atomic_compare_exchange(&pool->sp_discarding, discarding, 1)) {
		if (pool->sp_discard_source == DS_POOL_DISCARD_SOURCE_MANUAL &&
		    pool->sp_discard_quiesce_sec == in->ptdmi_quiesce_sec) {
			reused = 1;
			rc     = 0;
			D_INFO(DF_UUID " reusing active manual discard: quiesce %u sec\n",
			       DP_UUID(arg->pool_uuid), in->ptdmi_quiesce_sec);
		} else {
			rc = -DER_BUSY;
			D_INFO(DF_UUID " incompatible discard is already in progress\n",
			       DP_UUID(arg->pool_uuid));
		}
		ABT_mutex_unlock(pool->sp_mutex);
		goto out_put;
	}
	pool->sp_discard_status       = 0;
	pool->sp_discard_phase        = DS_POOL_DISCARD_DISCARDING;
	pool->sp_discard_map_version  = in->ptdmi_map_version;
	pool->sp_discard_source       = DS_POOL_DISCARD_SOURCE_MANUAL;
	pool->sp_discard_skip_quiesce = false;
	pool->sp_discard_quiesce_sec  = in->ptdmi_quiesce_sec;

	D_INFO(DF_UUID " manual discard is scheduled: rank %u all targets quiesce %u sec\n",
	       DP_UUID(arg->pool_uuid), in->ptdmi_rank, arg->quiesce_sec);

	tgt_discard_arg_set_pool(arg, pool);
	rc = dss_ult_create(ds_pool_tgt_discard_ult, arg, DSS_XS_SYS, 0, 0, NULL);
	if (rc == 0) {
		arg = NULL; /* taken over by ds_pool_tgt_discard_ult */
	} else {
		pool->sp_discard_status       = rc;
		pool->sp_discard_phase        = DS_POOL_DISCARD_FAILED;
		pool->sp_discard_skip_quiesce = false;
		pool->sp_discard_quiesce_sec  = 0;
		atomic_fetch_sub(&pool->sp_discarding, 1);
	}
	ABT_mutex_unlock(pool->sp_mutex);
out_put:
	ds_pool_put(pool);
out:
	out->ptdmo_rc     = rc;
	out->ptdmo_reused = reused;
	D_DEBUG(DB_MD, DF_UUID ": replying manual discard rpc " DF_RC "\n", DP_UUID(in->ptdmi_uuid),
		DP_RC(rc));
	crt_reply_send(rpc);
	if (arg != NULL)
		tgt_discard_arg_free(arg);
}

/*
 * Report the progress of the local discard flow. Used by the PS leader to
 * serve POOL_DISCARD_QUERY ("dmg pool query-discard").
 */
void
ds_pool_tgt_discard_query_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_discard_query_in  *in    = crt_req_get(rpc);
	struct pool_tgt_discard_query_out *out   = crt_reply_get(rpc);
	struct pool_discard_rank_state    *state = &out->ptdqo_state;
	struct ds_pool                    *pool;
	uint64_t                           done_time;
	int                                rc;

	if (in->ptdqi_rank != dss_self_rank()) {
		D_ERROR(DF_UUID ": misdispatched: request rank %u != self rank %u\n",
			DP_UUID(in->ptdqi_uuid), in->ptdqi_rank, dss_self_rank());
		D_GOTO(reply, rc = -DER_INVAL);
	}

	rc = ds_pool_lookup(in->ptdqi_uuid, &pool);
	if (rc) {
		D_INFO(DF_UUID " can not be found: %d\n", DP_UUID(in->ptdqi_uuid), rc);
		goto reply;
	}

	ABT_mutex_lock(pool->sp_mutex);
	state->pdrs_phase       = pool->sp_discard_phase;
	state->pdrs_status      = pool->sp_discard_status;
	state->pdrs_map_version = pool->sp_discard_map_version;
	state->pdrs_source      = pool->sp_discard_source;
	done_time               = pool->sp_discard_done_time;
	ABT_mutex_unlock(pool->sp_mutex);
	if (state->pdrs_phase == DS_POOL_DISCARD_DONE)
		state->pdrs_done_age_sec = (daos_getmtime_coarse() - done_time) / 1000;
	ds_pool_put(pool);
reply:
	state->pdrs_rank         = dss_self_rank();
	state->pdrs_query_status = rc;
	if (rc != 0) {
		D_DEBUG(DB_MD, DF_UUID ": discard query failed: " DF_RC "\n",
			DP_UUID(in->ptdqi_uuid), DP_RC(rc));
	} else {
		D_DEBUG(DB_MD,
			DF_UUID ": replying discard query: phase %u status %d age " DF_U64
				" source %u map version %u\n",
			DP_UUID(in->ptdqi_uuid), state->pdrs_phase, state->pdrs_status,
			state->pdrs_done_age_sec, state->pdrs_source, state->pdrs_map_version);
	}
	crt_reply_send(rpc);
}

static int
bulk_cb(const struct crt_bulk_cb_info *cb_info)
{
	ABT_eventual *eventual = cb_info->bci_arg;

	ABT_eventual_set(*eventual, (void *)&cb_info->bci_rc, sizeof(cb_info->bci_rc));
	return 0;
}

void
ds_pool_tgt_warmup_handler(crt_rpc_t *rpc)
{
	struct pool_tgt_warmup_in *in;
	crt_bulk_t                 bulk_cli;
	crt_bulk_t                 bulk_local = NULL;
	crt_bulk_opid_t            bulk_opid;
	uint64_t                   len;
	struct crt_bulk_desc       bulk_desc;
	ABT_eventual               eventual;
	void                      *buf = NULL;
	int                       *status;
	d_sg_list_t                sgl;
	d_iov_t                    iov;
	int                        rc;

	in       = crt_req_get(rpc);
	bulk_cli = in->tw_bulk;
	rc       = crt_bulk_get_len(bulk_cli, &len);
	if (rc != 0)
		D_GOTO(out, rc);
	D_ALLOC(buf, len);
	if (buf == NULL)
		D_GOTO(out, rc = -DER_NOMEM);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	d_iov_set(&iov, buf, len);
	rc = crt_bulk_create(rpc->cr_ctx, &sgl, CRT_BULK_RW, &bulk_local);
	if (rc)
		goto out;

	bulk_desc.bd_rpc        = rpc;
	bulk_desc.bd_bulk_op    = CRT_BULK_GET;
	bulk_desc.bd_remote_hdl = bulk_cli;
	bulk_desc.bd_remote_off = 0;
	bulk_desc.bd_local_hdl  = bulk_local;
	bulk_desc.bd_local_off  = 0;
	bulk_desc.bd_len        = len;

	rc = ABT_eventual_create(sizeof(*status), &eventual);
	if (rc != ABT_SUCCESS)
		D_GOTO(out, rc = dss_abterr2der(rc));

	rc = crt_bulk_transfer(&bulk_desc, bulk_cb, &eventual, &bulk_opid);
	if (rc != 0)
		D_GOTO(out_eventual, rc);

	rc = ABT_eventual_wait(eventual, (void **)&status);
	if (rc != ABT_SUCCESS)
		D_GOTO(out_eventual, rc = dss_abterr2der(rc));

	if (*status != 0)
		rc = *status;

out_eventual:
	ABT_eventual_free(&eventual);
out:
	if (bulk_local != NULL)
		crt_bulk_free(bulk_local);
	D_FREE(buf);
	if (rc)
		D_ERROR("rpc failed, " DF_RC "\n", DP_RC(rc));
	crt_reply_send(rpc);
}

struct pool_recov_cont_args {
	uuid_t                       prca_po_uuid;
	uint64_t                     prca_cont_nr;
	struct daos_pool_cont_info  *prca_conts;
	struct pool_target_addr_list prca_tgt_list;
};

struct pool_recov_cont_tgt_args {
	struct pool_recov_cont_args *prcta_parent;
	daos_handle_t                prcta_tree_hdl;
};

static int
pool_tgt_recov_cont_tgt_cb(daos_handle_t ih, vos_iter_entry_t *entry, vos_iter_type_t type,
			   vos_iter_param_t *iter_param, void *cb_arg, unsigned int *acts)
{
	struct pool_recov_cont_tgt_args *prcta = cb_arg;
	d_iov_t                          kiov;
	d_iov_t                          riov;
	int                              rc;

	D_ASSERT(type == VOS_ITER_COUUID);

	d_iov_set(&kiov, entry->ie_couuid, sizeof(entry->ie_couuid));
	d_iov_set(&riov, NULL, 0);
	rc = dbtree_lookup(prcta->prcta_tree_hdl, &kiov, &riov);
	if (rc == -DER_NO_HDL || rc == -DER_NONEXIST) {
		rc = ds_cont_child_destroy(prcta->prcta_parent->prca_po_uuid, entry->ie_couuid);
		if (rc == 0)
			*acts |= VOS_ITER_CB_DELETE;
	}

	if (rc != 0)
		D_ERROR("Failed to locate the container shard " DF_UUID " in the pool " DF_UUID
			" on the target %u/%u: " DF_RC "\n",
			DP_UUID(entry->ie_couuid), DP_UUID(prcta->prcta_parent->prca_po_uuid),
			dss_self_rank(), dss_get_module_info()->dmi_tgt_id, DP_RC(rc));

	return rc;
}

static int
pool_tgt_recov_cont(void *data)
{
	struct pool_recov_cont_args    *prca   = data;
	struct pool_recov_cont_tgt_args prcta  = {0};
	vos_iter_param_t                param  = {0};
	struct vos_iter_anchors         anchor = {0};
	struct umem_attr                uma    = {0};
	struct ds_pool_child           *pool   = NULL;
	struct pool_target_addr         addr;
	d_iov_t                         kiov;
	d_iov_t                         riov;
	uint32_t                        myrank = dss_self_rank();
	int                             rc;
	int                             i;

	addr.pta_rank   = myrank;
	addr.pta_target = dss_get_module_info()->dmi_tgt_id;

	/* Firstly, let's check whether current target in the recovery list or not. */
	if (!pool_target_addr_found(&prca->prca_tgt_list, &addr))
		D_GOTO(out, rc = 0);

	pool = ds_pool_child_lookup(prca->prca_po_uuid);
	if (pool == NULL) {
		D_ERROR("Failed to locate the pool " DF_UUID " on the target %u/%u\n",
			DP_UUID(prca->prca_po_uuid), myrank, addr.pta_target);
		D_GOTO(out, rc = -DER_NONEXIST);
	}
	rc = ds_pool_child_usable(pool);
	if (rc != 0)
		D_GOTO(out, rc);

	/*
	 * Then, go through the PS leader offered containers list, for each one check whether it
	 * exists locally or not, if not, create it. The sponsor has already held sp_recov_lock.
	 */
	for (i = 0; i < prca->prca_cont_nr; i++) {
		rc = ds_cont_child_open_create(prca->prca_po_uuid, prca->prca_conts[i].pci_uuid,
					       true, NULL);
		if (rc != 0) {
			D_ERROR("Failed to recover (create) cont " DF_UUID " in the pool " DF_UUID
				" on the target %u/%u: " DF_RC "\n",
				DP_UUID(prca->prca_po_uuid), DP_UUID(prca->prca_conts[i].pci_uuid),
				myrank, addr.pta_target, DP_RC(rc));
			goto out;
		}
	}

	uma.uma_id = UMEM_CLASS_VMEM;
	rc         = dbtree_create(DBTREE_CLASS_UV, 0, 8, &uma, NULL, &prcta.prcta_tree_hdl);
	if (rc != 0)
		goto out;

	for (i = 0; i < prca->prca_cont_nr; i++) {
		d_iov_set(&kiov, prca->prca_conts[i].pci_uuid,
			  sizeof(prca->prca_conts[i].pci_uuid));
		d_iov_set(&riov, prca->prca_conts[i].pci_label,
			  sizeof(prca->prca_conts[i].pci_label));
		rc = dbtree_upsert(prcta.prcta_tree_hdl, BTR_PROBE_EQ, DAOS_INTENT_UPDATE, &kiov,
				   &riov, NULL);
		if (rc != 0)
			goto out;
	}

	/*
	 * And then, iterate containers locally, for each one check whether it is in the PS leader
	 * offered containers list or not, if not, destroy the orphan container shard locally.
	 */
	prcta.prcta_parent = prca;
	param.ip_hdl       = pool->spc_hdl;
	rc = vos_iterate(&param, VOS_ITER_COUUID, false, &anchor, pool_tgt_recov_cont_tgt_cb, NULL,
			 &prcta, NULL);

out:
	if (pool != NULL)
		ds_pool_child_put(pool);

	if (daos_handle_is_valid(prcta.prcta_tree_hdl))
		dbtree_destroy(prcta.prcta_tree_hdl, NULL);

	DL_CDEBUG(rc != 0, DLOG_ERR, DB_REBUILD, rc,
		  "Recovery container for the pool " DF_UUID " on the target %u/%u",
		  DP_UUID(prca->prca_po_uuid), myrank, addr.pta_target);

	return rc;
}

void
ds_pool_recov_cont_handler(crt_rpc_t *rpc)
{
	struct pool_recov_cont_in  *prci      = crt_req_get(rpc);
	struct pool_recov_cont_out *prco      = crt_reply_get(rpc);
	struct ds_pool             *pool      = NULL;
	struct pool_recov_cont_args prca      = {0};
	d_sg_list_t                 sgl;
	d_iov_t                     cont_iov = {0};
	int                         rc;

	D_DEBUG(DB_REBUILD, "Try to recover ( " DF_U64 ") containers for the pool " DF_UUID "\n",
		prci->prci_cont_nr, DP_UUID(prci->prci_uuid));

	rc = ds_pool_prep_refuse_old(prci->prci_uuid, "POOL_RECOV_CONT");
	if (rc != 0)
		goto out;

	if (DAOS_FAIL_CHECK(DAOS_POOL_REINT_SLOW))
		dss_sleep(6000);

	if (DAOS_FAIL_CHECK(DAOS_POOL_RECOV_CONT_FAIL))
		D_GOTO(out, rc = -DER_IO);

	rc = ds_pool_lookup(prci->prci_uuid, &pool);
	if (rc != 0)
		goto out;

	uuid_copy(prca.prca_po_uuid, prci->prci_uuid);
	prca.prca_cont_nr             = prci->prci_cont_nr;
	prca.prca_tgt_list.pta_number = prci->prci_addrs.ca_count;
	prca.prca_tgt_list.pta_addrs  = prci->prci_addrs.ca_arrays;

	if (prci->prci_cont_nr == 0)
		goto lock;

	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &cont_iov;

	rc = crt_bulk_access(rpc->cr_co_bulk_hdl, &sgl);
	if (rc != 0)
		goto out;

	prca.prca_conts = cont_iov.iov_buf;

lock:
	/*
	 * When the PS leader waits for container recovery on the target to be reintegrated,
	 * the PS leader role maybe switched. The new PS leader may update pool map with UP
	 * current target earlier than the old PS leader. Then container tgt create/destroy
	 * RPC will be sent to current target. Under such case, the container recovery that
	 * is triggered by the old PS leader becomes stale, but current target may be not
	 * aware that easily. So here, holding sp_recov_lock to prevent such race.
	 */
	ABT_rwlock_wrlock(pool->sp_recov_lock);
	rc = ds_pool_thread_collective(prci->prci_uuid, 0 /* ex_status */, pool_tgt_recov_cont,
				       &prca, 0);
	ABT_rwlock_unlock(pool->sp_recov_lock);

	if (rc == 0)
		rc = ds_iv_ns_reint_prep(pool->sp_iv_ns); /* cleanup IV cache */

out:
	DL_CDEBUG(rc != 0, DLOG_ERR, DB_REBUILD, rc,
		  "rank %u recovered ( " DF_U64 ") containers for the pool " DF_UUID,
		  dss_self_rank(), prci->prci_cont_nr, DP_UUID(prci->prci_uuid));

	prco->prco_ret = rc;
	crt_reply_send(rpc);

	if (pool != NULL)
		ds_pool_put(pool);
}
