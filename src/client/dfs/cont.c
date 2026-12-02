/**
 * Copyright 2018-2024 Intel Corporation.
 * Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

/** DFS container operations */

#define D_LOGFAC DD_FAC(dfs)

#include <daos/pool.h>
#include <daos/container.h>
#include <daos/object.h>
#include <daos/common.h>

#include "dfs_internal.h"

static int
suggest_dfs_cs(daos_handle_t poh, daos_prop_t *prop, uint64_t rf, daos_oclass_id_t oc_id,
	       daos_size_t *cs)
{
	struct daos_oclass_attr *oc_attr;
	struct daos_prop_entry  *dpe;
	uint64_t                 ec_cell_size;
	uint32_t                 nr_grps;
	daos_size_t              base;
	int                      rc;

	/** No EC above RF 3, use default CS */
	if (rf > 3) {
		*cs = DFS_DEFAULT_CHUNK_SIZE;
		return 0;
	}

	if (oc_id == 0) {
		daos_obj_id_t oid       = {.hi = 0, .lo = 0};
		uint32_t      pa_domain = daos_cont_prop2redunlvl(prop);

		/** generate the oclass that would be used for file  */
		rc = daos_obj_generate_oid_by_rf(poh, rf, &oid, DAOS_OT_ARRAY_BYTE, OC_UNKNOWN, 0,
						 0, pa_domain);
		if (rc) {
			D_ERROR("daos_obj_generate_oid_by_rf() Failed: " DF_RC "\n", DP_RC(rc));
			return daos_der2errno(rc);
		}

		oc_attr = daos_oclass_attr_find(oid, &nr_grps);
		if (oc_attr == NULL)
			return EINVAL;
	} else {
		oc_attr = daos_oclass_id2attr(oc_id, &nr_grps);
		if (oc_attr == NULL)
			return EINVAL;
	}

	/** for Replication (including non-redundant), return the default chunk size - 1 MiB */
	if (oc_attr->ca_resil == DAOS_RES_REPL) {
		*cs = DFS_DEFAULT_CHUNK_SIZE;
		return 0;
	}

	/** query the EC cell size from container first */
	dpe = daos_prop_entry_get(prop, DAOS_PROP_CO_EC_CELL_SZ);
	if (dpe) {
		ec_cell_size = dpe->dpe_val;
	} else {
		daos_prop_t            *pool_prop;
		struct daos_prop_entry *entry;

		/** Check the EC Cell size property on pool */
		pool_prop = daos_prop_alloc(1);
		if (pool_prop == NULL)
			return ENOMEM;
		pool_prop->dpp_entries[0].dpe_type = DAOS_PROP_PO_EC_CELL_SZ;

		rc = daos_pool_query(poh, NULL, NULL, pool_prop, NULL);
		if (rc) {
			daos_prop_free(pool_prop);
			return daos_der2errno(rc);
		}
		entry = daos_prop_entry_get(pool_prop, DAOS_PROP_PO_EC_CELL_SZ);
		if (entry != NULL)
			ec_cell_size = entry->dpe_val;
		else
			ec_cell_size = DAOS_EC_CELL_DEF;
		daos_prop_free(pool_prop);
	}

	/** set the DFS chunk size to the the EC cell size x the number of data cells */
	base = oc_attr->u.ec.e_k * ec_cell_size;

	/*
	 * If the chunk size is still < than the default chunk size, bump it to be >=, but still a
	 * multiple of the EC cell size. Find the next multiple of EC_CELL_SIZE greater than
	 * DFS_DEFAULT_CHUNK_SIZE.
	 */
	if (base < DFS_DEFAULT_CHUNK_SIZE) {
		int nchunks;

		nchunks = DFS_DEFAULT_CHUNK_SIZE / base;
		if (DFS_DEFAULT_CHUNK_SIZE % base != 0)
			nchunks++;
		D_DEBUG(DB_TRACE,
			"Calculated chunk size (%zu) is smaller than %d, bump it by x %d\n", base,
			DFS_DEFAULT_CHUNK_SIZE, nchunks);
		*cs = nchunks * base;
	} else {
		*cs = base * 2;
	}
	D_DEBUG(DB_TRACE, "Setting the DFS chunk size of the container to %zu\n", *cs);
	return 0;
}

int
dfs_cont_create(daos_handle_t poh, uuid_t *cuuid, dfs_attr_t *attr, daos_handle_t *_coh,
		dfs_t **_dfs)
{
	daos_handle_t             coh, super_oh;
	struct dfs_entry          entry           = {0};
	daos_prop_t              *prop            = NULL;
	daos_oclass_hints_t       dir_oclass_hint = 0;
	uint64_t                  rf;
	daos_cont_info_t          co_info;
	dfs_t                    *dfs;
	dfs_attr_t                dattr = {0};
	char                      str[37];
	struct daos_prop_co_roots roots;
	int                       rc, rc2;
	struct daos_prop_entry   *dpe;
	struct daos_prop_entry   *roots_entry  = NULL;
	struct daos_prop_entry   *layout_entry = NULL;
	struct timespec           now;
	uint32_t                  cid_tf;
	uint32_t                  pa_domain;
	uint32_t                  prop_nr      = 0;
	uint32_t                  props_to_add = 0;
	int                       cont_tf;

	if (cuuid == NULL)
		return EINVAL;
	if (_dfs && _coh == NULL) {
		D_ERROR("Should pass a valid container handle pointer\n");
		return EINVAL;
	}

	if (attr != NULL && attr->da_props != NULL) {
		prop_nr = attr->da_props->dpp_nr;

		roots_entry = daos_prop_entry_get(attr->da_props, DAOS_PROP_CO_ROOTS);
		if (roots_entry == NULL)
			props_to_add++;

		layout_entry = daos_prop_entry_get(attr->da_props, DAOS_PROP_CO_LAYOUT_TYPE);
		if (layout_entry == NULL)
			props_to_add++;
	} else {
		/* roots and layout are still needed */
		props_to_add = 2;
	}
	prop_nr += props_to_add;

	prop = daos_prop_alloc(prop_nr);
	if (prop == NULL)
		return ENOMEM;

	if (attr != NULL && attr->da_props != NULL) {
		rc = daos_prop_copy(prop, attr->da_props);
		if (rc) {
			D_ERROR("failed to copy properties " DF_RC "\n", DP_RC(rc));
			D_GOTO(err_prop, rc = daos_der2errno(rc));
		}
	}

	/** check if RF factor is set on property */
	dpe = daos_prop_entry_get(prop, DAOS_PROP_CO_REDUN_FAC);
	if (!dpe) {
		rc = dc_pool_get_redunc(poh);
		if (rc < 0)
			D_GOTO(err_prop, rc = daos_der2errno(rc));
		rf = rc;
	} else {
		rf = dpe->dpe_val;
	}

	if (attr) {
		if (attr->da_oclass_id) {
			dattr.da_dir_oclass_id  = attr->da_oclass_id;
			dattr.da_file_oclass_id = attr->da_oclass_id;
			dattr.da_oclass_id      = attr->da_oclass_id;
		}
		if (attr->da_file_oclass_id)
			dattr.da_file_oclass_id = attr->da_file_oclass_id;
		if (attr->da_dir_oclass_id) {
			dattr.da_dir_oclass_id = attr->da_dir_oclass_id;
			if (daos_cid_is_ec(dattr.da_dir_oclass_id)) {
				D_WARN("EC object class for directories is not supported,"
				       " reverting to use default");
				dattr.da_dir_oclass_id = 0;
			}
		}

		/** check non default mode */
		if ((attr->da_mode & MODE_MASK) == DFS_RELAXED ||
		    (attr->da_mode & MODE_MASK) == DFS_BALANCED)
			dattr.da_mode = attr->da_mode;
		else
			dattr.da_mode = DFS_RELAXED;

		/** check non default chunk size */
		if (attr->da_chunk_size != 0)
			dattr.da_chunk_size = attr->da_chunk_size;
		else {
			rc = suggest_dfs_cs(poh, prop, rf, dattr.da_file_oclass_id,
					    &dattr.da_chunk_size);
			if (rc)
				D_GOTO(err_prop, rc);
		}

		if (attr->da_hints[0] != 0) {
			strncpy(dattr.da_hints, attr->da_hints, DAOS_CONT_HINT_MAX_LEN - 1);
			dattr.da_hints[DAOS_CONT_HINT_MAX_LEN - 1] = '\0';
		}
	} else {
		dattr.da_oclass_id      = 0;
		dattr.da_dir_oclass_id  = 0;
		dattr.da_file_oclass_id = 0;
		dattr.da_mode           = DFS_RELAXED;
		rc                      = suggest_dfs_cs(poh, prop, rf, 0, &dattr.da_chunk_size);
		if (rc)
			D_GOTO(err_prop, rc);
	}

	/** verify object class redundancy */
	cont_tf = daos_cont_rf2allowedfailures(rf);
	if (cont_tf < 0)
		D_GOTO(err_prop, rc = EINVAL);

	if (dattr.da_file_oclass_id) {
		rc = daos_oclass_cid2allowedfailures(dattr.da_file_oclass_id, &cid_tf);
		if (rc) {
			D_ERROR("Invalid oclass OID\n");
			D_GOTO(err_prop, rc = daos_der2errno(rc));
		}
		if (cid_tf < cont_tf) {
			D_ERROR("File object class cannot tolerate RF failures\n");
			D_GOTO(err_prop, rc = EINVAL);
		}
	}
	if (dattr.da_dir_oclass_id) {
		rc = daos_oclass_cid2allowedfailures(dattr.da_dir_oclass_id, &cid_tf);
		if (rc) {
			D_ERROR("Invalid oclass OID\n");
			D_GOTO(err_prop, rc = daos_der2errno(rc));
		}
		if (cid_tf < cont_tf) {
			D_ERROR("Directory object class cannot tolerate RF failures\n");
			D_GOTO(err_prop, rc = EINVAL);
		}
	}

	pa_domain = daos_cont_prop2redunlvl(prop);

	/** check hints for SB and Root Dir */
	if (dattr.da_hints[0] != 0) {
		daos_oclass_hints_t file_hints;

		rc = get_oclass_hints(dattr.da_hints, &dir_oclass_hint, &file_hints, rf);
		if (rc)
			D_GOTO(err_prop, rc);
	}

	/* select oclass and generate SB OID */
	roots.cr_oids[0].lo = RESERVED_LO;
	roots.cr_oids[0].hi = SB_HI;
	rc = daos_obj_generate_oid_by_rf(poh, rf, &roots.cr_oids[0], 0, dattr.da_dir_oclass_id,
					 dir_oclass_hint, 0, pa_domain);
	if (rc) {
		D_ERROR("Failed to generate SB OID " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_prop, rc = daos_der2errno(rc));
	}

	/* select oclass and generate ROOT OID */
	roots.cr_oids[1].lo = RESERVED_LO;
	roots.cr_oids[1].hi = ROOT_HI;
	rc = daos_obj_generate_oid_by_rf(poh, rf, &roots.cr_oids[1], 0, dattr.da_dir_oclass_id,
					 dir_oclass_hint, 0, pa_domain);
	if (rc) {
		D_ERROR("Failed to generate ROOT OID " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_prop, rc = daos_der2errno(rc));
	}

	/* select oclass and generate GIT (Global Inode Table) OID */
	roots.cr_oids[2].lo = RESERVED_LO;
	roots.cr_oids[2].hi = GIT_HI;
	rc = daos_obj_generate_oid_by_rf(poh, rf, &roots.cr_oids[2], 0, dattr.da_dir_oclass_id,
					 dir_oclass_hint, 0, pa_domain);
	if (rc) {
		D_ERROR("Failed to generate GIT OID " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_prop, rc = daos_der2errno(rc));
	}

	/* store SB, root & GIT OIDs as container property */
	roots.cr_oids[3] = DAOS_OBJ_NIL;

	if (roots_entry == NULL) {
		/* need to add roots prop to list */
		roots_entry           = &prop->dpp_entries[prop->dpp_nr - props_to_add];
		roots_entry->dpe_type = DAOS_PROP_CO_ROOTS;
		props_to_add--;
	}
	/* if an existing roots prop was passed in, it will be overwritten */
	rc = daos_prop_entry_set_ptr(roots_entry, &roots, sizeof(roots));
	if (rc)
		D_GOTO(err_prop, rc = daos_der2errno(rc));

	if (layout_entry == NULL) {
		/* need to add layout prop to list */
		layout_entry           = &prop->dpp_entries[prop->dpp_nr - props_to_add];
		layout_entry->dpe_type = DAOS_PROP_CO_LAYOUT_TYPE;
		props_to_add--;
	}

	/* layout passed in will be overwritten */
	layout_entry->dpe_val = DAOS_PROP_CO_LAYOUT_POSIX;

	D_ASSERT(props_to_add == 0);

	rc = daos_cont_create(poh, cuuid, prop, NULL);
	if (rc) {
		D_ERROR("daos_cont_create() failed " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_prop, rc = daos_der2errno(rc));
	}

	uuid_unparse(*cuuid, str);
	rc = daos_cont_open(poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	if (rc) {
		D_ERROR("daos_cont_open() failed " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_destroy, rc = daos_der2errno(rc));
	}

	/** Create SB */
	rc = open_sb(coh, true, false, DAOS_OO_RW, roots.cr_oids[0], &dattr, &super_oh, NULL, NULL);
	if (rc)
		D_GOTO(err_close, rc);

	/** Add root object */
	entry.oid  = roots.cr_oids[1];
	entry.mode = S_IFDIR | 0755;
	rc         = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		D_GOTO(err_super, rc = errno);
	entry.mtime = entry.ctime = now.tv_sec;
	entry.mtime_nano = entry.ctime_nano = now.tv_nsec;
	entry.uid                           = geteuid();
	entry.gid                           = getegid();

	/*
	 * Since we don't support daos cont create atomicity (2 or more cont
	 * creates on the same container will always succeed), we can get into a
	 * situation where the SB is created by one process, but return EEXIST
	 * on another. in this case we can just assume it is inserted, and
	 * continue.
	 */
	rc = insert_entry(DFS_LAYOUT_VERSION, super_oh, DAOS_TX_NONE, "/", 1, DAOS_COND_DKEY_INSERT,
			  &entry);
	if (rc && rc != EEXIST) {
		D_ERROR("Failed to insert root entry: %d (%s)\n", rc, strerror(rc));
		D_GOTO(err_super, rc);
	}

	rc = daos_obj_close(super_oh, NULL);
	if (rc) {
		D_ERROR("Failed to close SB object " DF_RC "\n", DP_RC(rc));
		D_GOTO(err_close, rc = daos_der2errno(rc));
	}

	if (_dfs) {
		/** Mount DFS on the container we just created */
		rc = dfs_mount(poh, coh, O_RDWR, &dfs);
		if (rc) {
			D_ERROR("dfs_mount() failed (%d)\n", rc);
			D_GOTO(err_close, rc);
		}
		dfs->layout_v = DFS_LAYOUT_VERSION;
		*_dfs         = dfs;
	}

	if (_coh) {
		*_coh = coh;
	} else {
		rc = daos_cont_close(coh, NULL);
		if (rc) {
			D_ERROR("daos_cont_close() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(err_close, rc = daos_der2errno(rc));
		}
	}
	daos_prop_free(prop);
	return 0;
err_super:
	daos_obj_close(super_oh, NULL);
err_close:
	rc2 = daos_cont_close(coh, NULL);
	if (rc2)
		D_ERROR("daos_cont_close failed " DF_RC "\n", DP_RC(rc2));
err_destroy:
	/*
	 * DAOS container create returns success even if container exists -
	 * DAOS-2700. So if the error here is EEXIST (it means we got it from
	 * the SB creation, so do not destroy the container, since another
	 * process might have created it.
	 */
	if (rc != EEXIST) {
		rc2 = daos_cont_destroy(poh, str, 1, NULL);
		if (rc2)
			D_ERROR("daos_cont_destroy failed " DF_RC "\n", DP_RC(rc2));
	}
err_prop:
	daos_prop_free(prop);
	return rc;
}

int
dfs_cont_create_with_label(daos_handle_t poh, const char *label, dfs_attr_t *attr, uuid_t *cuuid,
			   daos_handle_t *coh, dfs_t **dfs)
{
	daos_prop_t *label_prop;
	daos_prop_t *merged_props = NULL;
	daos_prop_t *orig         = NULL;
	dfs_attr_t   local        = {};
	int          rc;

	label_prop = daos_prop_alloc(1);
	if (label_prop == NULL)
		return ENOMEM;

	label_prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_LABEL;
	rc = daos_prop_entry_set_str(&label_prop->dpp_entries[0], label, DAOS_PROP_LABEL_MAX_LEN);
	if (rc)
		D_GOTO(out_prop, rc = daos_der2errno(rc));

	if (attr == NULL)
		attr = &local;

	if (attr->da_props) {
		rc = daos_prop_merge2(attr->da_props, label_prop, &merged_props);
		if (rc != 0)
			D_GOTO(out_prop, rc = daos_der2errno(rc));
		orig           = attr->da_props;
		attr->da_props = merged_props;
	} else {
		attr->da_props = label_prop;
	}

	if (cuuid == NULL) {
		uuid_t u;

		rc = dfs_cont_create(poh, &u, attr, coh, dfs);
	} else {
		rc = dfs_cont_create(poh, cuuid, attr, coh, dfs);
	}
	attr->da_props = orig;
	daos_prop_free(merged_props);
out_prop:
	daos_prop_free(label_prop);
	return rc;
}

#define DFS_ITER_NR        128
#define DFS_ITER_DKEY_BUF  (DFS_ITER_NR * sizeof(uint64_t))
#define DFS_ITER_ENTRY_BUF (DFS_ITER_NR * DFS_MAX_NAME)
#define DFS_ELAPSED_TIME   30

/** hardlinked inode loaded from the GIT */
struct git_node {
	daos_obj_id_t oid;
	uint64_t      link_cnt;
	daos_size_t   chunk_size;
	uint32_t      flags;
	/** names found in the namespace */
	uint32_t      nref;
	/** names found inside orphaned directories */
	uint32_t      nref_orphan;
};

/** not a regular file with the hardlink bit (C5) */
#define GN_BAD_MODE (1 << 0)
/** the OID stored in the inode differs from the GIT key (C6) */
#define GN_BAD_OID  (1 << 1)
/** the link count is 0 (C7) */
#define GN_BAD_CNT  (1 << 2)
/** the GIT key has no inode, only xattrs (C17) */
#define GN_NO_INODE (1 << 3)
/** the file object was already verified through another name */
#define GN_VERIFIED (1 << 4)
/** the GIT inode has no name, see hl_nameless() */
#define GN_NO_NAME  (1 << 5)

/*
 * Hardlinked file whose GIT inode is missing, see hl_repair(). The repair depends on the number of
 * its names, which needs a second namespace walk, so it is only collected with DFS_CHECK_FIX_HL.
 */
struct git_miss {
	daos_obj_id_t    oid;
	/** GM_NO_KEY or GM_NO_INODE */
	uint32_t         flags;
	/** inconsistencies reported for this file, fixed together */
	uint32_t         nissues;
	/** names found in the namespace by the second walk */
	uint32_t         nref;
	/** names found inside orphaned directories */
	uint32_t         nref_orphan;
	/** the names do not all have the same chunk size */
	bool             csize_conflict;
	/** the GIT inode was rebuilt: the third walk fixes the names */
	bool             rebuild;
	daos_size_t      csize;
	/** entry of the name with the newest ctime, and its location */
	struct dfs_entry newest;
	daos_obj_id_t    parent_oid;
	char             name[DFS_MAX_NAME + 1];
};

/** names with the hardlink bit, but no GIT key for their OID (C3) */
#define GM_NO_KEY   (1 << 0)
/** the GIT key has xattrs but no inode (C17) */
#define GM_NO_INODE (1 << 1)

struct dfs_oit_args {
	daos_handle_t    oit;
	uint64_t         flags;
	uint64_t         snap_epoch;
	uint64_t         skipped;
	uint64_t         failed;
	time_t           start_time;
	time_t           print_time;
	uint64_t         num_scanned;
	/** GIT inodes sorted by OID */
	struct git_node *git_nodes;
	uint64_t         git_nr;
	/** files whose GIT inode is missing, sorted by OID */
	struct git_miss *miss;
	uint64_t         miss_nr;
	uint64_t         miss_max;
	/** GIT inconsistencies found, see git_report() */
	uint64_t         git_bad_key;
	uint64_t         git_bad_mode;
	uint64_t         git_bad_oid;
	uint64_t         git_bad_cnt;
	uint64_t         git_no_inode;
	uint64_t         git_bad_nlink;
	uint64_t         git_no_name;
	/** entries inconsistent with the GIT, see git_report() */
	uint64_t         hl_no_git;
	uint64_t         hl_no_bit;
	uint64_t         hl_xattrs;
	uint64_t         hl_csize;
	/** inconsistencies fixed with DFS_CHECK_FIX_HL */
	uint64_t         hl_fixed;
};

static int
git_node_cmp(const void *a, const void *b)
{
	return daos_oid_cmp(((const struct git_node *)a)->oid, ((const struct git_node *)b)->oid);
}

static int
git_miss_cmp(const void *a, const void *b)
{
	return daos_oid_cmp(((const struct git_miss *)a)->oid, ((const struct git_miss *)b)->oid);
}

/** file of @oid whose GIT inode is missing, or NULL */
static struct git_miss *
miss_find(struct dfs_oit_args *args, daos_obj_id_t oid)
{
	struct git_miss key;

	if (args->miss_nr == 0)
		return NULL;
	oid_cp(&key.oid, oid);
	return bsearch(&key, args->miss, args->miss_nr, sizeof(struct git_miss), git_miss_cmp);
}

/** add the file of @oid to the files whose GIT inode is missing, unless already there */
static struct git_miss *
miss_add(struct dfs_oit_args *args, daos_obj_id_t oid, uint32_t flags)
{
	struct git_miss *miss;
	uint64_t         i;

	miss = miss_find(args, oid);
	if (miss)
		return miss;

	if (args->miss_nr == args->miss_max) {
		uint64_t max = args->miss_max ? args->miss_max * 2 : 16;

		D_REALLOC_ARRAY(miss, args->miss, args->miss_max, max);
		if (miss == NULL)
			return NULL;
		args->miss     = miss;
		args->miss_max = max;
	}

	/** keep the array sorted: these files only come from corruption, so they are few */
	for (i = args->miss_nr; i > 0 && daos_oid_cmp(args->miss[i - 1].oid, oid) > 0; i--)
		;
	memmove(&args->miss[i + 1], &args->miss[i], (args->miss_nr - i) * sizeof(*miss));
	args->miss_nr++;
	miss = &args->miss[i];
	memset(miss, 0, sizeof(*miss));
	oid_cp(&miss->oid, oid);
	miss->flags = flags;
	return miss;
}

/** write @len bytes at @idx of the inode stored under the dkey @key in object @oh */
static int
inode_update(daos_handle_t oh, void *key, size_t key_len, uint64_t idx, void *buf, size_t len)
{
	daos_key_t  dkey;
	daos_iod_t  iod;
	daos_recx_t recx;
	d_sg_list_t sgl;
	d_iov_t     iov;
	int         rc;

	d_iov_set(&dkey, key, key_len);
	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	recx.rx_idx   = idx;
	recx.rx_nr    = len;
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	d_iov_set(&iov, buf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;

	rc = daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl, NULL);
	if (rc) {
		D_ERROR("Failed to update inode: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}
	return 0;
}

/** fetch the GIT inode stored under the key node->oid and check it */
static int
git_node_check(daos_handle_t git_oh, struct git_node *node, struct dfs_oit_args *args)
{
	daos_key_t    dkey;
	daos_iod_t    iod;
	daos_recx_t   recxs[4];
	d_sg_list_t   sgl;
	d_iov_t       iovs[4];
	mode_t        mode = 0;
	daos_obj_id_t stored_oid;
	int           rc;

	d_iov_set(&dkey, &node->oid, sizeof(node->oid));
	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	recxs[0].rx_idx = MODE_IDX;
	recxs[0].rx_nr  = sizeof(mode_t);
	recxs[1].rx_idx = OID_IDX;
	recxs[1].rx_nr  = sizeof(daos_obj_id_t);
	recxs[2].rx_idx = CSIZE_IDX;
	recxs[2].rx_nr  = sizeof(daos_size_t);
	recxs[3].rx_idx = LINK_CNT_IDX;
	recxs[3].rx_nr  = sizeof(uint64_t);
	iod.iod_nr      = 4;
	iod.iod_recxs   = recxs;
	iod.iod_type    = DAOS_IOD_ARRAY;
	iod.iod_size    = 1;

	d_iov_set(&iovs[0], &mode, sizeof(mode_t));
	d_iov_set(&iovs[1], &stored_oid, sizeof(daos_obj_id_t));
	d_iov_set(&iovs[2], &node->chunk_size, sizeof(daos_size_t));
	d_iov_set(&iovs[3], &node->link_cnt, sizeof(uint64_t));
	sgl.sg_nr     = 4;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = iovs;

	rc = daos_obj_fetch(git_oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	if (rc) {
		D_ERROR("Failed to fetch GIT inode of " DF_OID ": " DF_RC "\n", DP_OID(node->oid),
			DP_RC(rc));
		return daos_der2errno(rc);
	}

	if (sgl.sg_nr_out == 0) {
		node->flags |= GN_NO_INODE;
		args->git_no_inode++;
		if (args->flags & DFS_CHECK_PRINT)
			D_PRINT("GIT entry " DF_OID " has no inode\n", DP_OID(node->oid));
		/** repaired by hl_repair() once all the names are known */
		if (args->flags & DFS_CHECK_FIX_HL) {
			struct git_miss *miss;

			miss = miss_add(args, node->oid, GM_NO_INODE);
			if (miss == NULL)
				return ENOMEM;
			miss->nissues++;
		}
		return 0;
	}
	if (!DFS_IS_HARDLINK(mode)) {
		node->flags |= GN_BAD_MODE;
		args->git_bad_mode++;
		if (args->flags & DFS_CHECK_PRINT)
			D_PRINT("GIT entry " DF_OID " has an invalid mode %#o\n", DP_OID(node->oid),
				mode);
		if (args->flags & DFS_CHECK_FIX_HL) {
			/** a GIT inode is always a regular file with the hardlink bit */
			mode = S_IFREG | (mode & ~(S_IFMT | DFS_MODE_INTERNAL_MASK));
			dfs_set_hardlink(&mode);
			rc = inode_update(git_oh, &node->oid, sizeof(node->oid), MODE_IDX, &mode,
					  sizeof(mode));
			if (rc)
				return rc;
			args->hl_fixed++;
		}
	}
	if (daos_oid_cmp(stored_oid, node->oid) != 0) {
		node->flags |= GN_BAD_OID;
		args->git_bad_oid++;
		if (args->flags & DFS_CHECK_PRINT)
			D_PRINT("GIT entry " DF_OID " stores a different OID " DF_OID "\n",
				DP_OID(node->oid), DP_OID(stored_oid));
		if (args->flags & DFS_CHECK_FIX_HL) {
			/** the GIT key is the OID of the file */
			rc = inode_update(git_oh, &node->oid, sizeof(node->oid), OID_IDX,
					  &node->oid, sizeof(node->oid));
			if (rc)
				return rc;
			args->hl_fixed++;
		}
	}
	if (node->link_cnt == 0) {
		node->flags |= GN_BAD_CNT;
		args->git_bad_cnt++;
		if (args->flags & DFS_CHECK_PRINT)
			D_PRINT("GIT entry " DF_OID " has a link count of 0\n", DP_OID(node->oid));
	}
	return 0;
}

/*
 * Punch the GIT keys that are not an OID. The listing restarts after each punch so that it does
 * not depend on keys that were removed.
 */
static int
git_punch_bad_keys(daos_handle_t git_oh, daos_key_desc_t *kds, char *enum_buf,
		   struct dfs_oit_args *args)
{
	daos_anchor_t anchor = {0};
	daos_key_t   *dkeys;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	int           rc = 0;

	D_ALLOC_ARRAY(dkeys, DFS_ITER_NR);
	if (dkeys == NULL)
		return ENOMEM;

	sgl.sg_nr   = 1;
	sgl.sg_iovs = &iov;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr     = DFS_ITER_NR;
		uint32_t nr_bad = 0;
		uint32_t i;
		char    *ptr;

		sgl.sg_nr_out = 0;
		d_iov_set(&iov, enum_buf, DFS_ITER_ENTRY_BUF);
		rc = daos_obj_list_dkey(git_oh, DAOS_TX_NONE, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_dkey() on GIT failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out, rc = daos_der2errno(rc));
		}

		for (ptr = enum_buf, i = 0; i < nr; ptr += kds[i].kd_key_len, i++) {
			if (kds[i].kd_key_len != sizeof(daos_obj_id_t))
				d_iov_set(&dkeys[nr_bad++], ptr, kds[i].kd_key_len);
		}
		if (nr_bad == 0)
			continue;

		rc = daos_obj_punch_dkeys(git_oh, DAOS_TX_NONE, 0, nr_bad, dkeys, NULL);
		if (rc) {
			D_ERROR("Failed to punch invalid GIT keys " DF_RC "\n", DP_RC(rc));
			D_GOTO(out, rc = daos_der2errno(rc));
		}
		args->hl_fixed += nr_bad;
		memset(&anchor, 0, sizeof(anchor));
	}
out:
	D_FREE(dkeys);
	return rc;
}

/** load and check every GIT inode */
static int
git_load(daos_handle_t git_oh, struct dfs_oit_args *args)
{
	daos_key_desc_t *kds      = NULL;
	char            *enum_buf = NULL;
	uint64_t         max_nr   = 0;
	daos_anchor_t    anchor   = {0};
	d_sg_list_t      sgl;
	d_iov_t          iov;
	int              rc = 0;

	D_ALLOC_ARRAY(kds, DFS_ITER_NR);
	if (kds == NULL)
		return ENOMEM;
	D_ALLOC_ARRAY(enum_buf, DFS_ITER_ENTRY_BUF);
	if (enum_buf == NULL)
		D_GOTO(out, rc = ENOMEM);

	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	d_iov_set(&iov, enum_buf, DFS_ITER_ENTRY_BUF);
	sgl.sg_iovs = &iov;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr = DFS_ITER_NR;
		uint32_t i;
		char    *ptr;

		rc = daos_obj_list_dkey(git_oh, DAOS_TX_NONE, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_dkey() on GIT failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out, rc = daos_der2errno(rc));
		}

		for (ptr = enum_buf, i = 0; i < nr; ptr += kds[i].kd_key_len, i++) {
			struct git_node *node;

			if (kds[i].kd_key_len != sizeof(daos_obj_id_t)) {
				args->git_bad_key++;
				if (args->flags & DFS_CHECK_PRINT)
					D_PRINT("GIT has an invalid key of length " DF_U64 "\n",
						kds[i].kd_key_len);
				continue;
			}

			if (args->git_nr == max_nr) {
				struct git_node *nodes;

				max_nr = max_nr ? max_nr * 2 : DFS_ITER_NR;
				D_REALLOC_ARRAY(nodes, args->git_nodes, args->git_nr, max_nr);
				if (nodes == NULL)
					D_GOTO(out, rc = ENOMEM);
				args->git_nodes = nodes;
			}
			node = &args->git_nodes[args->git_nr++];
			memcpy(&node->oid, ptr, sizeof(daos_obj_id_t));
			node->flags       = 0;
			node->nref        = 0;
			node->nref_orphan = 0;

			rc = git_node_check(git_oh, node, args);
			if (rc)
				D_GOTO(out, rc);
		}
	}

	if (args->git_nr)
		qsort(args->git_nodes, args->git_nr, sizeof(struct git_node), git_node_cmp);

	if (args->git_bad_key && (args->flags & DFS_CHECK_FIX_HL))
		rc = git_punch_bad_keys(git_oh, kds, enum_buf, args);
out:
	D_FREE(enum_buf);
	D_FREE(kds);
	return rc;
}

/** total number of hardlink inconsistencies */
static uint64_t
git_errors(struct dfs_oit_args *args)
{
	return args->git_bad_key + args->git_bad_mode + args->git_bad_oid + args->git_bad_cnt +
	       args->git_no_inode + args->git_bad_nlink + args->git_no_name + args->hl_no_git +
	       args->hl_no_bit + args->hl_xattrs + args->hl_csize;
}

static void
git_report(dfs_t *dfs, struct dfs_oit_args *args)
{
	if (!daos_handle_is_valid(dfs->git_oh))
		return;

	D_PRINT("DFS checker: Number of hardlinked inodes in GIT = " DF_U64 "\n", args->git_nr);
	D_PRINT("DFS checker: GIT keys that are not an OID = " DF_U64 "\n", args->git_bad_key);
	D_PRINT("DFS checker: GIT inodes with an invalid mode = " DF_U64 "\n", args->git_bad_mode);
	D_PRINT("DFS checker: GIT inodes storing a different OID = " DF_U64 "\n",
		args->git_bad_oid);
	D_PRINT("DFS checker: GIT inodes with a link count of 0 = " DF_U64 "\n", args->git_bad_cnt);
	D_PRINT("DFS checker: GIT entries without an inode = " DF_U64 "\n", args->git_no_inode);
	D_PRINT("DFS checker: GIT inodes with a wrong link count = " DF_U64 "\n",
		args->git_bad_nlink);
	D_PRINT("DFS checker: GIT inodes without any name = " DF_U64 "\n", args->git_no_name);
	D_PRINT("DFS checker: Hardlinked entries without a GIT inode = " DF_U64 "\n",
		args->hl_no_git);
	D_PRINT("DFS checker: Entries of a hardlinked file without the hardlink bit = " DF_U64 "\n",
		args->hl_no_bit);
	D_PRINT("DFS checker: Hardlinked entries with leftover xattrs = " DF_U64 "\n",
		args->hl_xattrs);
	D_PRINT("DFS checker: Hardlinked entries with a different chunk size = " DF_U64 "\n",
		args->hl_csize);
	if (args->flags & DFS_CHECK_FIX_HL)
		D_PRINT("DFS checker: Hardlink inconsistencies fixed = " DF_U64 "\n",
			args->hl_fixed);
}

/** GIT inode of @oid, or NULL if the GIT has none */
static struct git_node *
git_find(struct dfs_oit_args *args, daos_obj_id_t oid)
{
	struct git_node key;

	if (args->git_nr == 0)
		return NULL;
	oid_cp(&key.oid, oid);
	return bsearch(&key, args->git_nodes, args->git_nr, sizeof(struct git_node), git_node_cmp);
}

/*
 * A hardlinked file is reached through each of its names: return true only the first time, so
 * that it is verified once.
 */
static bool
verify_once(struct dfs_oit_args *args, dfs_obj_t *obj)
{
	struct git_node *node;

	if (!DFS_IS_HARDLINK(obj->mode))
		return true;

	node = git_find(args, obj->oid);
	if (node == NULL)
		return true;
	if (node->flags & GN_VERIFIED)
		return false;
	node->flags |= GN_VERIFIED;
	return true;
}

/*
 * Set @has if the entry @name in directory @oh has xattrs (x: akeys). With @punch, also punch them.
 * The listing restarts after each punch so that it does not depend on keys that were removed.
 */
static int
entry_xattrs(daos_handle_t oh, const char *name, bool punch, bool *has)
{
	daos_key_desc_t kds[ENUM_DESC_NR];
	daos_key_t      akeys[ENUM_DESC_NR];
	char            enum_buf[ENUM_XDESC_BUF];
	daos_anchor_t   anchor = {0};
	daos_key_t      dkey;
	d_sg_list_t     sgl;
	d_iov_t         iov;
	int             rc;

	*has = false;
	d_iov_set(&dkey, (void *)name, strlen(name));
	sgl.sg_nr   = 1;
	sgl.sg_iovs = &iov;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr   = ENUM_DESC_NR;
		uint32_t nr_x = 0;
		uint32_t i;
		char    *ptr;

		sgl.sg_nr_out = 0;
		d_iov_set(&iov, enum_buf, ENUM_XDESC_BUF);
		rc = daos_obj_list_akey(oh, DAOS_TX_NONE, &dkey, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_akey() of %s failed " DF_RC "\n", name, DP_RC(rc));
			return daos_der2errno(rc);
		}

		for (ptr = enum_buf, i = 0; i < nr; ptr += kds[i].kd_key_len, i++) {
			if (kds[i].kd_key_len >= 2 && strncmp(ptr, "x:", 2) == 0)
				d_iov_set(&akeys[nr_x++], ptr, kds[i].kd_key_len);
		}
		if (nr_x == 0)
			continue;

		*has = true;
		if (!punch)
			return 0;
		rc = daos_obj_punch_akeys(oh, DAOS_TX_NONE, 0, &dkey, nr_x, akeys, NULL);
		if (rc) {
			D_ERROR("Failed to punch xattrs of %s " DF_RC "\n", name, DP_RC(rc));
			return daos_der2errno(rc);
		}
		memset(&anchor, 0, sizeof(anchor));
	}
	return 0;
}

/*
 * Check the entry @name in @parent, opened in @obj, against the GIT. With DFS_CHECK_FIX_HL, the
 * entry is fixed from its GIT inode, which is authoritative.
 */
static int
hl_check_entry(dfs_t *dfs, dfs_obj_t *parent, const char *name, dfs_obj_t *obj,
	       struct dfs_oit_args *args)
{
	struct git_node *node;
	struct git_miss *miss = NULL;
	daos_size_t      csize, git_csize;
	bool             print = args->flags & DFS_CHECK_PRINT;
	bool             fix   = args->flags & DFS_CHECK_FIX_HL;
	bool             linked;
	bool             has_xattrs;
	size_t           len = strlen(name);
	mode_t           mode;
	int              rc;

	/** hardlinks are only checked on containers that support them, and only for files */
	if (!daos_handle_is_valid(dfs->git_oh) || !S_ISREG(obj->mode))
		return 0;

	node = git_find(args, obj->oid);
	if (node == NULL) {
		if (DFS_IS_HARDLINK(obj->mode)) {
			args->hl_no_git++;
			if (print)
				D_PRINT("Entry %s in " DF_OID " is a hardlink to " DF_OID
					" which has no GIT inode\n",
					name, DP_OID(parent->oid), DP_OID(obj->oid));
			/** repaired by hl_repair() once all the names are known */
			if (fix) {
				miss = miss_add(args, obj->oid, GM_NO_KEY);
				if (miss == NULL)
					return ENOMEM;
				miss->nissues++;
			}
		}
		return 0;
	}

	node->nref++;

	/** without an inode, the names are repaired by hl_repair() */
	if (fix && (node->flags & GN_NO_INODE)) {
		miss = miss_find(args, obj->oid);
		D_ASSERT(miss != NULL);
		fix = false;
	}

	linked = DFS_IS_HARDLINK(obj->mode);
	if (!linked) {
		args->hl_no_bit++;
		if (print)
			D_PRINT("Entry %s in " DF_OID " is a name of hardlinked file " DF_OID
				" without the hardlink bit\n",
				name, DP_OID(parent->oid), DP_OID(obj->oid));
		if (miss)
			miss->nissues++;
		if (fix) {
			mode = obj->mode;
			dfs_set_hardlink(&mode);
			rc = inode_update(parent->oh, (void *)name, len, MODE_IDX, &mode,
					  sizeof(mode));
			if (rc)
				return rc;
			args->hl_fixed++;
			linked = true;
		}
	}

	/** the xattrs of a hardlinked file are in its GIT inode */
	if (linked) {
		rc = entry_xattrs(parent->oh, name, fix, &has_xattrs);
		if (rc)
			return rc;
		if (has_xattrs) {
			args->hl_xattrs++;
			if (print)
				D_PRINT("Hardlinked entry %s in " DF_OID " has leftover xattrs\n",
					name, DP_OID(parent->oid));
			if (miss)
				miss->nissues++;
			if (fix)
				args->hl_fixed++;
		}
	}

	/** the chunk size of the GIT inode is only known if the inode is valid */
	if (node->flags & (GN_BAD_MODE | GN_NO_INODE))
		return 0;
	rc = dfs_get_chunk_size(obj, &csize);
	if (rc)
		return rc;
	git_csize = node->chunk_size ? node->chunk_size : dfs->attr.da_chunk_size;
	if (csize != git_csize) {
		args->hl_csize++;
		if (print)
			D_PRINT("Entry %s in " DF_OID " has chunk size " DF_U64
				", its GIT inode has " DF_U64 "\n",
				name, DP_OID(parent->oid), csize, git_csize);
		if (fix) {
			rc = inode_update(parent->oh, (void *)name, len, CSIZE_IDX,
					  &node->chunk_size, sizeof(node->chunk_size));
			if (rc)
				return rc;
			args->hl_fixed++;
		}
	}
	return 0;
}
/*
 * Count the names of hardlinked files in the orphaned directory @oid. With @fix, instead fix the
 * names of the files whose GIT inode was rebuilt by hl_repair(): set the hardlink bit and punch
 * leftover xattrs, as hl_walk() does in the namespace.
 */
static int
orphan_dir_count(daos_handle_t coh, daos_obj_id_t oid, daos_key_desc_t *kds, char *enum_buf,
		 struct dfs_oit_args *args, bool fix)
{
	daos_handle_t oh;
	daos_anchor_t anchor = {0};
	d_sg_list_t   sgl, entry_sgl;
	d_iov_t       iov, sg_iovs[2];
	daos_recx_t   recxs[2];
	daos_iod_t    iod;
	int           rc, rc2;

	rc = daos_obj_open(coh, oid, fix ? DAOS_OO_RW : DAOS_OO_RO, &oh, NULL);
	if (rc) {
		D_ERROR("daos_obj_open() failed " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	d_iov_set(&iov, enum_buf, DFS_ITER_ENTRY_BUF);
	sgl.sg_iovs = &iov;

	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	recxs[0].rx_idx = MODE_IDX;
	recxs[0].rx_nr  = sizeof(mode_t);
	recxs[1].rx_idx = OID_IDX;
	recxs[1].rx_nr  = sizeof(daos_obj_id_t);
	iod.iod_nr      = 2;
	iod.iod_recxs   = recxs;
	iod.iod_type    = DAOS_IOD_ARRAY;
	iod.iod_size    = 1;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr = DFS_ITER_NR;
		uint32_t i;
		char    *ptr;

		rc = daos_obj_list_dkey(oh, DAOS_TX_NONE, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_dkey() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_obj, rc = daos_der2errno(rc));
		}

		for (ptr = enum_buf, i = 0; i < nr; ptr += kds[i].kd_key_len, i++) {
			struct git_node *node;
			struct git_miss *miss;
			daos_obj_id_t    entry_oid;
			mode_t           mode;
			daos_key_t       dkey;

			d_iov_set(&dkey, ptr, kds[i].kd_key_len);
			d_iov_set(&sg_iovs[0], &mode, sizeof(mode_t));
			d_iov_set(&sg_iovs[1], &entry_oid, sizeof(daos_obj_id_t));
			entry_sgl.sg_nr     = 2;
			entry_sgl.sg_nr_out = 0;
			entry_sgl.sg_iovs   = sg_iovs;

			rc = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &entry_sgl, NULL,
					    NULL);
			if (rc) {
				D_ERROR("daos_obj_fetch() failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out_obj, rc = daos_der2errno(rc));
			}
			if (entry_sgl.sg_nr_out == 0 || !S_ISREG(mode))
				continue;

			if (fix) {
				char name[DFS_MAX_NAME + 1];
				bool has_xattrs;

				miss = miss_find(args, entry_oid);
				if (miss == NULL || !miss->rebuild)
					continue;
				if (!DFS_IS_HARDLINK(mode)) {
					dfs_set_hardlink(&mode);
					rc = inode_update(oh, ptr, kds[i].kd_key_len, MODE_IDX,
							  &mode, sizeof(mode));
					if (rc)
						D_GOTO(out_obj, rc);
				}
				memcpy(name, ptr, kds[i].kd_key_len);
				name[kds[i].kd_key_len] = '\0';

				rc = entry_xattrs(oh, name, true, &has_xattrs);
				if (rc)
					D_GOTO(out_obj, rc);
				continue;
			}

			node = git_find(args, entry_oid);
			if (node)
				node->nref_orphan++;
			miss = miss_find(args, entry_oid);
			if (miss)
				miss->nref_orphan++;
		}
	}

out_obj:
	rc2 = daos_obj_close(oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
	return rc;
}

/*
 * Count the names of hardlinked files inside orphaned directories. Every directory of an orphaned
 * subtree is unmarked after the namespace walk, so each one is listed here and only its own
 * entries are counted: every name in an orphaned subtree is counted once. With @fix, the names of
 * the files whose GIT inode was rebuilt are fixed instead, see orphan_dir_count().
 */
static int
git_count_orphans(daos_handle_t coh, struct dfs_oit_args *args, bool fix)
{
	daos_obj_id_t   *oids     = NULL;
	daos_anchor_t    anchor   = {0};
	daos_key_desc_t *kds      = NULL;
	char            *enum_buf = NULL;
	int              rc       = 0;

	D_ALLOC_ARRAY(oids, DFS_ITER_NR);
	if (oids == NULL)
		return ENOMEM;
	D_ALLOC_ARRAY(kds, DFS_ITER_NR);
	if (kds == NULL)
		D_GOTO(out, rc = ENOMEM);
	D_ALLOC_ARRAY(enum_buf, DFS_ITER_ENTRY_BUF);
	if (enum_buf == NULL)
		D_GOTO(out, rc = ENOMEM);

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr = DFS_ITER_NR;
		uint32_t i;

		rc = daos_oit_list_unmarked(args->oit, oids, &nr, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_oit_list_unmarked() failed: " DF_RC "\n", DP_RC(rc));
			D_GOTO(out, rc = daos_der2errno(rc));
		}

		for (i = 0; i < nr; i++) {
			if (daos_is_array_type(daos_obj_id2type(oids[i])))
				continue;
			rc = orphan_dir_count(coh, oids[i], kds, enum_buf, args, fix);
			if (rc)
				D_GOTO(out, rc);
		}
	}
out:
	D_FREE(enum_buf);
	D_FREE(kds);
	D_FREE(oids);
	return rc;
}

/*
 * Compare the link count of every GIT inode with the number of its names. Names inside orphaned
 * directories are counted unless "remove" punches those directories. With DFS_CHECK_FIX_HL, the
 * link count is set to the number of names, which is only reached after a complete namespace walk.
 */
static int
git_check_names(daos_handle_t git_oh, struct dfs_oit_args *args)
{
	bool     print  = args->flags & DFS_CHECK_PRINT;
	bool     remove = args->flags & DFS_CHECK_REMOVE;
	uint64_t i;
	int      rc;

	for (i = 0; i < args->git_nr; i++) {
		struct git_node *node = &args->git_nodes[i];
		uint64_t         nref;

		/** no link count to compare: reported as a GIT entry without an inode */
		if (node->flags & GN_NO_INODE)
			continue;

		nref = node->nref + (remove ? 0 : node->nref_orphan);
		if (nref == 0) {
			node->flags |= GN_NO_NAME;
			args->git_no_name++;
			if (print)
				D_PRINT("GIT inode " DF_OID " has no name\n", DP_OID(node->oid));
			continue;
		}

		/** a link count of 0 is already reported */
		if (!(node->flags & GN_BAD_CNT)) {
			if (node->link_cnt == nref)
				continue;
			args->git_bad_nlink++;
			if (print)
				D_PRINT("GIT inode " DF_OID " has a link count of " DF_U64
					" but " DF_U64 " names (" DF_U64 " in orphaned "
					"directories)\n",
					DP_OID(node->oid), node->link_cnt, nref,
					remove ? 0 : (uint64_t)node->nref_orphan);
		}

		if (args->flags & DFS_CHECK_FIX_HL) {
			rc = inode_update(git_oh, &node->oid, sizeof(node->oid), LINK_CNT_IDX,
					  &nref, sizeof(nref));
			if (rc)
				return rc;
			args->hl_fixed++;
		}
	}
	return 0;
}
/** copy the xattrs (x: akeys) stored under @src_dkey in @src_oh to @dst_dkey in @dst_oh */
static int
xattr_copy(daos_handle_t src_oh, daos_key_t *src_dkey, daos_handle_t dst_oh, daos_key_t *dst_dkey)
{
	daos_key_desc_t kds[ENUM_DESC_NR];
	char            enum_buf[ENUM_XDESC_BUF];
	daos_anchor_t   anchor = {0};
	d_sg_list_t     sgl, fsgl;
	d_iov_t         iov, fiov;
	daos_iod_t      iod;
	void           *val_buf;
	int             rc = 0;

	D_ALLOC(val_buf, DFS_MAX_XATTR_LEN);
	if (val_buf == NULL)
		return ENOMEM;

	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	fsgl.sg_nr    = 1;
	fsgl.sg_iovs  = &fiov;
	sgl.sg_nr     = 1;
	sgl.sg_iovs   = &iov;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr = ENUM_DESC_NR;
		uint32_t i;
		char    *ptr;

		sgl.sg_nr_out = 0;
		d_iov_set(&iov, enum_buf, ENUM_XDESC_BUF);
		rc = daos_obj_list_akey(src_oh, DAOS_TX_NONE, src_dkey, &nr, kds, &sgl, &anchor,
					NULL);
		if (rc) {
			D_ERROR("daos_obj_list_akey() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out, rc = daos_der2errno(rc));
		}

		for (ptr = enum_buf, i = 0; i < nr; ptr += kds[i].kd_key_len, i++) {
			if (kds[i].kd_key_len < 2 || strncmp(ptr, "x:", 2) != 0)
				continue;

			d_iov_set(&iod.iod_name, ptr, kds[i].kd_key_len);
			iod.iod_size   = DFS_MAX_XATTR_LEN;
			fsgl.sg_nr_out = 0;
			d_iov_set(&fiov, val_buf, DFS_MAX_XATTR_LEN);
			rc = daos_obj_fetch(src_oh, DAOS_TX_NONE, 0, src_dkey, 1, &iod, &fsgl, NULL,
					    NULL);
			if (rc) {
				D_ERROR("daos_obj_fetch() of xattr failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out, rc = daos_der2errno(rc));
			}

			d_iov_set(&fiov, val_buf, iod.iod_size);
			rc = daos_obj_update(dst_oh, DAOS_TX_NONE, 0, dst_dkey, 1, &iod, &fsgl,
					     NULL);
			if (rc) {
				D_ERROR("daos_obj_update() of xattr failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out, rc = daos_der2errno(rc));
			}
		}
	}
out:
	D_FREE(val_buf);
	return rc;
}

struct hl_walk {
	struct dfs_oit_args *args;
	/** false: count the names of the files in args->miss, true: fix those of rebuilt ones */
	bool                 apply;
};

static int
hl_walk_cb(dfs_t *dfs, dfs_obj_t *parent, const char name[], void *arg)
{
	struct hl_walk  *walk  = arg;
	struct dfs_entry entry = {0};
	struct git_miss *miss;
	dfs_obj_t       *dir;
	daos_size_t      csize;
	size_t           len = strlen(name);
	bool             exists;
	bool             has_xattrs;
	mode_t           mode;
	int              rc, rc2;

	rc = fetch_entry(dfs->layout_v, parent->oh, DAOS_TX_NONE, name, len, false, &exists, &entry,
			 0, NULL, NULL, NULL);
	if (rc) {
		D_ERROR("fetch_entry() of %s failed: %d\n", name, rc);
		return rc;
	}
	if (!exists)
		return 0;

	if (S_ISDIR(entry.mode)) {
		daos_anchor_t anchor     = {0};
		uint32_t      nr_entries = DFS_ITER_NR;

		rc = dfs_lookup_dentry(dfs, parent, name, O_RDWR | O_NOFOLLOW, &dir);
		if (rc) {
			D_ERROR("dfs_lookup_dentry() of %s failed: %d\n", name, rc);
			return rc;
		}
		while (!daos_anchor_is_eof(&anchor)) {
			rc = dfs_iterate(dfs, dir, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
					 hl_walk_cb, arg);
			if (rc)
				break;
			nr_entries = DFS_ITER_NR;
		}
		rc2 = dfs_release(dir);
		if (rc == 0)
			rc = rc2;
		return rc;
	}

	if (!S_ISREG(entry.mode))
		return 0;
	miss = miss_find(walk->args, entry.oid);
	if (miss == NULL)
		return 0;

	if (!walk->apply) {
		csize = entry.chunk_size ? entry.chunk_size : dfs->attr.da_chunk_size;
		if (miss->nref == 0)
			miss->csize = csize;
		else if (csize != miss->csize)
			miss->csize_conflict = true;

		if (miss->nref == 0 || entry.ctime > miss->newest.ctime ||
		    (entry.ctime == miss->newest.ctime &&
		     entry.ctime_nano > miss->newest.ctime_nano)) {
			miss->newest = entry;
			oid_cp(&miss->parent_oid, parent->oid);
			strncpy(miss->name, name, len + 1);
		}
		miss->nref++;
		return 0;
	}

	/** every name of a file whose GIT inode was rebuilt is a hardlink without xattrs */
	if (!miss->rebuild)
		return 0;
	if (!DFS_IS_HARDLINK(entry.mode)) {
		mode = entry.mode;
		dfs_set_hardlink(&mode);
		rc = inode_update(parent->oh, (void *)name, len, MODE_IDX, &mode, sizeof(mode));
		if (rc)
			return rc;
	}
	return entry_xattrs(parent->oh, name, true, &has_xattrs);
}

static int
hl_walk(dfs_t *dfs, struct dfs_oit_args *args, bool apply)
{
	struct hl_walk walk       = {.args = args, .apply = apply};
	daos_anchor_t  anchor     = {0};
	uint32_t       nr_entries = DFS_ITER_NR;
	int            rc;

	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_iterate(dfs, &dfs->root, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
				 hl_walk_cb, &walk);
		if (rc) {
			D_ERROR("dfs_iterate() failed: %d\n", rc);
			return rc;
		}
		nr_entries = DFS_ITER_NR;
	}
	return 0;
}

/*
 * The only name of a file without a GIT key becomes a plain file: its own metadata and xattrs are
 * the only ones left.
 */
static int
hl_repair_single(dfs_t *dfs, struct git_miss *miss)
{
	daos_handle_t oh;
	mode_t        mode;
	int           rc, rc2;

	rc = daos_obj_open(dfs->coh, miss->parent_oid, DAOS_OO_RW, &oh, NULL);
	if (rc)
		return daos_der2errno(rc);

	mode = miss->newest.mode & ~DFS_MODE_HARDLINK;
	rc   = inode_update(oh, miss->name, strlen(miss->name), MODE_IDX, &mode, sizeof(mode));

	rc2 = daos_obj_close(oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
	return rc;
}
/*
 * Rebuild the GIT inode of a file from the name with the newest ctime. Without a GIT key, the
 * xattrs of that name are copied first: a repair stopped in between leaves a GIT key
 * with xattrs but no inode, which the next run repairs. The names are fixed by the next hl_walk().
 */
static int
hl_repair_rebuild(dfs_t *dfs, struct git_miss *miss, uint64_t nref)
{
	struct dfs_entry entry = miss->newest;
	daos_handle_t    oh;
	daos_key_t       gkey, dkey;
	int              rc, rc2;

	if (miss->flags & GM_NO_KEY) {
		rc = daos_obj_open(dfs->coh, miss->parent_oid, DAOS_OO_RO, &oh, NULL);
		if (rc)
			return daos_der2errno(rc);
		d_iov_set(&gkey, &miss->oid, sizeof(miss->oid));
		d_iov_set(&dkey, miss->name, strlen(miss->name));
		rc  = xattr_copy(oh, &dkey, dfs->git_oh, &gkey);
		rc2 = daos_obj_close(oh, NULL);
		if (rc == 0)
			rc = daos_der2errno(rc2);
		if (rc)
			return rc;
	}

	dfs_set_hardlink(&entry.mode);
	entry.link_cnt = nref;
	rc             = git_insert_entry(dfs->git_oh, DAOS_TX_NONE, &miss->oid, 0, &entry);
	if (rc)
		return rc;
	miss->rebuild = true;
	return 0;
}

/*
 * Repair the files whose GIT inode is missing, once all their names are counted. Names inside
 * orphaned directories are counted unless "remove" punches those directories. A file is only
 * rebuilt from a name in the namespace, but once rebuilt, its names in orphaned directories are
 * fixed as well, so that they are consistent when "relink" makes them reachable.
 *  - no name (only for a GIT key without an inode): the GIT key is punched.
 *  - one name and no GIT key: it becomes a plain file, see hl_repair_single().
 *  - one name and a GIT key with xattrs, or several names with the same chunk size: the GIT inode
 *    is rebuilt from the name with the newest ctime, then every name gets the hardlink bit and
 *    loses its leftover xattrs. The xattrs of a GIT key are kept, they are those of the file. A
 *    file with one name stays a hardlink, as after unlinking all its other names.
 * Other files are only reported.
 */
static int
hl_repair(dfs_t *dfs, struct dfs_oit_args *args)
{
	bool     print   = args->flags & DFS_CHECK_PRINT;
	bool     remove  = args->flags & DFS_CHECK_REMOVE;
	bool     rebuild = false;
	uint64_t i;
	int      rc;

	rc = hl_walk(dfs, args, false);
	if (rc)
		return rc;

	for (i = 0; i < args->miss_nr; i++) {
		struct git_miss *miss = &args->miss[i];
		uint64_t         nref = miss->nref + (remove ? 0 : miss->nref_orphan);
		daos_key_t       gkey;

		if (nref == 0) {
			d_iov_set(&gkey, &miss->oid, sizeof(miss->oid));
			rc = daos_obj_punch_dkeys(dfs->git_oh, DAOS_TX_NONE, 0, 1, &gkey, NULL);
			if (rc) {
				D_ERROR("Failed to punch GIT entry " DF_RC "\n", DP_RC(rc));
				return daos_der2errno(rc);
			}
			if (print)
				D_PRINT("GIT entry " DF_OID " without any name punched\n",
					DP_OID(miss->oid));
		} else if (nref == 1 && miss->nref == 1 && (miss->flags & GM_NO_KEY)) {
			rc = hl_repair_single(dfs, miss);
			if (rc)
				return rc;
			/** best-effort repairs are always reported */
			D_PRINT("Hardlink inode information for the file %s in directory with "
				"OID " DF_OID
				" is missing. The new inode is created based on the last known "
				"value. Extended attributes, if any, are lost.\n",
				miss->name, DP_OID(miss->parent_oid));
		} else if ((nref > 1 || (miss->flags & GM_NO_INODE)) && miss->nref > 0 &&
			   !miss->csize_conflict) {
			rc = hl_repair_rebuild(dfs, miss, nref);
			if (rc)
				return rc;
			rebuild = true;
			D_PRINT("Hardlink inode of " DF_OID
				" is missing and rebuilt using inode info "
				"seen at the time of creating the hardlink file %s under directory "
				"with OID " DF_OID ". Any later changes are lost. Extended "
				"attributes set on the file, if any, %s.\n",
				DP_OID(miss->oid), miss->name, DP_OID(miss->parent_oid),
				(miss->flags & GM_NO_INODE) ? "are kept" : "are lost");
		} else {
			if (print)
				D_PRINT("Hardlinked file " DF_OID " not repaired: %s\n",
					DP_OID(miss->oid),
					miss->csize_conflict ? "different chunk sizes"
							     : "names in orphaned directories");
			continue;
		}
		args->hl_fixed += miss->nissues;
	}

	if (!rebuild)
		return 0;
	rc = hl_walk(dfs, args, true);
	if (rc)
		return rc;
	/** names in orphaned directories, unless "remove" punches them */
	if (remove)
		return 0;
	return git_count_orphans(dfs->coh, args, true);
}

/*
 * Relink or remove the GIT inodes without any name. Their file objects are marked in the OIT first,
 * so that they are not handled as generic leaked objects.
 *  - "relink": the file is linked in @lf_dir as a plain file, with the mode, owner, times, chunk
 *    size, object class and xattrs of its GIT inode, then the GIT inode is punched. A file that was
 *    never written is relinked as well.
 *  - "remove": the file object, if it was written, and the GIT inode are punched.
 * The GIT inode is punched last, so that a repair stopped in between is finished by the next run.
 */
static int
hl_nameless(dfs_t *dfs, dfs_obj_t *lf_dir, struct dfs_oit_args *args)
{
	bool     print     = args->flags & DFS_CHECK_PRINT;
	bool     mark_data = true;
	d_iov_t  marker;
	uint64_t i;
	int      rc;

	d_iov_set(&marker, &mark_data, sizeof(mark_data));
	for (i = 0; i < args->git_nr; i++) {
		struct git_node *node  = &args->git_nodes[i];
		struct dfs_entry entry = {0};
		daos_handle_t    oh;
		daos_key_t       gkey, dkey;
		char             name[DFS_MAX_NAME + 1];
		bool             in_oit;
		int              len;

		if (!(node->flags & GN_NO_NAME))
			continue;

		/** a file that was never written is not in the OIT */
		rc = daos_oit_mark(args->oit, node->oid, &marker, NULL);
		if (rc && rc != -DER_NONEXIST) {
			D_ERROR("Failed to mark OID in OIT: " DF_RC "\n", DP_RC(rc));
			return daos_der2errno(rc);
		}
		in_oit = (rc == 0);
		d_iov_set(&gkey, &node->oid, sizeof(node->oid));

		if (lf_dir) {
			rc = git_fetch_entry(dfs->git_oh, DAOS_TX_NONE, &node->oid, &entry, 0, NULL,
					     NULL, NULL);
			/** a GIT inode with a directory or symlink mode is fixed by fix-hl */
			if (rc == EIO && (node->flags & GN_BAD_MODE)) {
				if (print)
					D_PRINT("GIT inode " DF_OID " without any name not "
						"relinked: invalid mode\n",
						DP_OID(node->oid));
				continue;
			}
			if (rc)
				return rc;

			/** the GIT key is the OID of the file */
			oid_cp(&entry.oid, node->oid);
			entry.mode = S_IFREG | (entry.mode & ~(S_IFMT | DFS_MODE_INTERNAL_MASK));
			len = snprintf(name, sizeof(name), "%" PRIu64 ".%" PRIu64, node->oid.hi,
				       node->oid.lo);
			rc  = insert_entry(dfs->layout_v, lf_dir->oh, DAOS_TX_NONE, name, len,
					   DAOS_COND_DKEY_INSERT, &entry);
			if (rc) {
				D_ERROR("Failed to insert GIT inode in l+f (%d)\n", rc);
				return rc;
			}
			d_iov_set(&dkey, name, len);
			rc = xattr_copy(dfs->git_oh, &gkey, lf_dir->oh, &dkey);
			if (rc)
				return rc;
			if (print)
				D_PRINT("GIT inode " DF_OID " without any name relinked as %s\n",
					DP_OID(node->oid), name);
		} else {
			if (in_oit) {
				rc = daos_obj_open(dfs->coh, node->oid, DAOS_OO_RW, &oh, NULL);
				if (rc)
					return daos_der2errno(rc);
				rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, NULL);
				if (rc) {
					daos_obj_close(oh, NULL);
					return daos_der2errno(rc);
				}
				rc = daos_obj_close(oh, NULL);
				if (rc)
					return daos_der2errno(rc);
			}
			if (print)
				D_PRINT("GIT inode " DF_OID " without any name removed\n",
					DP_OID(node->oid));
		}

		rc = daos_obj_punch_dkeys(dfs->git_oh, DAOS_TX_NONE, 0, 1, &gkey, NULL);
		if (rc) {
			D_ERROR("Failed to punch GIT entry " DF_RC "\n", DP_RC(rc));
			return daos_der2errno(rc);
		}
		args->hl_fixed++;
	}
	return 0;
}
static int
fetch_mark_oids(daos_handle_t coh, daos_obj_id_t oid, daos_key_desc_t *kds, char *enum_buf,
		struct dfs_oit_args *args)
{
	daos_handle_t oh;
	d_sg_list_t   sgl, entry_sgl;
	d_iov_t       iov, sg_iov;
	daos_recx_t   recx;
	uint32_t      nr;
	daos_iod_t    iod;
	d_iov_t       marker;
	bool          mark_data = true;
	daos_anchor_t anchor    = {0};
	int           rc, rc2;

	rc = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL);
	if (rc) {
		D_ERROR("daos_obj_open() failed " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	/** set sgl for enumeration */
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	d_iov_set(&iov, enum_buf, DFS_ITER_ENTRY_BUF);
	sgl.sg_iovs = &iov;

	/** set sgl for fetch */
	entry_sgl.sg_nr     = 1;
	entry_sgl.sg_nr_out = 0;
	entry_sgl.sg_iovs   = &sg_iov;

	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	recx.rx_idx   = OID_IDX;
	recx.rx_nr    = sizeof(daos_obj_id_t);
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;

	d_iov_set(&marker, &mark_data, sizeof(mark_data));
	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t i;
		char    *ptr;

		nr = DFS_ITER_NR;
		rc = daos_obj_list_dkey(oh, DAOS_TX_NONE, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_dkey() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_obj, rc = daos_der2errno(rc));
		}

		/** for every entry, fetch its oid and mark it in the oit table */
		for (ptr = enum_buf, i = 0; i < nr; i++) {
			daos_obj_id_t entry_oid;
			daos_key_t    dkey;

			d_iov_set(&dkey, ptr, kds[i].kd_key_len);
			d_iov_set(&sg_iov, &entry_oid, sizeof(daos_obj_id_t));

			rc = daos_obj_fetch(oh, DAOS_TX_NONE, DAOS_COND_DKEY_FETCH, &dkey, 1, &iod,
					    &entry_sgl, NULL, NULL);
			if (rc) {
				D_ERROR("daos_obj_fetch() failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out_obj, rc = daos_der2errno(rc));
			}

			/** mark oid in the oit table */
			rc = daos_oit_mark(args->oit, entry_oid, &marker, NULL);
			if (rc && rc != -DER_NONEXIST) {
				D_ERROR("daos_oit_mark() failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out_obj, rc = daos_der2errno(rc));
			}
			rc = 0;
			ptr += kds[i].kd_key_len;
		}
	}

out_obj:
	rc2 = daos_obj_close(oh, NULL);
	if (rc == 0)
		rc = rc2;
	return rc;
}

static int
oit_mark_cb(dfs_t *dfs, dfs_obj_t *parent, const char name[], void *args)
{
	struct dfs_oit_args *oit_args = (struct dfs_oit_args *)args;
	dfs_obj_t           *obj;
	daos_obj_id_t        oid;
	d_iov_t              marker;
	bool                 mark_data = true;
	struct timespec      current_time;
	int                  oflags;
	int                  rc, rc2;

	rc = clock_gettime(CLOCK_REALTIME, &current_time);
	if (rc)
		return errno;
	oit_args->num_scanned++;
	if (current_time.tv_sec - oit_args->print_time >= DFS_ELAPSED_TIME) {
		D_PRINT("DFS checker: Scanned " DF_U64 " files/directories (runtime: " DF_U64
			" sec)\n",
			oit_args->num_scanned, current_time.tv_sec - oit_args->start_time);
		oit_args->print_time = current_time.tv_sec;
	}

	/*
	 * Use the OID in the entry: the GIT inode of a hardlinked file is not needed to walk the
	 * namespace, so a missing or damaged one does not stop the walk.
	 */
	oflags = (oit_args->flags & DFS_CHECK_FIX_HL) ? O_RDWR : O_RDONLY;
	rc     = dfs_lookup_dentry(dfs, parent, name, oflags | O_NOFOLLOW, &obj);
	if (rc) {
		D_ERROR("dfs_lookup_dentry() of %s failed: %d\n", name, rc);
		return rc;
	}

	rc = dfs_obj2id(obj, &oid);
	if (rc)
		D_GOTO(out_obj, rc);

	rc = hl_check_entry(dfs, parent, name, obj, oit_args);
	if (rc)
		D_GOTO(out_obj, rc);

	if ((oit_args->flags & DFS_CHECK_VERIFY) && verify_once(oit_args, obj)) {
		rc = daos_obj_verify(dfs->coh, oid, oit_args->snap_epoch);
		if (rc == -DER_NOSYS) {
			oit_args->skipped++;
		} else if (rc == -DER_MISMATCH) {
			oit_args->failed++;
			if (oit_args->flags & DFS_CHECK_PRINT)
				D_PRINT("" DF_OID " failed data consistency check!\n", DP_OID(oid));
		} else if (rc) {
			D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_obj, rc = daos_der2errno(rc));
		}
	}

	d_iov_set(&marker, &mark_data, sizeof(mark_data));
	rc = daos_oit_mark(oit_args->oit, oid, &marker, NULL);
	/*
	 * If the entry exists but the file or directory are empty, the corresponding oid itself has
	 * not been written to, so it doesn't exist in the OIT. The mark operation would return
	 * NONEXIST in this case, so check and avoid returning an error in this case.
	 */
	if (rc && rc != -DER_NONEXIST) {
		D_ERROR("Failed to mark OID in OIT: " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_obj, rc = daos_der2errno(rc));
	}
	rc = 0;

	/** descend into directories */
	if (S_ISDIR(obj->mode)) {
		daos_anchor_t anchor     = {0};
		uint32_t      nr_entries = DFS_ITER_NR;

		while (!daos_anchor_is_eof(&anchor)) {
			rc = dfs_iterate(dfs, obj, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
					 oit_mark_cb, args);
			if (rc) {
				D_ERROR("dfs_iterate() failed: %d\n", rc);
				D_GOTO(out_obj, rc);
			}
			nr_entries = DFS_ITER_NR;
		}
	}

out_obj:
	rc2 = dfs_release(obj);
	if (rc == 0)
		rc = rc2;
	return rc;
}

static int
adjust_chunk_size(daos_handle_t coh, daos_obj_id_t oid, daos_key_desc_t *kds, char *enum_buf,
		  uint64_t *_max_offset)
{
	daos_handle_t oh;
	daos_anchor_t anchor = {0};
	d_sg_list_t   sgl;
	d_iov_t       iov;
	uint64_t      max_offset = *_max_offset;
	int           rc, rc2;

	rc = daos_obj_open(coh, oid, DAOS_OO_RW, &oh, NULL);
	if (rc) {
		D_ERROR("daos_obj_open() failed " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	/** iterate over all (integer) dkeys and then query the max record / offset */
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	d_iov_set(&iov, enum_buf, DFS_ITER_DKEY_BUF);
	sgl.sg_iovs = &iov;

	while (!daos_anchor_is_eof(&anchor)) {
		uint32_t nr  = DFS_ITER_NR;
		char    *ptr = &enum_buf[0];
		uint32_t i;

		rc = daos_obj_list_dkey(oh, DAOS_TX_NONE, &nr, kds, &sgl, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_obj_list_dkey() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_obj, rc = daos_der2errno(rc));
		}

		if (nr == 0)
			continue;

		for (i = 0; i < nr; i++) {
			daos_key_t  dkey, akey;
			uint64_t    dkey_val, offset;
			char        akey_val = '0';
			daos_recx_t recx;

			memcpy(&dkey_val, ptr, kds[i].kd_key_len);
			ptr += kds[i].kd_key_len;
			d_iov_set(&dkey, &dkey_val, sizeof(uint64_t));
			d_iov_set(&akey, &akey_val, 1);
			rc = daos_obj_query_key(oh, DAOS_TX_NONE, DAOS_GET_RECX | DAOS_GET_MAX,
						&dkey, &akey, &recx, NULL);
			if (rc) {
				D_ERROR("daos_obj_query_key() failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out_obj, rc = daos_der2errno(rc));
			}

			/** maintain the highest offset seen in each dkey */
			offset = recx.rx_idx + recx.rx_nr;
			if (max_offset < offset)
				max_offset = offset;
		}
	}

	*_max_offset = max_offset;
out_obj:
	rc2 = daos_obj_close(oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
	return rc;
}

/** GIT root OID stored in the container roots property, nil if none */
static int
cont_git_root(daos_handle_t coh, daos_obj_id_t *oid)
{
	daos_prop_t               *prop;
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	int                        rc;

	prop = daos_prop_alloc(1);
	if (prop == NULL)
		return ENOMEM;
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ROOTS;

	rc = daos_cont_query(coh, NULL, prop, NULL);
	if (rc) {
		D_ERROR("daos_cont_query() failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out, rc = daos_der2errno(rc));
	}
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	D_ASSERT(entry != NULL);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	oid_cp(oid, roots->cr_oids[2]);
out:
	daos_prop_free(prop);
	return rc;
}

int
dfs_cont_check(daos_handle_t poh, const char *cont, uint64_t flags, const char *name)
{
	dfs_t               *dfs;
	daos_handle_t        coh;
	struct dfs_oit_args *oit_args = NULL;
	daos_epoch_t         snap_epoch;
	dfs_obj_t           *lf, *now_dir;
	daos_anchor_t        anchor            = {0};
	uint32_t             nr_entries        = DFS_ITER_NR, i;
	daos_obj_id_t        oids[DFS_ITER_NR] = {0};
	daos_key_desc_t     *kds               = NULL;
	char                *dkey_enum_buf     = NULL;
	char                *entry_enum_buf    = NULL;
	uint64_t             unmarked_entries  = 0;
	d_iov_t              marker;
	bool                 mark_data  = true;
	bool                 git_in_oit = false;
	daos_epoch_range_t   epr;
	struct timespec      now, current_time;
	uid_t                uid      = geteuid();
	gid_t                gid      = getegid();
	unsigned int         co_flags = DAOS_COO_EX;
	char                 now_name[24];
	struct tm           *now_tm;
	daos_size_t          len;
	dfs_attr_t           sb_attr = {0};
	daos_handle_t        super_oh;
	dfs_layout_ver_t     layout_v;
	dfs_sb_ver_t         sb_ver;
	int                  rc, rc2;

	rc = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		return errno;
	now_tm = localtime(&now.tv_sec);
	if (now_tm == NULL)
		return errno ? errno : EINVAL;
	len    = strftime(now_name, sizeof(now_name), "%Y-%m-%d-%H:%M:%S", now_tm);
	if (len == 0)
		return EINVAL;
	D_PRINT("DFS checker: Start (%s)\n", now_name);

	if (flags & DFS_CHECK_RELINK && flags & DFS_CHECK_REMOVE) {
		D_ERROR("can't request remove and link to l+f at the same time\n");
		return EINVAL;
	}

	if (flags & DFS_CHECK_EVICT_ALL)
		co_flags |= DAOS_COO_EVICT_ALL;

	rc = daos_cont_open(poh, cont, co_flags, &coh, NULL, NULL);
	if (rc) {
		D_ERROR("daos_cont_open() failed: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	rc = dfs_mount(poh, coh, O_RDWR, &dfs);
	if (rc) {
		D_ERROR("dfs_mount() failed (%d)\n", rc);
		D_GOTO(out_cont, rc);
	}

	rc = open_sb(coh, false, false, DAOS_OO_RO, dfs->super_oid, &sb_attr, &super_oh, &layout_v,
		     &sb_ver);
	if (rc)
		D_GOTO(out_dfs, rc);
	rc = daos_obj_close(super_oh, NULL);
	if (rc)
		D_GOTO(out_dfs, rc = daos_der2errno(rc));
	if (sb_ver >= DFS_MIN_GIT_SB_VERSION && daos_obj_id_is_nil(dfs->git_oid)) {
		D_ERROR("SB version %u supports hardlinks, but the GIT root OID is not set\n",
			(unsigned int)sb_ver);
		D_PRINT("DFS checker: SB version %u, but the container has no GIT root OID.\n"
			"Fix the GIT root OID or the SB version before checking the container.\n",
			(unsigned int)sb_ver);
		D_GOTO(out_dfs, rc = EINVAL);
	}
	/*
	 * Mount ignores the GIT root OID below the hardlink SB version, so the checker would not
	 * protect the GIT object and would handle it as a leaked object. Containers get both the
	 * GIT root OID and the hardlink SB version at creation, so this is a corrupted SB version.
	 */
	if (sb_ver < DFS_MIN_GIT_SB_VERSION) {
		daos_obj_id_t git_root = DAOS_OBJ_NIL;

		rc = cont_git_root(coh, &git_root);
		if (rc)
			D_GOTO(out_dfs, rc);
		if (!daos_obj_id_is_nil(git_root)) {
			D_ERROR("SB version %u does not support hardlinks, but the GIT root OID is "
				"set\n",
				(unsigned int)sb_ver);
			D_PRINT(
			    "DFS checker: SB version %u, but the container has a GIT root OID.\n"
			    "Fix the SB version (daos fs fix-sb) before checking the container.\n",
			    (unsigned int)sb_ver);
			D_GOTO(out_dfs, rc = EINVAL);
		}
	}

	D_PRINT("DFS checker: Create OIT table\n");
	/** create snapshot for OIT */
	rc = daos_cont_create_snap_opt(coh, &snap_epoch, NULL, DAOS_SNAP_OPT_CR | DAOS_SNAP_OPT_OIT,
				       NULL);
	if (rc) {
		D_ERROR("daos_cont_create_snap_opt failed " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_dfs, rc = daos_der2errno(rc));
	}

	D_ALLOC_PTR(oit_args);
	if (oit_args == NULL)
		D_GOTO(out_dfs, rc = ENOMEM);
	oit_args->flags      = flags;
	oit_args->snap_epoch = snap_epoch;
	oit_args->start_time = now.tv_sec;
	oit_args->print_time = now.tv_sec;

	/** Open OIT table */
	rc = daos_oit_open(coh, snap_epoch, &oit_args->oit, NULL);
	if (rc) {
		D_ERROR("daos_oit_open failed " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_snap, rc = daos_der2errno(rc));
	}

	/** get and mark the SB and root OIDs */
	d_iov_set(&marker, &mark_data, sizeof(mark_data));
	rc = daos_oit_mark(oit_args->oit, dfs->super_oid, &marker, NULL);
	if (rc) {
		D_ERROR("Failed to mark SB OID in OIT: " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_oit, rc = daos_der2errno(rc));
	}
	rc = daos_oit_mark(oit_args->oit, dfs->root.oid, &marker, NULL);
	if (rc && rc != -DER_NONEXIST) {
		D_ERROR("Failed to mark ROOT OID in OIT: " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_oit, rc = daos_der2errno(rc));
	}
	rc = 0;

	/** mark the GIT object */
	if (daos_handle_is_valid(dfs->git_oh)) {
		rc = daos_oit_mark(oit_args->oit, dfs->git_oid, &marker, NULL);
		/** the GIT object is not written until the first hardlink is created */
		if (rc == 0) {
			git_in_oit = true;
		} else if (rc != -DER_NONEXIST) {
			D_ERROR("Failed to mark GIT OID in OIT: " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_oit, rc = daos_der2errno(rc));
		}
		rc = 0;
	}

	if (flags & DFS_CHECK_VERIFY) {
		rc = daos_obj_verify(coh, dfs->super_oid, snap_epoch);
		if (rc == -DER_NOSYS) {
			oit_args->skipped++;
		} else if (rc == -DER_MISMATCH) {
			oit_args->failed++;
			if (flags & DFS_CHECK_PRINT)
				D_PRINT("SB Object " DF_OID " failed data consistency check!\n",
					DP_OID(dfs->super_oid));
		} else if (rc) {
			D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_oit, rc = daos_der2errno(rc));
		}

		rc = daos_obj_verify(coh, dfs->root.oid, snap_epoch);
		if (rc == -DER_NOSYS) {
			oit_args->skipped++;
		} else if (rc == -DER_MISMATCH) {
			oit_args->failed++;
			if (flags & DFS_CHECK_PRINT)
				D_PRINT("ROOT Object " DF_OID " failed data consistency check!\n",
					DP_OID(dfs->root.oid));
		} else if (rc) {
			D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_oit, rc = daos_der2errno(rc));
		}

		if (git_in_oit) {
			rc = daos_obj_verify(coh, dfs->git_oid, snap_epoch);
			if (rc == -DER_NOSYS) {
				oit_args->skipped++;
			} else if (rc == -DER_MISMATCH) {
				oit_args->failed++;
				if (flags & DFS_CHECK_PRINT)
					D_PRINT("GIT Object " DF_OID
						" failed data consistency check!\n",
						DP_OID(dfs->git_oid));
			} else if (rc) {
				D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
				D_GOTO(out_oit, rc = daos_der2errno(rc));
			}
			rc = 0;
		}
	}

	/** load and check the GIT inodes of containers that support hardlinks */
	if (daos_handle_is_valid(dfs->git_oh)) {
		D_PRINT("DFS checker: Checking GIT\n");
		rc = git_load(dfs->git_oh, oit_args);
		if (rc) {
			D_ERROR("Failed to check GIT: %d\n", rc);
			D_GOTO(out_oit, rc);
		}
	}

	D_PRINT("DFS checker: Iterating namespace and marking objects\n");
	oit_args->num_scanned = 2;
	/** iterate through the namespace and mark OITs starting from the root object */
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_iterate(dfs, &dfs->root, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
				 oit_mark_cb, oit_args);
		if (rc) {
			D_ERROR("dfs_iterate() failed: %d\n", rc);
			D_GOTO(out_oit, rc);
		}

		nr_entries = DFS_ITER_NR;
	}

	rc = clock_gettime(CLOCK_REALTIME, &current_time);
	if (rc)
		D_GOTO(out_oit, rc = errno);
	D_PRINT("DFS checker: marked " DF_U64 " files/directories (runtime: " DF_U64 " sec))\n",
		oit_args->num_scanned, current_time.tv_sec - oit_args->start_time);

	/** compare the link count of every GIT inode with the number of its names */
	if (oit_args->git_nr || oit_args->miss_nr) {
		D_PRINT("DFS checker: Counting hardlinks in orphaned directories\n");
		rc = git_count_orphans(coh, oit_args, false);
		if (rc) {
			D_ERROR("Failed to count names in orphaned directories: %d\n", rc);
			D_GOTO(out_oit, rc);
		}
		rc = git_check_names(dfs->git_oh, oit_args);
		if (rc) {
			D_ERROR("Failed to check link counts: %d\n", rc);
			D_GOTO(out_oit, rc);
		}
	}

	/** repair the hardlinked files whose GIT inode is missing */
	if (oit_args->miss_nr) {
		D_PRINT("DFS checker: Repairing hardlinked files without a GIT inode\n");
		rc = hl_repair(dfs, oit_args);
		if (rc) {
			D_ERROR("Failed to repair hardlinked files: %d\n", rc);
			D_GOTO(out_oit, rc);
		}
	}

	/** Create lost+found directory to link unmarked oids there. */
	if (flags & DFS_CHECK_RELINK) {
		rc = dfs_open(dfs, NULL, "lost+found", S_IFDIR | 0755, O_CREAT | O_RDWR, 0, 0, NULL,
			      &lf);
		if (rc) {
			D_ERROR("Failed to create/open lost+found directory: %d\n", rc);
			D_GOTO(out_oit, rc);
		}

		if (name == NULL) {
			/*
			 * Create a directory with current timestamp in l+f where leaked oids will
			 * be linked in this run.
			 */
			D_PRINT("DFS checker: Leaked OIDs will be inserted in /lost+found/%s\n",
				now_name);
		} else {
			D_PRINT("DFS checker: Leaked OIDs will be inserted in /lost+found/%s\n",
				name);
		}

		rc = dfs_open(dfs, lf, name ? name : now_name, S_IFDIR | 0755,
			      O_CREAT | O_RDWR | O_EXCL, 0, 0, NULL, &now_dir);
		if (rc) {
			D_ERROR("Failed to create dir in lost+found: %d\n", rc);
			D_GOTO(out_lf1, rc);
		}

		/** allocate kds and enumeration buffers */
		D_ALLOC_ARRAY(kds, DFS_ITER_NR);
		if (kds == NULL)
			D_GOTO(out_lf2, rc = ENOMEM);

		/** Allocate a buffer to store the array int dkeys */
		D_ALLOC_ARRAY(dkey_enum_buf, DFS_ITER_DKEY_BUF);
		if (dkey_enum_buf == NULL)
			D_GOTO(out_lf2, rc = ENOMEM);

		/** Allocate a buffer to store the entries */
		D_ALLOC_ARRAY(entry_enum_buf, DFS_ITER_ENTRY_BUF);
		if (entry_enum_buf == NULL)
			D_GOTO(out_lf2, rc = ENOMEM);
	}

	/** relink or remove the GIT inodes without any name, before the generic leaked objects */
	if (oit_args->git_no_name && (flags & (DFS_CHECK_RELINK | DFS_CHECK_REMOVE))) {
		D_PRINT("DFS checker: %s GIT inodes without any name\n",
			(flags & DFS_CHECK_RELINK) ? "Relinking" : "Removing");
		rc = hl_nameless(dfs, (flags & DFS_CHECK_RELINK) ? now_dir : NULL, oit_args);
		if (rc) {
			D_ERROR("Failed to relink or remove GIT inodes without any name: %d\n", rc);
			D_GOTO(out_lf2, rc);
		}
	}
	/*
	 * list all unmarked oids and print / remove / punch. In the case of the L+F relink flag, we
	 * need 2 passes instead of 1:
	 * Pass 1: check directories only and descend to mark all oids in the namespace of each dir.
	 * Pass 2: relink remaining oids in the L+F root that are unmarked still after first pass.
	 */
	D_PRINT("DFS checker: Checking unmarked OIDs (Pass 1)\n");
	oit_args->num_scanned = 0;
	memset(&anchor, 0, sizeof(anchor));
	/** Start Pass 1 */
	while (!daos_anchor_is_eof(&anchor)) {
		nr_entries = DFS_ITER_NR;
		rc = daos_oit_list_unmarked(oit_args->oit, oids, &nr_entries, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_oit_list_unmarked() failed: " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_lf2, rc = daos_der2errno(rc));
		}

		rc = clock_gettime(CLOCK_REALTIME, &current_time);
		if (rc)
			D_GOTO(out_lf2, rc = errno);
		oit_args->num_scanned += nr_entries;
		if (current_time.tv_sec - oit_args->print_time >= DFS_ELAPSED_TIME) {
			D_PRINT("DFS checker: Checked " DF_U64 " objects (runtime: " DF_U64
				" sec)\n",
				oit_args->num_scanned, current_time.tv_sec - oit_args->start_time);
			oit_args->print_time = current_time.tv_sec;
		}

		for (i = 0; i < nr_entries; i++) {
			if (flags & DFS_CHECK_RELINK) {
				enum daos_otype_t otype = daos_obj_id2type(oids[i]);

				/** Pass 1 - if a file is seen, skip in this pass */
				if (daos_is_array_type(otype))
					continue;

				/** for a directory, mark the oids reachable from it */
				rc = fetch_mark_oids(coh, oids[i], kds, entry_enum_buf, oit_args);
				if (rc)
					D_GOTO(out_lf2, rc);
				continue;
			}

			if (flags & DFS_CHECK_PRINT)
				D_PRINT("oid[" DF_U64 "]: " DF_OID "\n", unmarked_entries,
					DP_OID(oids[i]));

			if (flags & DFS_CHECK_VERIFY) {
				rc = daos_obj_verify(dfs->coh, oids[i], snap_epoch);
				if (rc == -DER_NOSYS) {
					oit_args->skipped++;
				} else if (rc == -DER_MISMATCH) {
					oit_args->failed++;
					if (flags & DFS_CHECK_PRINT)
						D_PRINT("" DF_OID
							" failed data consistency check!\n",
							DP_OID(oids[i]));
				} else if (rc) {
					D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
					D_GOTO(out_oit, rc = daos_der2errno(rc));
				}
			}

			if (flags & DFS_CHECK_REMOVE) {
				daos_handle_t oh;

				rc = daos_obj_open(dfs->coh, oids[i], DAOS_OO_RW, &oh, NULL);
				if (rc)
					D_GOTO(out_oit, rc = daos_der2errno(rc));

				rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, NULL);
				if (rc) {
					daos_obj_close(oh, NULL);
					D_GOTO(out_oit, rc = daos_der2errno(rc));
				}

				rc = daos_obj_close(oh, NULL);
				if (rc)
					D_GOTO(out_oit, rc = daos_der2errno(rc));
			}

			unmarked_entries++;
		}
	}

	/** Start Pass 2 only if L+F flag is used */
	if (!(flags & DFS_CHECK_RELINK))
		goto done;

	D_PRINT("DFS checker: Checking unmarked OIDs (Pass 2)\n");
	oit_args->num_scanned = 0;
	memset(&anchor, 0, sizeof(anchor));
	while (!daos_anchor_is_eof(&anchor)) {
		nr_entries = DFS_ITER_NR;
		rc = daos_oit_list_unmarked(oit_args->oit, oids, &nr_entries, &anchor, NULL);
		if (rc) {
			D_ERROR("daos_oit_list_unmarked() failed: " DF_RC "\n", DP_RC(rc));
			D_GOTO(out_lf2, rc = daos_der2errno(rc));
		}

		rc = clock_gettime(CLOCK_REALTIME, &current_time);
		if (rc)
			D_GOTO(out_lf2, rc = errno);
		oit_args->num_scanned += nr_entries;
		if (current_time.tv_sec - oit_args->print_time >= DFS_ELAPSED_TIME) {
			D_PRINT("DFS checker: Checked " DF_U64 " objects (runtime: " DF_U64
				" sec)\n",
				oit_args->num_scanned, current_time.tv_sec - oit_args->start_time);
			oit_args->print_time = current_time.tv_sec;
		}

		for (i = 0; i < nr_entries; i++) {
			struct dfs_entry  entry = {0};
			enum daos_otype_t otype = daos_obj_id2type(oids[i]);
			char              oid_name[DFS_MAX_NAME + 1];

			if (flags & DFS_CHECK_PRINT)
				D_PRINT("oid[" DF_U64 "]: " DF_OID "\n", unmarked_entries,
					DP_OID(oids[i]));

			if (flags & DFS_CHECK_VERIFY) {
				rc = daos_obj_verify(dfs->coh, oids[i], snap_epoch);
				if (rc == -DER_NOSYS) {
					oit_args->skipped++;
				} else if (rc == -DER_MISMATCH) {
					oit_args->failed++;
					if (flags & DFS_CHECK_PRINT)
						D_PRINT("" DF_OID
							" failed data consistency check!\n",
							DP_OID(oids[i]));
				} else if (rc) {
					D_ERROR("daos_obj_verify() failed " DF_RC "\n", DP_RC(rc));
					D_GOTO(out_lf2, rc = daos_der2errno(rc));
				}
			}

			if (daos_is_array_type(otype))
				entry.mode = S_IFREG | 0600;
			else
				entry.mode = S_IFDIR | 0700;
			entry.uid = uid;
			entry.gid = gid;
			oid_cp(&entry.oid, oids[i]);
			entry.mtime = entry.ctime = now.tv_sec;
			entry.mtime_nano = entry.ctime_nano = now.tv_nsec;
			entry.chunk_size                    = dfs->attr.da_chunk_size;

			/*
			 * If this is a regular file / array object, the user might have used a
			 * different chunk size than the default one. Since we lost the directory
			 * entry where the chunks size for that file would have been stored, we can
			 * make a best attempt to set the chunk size. To do that, we get the largest
			 * offset of every dkey in the array to see if it's larger than the default
			 * chunk size. If it is, adjust the chunk size to that, otherwise leave the
			 * chunk size as default. This of course does not account for the fact that
			 * if the chunk size is smaller than the default or is larger than the
			 * largest offset seen then we have added or removed existing holes from the
			 * file respectively. This can be fixed later by the user by adjusting the
			 * chunk size to the correct one they know using the daos tool.
			 */
			if (daos_is_array_type(otype)) {
				rc = adjust_chunk_size(dfs->coh, oids[i], kds, dkey_enum_buf,
						       &entry.chunk_size);
				if (rc)
					D_GOTO(out_lf2, rc);
				if (flags & DFS_CHECK_PRINT &&
				    entry.chunk_size != dfs->attr.da_chunk_size)
					D_PRINT("Adjusting File (" DF_OID ") chunk size to %zu\n",
						DP_OID(oids[i]), entry.chunk_size);
			}

			len = sprintf(oid_name, "%" PRIu64 ".%" PRIu64 "", oids[i].hi, oids[i].lo);
			D_ASSERT(len <= DFS_MAX_NAME);
			rc = insert_entry(dfs->layout_v, now_dir->oh, DAOS_TX_NONE, oid_name, len,
					  DAOS_COND_DKEY_INSERT, &entry);
			if (rc) {
				D_ERROR("Failed to insert leaked entry in l+f (%d)\n", rc);
				D_GOTO(out_lf2, rc);
			}
			unmarked_entries++;
		}
	}

done:
	rc = clock_gettime(CLOCK_REALTIME, &current_time);
	if (rc)
		D_GOTO(out_lf2, rc = errno);
	D_PRINT("DFS checker: Done! (runtime: " DF_U64 " sec)\n",
		current_time.tv_sec - oit_args->start_time);
	git_report(dfs, oit_args);
	/** keep the number of leaked OIDs last, tools parse it from the last line */
	D_PRINT("DFS checker: Number of leaked OIDs in namespace = " DF_U64 "\n", unmarked_entries);
	if (flags & DFS_CHECK_VERIFY) {
		if (oit_args->failed) {
			D_ERROR("" DF_U64 " OIDs failed data consistency check!\n",
				oit_args->failed);
			D_GOTO(out_lf2, rc = EIO);
		}
	}
	if (git_errors(oit_args) > oit_args->hl_fixed) {
		D_ERROR("" DF_U64 " hardlink inconsistencies not fixed\n",
			git_errors(oit_args) - oit_args->hl_fixed);
		D_GOTO(out_lf2, rc = EIO);
	}
out_lf2:
	D_FREE(kds);
	D_FREE(dkey_enum_buf);
	D_FREE(entry_enum_buf);
	if (flags & DFS_CHECK_RELINK) {
		rc2 = dfs_release(now_dir);
		if (rc == 0)
			rc = rc2;
	}
out_lf1:
	if (flags & DFS_CHECK_RELINK) {
		rc2 = dfs_release(lf);
		if (rc == 0)
			rc = rc2;
	}
out_oit:
	rc2 = daos_oit_close(oit_args->oit, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
out_snap:
	if (oit_args) {
		D_FREE(oit_args->git_nodes);
		D_FREE(oit_args->miss);
	}
	D_FREE(oit_args);
	epr.epr_hi = epr.epr_lo = snap_epoch;
	rc2 = daos_cont_destroy_snap(coh, epr, NULL);
	if (rc2 != 0)
		D_ERROR("Failed to destroy OID table: " DF_RC "\n", DP_RC(rc2));
	if (rc == 0)
		rc = daos_der2errno(rc2);
out_dfs:
	rc2 = dfs_umount(dfs);
	if (rc == 0)
		rc = rc2;
out_cont:
	rc2 = daos_cont_close(coh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);

	return rc;
}

int
dfs_recreate_sb(daos_handle_t coh, dfs_attr_t *attr)
{
	uint32_t                   props[]   = {DAOS_PROP_CO_LAYOUT_TYPE, DAOS_PROP_CO_ROOTS};
	const int                  num_props = ARRAY_SIZE(props);
	daos_prop_t               *prop;
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	daos_handle_t              super_oh;
	struct dfs_entry           rentry = {0};
	struct timespec            now;
	dfs_sb_ver_t               sb_ver;
	int                        i;
	int                        rc, rc2;

	if (attr == NULL)
		return EINVAL;

	prop = daos_prop_alloc(num_props);
	if (prop == NULL)
		return ENOMEM;

	for (i = 0; i < num_props; i++)
		prop->dpp_entries[i].dpe_type = props[i];

	rc = daos_cont_query(coh, NULL, prop, NULL);
	if (rc) {
		D_ERROR("daos_cont_query() failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_LAYOUT_TYPE);
	if (entry == NULL || entry->dpe_val != DAOS_PROP_CO_LAYOUT_POSIX) {
		D_ERROR("container is not of type POSIX\n");
		D_GOTO(out_prop, rc = EINVAL);
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	D_ASSERT(entry != NULL);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	if (daos_obj_id_is_nil(roots->cr_oids[0]) || daos_obj_id_is_nil(roots->cr_oids[1])) {
		D_ERROR("Invalid superblock or root object ID\n");
		D_GOTO(out_prop, rc = EIO);
	}

	/*
	 * Recreate SB. A container created before hardlink support has no GIT root OID, so keep it
	 * at the pre-GIT SB version: writing the current version would claim hardlink support that
	 * the container cannot provide, and would prevent older clients from mounting it.
	 */
	sb_ver = DFS_SB_VERSION;
	if (daos_obj_id_is_nil(roots->cr_oids[2]))
		sb_ver = DFS_MIN_GIT_SB_VERSION - 1;
	rc =
	    open_sb(coh, true, true, DAOS_OO_RW, roots->cr_oids[0], attr, &super_oh, NULL, &sb_ver);
	if (rc)
		D_GOTO(out_prop, rc);

	/** relink the root object */
	rentry.oid  = roots->cr_oids[1];
	rentry.mode = S_IFDIR | 0755;
	rc          = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		D_GOTO(out_super, rc = errno);
	rentry.mtime = rentry.ctime = now.tv_sec;
	rentry.mtime_nano = rentry.ctime_nano = now.tv_nsec;
	rentry.uid                            = geteuid();
	rentry.gid                            = getegid();

	rc = insert_entry(DFS_LAYOUT_VERSION, super_oh, DAOS_TX_NONE, "/", 1, DAOS_COND_DKEY_INSERT,
			  &rentry);
	if (rc) {
		D_ERROR("Failed to insert root entry: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_super, rc);
	}

out_super:
	rc2 = daos_obj_close(super_oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
out_prop:
	daos_prop_free(prop);
	return rc;
}

int
dfs_relink_root(daos_handle_t coh)
{
	uint32_t                   props[]   = {DAOS_PROP_CO_LAYOUT_TYPE, DAOS_PROP_CO_ROOTS};
	const int                  num_props = ARRAY_SIZE(props);
	daos_prop_t               *prop;
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	daos_handle_t              super_oh;
	dfs_layout_ver_t           layout_v;
	dfs_attr_t                 attr;
	bool                       exists;
	struct dfs_entry           rentry = {0};
	struct timespec            now;
	int                        i;
	int                        rc, rc2;

	prop = daos_prop_alloc(num_props);
	if (prop == NULL)
		return ENOMEM;

	for (i = 0; i < num_props; i++)
		prop->dpp_entries[i].dpe_type = props[i];

	rc = daos_cont_query(coh, NULL, prop, NULL);
	if (rc) {
		D_ERROR("daos_cont_query() failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_LAYOUT_TYPE);
	if (entry == NULL || entry->dpe_val != DAOS_PROP_CO_LAYOUT_POSIX) {
		D_ERROR("container is not of type POSIX\n");
		D_GOTO(out_prop, rc = EINVAL);
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	D_ASSERT(entry != NULL);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	if (daos_obj_id_is_nil(roots->cr_oids[0]) || daos_obj_id_is_nil(roots->cr_oids[1])) {
		D_ERROR("Invalid superblock or root object ID\n");
		D_GOTO(out_prop, rc = EIO);
	}

	/** Verify SB */
	rc = open_sb(coh, false, false, DAOS_OO_RW, roots->cr_oids[0], &attr, &super_oh, &layout_v,
		     NULL);
	if (rc)
		D_GOTO(out_prop, rc);

	/** Check if super object has the root entry */
	rc = fetch_entry(layout_v, super_oh, DAOS_TX_NONE, "/", 1, false, &exists, &rentry, 0, NULL,
			 NULL, NULL);
	if (rc) {
		D_ERROR("Failed to fetch object: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_super, rc);
	}
	if (exists) {
		D_PRINT("Root object already linked in SB\n");
		D_GOTO(out_super, rc = 0);
	}

	/** relink the root object */
	rentry.oid  = roots->cr_oids[1];
	rentry.mode = S_IFDIR | 0755;
	rc          = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		D_GOTO(out_super, rc = errno);
	rentry.mtime = rentry.ctime = now.tv_sec;
	rentry.mtime_nano = rentry.ctime_nano = now.tv_nsec;
	rentry.uid                            = geteuid();
	rentry.gid                            = getegid();

	rc = insert_entry(layout_v, super_oh, DAOS_TX_NONE, "/", 1, DAOS_COND_DKEY_INSERT, &rentry);
	if (rc) {
		D_ERROR("Failed to insert root entry: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_super, rc);
	}

out_super:
	rc2 = daos_obj_close(super_oh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);
out_prop:
	daos_prop_free(prop);
	return rc;
}

int
dfs_obj_fix_type(dfs_t *dfs, dfs_obj_t *parent, const char *name)
{
	struct dfs_entry  entry = {0};
	bool              exists;
	daos_key_t        dkey;
	size_t            len;
	enum daos_otype_t otype;
	mode_t            mode;
	d_sg_list_t       sgl;
	d_iov_t           sg_iov;
	daos_recx_t       recx;
	daos_iod_t        iod;
	int               rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (parent == NULL)
		parent = &dfs->root;
	else if (!S_ISDIR(parent->mode))
		return ENOTDIR;

	rc = check_name(name, &len);
	if (rc)
		return rc;

	rc = fetch_entry(dfs->layout_v, parent->oh, DAOS_TX_NONE, name, len, true, &exists, &entry,
			 0, NULL, NULL, NULL);
	if (rc) {
		D_ERROR("Failed to fetch entry %s (%d)\n", name, rc);
		D_GOTO(out, rc);
	}
	if (exists == false)
		D_GOTO(out, rc = ENOENT);

	/** get the object type from the oid */
	otype = daos_obj_id2type(entry.oid);

	/** reset the type bits to 0 and set 700 permission bits */
	mode = S_IWUSR | S_IRUSR | S_IXUSR;
	/** set the type bits according to oid type and entry value */
	if (daos_is_array_type(otype)) {
		mode |= S_IFREG;
		D_PRINT("Setting entry type to S_IFREG\n");
		/*
		 * The stored mode is corrupted, so its hardlink bit cannot be trusted: set it only
		 * if the GIT has an entry for the OID, so that the entry stays tracked in GIT. A
		 * GIT entry with a directory or symlink mode (EIO) is fixed by the DFS checker. The
		 * GIT handle is only open on containers that support hardlinks; on others the bit
		 * is dropped.
		 */
		if (daos_handle_is_valid(dfs->git_oh)) {
			struct dfs_entry git_entry = {0};

			rc = git_fetch_entry(dfs->git_oh, DAOS_TX_NONE, &entry.oid, &git_entry, 0,
					     NULL, NULL, NULL);
			D_FREE(git_entry.value);
			if (rc == 0 || rc == EIO) {
				dfs_set_hardlink(&mode);
				D_PRINT("Keeping the hardlink bit\n");
			} else if (rc != ENOENT) {
				D_ERROR("Failed to fetch GIT entry of %s (%d)\n", name, rc);
				D_GOTO(out, rc);
			}
		}
	} else if (entry.value_len) {
		mode |= S_IFLNK;
		D_PRINT("Setting entry type to S_IFLNK\n");
	} else {
		mode |= S_IFDIR;
		D_PRINT("Setting entry type to S_IFDIR\n");
	}

	/** Update mode bits on storage */
	d_iov_set(&dkey, (void *)name, len);
	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	recx.rx_idx   = MODE_IDX;
	recx.rx_nr    = sizeof(mode_t);
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	d_iov_set(&sg_iov, &mode, sizeof(mode_t));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iov;
	rc = daos_obj_update(parent->oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl,
			     NULL);
	if (rc) {
		D_ERROR("Failed to update object type " DF_RC "\n", DP_RC(rc));
		D_GOTO(out, rc = daos_der2errno(rc));
	}

out:
	if (entry.value)
		D_FREE(entry.value);
	return rc;
}

int
dfs_get_size_by_oid(dfs_t *dfs, daos_obj_id_t oid, daos_size_t chunk_size, daos_size_t *size)
{
	daos_handle_t oh;
	int           rc;

	if (dfs == NULL || !dfs->mounted)
		return EINVAL;
	if (daos_obj_id2type(oid) != DAOS_OT_ARRAY_BYTE)
		return EINVAL;

	rc =
	    daos_array_open_with_attr(dfs->coh, oid, dfs->th, DAOS_OO_RO, 1,
				      chunk_size ? chunk_size : dfs->attr.da_chunk_size, &oh, NULL);
	if (rc != 0) {
		D_ERROR("daos_array_open() failed: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	rc = daos_array_get_size(oh, dfs->th, size, NULL);
	if (rc) {
		daos_array_close(oh, NULL);
		D_ERROR("daos_array_get_size() failed: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	rc = daos_array_close(oh, NULL);
	return daos_der2errno(rc);
}

inline static bool
is_uid_invalid(uid_t uid)
{
	return uid == (uid_t)-1;
}

inline static bool
is_gid_invalid(gid_t gid)
{
	return gid == (gid_t)-1;
}

int
dfs_cont_set_owner(daos_handle_t coh, d_string_t user, uid_t uid, d_string_t group, gid_t gid)
{
	daos_key_t                 dkey;
	d_sg_list_t                sgl;
	d_iov_t                    sg_iovs[4];
	daos_iod_t                 iod;
	daos_recx_t                recxs[4];
	daos_handle_t              oh;
	int                        i;
	struct timespec            now;
	daos_prop_t               *prop;
	uint32_t                   props[]   = {DAOS_PROP_CO_LAYOUT_TYPE, DAOS_PROP_CO_ROOTS};
	const int                  num_props = ARRAY_SIZE(props);
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	int                        rc;

	prop = daos_prop_alloc(num_props);
	if (prop == NULL)
		return ENOMEM;

	for (i = 0; i < num_props; i++)
		prop->dpp_entries[i].dpe_type = props[i];
	rc = daos_cont_query(coh, NULL, prop, NULL);
	if (rc) {
		D_ERROR("daos_cont_query() failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}

	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_LAYOUT_TYPE);
	if (entry == NULL || entry->dpe_val != DAOS_PROP_CO_LAYOUT_POSIX) {
		rc = EINVAL;
		D_ERROR("container is not of type POSIX: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_prop, rc);
	}

	/** retrieve the SB OID */
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	if (entry == NULL) {
		rc = EINVAL;
		D_ERROR("Missing ROOTS property from POSIX container: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_prop, rc);
	}

	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	if (daos_obj_id_is_nil(roots->cr_oids[0]) || daos_obj_id_is_nil(roots->cr_oids[1])) {
		rc = EIO;
		D_ERROR("Invalid superblock or root object ID: %d (%s)\n", rc, strerror(rc));
		D_GOTO(out_prop, rc = EIO);
	}

	rc = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		D_GOTO(out_prop, rc = errno);

	i               = 0;
	recxs[i].rx_idx = CTIME_IDX;
	recxs[i].rx_nr  = sizeof(uint64_t);
	d_iov_set(&sg_iovs[i], &now.tv_sec, sizeof(uint64_t));
	i++;

	recxs[i].rx_idx = CTIME_NSEC_IDX;
	recxs[i].rx_nr  = sizeof(uint64_t);
	d_iov_set(&sg_iovs[i], &now.tv_nsec, sizeof(uint64_t));
	i++;

	if (user != NULL) {
		if (is_uid_invalid(uid)) {
			rc = daos_acl_principal_to_uid(user, &uid);
			if (rc) {
				D_ERROR("daos_acl_principal_to_uid() failed: " DF_RC "\n",
					DP_RC(rc));
				D_GOTO(out_prop, rc = EINVAL);
			}
		}
		d_iov_set(&sg_iovs[i], &uid, sizeof(uid_t));
		recxs[i].rx_idx = UID_IDX;
		recxs[i].rx_nr  = sizeof(uid_t);
		i++;
	}

	if (group != NULL) {
		if (is_gid_invalid(gid)) {
			rc = daos_acl_principal_to_gid(group, &gid);
			if (rc) {
				D_ERROR("daos_acl_principal_to_gid() failed: " DF_RC "\n",
					DP_RC(rc));
				D_GOTO(out_prop, rc = EINVAL);
			}
		}
		d_iov_set(&sg_iovs[i], &gid, sizeof(gid_t));
		recxs[i].rx_idx = GID_IDX;
		recxs[i].rx_nr  = sizeof(gid_t);
		i++;
	}

	/* set the owner ACL - already checked user/group are real above, if needed */
	rc = daos_cont_set_owner_no_check(coh, user, group, NULL);
	if (rc) {
		D_ERROR("daos_cont_set_owner() failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}

	/** set root dkey as the entry name */
	d_iov_set(&dkey, "/", 1);
	d_iov_set(&iod.iod_name, INODE_AKEY_NAME, sizeof(INODE_AKEY_NAME) - 1);
	iod.iod_nr    = i;
	iod.iod_recxs = recxs;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;

	/** set sgl for update */
	sgl.sg_nr     = i;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &sg_iovs[0];

	/** Open SB object */
	rc = daos_obj_open(coh, roots->cr_oids[0], DAOS_OO_RW, &oh, NULL);
	if (rc) {
		D_ERROR("daos_obj_open() Failed, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}

	/** update the owner of the root group in the SB entry */
	rc = daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl, NULL);
	if (rc) {
		daos_obj_close(oh, NULL);
		D_ERROR("Failed to update owner/group, " DF_RC "\n", DP_RC(rc));
		D_GOTO(out_prop, rc = daos_der2errno(rc));
	}
	rc = daos_obj_close(oh, NULL);
	if (rc)
		D_GOTO(out_prop, rc = daos_der2errno(rc));

out_prop:
	daos_prop_free(prop);
	return rc;
}

struct dfs_scan_args {
	time_t   start_time;
	time_t   print_time;
	uint64_t cur_depth;
	uint64_t max_depth;
	uint64_t num_files;
	uint64_t num_dirs;
	uint64_t num_symlinks;
	uint64_t total_bytes;
	uint64_t largest_file;
	uint64_t largest_dir;
	uint64_t num_scanned;
};

static int
scan_cb(dfs_t *dfs, dfs_obj_t *parent, const char name[], void *args)
{
	struct dfs_scan_args *scan_args = (struct dfs_scan_args *)args;
	dfs_obj_t            *obj;
	struct timespec       current_time;
	int                   rc, rc2;

	rc = clock_gettime(CLOCK_REALTIME, &current_time);
	if (rc)
		return errno;

	scan_args->num_scanned++;
	if (scan_args->cur_depth > scan_args->max_depth)
		scan_args->max_depth = scan_args->cur_depth;

	if (current_time.tv_sec - scan_args->print_time >= DFS_ELAPSED_TIME) {
		D_PRINT("DFS scanner: Scanned " DF_U64 " files/directories (runtime: " DF_U64
			" sec)\n",
			scan_args->num_scanned, current_time.tv_sec - scan_args->start_time);
		scan_args->print_time = current_time.tv_sec;
	}

	/** open the entry name */
	rc = dfs_lookup_rel(dfs, parent, name, O_RDONLY | O_NOFOLLOW, &obj, NULL, NULL);
	if (rc) {
		D_ERROR("dfs_lookup_rel() of %s failed: %d\n", name, rc);
		return rc;
	}

	/** descend into directories */
	if (S_ISDIR(obj->mode)) {
		daos_anchor_t anchor     = {0};
		uint32_t      nr_entries = DFS_ITER_NR;
		uint64_t      nr_total   = 0;

		scan_args->num_dirs++;
		while (!daos_anchor_is_eof(&anchor)) {
			scan_args->cur_depth++;
			rc = dfs_iterate(dfs, obj, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
					 scan_cb, args);
			scan_args->cur_depth--;
			if (rc) {
				D_ERROR("dfs_iterate() failed: %d\n", rc);
				D_GOTO(out_obj, rc);
			}
			nr_total += nr_entries;
			nr_entries = DFS_ITER_NR;
		}
		if (scan_args->largest_dir < nr_total)
			scan_args->largest_dir = nr_total;
	} else if (S_ISLNK(obj->mode)) {
		scan_args->num_symlinks++;
	} else {
		struct stat stbuf;

		scan_args->num_files++;
		rc = dfs_ostat(dfs, obj, &stbuf);
		if (rc) {
			D_ERROR("dfs_ostat() failed: %d\n", rc);
			D_GOTO(out_obj, rc);
		}
		scan_args->total_bytes += stbuf.st_size;
		if (scan_args->largest_file < stbuf.st_size)
			scan_args->largest_file = stbuf.st_size;
	}

out_obj:
	rc2 = dfs_release(obj);
	if (rc == 0)
		rc = rc2;
	return rc;
}

int
dfs_cont_scan(daos_handle_t poh, const char *cont, uint64_t flags, const char *subdir)
{
	dfs_t               *dfs;
	daos_handle_t        coh;
	struct dfs_scan_args scan_args  = {0};
	daos_anchor_t        anchor     = {0};
	uint32_t             nr_entries = DFS_ITER_NR;
	uint64_t             nr_total   = 0;
	struct timespec      now, current_time;
	char                 now_name[24];
	struct tm           *now_tm;
	daos_size_t          len;
	int                  rc, rc2;

	rc = clock_gettime(CLOCK_REALTIME, &now);
	if (rc)
		return errno;
	now_tm = localtime(&now.tv_sec);
	if (now_tm == NULL)
		return errno ? errno : EINVAL;
	len    = strftime(now_name, sizeof(now_name), "%Y-%m-%d-%H:%M:%S", now_tm);
	if (len == 0)
		return EINVAL;
	D_PRINT("DFS scanner: Start (%s)\n", now_name);

	rc = daos_cont_open(poh, cont, DAOS_COO_RO, &coh, NULL, NULL);
	if (rc) {
		D_ERROR("daos_cont_open() failed: " DF_RC "\n", DP_RC(rc));
		return daos_der2errno(rc);
	}

	rc = dfs_mount(poh, coh, O_RDONLY, &dfs);
	if (rc) {
		D_ERROR("dfs_mount() failed (%d)\n", rc);
		D_GOTO(out_cont, rc);
	}

	scan_args.start_time = now.tv_sec;
	scan_args.print_time = now.tv_sec;
	scan_args.cur_depth  = 1; /** starting from root at depth 1 */

	/** TODO: add support for starting from the subdir args */

	/** iterate through the namespace */
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_iterate(dfs, &dfs->root, &anchor, &nr_entries, DFS_MAX_NAME * nr_entries,
				 scan_cb, &scan_args);
		if (rc) {
			D_ERROR("dfs_iterate() failed: %d\n", rc);
			D_GOTO(out, rc);
		}

		nr_total += nr_entries;
		nr_entries = DFS_ITER_NR;
	}

	if (scan_args.largest_dir < nr_total)
		scan_args.largest_dir = nr_total;

	rc = clock_gettime(CLOCK_REALTIME, &current_time);
	if (rc)
		D_GOTO(out, rc = errno);
	D_PRINT("DFS scanner: Done! (runtime: " DF_U64 " sec)\n",
		current_time.tv_sec - scan_args.start_time);

	D_PRINT("DFS scanner: " DF_U64 " scanned objects\n", scan_args.num_scanned);
	D_PRINT("DFS scanner: " DF_U64 " files\n", scan_args.num_files);
	D_PRINT("DFS scanner: " DF_U64 " symlinks\n", scan_args.num_symlinks);
	D_PRINT("DFS scanner: " DF_U64 " directories\n", scan_args.num_dirs);
	D_PRINT("DFS scanner: " DF_U64 " max tree depth\n", scan_args.max_depth);
	D_PRINT("DFS scanner: " DF_U64 " bytes of total data\n", scan_args.total_bytes);
	if (scan_args.num_files > 0)
		D_PRINT("DFS scanner: " DF_U64 " bytes per file on average\n",
			scan_args.total_bytes / scan_args.num_files);
	D_PRINT("DFS scanner: " DF_U64 " bytes is largest file size\n", scan_args.largest_file);
	D_PRINT("DFS scanner: " DF_U64 " entries in the largest directory\n",
		scan_args.largest_dir);

out:
	rc2 = dfs_umount(dfs);
	if (rc == 0)
		rc = rc2;
out_cont:
	rc2 = daos_cont_close(coh, NULL);
	if (rc == 0)
		rc = daos_der2errno(rc2);

	return rc;
}
