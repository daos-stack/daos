/**
 * (C) Copyright 2022-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP.
 * (C) Copyright 2025 Vdura Inc.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef DAOS_DDB_VOS_H
#define DAOS_DDB_VOS_H

#include <daos_prop.h>
#include <daos_srv/vos_types.h>
#include "ddb_parse.h"
#include "ddb_tree_path.h"

struct ddb_cont {
	uuid_t				 ddbc_cont_uuid;
	uint32_t			 ddbc_idx;
	struct dv_indexed_tree_path	*ddbc_path;
};

struct ddb_obj {
	daos_obj_id_t                ddbo_oid;
	uint32_t                     ddbo_idx;
	uint32_t                     ddbo_nr_grps;
	char                         ddbo_otype_str[32];
	struct dv_indexed_tree_path *ddbo_path;
};

struct ddb_key {
	daos_key_t                   ddbk_key;
	uint32_t                     ddbk_idx;
	enum daos_otype_t            ddbk_otype;
	vos_iter_type_t              ddbk_child_type;
	struct dv_indexed_tree_path *ddbk_path;
};

struct ddb_sv {
	uint64_t                     ddbs_record_size;
	daos_epoch_t                 ddbs_epoch;
	uint32_t                     ddbs_idx;
	struct dv_indexed_tree_path *ddbs_path;
};

struct ddb_array {
	uint64_t                     ddba_record_size;
	daos_recx_t                  ddba_recx;
	daos_epoch_t                 ddba_epoch;
	uint32_t                     ddba_idx;
	struct dv_indexed_tree_path *ddba_path;
};

/**
 * Open a VOS pool file.
 *
 * @param path		VOS pool file path in the format "[/dir/]<pool-uuid>/(vos-N|rdb-pool)".
 * @param db_path	Path to the VOS metadata DB directory (SMD/NVMe). If NULL or empty,
 *			the DB directory is derived from the leading path component of path.
 * @param ctx		DDB context.
 * @param poh		Pool handle set on success.
 * @param flags		Flags forwarded to vos_pool_open() (e.g. VOS_POF_FOR_FEATURE_FLAG to
 *			skip VEA load when only reading/writing pool feature flags).
 * @param write_mode	When false the pool is mapped copy-on-write so that internal PMEMOBJ
 *			bookkeeping (SDS, ULOG replay) does not persist to the storage medium.
 * @return		0 on success, negative DER error code otherwise.
 */
int
dv_pool_open(const char *path, const char *db_path, struct ddb_ctx *ctx, daos_handle_t *poh,
	     uint32_t flags, bool write_mode);
int
dv_pool_close(daos_handle_t poh);
int
dv_pool_destroy(const char *path, const char *db_path, struct ddb_ctx *ctx);

/* Update vos pool flags */
int
dv_pool_update_flags(daos_handle_t poh, uint64_t compat_flags, uint64_t incompat_flags);
/* Get vos pool flags */
int
    dv_pool_get_flags(daos_handle_t poh, uint64_t *compat_flags, uint64_t *incompat_flags);

/* Open and close a cont for a ddb_ctx */
int dv_cont_open(daos_handle_t poh, uuid_t uuid, daos_handle_t *coh);
int dv_cont_close(daos_handle_t *coh);

/*
 * Table of functions for handling parts of a vos tree. Is used with vos_iterate and well defined
 * structures for each tree branch.
 */
struct vos_tree_handlers {
	int (*ddb_cont_handler)(struct ddb_cont *cont, void *args);
	int (*ddb_obj_handler)(struct ddb_obj *obj, void *args);
	int (*ddb_dkey_handler)(struct ddb_key *key, void *args);
	int (*ddb_akey_handler)(struct ddb_key *key, void *args);
	int (*ddb_sv_handler)(struct ddb_sv *key, void *args);
	int (*ddb_array_handler)(struct ddb_array *key, void *args);
};

/*
 * Traverse over a vos tree. The starting point is indicated by the path passed.
 */
/**
 *
 * @param poh		Open pool handle
 * @param path		Starting point for traversing the tree
 * @param recursive	Whether to traverse the tree from the starting path recursively, or
 *			just the immediate children
 * @param handlers	Function table providing the callbacks for handling the vos tree parts
 * @param handler_args	arguments to the handlers
 * @return		0 if success, else error
 */
int dv_iterate(daos_handle_t poh, struct dv_tree_path *path, bool recursive,
	       struct vos_tree_handlers *handlers, void *handler_args,
	       struct dv_indexed_tree_path *itp);

/* need a special function to get a container idx */
int dv_get_cont_idx(daos_handle_t poh, uuid_t uuid);
/* The following functions lookup a vos path part given a starting point and the index desired */
int dv_get_cont_uuid(daos_handle_t poh, uint32_t idx, uuid_t uuid);
int dv_get_object_oid(daos_handle_t coh, uint32_t idx, daos_unit_oid_t *uoid);
int dv_get_dkey(daos_handle_t coh, daos_unit_oid_t uoid, uint32_t idx, daos_key_t *dkey);
int dv_get_akey(daos_handle_t coh, daos_unit_oid_t uoid, daos_key_t *dkey, uint32_t idx,
		daos_key_t *akey);
int dv_get_recx(daos_handle_t coh, daos_unit_oid_t uoid, daos_key_t *dkey, daos_key_t *akey,
		uint32_t idx, daos_recx_t *recx);

/**
 * Verify and update the tree path within the builder. For any indexes set in the builder, will
 * try to find and update appropriate path parts. If the path part is already set, will
 * verify that it exists.
 * @param ctx		application context
 * @param pb		The path builder structure
 * @return		0 if successful, else error
 */
int dv_path_verify(daos_handle_t poh, struct dv_indexed_tree_path *vtp);

struct ddb_superblock {
	uuid_t		dsb_id;
	uint64_t	dsb_cont_nr;
	uint64_t	dsb_nvme_sz;
	uint64_t	dsb_scm_sz;
	uint64_t        dsb_compat_flags;
	uint64_t        dsb_incompat_flags;
	uint64_t	dsb_tot_blks; /* vea: Block device capacity */
	uint32_t	dsb_durable_format_version;
	uint32_t	dsb_blk_sz; /* vea: Block size, 4k bytes by default */
	uint32_t	dsb_hdr_blks; /* vea: Reserved blocks for the block device header */
};

typedef int (*dv_dump_superblock_cb)(void *cb_arg, struct ddb_superblock *sb);

int dv_superblock(daos_handle_t poh, dv_dump_superblock_cb cb, void *cb_args);

typedef int (*dv_dump_value_cb)(void *cb_arg, d_iov_t *value);
int dv_dump_value(daos_handle_t poh, struct dv_tree_path *path, dv_dump_value_cb dump_cb,
		  void *cb_arg);

/**
 * Callback invoked by dv_dump_csum() with the fetched checksum information.
 *
 * @param cb_arg    User-provided argument passed through from dv_dump_csum().
 * @param recx_rel  Recx/epoch list describing the stored extents. NULL for single-value akeys,
 *                  and for array akeys when no data extent is stored in the requested range at
 *                  the requested epoch (\a cil is then empty). The caller must not free this
 *                  pointer.
 * @param sv_epoch  Actual stored epoch of the single value. Non-zero for single-value akeys
 *                  when an SV was found within the requested epoch range; 0 for array akeys
 *                  or when no SV was found (hole or -DER_NONEXIST).
 * @param cil       Checksum info list. dv_dump_csum() has already checked it, so the callback can
 *                  rely on every entry passing ci_is_valid() and having a checksum type known to
 *                  the checksum library (daos_mhash_type2algo()). Valid only for the duration of
 *                  the callback.
 * @retval          0 on success
 * @retval          -DER_* error code, propagated back to the caller of dv_dump_csum()
 */
typedef int (*dv_dump_csum_cb)(void *cb_arg, struct daos_recx_ep_list *recx_rel,
			       daos_epoch_t sv_epoch, struct dcs_ci_list *cil);

/**
 * Fetch and dump the checksum information for the akey identified by \a path.
 *
 * @param poh      Open pool handle.
 * @param path     VOS tree path identifying the container, object, dkey, and akey.
 *                 For array akeys, path->vtp_recx selects the extent to inspect.
 * @param epoch    Epoch for the fetch. For single-value akeys, controls which version is
 *                 returned - pass DAOS_EPOCH_MAX to get the latest, or a snapshot epoch to
 *                 access an earlier version. For array akeys, selects the visible extent set.
 * @param dump_cb  Callback invoked with the result. If NULL, the function returns 0
 *                 without opening the container or calling VOS. It is not invoked if the
 *                 container cannot be opened, the fetch fails or the checksum metadata is
 *                 inconsistent.
 * @param cb_arg   Opaque argument forwarded to \a dump_cb.
 * @retval         0 on success
 * @retval         -DER_CSUM if the fetched checksum metadata is inconsistent, e.g. a
 *                 checksum-info count that does not match the stored entries, an invalid checksum
 *                 info or an unknown checksum type
 * @retval         -DER_* other errors, including the one returned by \a dump_cb
 */
int
dv_dump_csum(daos_handle_t poh, struct dv_tree_path *path, daos_epoch_t epoch,
	     dv_dump_csum_cb dump_cb, void *cb_arg);

/**
 * Callback invoked by dv_check_csum() with the fetched checksum information and, for each
 * checksum entry, whether the checksum recomputed from the currently stored data matches.
 *
 * @param cb_arg      User-provided argument passed through from dv_check_csum().
 * @param recx_rel    Recx/epoch list describing the stored extents. NULL for single-value
 *                    akeys, and for array akeys when no data extent is stored in the requested
 *                    range at the requested epoch (\a cil is then empty). The caller must not
 *                    free this pointer.
 * @param sv_epoch    Actual stored epoch of the single value. Non-zero for single-value akeys
 *                    when an SV was found within the requested epoch range; 0 for array akeys
 *                    or when no SV was found (hole or -DER_NONEXIST).
 * @param cil         Checksum info list. dv_check_csum() has already checked it, so the callback
 *                    can rely on every entry passing ci_is_valid() and having a checksum type
 *                    known to the checksum library (daos_mhash_type2algo()). Valid only for the
 *                    duration of the callback.
 * @param got_csums   Array of cil->dcl_csum_infos_nr struct dcs_csum_info pointers, aligned 1:1
 *                    with recx_rel->re_items for array akeys (a single pointer for single-value
 *                    akeys). got_csums[i] holds the checksum recomputed from the currently
 *                    stored data when entry i failed verification against the stored data, and
 *                    is NULL when entry i matched -- got_csums[i] != NULL therefore also serves
 *                    as the mismatch flag for entry i. NULL (the whole array) when cil has 0
 *                    entries (nothing to verify). Valid only for the duration of the callback;
 *                    the caller must not free it.
 * @retval            0 on success, including when mismatches are reported through \a got_csums
 * @retval            -DER_* error code, propagated back to the caller of dv_check_csum(); it takes
 *                    precedence over the -DER_CSUM returned for a reported mismatch
 */
typedef int (*dv_check_csum_cb)(void *cb_arg, struct daos_recx_ep_list *recx_rel,
				daos_epoch_t sv_epoch, struct dcs_ci_list *cil,
				struct dcs_csum_info **got_csums);

/**
 * Fetch the checksum information for the akey identified by \a path, recompute the checksum(s)
 * from the currently stored data, and compare them against what is stored on disk.
 *
 * Every extent of an array value that is listed for the range is verified in full, with the data
 * stored for that extent itself, even where a newer extent hides a part of it.
 *
 * @param poh       Open pool handle.
 * @param path      VOS tree path identifying the container, object, dkey, and akey.
 *                  For array akeys, path->vtp_recx selects the extent to inspect.
 * @param epoch     Epoch for the fetch. For single-value akeys, controls which version is
 *                  checked - pass DAOS_EPOCH_MAX to check the latest, or a snapshot epoch to
 *                  check an earlier version. For array akeys, selects the visible extent set.
 * @param check_cb  Callback invoked with the result, at most once per call. If NULL, the function
 *                  returns 0 without opening the container or calling VOS. It is not invoked if
 *                  the container cannot be opened, the fetch or the verification fails, the
 *                  checksum metadata is inconsistent or a detected mismatch cannot be reported.
 * @param cb_arg    Opaque argument forwarded to \a check_cb.
 * @retval          0 on success: no checksum found, or all checksum(s) matched the stored data
 * @retval          -DER_CSUM if at least one checksum entry did not match the stored data
 *                  (\a check_cb is invoked first, with the recomputed checksum(s)); if the fetched
 *                  checksum metadata is inconsistent, e.g. a checksum-info count that does not
 *                  match the stored entries, an invalid checksum info, an unknown checksum type
 *                  or a stored checksum with no data behind it (nothing is verified and
 *                  \a check_cb is not invoked); or if a mismatch was detected but the
 *                  recomputed checksum could not be allocated to report it through \a check_cb
 *                  (not invoked either; the mismatch is logged)
 * @retval          -DER_* other errors, including the one returned by \a check_cb, which takes
 *                  precedence over -DER_CSUM
 */
int
dv_check_csum(daos_handle_t poh, struct dv_tree_path *path, daos_epoch_t epoch,
	      dv_check_csum_cb check_cb, void *cb_arg);

struct ddb_ilog_entry {
	uint32_t	die_idx;
	int32_t		die_status;
	char		die_status_str[32];
	daos_epoch_t	die_epoch;
	uint32_t	die_tx_id;
	uint16_t	die_update_minor_eph;
	uint16_t	die_punch_minor_eph;
};

enum ddb_ilog_op {
	DDB_ILOG_OP_UNKNOWN = 0,
	DDB_ILOG_OP_ABORT = 1,
	DDB_ILOG_OP_PERSIST = 2,
};

typedef int (*dv_dump_ilog_entry)(void *cb_arg, struct ddb_ilog_entry *entry);
int dv_get_obj_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, dv_dump_ilog_entry cb,
			    void *cb_args);
int dv_process_obj_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, enum ddb_ilog_op op);

int
dv_get_key_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, daos_key_t *dkey, daos_key_t *akey,
			dv_dump_ilog_entry cb, void *cb_args);

int dv_process_key_ilog_entries(daos_handle_t coh, daos_unit_oid_t oid, daos_key_t *dkey,
				daos_key_t *akey, enum ddb_ilog_op op);

struct dv_dtx_committed_entry {
	struct dtx_id ddtx_id;
};

struct dv_dtx_active_entry {
	struct dtx_id	ddtx_id;
	daos_epoch_t	ddtx_handle_time;
	daos_epoch_t	ddtx_epoch;
	uint32_t	ddtx_grp_cnt;
	uint32_t	ddtx_ver;
	uint32_t	ddtx_rec_cnt;
	uint16_t	ddtx_mbs_flags;
	uint16_t	ddtx_flags;
	daos_unit_oid_t ddtx_oid;
};

typedef int (*dv_dtx_cmt_handler)(struct dv_dtx_committed_entry *entry, void *cb_arg);
int dv_dtx_get_cmt_table(daos_handle_t coh, dv_dtx_cmt_handler handler_cb, void *handler_arg);
typedef int (*dv_dtx_act_handler)(struct dv_dtx_active_entry *entry, void *cb_arg);
int dv_dtx_get_act_table(daos_handle_t coh, dv_dtx_act_handler handler_cb, void *handler_arg);
int dv_dtx_clear_cmt_table(daos_handle_t coh);
int dv_dtx_commit_active_entry(daos_handle_t coh, struct dtx_id *dti);
int dv_dtx_abort_active_entry(daos_handle_t coh, struct dtx_id *dti);
int
dv_dtx_active_entry_discard_invalid(daos_handle_t coh, struct dtx_id *dti, int *discarded);

/* Sync the smd table with information saved in blobs */
typedef int (*dv_smd_sync_complete)(void *cb_args, uuid_t pool_id, uint32_t vos_id,
				    uint64_t blob_id, daos_size_t blob_size, uuid_t dev_id,
				    enum smd_dev_type st);
int
dv_sync_smd(const char *nvme_conf, const char *db_path, struct ddb_ctx *ctx,
	    dv_smd_sync_complete complete_cb, void *cb_args);

typedef int (*dv_vea_extent_handler)(void *cb_arg, struct vea_free_extent *free_extent);
int dv_enumerate_vea(daos_handle_t poh, dv_vea_extent_handler cb, void *cb_arg);
int dv_vea_free_region(daos_handle_t poh, uint32_t offset, uint32_t blk_cnt);
int dv_delete(daos_handle_t poh, struct dv_tree_path *vtp);
int dv_update(daos_handle_t poh, struct dv_tree_path *vtp, d_iov_t *iov);

void dv_oid_to_obj(daos_obj_id_t oid, struct ddb_obj *obj);

int ddb_vtp_verify(daos_handle_t poh, struct dv_tree_path *vtp);

int
dv_dev_list(const char *db_path, struct ddb_ctx *ctx, d_list_t *dev_list, int *dev_cnt);
int
dv_dev_replace(const char *db_path, struct ddb_ctx *ctx, uuid_t old_devid, uuid_t new_devid);
int
dv_run_prov_mem(const char *db_path, struct ddb_ctx *ctx, const char *scm_mount,
		unsigned int scm_mount_size);

#endif /* DAOS_DDB_VOS_H */
