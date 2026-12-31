/*
 * (C) Copyright 2016-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/*
 * Target Methods
 */
#define D_LOGFAC	DD_FAC(mgmt)

#include <sys/stat.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/sysinfo.h>
#include <ftw.h>
#include <dirent.h>

#include <daos_srv/vos.h>
#include <daos_srv/pool.h>
#include <daos_srv/daos_mgmt_srv.h>
#include <daos_mgmt.h>

#include "srv_internal.h"
#include "srv_layout.h"		/* for a couple of constants only */

/** directory for newly created pool, reclaimed on restart */
static char *newborns_path;
/** directory for destroyed pool */
static char *zombies_path;

/*
 * ds_pooltgts keeps two independent in-memory synchronization domains:
 * - create vs destroy: dpt_creates_ht tracks in-flight creates so destroy can
 *   request cancellation and wait until preallocation exits.
 * - destroy vs destroy: dpt_destroys_ht tracks in-flight destroys so only one
 *   destroy handler runs per pool UUID at a time.
 */
struct ds_pooltgts {
	ABT_mutex               dpt_create_mutex;
	ABT_cond                dpt_create_cv;
	struct d_hash_table	dpt_creates_ht;
	ABT_mutex               dpt_destroy_mutex;
	ABT_cond                dpt_destroy_cv;
	struct d_hash_table     dpt_destroys_ht;
};

struct ds_pooltgts_create_rec {
	uuid_t		dptr_uuid;
	bool		cancel_create;	/* ask create hdlr to stop prealloc */
	d_list_t	dptr_hlink;	/* in hash table */
};

struct ds_pooltgts_destroy_rec {
	uuid_t   dptr_uuid;
	d_list_t dptr_hlink; /* in hash table */
};

static struct ds_pooltgts	*pooltgts;

static inline struct ds_pooltgts_create_rec *
pooltgts_create_obj(d_list_t *rlink)
{
	return container_of(rlink, struct ds_pooltgts_create_rec, dptr_hlink);
}

static inline struct ds_pooltgts_destroy_rec *
pooltgts_destroy_obj(d_list_t *rlink)
{
	return container_of(rlink, struct ds_pooltgts_destroy_rec, dptr_hlink);
}

static bool
pooltgts_cmp_keys(struct d_hash_table *htable, d_list_t *rlink,
		  const void *key, unsigned int ksize)
{
	struct ds_pooltgts_create_rec *ptrec = pooltgts_create_obj(rlink);

	return uuid_compare(key, ptrec->dptr_uuid) == 0;
}

static bool
pooltgts_destroy_cmp_keys(struct d_hash_table *htable, d_list_t *rlink, const void *key,
			  unsigned int ksize)
{
	struct ds_pooltgts_destroy_rec *ptrec = pooltgts_destroy_obj(rlink);

	return uuid_compare(key, ptrec->dptr_uuid) == 0;
}

static d_hash_table_ops_t pooltgts_hops = {
	.hop_key_cmp		= pooltgts_cmp_keys,
};

static d_hash_table_ops_t pooltgts_destroy_hops = {
    .hop_key_cmp = pooltgts_destroy_cmp_keys,
};

static int
destroy_cb(const char *path, const struct stat *sb, int flag,
	   struct FTW *ftwbuf)
{
	int rc;

	if (ftwbuf->level == 0)
		return 0;

	if (flag == FTW_DP || flag == FTW_D)
		rc = rmdir(path);
	else
		rc = unlink(path);
	if (rc)
		D_ERROR("failed to remove %s\n", path);
	return rc;
}

static int
subtree_destroy(const char *path)
{
	int rc;

	rc = nftw(path, destroy_cb, 32, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
	if (rc)
		rc = daos_errno2der(errno);

	return rc;
}

struct tgt_destroy_args {
	struct d_uuid		 tda_id;
	struct dss_xstream	*tda_dx;
	char			*tda_path;
	int			 tda_rc;
};

struct tgt_kill_arg {
	uuid_t	     pool_uuid;
	unsigned int flags;
};

static inline int
tgt_kill_pool(void *data)
{
	struct tgt_kill_arg	*arg = data;

	return vos_pool_kill(arg->pool_uuid, arg->flags);
}

/**
 * Iterate pools that have targets on this node by scanning the storage. \a cb
 * will be called with the UUID of each pool. When \a cb returns an rc,
 *
 *   - if rc == 0, the iteration continues;
 *   - if rc == 1, the iteration stops and returns 0;
 *   - otherwise, the iteration stops and returns rc.
 *
 * \param[in]	cb	callback called for each pool
 * \param[in]	arg	argument passed to each \a cb call
 */
static int
common_pool_iterate(const char *path, int (*cb)(uuid_t uuid, void *arg), void *arg)
{
	DIR    *storage;
	int	rc;
	int	rc_tmp;

	storage = opendir(path);
	if (storage == NULL) {
		D_ERROR("failed to open %s: %d\n", path, errno);
		return daos_errno2der(errno);
	}

	for (;;) {
		struct dirent  *entry;
		uuid_t		uuid;

		rc = 0;
		errno = 0;
		entry = readdir(storage);
		if (entry == NULL) {
			if (errno != 0) {
				D_ERROR("failed to read %s: %d\n",
					path, errno);
				rc = daos_errno2der(errno);
			}
			break;
		}

		/* A pool directory must have a valid UUID as its name. */
		rc = uuid_parse(entry->d_name, uuid);
		if (rc != 0)
			continue;

		rc = cb(uuid, arg);
		if (rc != 0) {
			if (rc == 1)
				rc = 0;
			break;
		}
	}

	rc_tmp = closedir(storage);
	if (rc_tmp != 0) {
		D_ERROR("failed to close %s: %d\n", path, errno);
		rc_tmp = daos_errno2der(errno);
	}

	return rc == 0 ? rc_tmp : rc;
}

int
ds_mgmt_tgt_pool_iterate(int (*cb)(uuid_t uuid, void *arg), void *arg)
{
	return common_pool_iterate(dss_storage_path, cb, arg);
}

int
ds_mgmt_newborn_pool_iterate(int (*cb)(uuid_t uuid, void *arg), void *arg)
{
	return common_pool_iterate(newborns_path, cb, arg);
}

int
ds_mgmt_zombie_pool_iterate(int (*cb)(uuid_t uuid, void *arg), void *arg)
{
	return common_pool_iterate(zombies_path, cb, arg);
}

static int
ds_mgmt_pool_exist_internal(uuid_t uuid, const char *dir, const char *fname, int *idx, char **out)
{
	char	*path = NULL;
	int	 rc;

	rc = ds_mgmt_file(dss_storage_path, uuid, fname, idx, &path);
	if (rc != 0)
		goto out;

	rc = access(path, F_OK);
	if (rc >= 0)
		D_GOTO(out, rc = 1);

	if (errno == ENOENT)
		D_GOTO(out, rc = 0);

	D_ERROR("Failed to check existence for "DF_UUID" with name %s, idx %d: "DF_RC"\n",
		DP_UUID(uuid), fname != NULL ? fname : "<null>", idx != NULL ? *idx : -1,
		DP_RC(rc));

out:
	if (rc > 0 && out != NULL)
		*out = path;
	else
		D_FREE(path);
	return rc;
}

int
ds_mgmt_pool_exist(uuid_t uuid)
{
	int	rc;

	rc = ds_mgmt_pool_exist_internal(uuid, dss_storage_path, NULL, NULL, NULL);
	if (rc != 0)
		goto out;

	rc = ds_mgmt_pool_exist_internal(uuid, newborns_path, NULL, NULL, NULL);
	if (rc != 0)
		goto out;

	rc = ds_mgmt_pool_exist_internal(uuid, zombies_path, NULL, NULL, NULL);

out:
	return rc;
}

int
ds_mgmt_tgt_pool_exist(uuid_t uuid, char **path)
{
	int	tid = dss_get_module_info()->dmi_tgt_id;
	int	rc;

	rc = ds_mgmt_pool_exist_internal(uuid, dss_storage_path, VOS_FILE, &tid, path);
	if (rc != 0)
		goto out;

	rc = ds_mgmt_pool_exist_internal(uuid, newborns_path, VOS_FILE, &tid, path);
	if (rc != 0)
		goto out;

	rc = ds_mgmt_pool_exist_internal(uuid, zombies_path, VOS_FILE, &tid, path);

out:
	return rc;
}

struct dead_pool {
	d_list_t	dp_link;
	uuid_t		dp_uuid;
};


static int
clear_vos_pool(uuid_t uuid)
{
	struct tgt_kill_arg arg;
	int		    rc;

	/* destroy blobIDs */
	D_DEBUG(DB_MGMT, "Clear SPDK blobs for pool "DF_UUID"\n", DP_UUID(uuid));
	uuid_copy(arg.pool_uuid, uuid);
	arg.flags = VOS_POF_RDB;
	/* This maybe called from main thread, so let's execute the kill on system xtream */
	rc = dss_ult_execute(tgt_kill_pool, &arg, NULL, NULL, DSS_XS_SYS, 0, 0);
	if (rc != 0) {
		D_ERROR(DF_UUID": kill pool service VOS pool: "DF_RC"\n", DP_UUID(uuid), DP_RC(rc));
		return rc;
	}

	arg.flags = 0;
	rc = dss_thread_collective(tgt_kill_pool, &arg, 0);
	if (rc != 0) {
		D_ERROR("tgt_kill_pool, rc: "DF_RC"\n", DP_RC(rc));
		return rc;
	}

	return 0;
}

/* Remove leftover SPDK resources from pools not fully created/destroyed */
static int
cleanup_leftover_cb(uuid_t uuid, void *arg)
{
	d_list_t         *dead_list = arg;
	struct dead_pool *dp;
	int               rc;

	rc = clear_vos_pool(uuid);
	if (rc != 0)
		return rc;

	D_ALLOC_PTR(dp);
	if (dp == NULL)
		return -DER_NOMEM;

	uuid_copy(dp->dp_uuid, uuid);
	d_list_add(&dp->dp_link, dead_list);
	return rc;
}

static void
cleanup_dead_list(d_list_t *dead_list, const char *path)
{
	struct dead_pool	*dp, *tmp;
	char			*dead_dir;
	int			 rc;

	d_list_for_each_entry_safe(dp, tmp, dead_list, dp_link) {
		rc = ds_mgmt_file(path, dp->dp_uuid, NULL, NULL, &dead_dir);

		d_list_del_init(&dp->dp_link);
		D_FREE(dp);
		if (rc) {
			D_ERROR("failed to gen path\n");
			continue;
		}

		D_INFO("Cleanup leftover pool: %s\n", dead_dir);
		(void)subtree_destroy(dead_dir);
		(void)rmdir(dead_dir);
		D_FREE(dead_dir);
	}
}

static void
cleanup_leftover_pools(bool zombie_only)
{
	d_list_t	dead_list;
	int		rc;

	D_INIT_LIST_HEAD(&dead_list);

	rc = ds_mgmt_zombie_pool_iterate(cleanup_leftover_cb, &dead_list);
	if (rc)
		D_ERROR("failed to delete SPDK blobs for ZOMBIES pools: "
			"%d, will try again\n", rc);
	cleanup_dead_list(&dead_list, zombies_path);

	if (zombie_only)
		return;

	rc = ds_mgmt_newborn_pool_iterate(cleanup_leftover_cb, &dead_list);
	if (rc)
		D_ERROR("failed to delete SPDK blobs for NEWBORNS pools: "
			"%d, will try again\n", rc);
	cleanup_dead_list(&dead_list, newborns_path);
}

static int
recreate_pooltgts()
{
	struct smd_pool_info    *pool_info = NULL;
	struct smd_pool_info    *tmp;
	d_list_t                 pool_list;
	int			 rc = 0;
	int			 pool_list_cnt;
	daos_size_t              rdb_blob_sz;

	D_ASSERT(bio_nvme_configured(SMD_DEV_TYPE_META));
	D_INIT_LIST_HEAD(&pool_list);
	rc = smd_pool_list(&pool_list, &pool_list_cnt);
	if (rc != 0) {
		D_ERROR("Failed to get pool info list from SMD\n");
		return rc;
	}

	d_list_for_each_entry_safe(pool_info, tmp, &pool_list, spi_link) {
		/* Cleanup Newborns */
		if ((pool_info->spi_blob_sz[SMD_DEV_TYPE_META] == 0) ||
		    (pool_info->spi_flags[SMD_DEV_TYPE_META] & SMD_POOL_IN_CREATION)) {
			struct tgt_kill_arg arg;

			D_INFO("cleaning up newborn pool "DF_UUID"\n",
			       DP_UUID(pool_info->spi_id));
			uuid_copy(arg.pool_uuid, pool_info->spi_id);
			arg.flags = 0;
			rc = dss_thread_collective(tgt_kill_pool, &arg, 0);
			if (rc) {
				D_ERROR("failed to cleanup newborn pool "DF_UUID": "DF_RC"\n",
					DP_UUID(pool_info->spi_id), DP_RC(rc));
			}
			continue;
		}

		D_INFO("recreating files for pool "DF_UUID"\n", DP_UUID(pool_info->spi_id));
		rdb_blob_sz = 0;
		rc = smd_rdb_get_blob_sz(pool_info->spi_id, &rdb_blob_sz);
		if (rc && (rc != -DER_NONEXIST)) {
			D_ERROR(DF_UUID": failed to extract the size of rdb file: "DF_RC"\n",
				DP_UUID(pool_info->spi_id), DP_RC(rc));
			goto out;
		}

		D_ASSERT(pool_info->spi_scm_sz > 0);
		rc = ds_mgmt_tgt_recreate(pool_info->spi_id, pool_info->spi_scm_sz,
					  pool_info->spi_tgt_cnt[SMD_DEV_TYPE_META],
					  pool_info->spi_tgts[SMD_DEV_TYPE_META], rdb_blob_sz,
					  dss_storage_path, dss_bind_to_xstream_cpuset);
		if (rc)
			goto out;
	}
out:
	d_list_for_each_entry_safe(pool_info, tmp, &pool_list, spi_link) {
		d_list_del(&pool_info->spi_link);
		/* Frees spi_tgts, spi_blobs, and pool_info */
		smd_pool_free_info(pool_info);
	}
	return rc;
}

int
ds_mgmt_tgt_setup(void)
{
	mode_t	stored_mode;
	int	rc;

	/** create the path string */
	D_ASPRINTF(newborns_path, "%s/" DIR_NEWBORNS "", dss_storage_path);
	if (newborns_path == NULL)
		D_GOTO(err, rc = -DER_NOMEM);
	D_ASPRINTF(zombies_path, "%s/" DIR_ZOMBIES "", dss_storage_path);
	if (zombies_path == NULL)
		D_GOTO(err_newborns, rc = -DER_NOMEM);

	stored_mode = umask(0);
	/** create NEWBORNS directory if it does not exist already */
	rc = mkdir(newborns_path, DEFAULT_DIR_PERM);
	if (rc < 0 && errno != EEXIST) {
		D_ERROR("failed to create NEWBORNS dir: %d\n", errno);
		umask(stored_mode);
		D_GOTO(err_zombies, rc = daos_errno2der(errno));
	}

	/** create ZOMBIES directory if it does not exist already */
	rc = mkdir(zombies_path, DEFAULT_DIR_PERM);
	if (rc < 0 && errno != EEXIST) {
		D_ERROR("failed to create ZOMBIES dir: %d\n", errno);
		umask(stored_mode);
		D_GOTO(err_zombies, rc = daos_errno2der(errno));
	}
	umask(stored_mode);

	/** remove leftover from previous runs */
	cleanup_leftover_pools(false);

	if (bio_nvme_configured(SMD_DEV_TYPE_META)) {
		rc = recreate_pooltgts();
		if (rc) {
			D_ERROR("failed to create pool tgts: "DF_RC"\n", DP_RC(rc));
			goto err_zombies;
		}
	}

	/* Create-side synchronization: create mutex/cv + in-flight create hash. */
	D_ALLOC_PTR(pooltgts);
	if (pooltgts == NULL) {
		D_GOTO(err_zombies, rc = -DER_NOMEM);
	}

	rc = ABT_mutex_create(&pooltgts->dpt_create_mutex);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create create mutex: %d\n", rc);
		rc = dss_abterr2der(rc);
		goto err_pooltgts_alloc;
	}

	rc = ABT_cond_create(&pooltgts->dpt_create_cv);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create create cv: %d\n", rc);
		rc = dss_abterr2der(rc);
		goto err_create_mutex;
	}

	/* Destroy-side synchronization: destroy mutex/cv + in-flight destroy hash. */
	rc = ABT_mutex_create(&pooltgts->dpt_destroy_mutex);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create destroy mutex: %d\n", rc);
		rc = dss_abterr2der(rc);
		goto err_create_cv;
	}

	rc = ABT_cond_create(&pooltgts->dpt_destroy_cv);
	if (rc != ABT_SUCCESS) {
		D_ERROR("failed to create destroy cv: %d\n", rc);
		rc = dss_abterr2der(rc);
		goto err_destroy_mutex;
	}

	rc = d_hash_table_create_inplace(D_HASH_FT_NOLOCK, 6 /* bits */,
					 NULL /* priv */, &pooltgts_hops,
					 &pooltgts->dpt_creates_ht);
	if (rc) {
		D_ERROR("failed to create hash table (creates) "DF_RC"\n",
			DP_RC(rc));
		goto err_destroy_cv;
	}

	rc = d_hash_table_create_inplace(D_HASH_FT_NOLOCK, 6 /* bits */, NULL /* priv */,
					 &pooltgts_destroy_hops, &pooltgts->dpt_destroys_ht);
	if (rc) {
		D_ERROR("failed to create hash table (destroys) " DF_RC "\n", DP_RC(rc));
		goto err_creates_ht;
	}

	rc = subtree_destroy(newborns_path);
	if (rc)
		/** only log error, will try again next time */
		D_ERROR("failed to cleanup NEWBORNS dir: %d, will try again\n",
			rc);
	rc = subtree_destroy(zombies_path);
	if (rc)
		/** only log error, will try again next time */
		D_ERROR("failed to cleanup ZOMBIES dir: %d, will try again\n",
			rc);
	return 0;

err_creates_ht:
	d_hash_table_destroy_inplace(&pooltgts->dpt_creates_ht, true);
err_destroy_cv:
	ABT_cond_free(&pooltgts->dpt_destroy_cv);
err_destroy_mutex:
	ABT_mutex_free(&pooltgts->dpt_destroy_mutex);

err_create_cv:
	ABT_cond_free(&pooltgts->dpt_create_cv);
err_create_mutex:
	ABT_mutex_free(&pooltgts->dpt_create_mutex);
err_pooltgts_alloc:
	D_FREE(pooltgts);
err_zombies:
	D_FREE(zombies_path);
err_newborns:
	D_FREE(newborns_path);
err:
	return rc;
}

void
ds_mgmt_tgt_cleanup(void)
{
	int rc;

	rc = d_hash_table_destroy_inplace(&pooltgts->dpt_creates_ht, true);
	if (rc) {
		D_ERROR("failed to destroy table: dpt_creates_ht: "DF_RC"\n",
			DP_RC(rc));
	}
	rc = d_hash_table_destroy_inplace(&pooltgts->dpt_destroys_ht, true);
	if (rc) {
		D_ERROR("failed to destroy table: dpt_destroys_ht: " DF_RC "\n", DP_RC(rc));
	}
	ABT_cond_free(&pooltgts->dpt_destroy_cv);
	ABT_mutex_free(&pooltgts->dpt_destroy_mutex);
	ABT_cond_free(&pooltgts->dpt_create_cv);
	ABT_mutex_free(&pooltgts->dpt_create_mutex);
	D_FREE(pooltgts);
	D_FREE(zombies_path);
	D_FREE(newborns_path);
}

struct vos_pool_arg {
	uuid_t		vpa_uuid;
	daos_size_t	vpa_scm_size;
	daos_size_t	vpa_nvme_size;
	daos_size_t	vpa_meta_size;
};

static int
tgt_vos_create_one(void *varg)
{
	struct dss_module_info	*info = dss_get_module_info();
	struct vos_pool_arg	*vpa = varg;
	char			*path = NULL;
	int			 rc;

	rc = ds_mgmt_file(newborns_path, vpa->vpa_uuid, VOS_FILE, &info->dmi_tgt_id, &path);
	if (rc)
		return rc;

	rc = vos_pool_create(path, (unsigned char *)vpa->vpa_uuid, vpa->vpa_scm_size,
			     vpa->vpa_nvme_size, vpa->vpa_meta_size, 0 /* flags */,
			     ds_pool_get_vos_df_version_default(), NULL);
	if (rc)
		D_ERROR(DF_UUID": failed to init vos pool %s: %d\n",
			DP_UUID(vpa->vpa_uuid), path, rc);

	D_FREE(path);
	return rc;
}

int
ds_mgmt_tgt_create_post_reply(crt_rpc_t *rpc, void *priv)
{
	struct mgmt_tgt_create_out	*tc_out;

	tc_out = crt_reply_get(rpc);
	D_FREE(tc_out->tc_ranks.ca_arrays);

	return 0;
}

int
ds_mgmt_tgt_create_aggregator(crt_rpc_t *source, crt_rpc_t *result,
			      void *priv)
{
	struct mgmt_tgt_create_out	*tc_out;
	struct mgmt_tgt_create_out	*ret_out;
	d_rank_t			*tc_ranks;
	unsigned int			tc_ranks_nr;
	d_rank_t			*ret_ranks;
	unsigned int			ret_ranks_nr;
	d_rank_t			*new_ranks;
	unsigned int			new_ranks_nr;
	int				i;

	tc_out = crt_reply_get(source);
	tc_ranks = tc_out->tc_ranks.ca_arrays;
	tc_ranks_nr = tc_out->tc_ranks.ca_count;

	ret_out = crt_reply_get(result);
	ret_ranks = ret_out->tc_ranks.ca_arrays;
	ret_ranks_nr = ret_out->tc_ranks.ca_count;

	if (tc_out->tc_rc != 0)
		ret_out->tc_rc = tc_out->tc_rc;
	if (tc_ranks_nr == 0)
		return 0;

	new_ranks_nr = ret_ranks_nr + tc_ranks_nr;

	D_ALLOC_ARRAY(new_ranks, new_ranks_nr);
	if (new_ranks == NULL)
		return -DER_NOMEM;

	for (i = 0; i < new_ranks_nr; i++) {
		if (i < ret_ranks_nr)
			new_ranks[i] = ret_ranks[i];
		else
			new_ranks[i] = tc_ranks[i - ret_ranks_nr];
	}

	D_FREE(ret_ranks);

	ret_out->tc_ranks.ca_arrays = new_ranks;
	ret_out->tc_ranks.ca_count = new_ranks_nr;
	return 0;
}

struct tgt_create_args {
	char			*tca_newborn;
	char			*tca_path;
	struct ds_pooltgts_create_rec *tca_ptrec;
	struct dss_xstream	*tca_dx;
	daos_size_t		 tca_scm_size;
	daos_size_t		 tca_nvme_size;
	int			 tca_rc;
};

static void *
tgt_create_preallocate(void *arg)
{
	struct tgt_create_args  *tca = arg;
	int			 rc;

	(void)dss_xstream_set_affinity(tca->tca_dx);

	/** generate path to the target directory */
	rc = ds_mgmt_file(dss_storage_path, tca->tca_ptrec->dptr_uuid, NULL, NULL, &tca->tca_path);
	if (rc)
		goto out;

	/** check whether the target already exists */
	rc = access(tca->tca_path, F_OK);
	if (rc >= 0) {
		/** target already exists, let's reuse it for idempotence */

		/**
		 * flush again in case the previous one in tgt_create()
		 * failed
		 */
		rc = ds_mgmt_dir_fsync(tca->tca_path);
		D_DEBUG(DB_MGMT, "reuse existing tca_path: %s, dir_fsync rc: "DF_RC"\n",
			tca->tca_path, DP_RC(rc));
	} else if (errno == ENOENT) { /** target doesn't exist, create one */
		/** create the pool directory under NEWBORNS */
		rc = ds_mgmt_file(newborns_path, tca->tca_ptrec->dptr_uuid, NULL, NULL,
				  &tca->tca_newborn);
		if (rc)
			goto out;

		rc = mkdir(tca->tca_newborn, DEFAULT_DIR_PERM);
		if (rc < 0 && errno != EEXIST) {
			rc = daos_errno2der(errno);
			D_ERROR("failed to created pool directory: "DF_RC"\n",
				DP_RC(rc));
			/* avoid tgt_destroy(), nothing to do */
			D_FREE(tca->tca_newborn);
			goto out;
		}

		/** create VOS files */

		/**
		 * Create one VOS file per execution stream
		 * 16MB minimum per pmemobj file (SCM partition)
		 */
		D_ASSERT(dss_tgt_nr > 0);
		D_ASSERT((tca->tca_scm_size / dss_tgt_nr) >= (1 << 24));
		if (!bio_nvme_configured(SMD_DEV_TYPE_META)) {
			rc = ds_mgmt_tgt_preallocate_sequential(tca->tca_ptrec->dptr_uuid,
								tca->tca_scm_size / dss_tgt_nr,
								dss_tgt_nr, newborns_path);
		} else {
			rc = ds_mgmt_tgt_preallocate_parallel(
			    tca->tca_ptrec->dptr_uuid, tca->tca_scm_size / dss_tgt_nr, dss_tgt_nr,
			    &tca->tca_ptrec->cancel_create, newborns_path,
			    dss_bind_to_xstream_cpuset, NULL);
		}
		if (rc)
			goto out;
	} else {
		rc = daos_errno2der(errno);
	}
out:
	tca->tca_rc = rc;

	return NULL;
}

static int tgt_destroy(uuid_t pool_uuid, char *path);

/**
 * RPC handler for target creation
 */
void
ds_mgmt_hdlr_tgt_create(crt_rpc_t *tc_req)
{
	struct mgmt_tgt_create_in	*tc_in;
	struct mgmt_tgt_create_out	*tc_out;
	struct tgt_create_args		 tca = {0};
	d_rank_t			*rank = NULL;
	pthread_t			 thread;
	bool				 canceled_thread = false;
	int				 rc = 0;
	size_t                           tgt_scm_sz;
	size_t                           tgt_meta_sz;

	/** incoming request buffer */
	tc_in = crt_req_get(tc_req);
	D_DEBUG(DB_MGMT, DF_UUID": processing rpc %p\n",
		DP_UUID(tc_in->tc_pool_uuid), tc_req);

	/** reply buffer */
	tc_out = crt_reply_get(tc_req);
	D_ASSERT(tc_in != NULL && tc_out != NULL);

	if (DAOS_FAIL_CHECK(DAOS_MGMT_TGT_CREATE_FAIL))
		D_GOTO(out_reply, rc = -DER_IO);

	/* cleanup lingering pools to free up space */
	cleanup_leftover_pools(true);

	/** insert record in dpt_creates_ht hash table (creates in progress) */
	D_ALLOC_PTR(tca.tca_ptrec);
	if (tca.tca_ptrec == NULL)
		D_GOTO(out_reply, rc = -DER_NOMEM);
	uuid_copy(tca.tca_ptrec->dptr_uuid, tc_in->tc_pool_uuid);
	tca.tca_ptrec->cancel_create = false;
	ABT_mutex_lock(pooltgts->dpt_create_mutex);
	rc = d_hash_rec_insert(&pooltgts->dpt_creates_ht,
			       tca.tca_ptrec->dptr_uuid, sizeof(uuid_t),
			       &tca.tca_ptrec->dptr_hlink, true);
	ABT_mutex_unlock(pooltgts->dpt_create_mutex);
	if (rc == -DER_EXIST) {
		D_ERROR(DF_UUID": already creating or cleaning up\n",
			DP_UUID(tc_in->tc_pool_uuid));
		D_GOTO(out_rec, rc = -DER_AGAIN);
	} else if (rc) {
		D_ERROR(DF_UUID": failed insert dpt_creates_ht: "DF_RC"\n",
			DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
		goto out_rec;
	}
	D_DEBUG(DB_MGMT, DF_UUID": record inserted to dpt_creates_ht\n",
		DP_UUID(tca.tca_ptrec->dptr_uuid));

	/*
	 * Racing with any in-flight destroy of the same pool UUID is not allowed: it could destroy
	 * the new targets or leave remnants of the previous attempt behind (DER_EXIST). Waiting
	 * with our record already in dpt_creates_ht lets a destroy sent after this create cancel
	 * us instead of running concurrently with us, hence the cancel check after each wake-up.
	 */
	ABT_mutex_lock(pooltgts->dpt_destroy_mutex);
	while (d_hash_rec_find(&pooltgts->dpt_destroys_ht, tc_in->tc_pool_uuid, sizeof(uuid_t)) !=
	       NULL) {
		if (tca.tca_ptrec->cancel_create) {
			D_DEBUG(DB_MGMT, DF_UUID ": canceled while waiting for in-flight destroy\n",
				DP_UUID(tc_in->tc_pool_uuid));
			ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);
			D_GOTO(out, rc = -DER_CANCELED);
		}
		D_INFO(DF_UUID ": waiting for in-flight target destroy before creating\n",
		       DP_UUID(tc_in->tc_pool_uuid));
		ABT_cond_wait(pooltgts->dpt_destroy_cv, pooltgts->dpt_destroy_mutex);
	}
	ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);

	tgt_scm_sz  = tc_in->tc_scm_size / dss_tgt_nr;
	tgt_meta_sz = tc_in->tc_meta_size / dss_tgt_nr;
	rc          = vos_pool_roundup_size(&tgt_scm_sz, &tgt_meta_sz);
	if (rc) {
		D_ERROR(DF_UUID": failed to roundup the vos size: "DF_RC"\n",
			DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
		goto out;
	}
	tc_in->tc_scm_size  = tgt_scm_sz * dss_tgt_nr;
	tc_in->tc_meta_size = tgt_meta_sz * dss_tgt_nr;

	tca.tca_scm_size  = tc_in->tc_scm_size;
	tca.tca_nvme_size = tc_in->tc_nvme_size;
	tca.tca_dx = dss_current_xstream();
	rc = pthread_create(&thread, NULL, tgt_create_preallocate, &tca);
	if (rc) {
		rc = daos_errno2der(rc);
		D_ERROR(DF_UUID": failed to create thread for target file "
			"creation: "DF_RC"\n", DP_UUID(tc_in->tc_pool_uuid),
			DP_RC(rc));
		goto out;
	}

	for (;;) {
		void *res;

		/* Cancel thread if tgt destroy occurs before done. */
		if (!canceled_thread && tca.tca_ptrec->cancel_create) {
			D_DEBUG(DB_MGMT, DF_UUID": received cancel request\n",
				DP_UUID(tc_in->tc_pool_uuid));
			rc = pthread_cancel(thread);
			if (rc) {
				rc = daos_errno2der(rc);
				D_ERROR("pthread_cancel failed: "DF_RC"\n",
					DP_RC(rc));
				break;
			}
			canceled_thread = true;
		}

		/* Try to join with thread - either canceled or normal exit. */
		rc = pthread_tryjoin_np(thread, &res);
		if (rc == 0) {
			rc = canceled_thread ? -DER_CANCELED : tca.tca_rc;
			break;
		}
		ABT_thread_yield();
	}
	/* check the result of tgt_create_preallocate() */
	if (rc == -DER_CANCELED) {
		D_DEBUG(DB_MGMT, DF_UUID": tgt preallocate thread canceled\n",
			DP_UUID(tc_in->tc_pool_uuid));
		goto out;
	} else if (rc) {
		D_ERROR(DF_UUID": tgt preallocate thread failed, "DF_RC"\n",
			DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
		goto out;
	} else {
		D_INFO(DF_UUID": tgt preallocate thread succeeded\n", DP_UUID(tc_in->tc_pool_uuid));
	}

	if (tca.tca_newborn != NULL) {
		struct vos_pool_arg vpa = {0};

		/* clear any orphaned blobs that are associated with this uuid */
		rc = clear_vos_pool(tc_in->tc_pool_uuid);
		if (rc != 0) {
			DL_ERROR(rc, DF_UUID ": failed to clear orphan blobs",
				 DP_UUID(tc_in->tc_pool_uuid));
			goto out;
		}

		D_ASSERT(dss_tgt_nr > 0);
		uuid_copy(vpa.vpa_uuid, tc_in->tc_pool_uuid);
		/* A zero size accommodates the existing file */
		vpa.vpa_scm_size  = 0;
		vpa.vpa_nvme_size = tc_in->tc_nvme_size / dss_tgt_nr;
		vpa.vpa_meta_size = tc_in->tc_meta_size / dss_tgt_nr;
		rc = dss_thread_collective(tgt_vos_create_one, &vpa, DSS_ULT_DEEP_STACK);
		if (rc) {
			D_ERROR(DF_UUID": thread collective tgt_vos_create_one failed, "DF_RC"\n",
				DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
			goto out;
		}

		/** ready for prime time, move away from NEWBORNS dir */
		rc = rename(tca.tca_newborn, tca.tca_path);
		if (rc < 0) {
			rc = daos_errno2der(errno);
			D_ERROR("failed to rename pool directory: "DF_RC"\n",
				DP_RC(rc));
			goto out;
		}

		/** make sure the rename is persistent */
		(void)ds_mgmt_dir_fsync(tca.tca_path);
		/** Mark the pool as ready in smd */
		smd_pool_mark_ready(tc_in->tc_pool_uuid);
	}

	D_ALLOC_PTR(rank);
	if (rank == NULL)
		D_GOTO(out, rc = -DER_NOMEM);

	rc = crt_group_rank(NULL, rank);
	if (rc)
		D_GOTO(out, rc);
	tc_out->tc_ranks.ca_arrays = rank;
	tc_out->tc_ranks.ca_count  = 1;

	rc = ds_pool_start(tc_in->tc_pool_uuid, false, false);
	if (rc) {
		D_ERROR(DF_UUID": failed to start pool: "DF_RC"\n",
			DP_UUID(tc_in->tc_pool_uuid), DP_RC(rc));
		D_GOTO(out, rc);
	} else {
		D_INFO(DF_UUID": started pool\n", DP_UUID(tc_in->tc_pool_uuid));
	}
out:
	if (rc && tca.tca_newborn != NULL) {
		/*
		 * Ensure partially created resources (e.g., SPDK blobs)
		 * not leaked
		 */
		(void)tgt_destroy(tca.tca_ptrec->dptr_uuid,
				  tca.tca_newborn);
		D_DEBUG(DB_MGMT, DF_UUID": cleaned up failed create targets\n",
			DP_UUID(tc_in->tc_pool_uuid));
	}
	D_FREE(tca.tca_newborn);
	D_FREE(tca.tca_path);
	ABT_mutex_lock(pooltgts->dpt_create_mutex);
	d_hash_rec_delete_at(&pooltgts->dpt_creates_ht,
			     &tca.tca_ptrec->dptr_hlink);
	ABT_cond_signal(pooltgts->dpt_create_cv);
	ABT_mutex_unlock(pooltgts->dpt_create_mutex);
	D_DEBUG(DB_MGMT, DF_UUID" record removed from dpt_creates_ht\n",
		DP_UUID(tca.tca_ptrec->dptr_uuid));
out_rec:
	D_FREE(tca.tca_ptrec);
out_reply:
	tc_out->tc_rc = rc;
	rc = crt_reply_send(tc_req);
	if (rc)
		D_FREE(rank);
}

struct vos_unlink_arg {
	pthread_t vua_thread;
	char     *vua_path;
	int       vua_tgt_id;
	int       vua_rc;
};

static void *
vos_unlink_thread(void *varg)
{
	struct vos_unlink_arg *arg = varg;

	dss_bind_to_xstream_cpuset(arg->vua_tgt_id);
	if (unlink(arg->vua_path) != 0 && errno != ENOENT) {
		arg->vua_rc = daos_errno2der(errno);
		DL_ERROR(arg->vua_rc, "failed to remove %s", arg->vua_path);
	}
	return NULL;
}

/*
 * Free the VOS files with one thread per target, as ds_mgmt_tgt_preallocate_parallel() creates
 * them. Each thread is bound to its target, or all would inherit the CPU of the caller.
 */
static int
vos_files_unlink_parallel(const char *dir)
{
	struct vos_unlink_arg *args;
	int                    nr;
	int                    i;
	int                    rc = 0;

	D_ALLOC_ARRAY(args, dss_tgt_nr);
	if (args == NULL)
		return -DER_NOMEM;
	for (nr = 0; nr < dss_tgt_nr; nr++) {
		args[nr].vua_tgt_id = nr;
		D_ASPRINTF(args[nr].vua_path, "%s/" VOS_FILE "%d", dir, nr);
		if (args[nr].vua_path == NULL) {
			rc = -DER_NOMEM;
			break;
		}
		rc = pthread_create(&args[nr].vua_thread, NULL, vos_unlink_thread, &args[nr]);
		if (rc != 0) {
			rc = daos_errno2der(rc);
			D_FREE(args[nr].vua_path);
			break;
		}
	}
	for (i = 0; i < nr; i++) {
		pthread_join(args[i].vua_thread, NULL);
		if (rc == 0)
			rc = args[i].vua_rc;
		D_FREE(args[i].vua_path);
	}
	D_FREE(args);
	return rc;
}

static void *
tgt_destroy_cleanup(void *arg)
{
	struct tgt_destroy_args	*tda = arg;
	char			*zombie;
	int			 rc;

	(void)dss_xstream_set_affinity(tda->tda_dx);

	/** move target directory to ZOMBIES */
	rc = ds_mgmt_file(zombies_path, tda->tda_id.uuid, NULL, NULL, &zombie);
	if (rc)
		goto out;

	rc = rename(tda->tda_path, zombie);
	if (rc < 0) {
		rc = daos_errno2der(errno);
		D_ERROR("Failed to rename %s to %s: "DF_RC"\n",
			tda->tda_path, zombie, DP_RC(rc));
		goto out;
	}

	/** make sure the rename is persistent */
	(void)ds_mgmt_dir_fsync(zombie);
	D_INFO(DF_UUID ": moved %s to %s\n", DP_UUID(tda->tda_id.uuid), tda->tda_path, zombie);

	/**
	 * once successfully moved to the ZOMBIES directory, the target will
	 * take care of retrying on failure and thus always report success to
	 * the caller.
	 */
	if (tda->tda_rc == 0) {
		if (bio_nvme_configured(SMD_DEV_TYPE_META)) {
			int unlink_rc = vos_files_unlink_parallel(zombie);

			if (unlink_rc != 0)
				DL_WARN(unlink_rc,
					DF_UUID ": failed to remove the VOS files in parallel",
					DP_UUID(tda->tda_id.uuid));
		}
		/** remove the rest: the RDB file, and any VOS file that is still there */
		(void)subtree_destroy(zombie);
		(void)rmdir(zombie);
		D_INFO(DF_UUID ": removed %s\n", DP_UUID(tda->tda_id.uuid), zombie);
	} else {
		D_INFO("Defer cleanup for lingering pool:"DF_UUID"\n",
		       DP_UUID(tda->tda_id.uuid));
	}
out:
	D_FREE(zombie);
	tda->tda_rc = rc;
	return NULL;
}

static int
tgt_destroy(uuid_t pool_uuid, char *path)
{
	struct tgt_destroy_args	 tda = {0};
	struct tgt_kill_arg	 arg;
	pthread_t		 thread;
	int			 rc;

	/* destroy blobIDs first */
	uuid_copy(arg.pool_uuid, pool_uuid);
	arg.flags = 0;
	rc = dss_thread_collective(tgt_kill_pool, &arg, 0);
	if (rc && rc != -DER_BUSY)
		goto out;

	uuid_copy(tda.tda_id.uuid, pool_uuid);
	tda.tda_path = path;
	tda.tda_rc   = rc;
	tda.tda_dx   = dss_current_xstream();
	rc = pthread_create(&thread, NULL, tgt_destroy_cleanup, &tda);
	if (rc) {
		rc = daos_errno2der(errno);
		D_ERROR(DF_UUID": failed to create thread for target file "
			"cleanup: "DF_RC"\n", DP_UUID(pool_uuid),
			DP_RC(rc));
		goto out;
	}

	for (;;) {
		void *res;

		/* Try to join with thread - either canceled or normal exit. */
		rc = pthread_tryjoin_np(thread, &res);
		if (rc == 0) {
			rc = (res == PTHREAD_CANCELED) ? -DER_CANCELED : tda.tda_rc;
			break;
		}
		ABT_thread_yield();
	}
out:
	if (rc)
		D_ERROR(DF_UUID": tgt_destroy_cleanup() thread failed, "DF_RC"\n",
			DP_UUID(pool_uuid), DP_RC(rc));
	else
		D_INFO(DF_UUID": tgt_destroy_cleanup() thread finished\n", DP_UUID(pool_uuid));
	return rc;
}

/**
 * RPC handler for target destroy
 */
void
ds_mgmt_hdlr_tgt_destroy(crt_rpc_t *td_req)
{
	struct mgmt_tgt_destroy_in	*td_in;
	struct mgmt_tgt_destroy_out	*td_out;
	struct ds_pooltgts_destroy_rec  *dtrec = NULL;
	char                            *path  = NULL;
	int				 rc;
	bool                             destroy_registered = false;

	/** incoming request buffer */
	td_in = crt_req_get(td_req);
	D_DEBUG(DB_MGMT, DF_UUID": processing rpc %p\n",
		DP_UUID(td_in->td_pool_uuid), td_req);

	/** reply buffer */
	td_out = crt_reply_get(td_req);
	D_ASSERT(td_in != NULL && td_out != NULL);

	/*
	 * If create is in flight for this UUID, request cancel and wait until the
	 * create handler removes its record from dpt_creates_ht.
	 */
	ABT_mutex_lock(pooltgts->dpt_create_mutex);
	do {
		d_list_t		*rec = NULL;
		struct ds_pooltgts_create_rec *ptrec = NULL;
		uint32_t		 nreqs = 0;

		rec = d_hash_rec_find(&pooltgts->dpt_creates_ht,
				      td_in->td_pool_uuid, sizeof(uuid_t));
		if (!rec)
			break;

		ptrec = pooltgts_create_obj(rec);
		nreqs++;
		D_DEBUG(DB_MGMT, DF_UUID": busy creating tgts, ask to cancel "
			"(request %u)\n", DP_UUID(td_in->td_pool_uuid), nreqs);
		ptrec->cancel_create = true;
		ABT_cond_wait(pooltgts->dpt_create_cv, pooltgts->dpt_create_mutex);
	} while (1);
	ABT_mutex_unlock(pooltgts->dpt_create_mutex);

	/*
	 * Serialize destroy handlers for the same pool UUID. The first destroy
	 * inserts into dpt_destroys_ht and proceeds; later destroy requests wait.
	 */
	ABT_mutex_lock(pooltgts->dpt_destroy_mutex);
	do {
		d_list_t *rec;

		rec = d_hash_rec_find(&pooltgts->dpt_destroys_ht, td_in->td_pool_uuid,
				      sizeof(uuid_t));
		if (rec != NULL) {
			D_DEBUG(DB_MGMT, DF_UUID ": waiting for in-flight target destroy\n",
				DP_UUID(td_in->td_pool_uuid));
			ABT_cond_wait(pooltgts->dpt_destroy_cv, pooltgts->dpt_destroy_mutex);
			continue;
		}

		D_ALLOC_PTR(dtrec);
		if (dtrec == NULL) {
			rc = -DER_NOMEM;
			ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);
			goto out;
		}
		uuid_copy(dtrec->dptr_uuid, td_in->td_pool_uuid);

		rc = d_hash_rec_insert(&pooltgts->dpt_destroys_ht, dtrec->dptr_uuid, sizeof(uuid_t),
				       &dtrec->dptr_hlink, true);
		if (rc != 0) {
			D_FREE(dtrec);
			dtrec = NULL;
			ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);
			goto out;
		}

		destroy_registered = true;
		break;
	} while (1);
	ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);

	D_INFO(DF_UUID ": ready to destroy targets\n", DP_UUID(td_in->td_pool_uuid));

	if (engine_in_check()) {
		rc = chk_engine_pool_stop(td_in->td_pool_uuid, true);
		if (rc != 0) {
			D_ERROR(DF_UUID": failed to stop check engine on pool: "DF_RC"\n",
				DP_UUID(td_in->td_pool_uuid), DP_RC(rc));
			goto out;
		}
	}

	rc = ds_pool_stop(td_in->td_pool_uuid);
	if (rc != 0)
		goto out;

	/*
	 * Emulate a slow rank whose pool is stopped but whose target files are not removed yet
	 * (the window in which a retried create of the same UUID used to hit DER_EXIST).
	 */
	if (DAOS_FAIL_CHECK(DAOS_MGMT_TGT_DESTROY_SLOW)) {
		uint64_t delay_ms = daos_fail_value_get();

		if (delay_ms == 0)
			delay_ms = DAOS_FAIL_DELAY_DEFAULT_MS;
		D_INFO(DF_UUID ": fault injection: delaying target destroy by " DF_U64 " ms\n",
		       DP_UUID(td_in->td_pool_uuid), delay_ms);
		dss_sleep(delay_ms);
	}

	/** generate path to the target directory */
	rc = ds_mgmt_file(dss_storage_path, td_in->td_pool_uuid, NULL, NULL, &path);
	if (rc != 0)
		goto out;

	/** check whether the target exists */
	rc = access(path, F_OK);
	if (rc >= 0) {
		/** target is still there, destroy it */
		rc = vos_pool_kill(td_in->td_pool_uuid, VOS_POF_RDB);
		if (rc != 0 && rc != -DER_BUSY) {
			D_ERROR(DF_UUID": kill pool service VOS pool: "DF_RC"\n",
				DP_UUID(td_in->td_pool_uuid), DP_RC(rc));
			goto out;
		}
		rc = tgt_destroy(td_req->cr_input, path);
	} else if (errno == ENOENT) {
		char	*zombie;

		/**
		 * target is gone already, report success for idempotence
		 * that said, the previous flush in tgt_destroy() might have
		 * failed, so flush again.
		 */
		rc = ds_mgmt_file(zombies_path, td_in->td_pool_uuid, NULL, NULL, &zombie);
		if (rc != 0)
			goto out;
		rc = ds_mgmt_dir_fsync(zombie);
		if (rc == -DER_NONEXIST)
			rc = 0;
		D_FREE(zombie);
	} else {
		rc = daos_errno2der(errno);
	}

out:
	D_FREE(path);
	if (destroy_registered) {
		ABT_mutex_lock(pooltgts->dpt_destroy_mutex);
		d_hash_rec_delete_at(&pooltgts->dpt_destroys_ht, &dtrec->dptr_hlink);
		ABT_cond_broadcast(pooltgts->dpt_destroy_cv);
		ABT_mutex_unlock(pooltgts->dpt_destroy_mutex);
	}
	D_FREE(dtrec);
	td_out->td_rc = rc;
	crt_reply_send(td_req);
}

int
ds_mgmt_tgt_destroy_aggregator(crt_rpc_t *source, crt_rpc_t *result, void *priv)
{
	struct mgmt_tgt_destroy_out *out_source = crt_reply_get(source);
	struct mgmt_tgt_destroy_out *out_result = crt_reply_get(result);

	if (out_source->td_rc != 0)
		out_result->td_rc = out_source->td_rc;
	return 0;
}

/**
 * Set parameter on a single target.
 */
void
ds_mgmt_tgt_params_set_hdlr(crt_rpc_t *rpc)
{
	struct mgmt_tgt_params_set_in	*in;
	struct mgmt_tgt_params_set_out	*out;
	int rc;

	in = crt_req_get(rpc);
	D_ASSERT(in != NULL);

	rc = dss_parameters_set(in->tps_key_id, in->tps_value);
	if (rc == 0 && in->tps_key_id == DMG_KEY_FAIL_LOC) {
		D_DEBUG(DB_MGMT, "Set param DMG_KEY_FAIL_VALUE=%"PRIu64"\n",
			in->tps_value_extra);
		rc = dss_parameters_set(DMG_KEY_FAIL_VALUE,
					in->tps_value_extra);
	}
	if (rc)
		D_ERROR("Set parameter failed key_id %d: rc %d\n",
			 in->tps_key_id, rc);

	out = crt_reply_get(rpc);
	out->srv_rc = rc;
	crt_reply_send(rpc);
}

static int
tgt_profile_task(void *arg)
{
	struct mgmt_profile_in *in = arg;
	int rc = 0;

	if (in->p_op == MGMT_PROFILE_START)
		rc = srv_profile_start(in->p_path, in->p_avg);
	else
		rc = srv_profile_stop();

	D_DEBUG(DB_MGMT, "profile task: rc "DF_RC"\n", DP_RC(rc));
	return rc;
}

/**
 * start/stop profile on a single target.
 */
void
ds_mgmt_tgt_profile_hdlr(crt_rpc_t *rpc)
{
	struct mgmt_profile_in	*in;
	struct mgmt_profile_out	*out;
	int rc;

	in = crt_req_get(rpc);
	D_ASSERT(in != NULL);

	rc = dss_task_collective(tgt_profile_task, in, 0);

	out = crt_reply_get(rpc);
	out->p_rc = rc;
	crt_reply_send(rpc);
}

/**
 * Do Mark on a single target.
 */
void
ds_mgmt_tgt_mark_hdlr(crt_rpc_t *rpc)
{
	struct mgmt_mark_in	*in;
	struct mgmt_mark_out	*out;

	in = crt_req_get(rpc);
	D_ASSERT(in != NULL);

	D_DEBUG(DB_TRACE, "Mark trace %s.\n", in->m_mark);

	out = crt_reply_get(rpc);
	out->m_rc = 0;
	crt_reply_send(rpc);
}

int
ds_mgmt_tgt_map_update_pre_forward(crt_rpc_t *rpc, void *arg)
{
	struct mgmt_tgt_map_update_in  *in = crt_req_get(rpc);

	return ds_mgmt_group_update(in->tm_servers.ca_arrays, in->tm_servers.ca_count,
				    in->tm_map_version);
}

void
ds_mgmt_hdlr_tgt_map_update(crt_rpc_t *rpc)
{
	struct mgmt_tgt_map_update_in  *in = crt_req_get(rpc);
	struct mgmt_tgt_map_update_out *out = crt_reply_get(rpc);
	uint32_t			version;
	int				rc;

	/*
	 * If ds_mgmt_tgt_map_update_pre_forward succeeded, in->tm_map_version
	 * should be <= the system group version.
	 */
	rc = crt_group_version(NULL /* grp */, &version);
	D_ASSERTF(rc == 0, "%d\n", rc);
	if (in->tm_map_version > version)
		out->tm_rc = 1;

	crt_reply_send(rpc);
}

int
ds_mgmt_tgt_map_update_aggregator(crt_rpc_t *source, crt_rpc_t *result,
				  void *priv)
{
	struct mgmt_tgt_map_update_out *out_source = crt_reply_get(source);
	struct mgmt_tgt_map_update_out *out_result = crt_reply_get(result);

	out_result->tm_rc += out_source->tm_rc;
	return 0;
}

/**
 * RPC handler for pool shard destroy
 */
void
ds_mgmt_hdlr_tgt_shard_destroy(crt_rpc_t *req)
{
	struct mgmt_tgt_shard_destroy_in	*tsdi;
	struct mgmt_tgt_shard_destroy_out	*tsdo;
	char					*path = NULL;
	int					 rc = 0;

	tsdi = crt_req_get(req);
	tsdo = crt_reply_get(req);

	/*
	 * The being destroyed one must be down or downout, or not in the pool map.
	 * It is the RPC sponsor (PS leader)'s duty to guarantee that. Need not to
	 * stop the pool service.
	 */

	rc = ds_pool_child_stop(tsdi->tsdi_pool_uuid, true);
	if (rc != 0 && rc != -DER_NONEXIST)
		goto out;

	rc = ds_mgmt_file(dss_storage_path, tsdi->tsdi_pool_uuid, VOS_FILE, &tsdi->tsdi_shard_idx,
			  &path);
	if (rc == 0) {
		rc = unlink(path);
		if (rc < 0) {
			if (errno == ENOENT)
				rc = 0;
			else
				rc = daos_errno2der(errno);
		}

		D_FREE(path);
	}

out:
	D_DEBUG(DB_MGMT, "Processed rpc %p to destroy pool "DF_UUIDF" shard %u: "DF_RC"\n",
		req, DP_UUID(tsdi->tsdi_pool_uuid), tsdi->tsdi_shard_idx, DP_RC(rc));

	tsdo->tsdo_rc = rc;
	crt_reply_send(req);
}
