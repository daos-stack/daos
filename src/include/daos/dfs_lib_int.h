/**
 * (C) Copyright 2019-2023 Intel Corporation.
 * (C) Copyright 2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
/**
 * This is an extension of the DAOS File System API that is used internally in the DAOS library,
 * mainly in dfuse and the daos fs handler.
 */
#ifndef __DFS_LIB_INT_H__
#define __DFS_LIB_INT_H__

#if defined(__cplusplus)
extern "C" {
#endif

#include <daos.h>
#include <daos_fs.h>

/*
 * Get the DFS superblock D-Key and A-Keys
 *
 * \param[out] dkey DFS superblock D-Key
 * \param[out] iods DFS superblock A-keys
 * \param[out] akey_count number of superblock A-keys
 * \param[out] dfs_entry_key_size key size of the inode entry
 * \param[out] dfs_entry_size size of the dfs entry
 *
 * \return              0 on success, errno code on failure.
 */
int
dfs_get_sb_layout(daos_key_t *dkey, daos_iod_t *iods[], int *akey_count, int *dfs_entry_key_size,
		  int *dfs_entry_size);

/*
 * Releases the memory allocated by the dfs_get_sb_layout() function.
 *
 * \param[in] iods DFS superblock A-keys
 */
void
dfs_free_sb_layout(daos_iod_t *iods[]);

/** as dfs_open() but takes a stbuf to be populated if O_CREATE is specified
 *
 * If O_CREATE is set then entry->uid and entry->gid are popouated with the desired user,
 * otherwise read them from the calling process.
 */
int
dfs_open_stat(dfs_t *dfs, dfs_obj_t *parent, const char *name, mode_t mode, int flags,
	      daos_oclass_id_t cid, daos_size_t chunk_size, const char *value, dfs_obj_t **obj,
	      struct stat *stbuf);

int
dfs_lookupx(dfs_t *dfs, dfs_obj_t *parent, const char *name, int flags, dfs_obj_t **obj,
	    mode_t *mode, struct stat *stbuf, int xnr, char *xnames[], void *xvals[],
	    daos_size_t *xsizes);

/* moid is the moved oid, oid is the clobbered file (if any).  deleted, when non-NULL, reports
 * whether the clobbered object was actually deleted (true for a regular file or the last hardlink,
 * false when the clobbered name was one of several hardlinks and the file still exists).
 */
int
dfs_move_internal(dfs_t *dfs, unsigned int flags, dfs_obj_t *parent, const char *name,
		  dfs_obj_t *new_parent, const char *new_name, daos_obj_id_t *moid,
		  daos_obj_id_t *oid, bool *deleted);

/* As dfs_remove() but reports whether the object was actually deleted.  This is true for a regular
 * file or when the last hardlink is removed, and false when only one of several hardlinks is
 * removed and the file still exists.
 */
int
dfs_remove_internal(dfs_t *dfs, dfs_obj_t *parent, const char *name, bool force, daos_obj_id_t *oid,
		    bool *deleted);

/* Set the in-memory parent, but takes the parent, rather than another file object */
void
dfs_update_parentfd(dfs_obj_t *obj, dfs_obj_t *new_parent, const char *name);

/** update chunk size and oclass of obj with the ones from new_obj, and adopt its hardlink bit */
void
dfs_obj_copy_attr(dfs_obj_t *dst_obj, dfs_obj_t *src_obj);

/*
 * Internal routine for the daos fs tool to update an existing chunk size of a file. Note that this
 * is just meant to be used for updating the chunk size on leaked oids for files that were relinked
 * in lost+found. For a hardlinked file, the chunk size is updated in its GIT inode and in the entry
 * of this name only; if the file has other names, a message asks to run the DFS checker to fix
 * hardlinks so that all names use the new chunk size.
 */
int
dfs_file_update_chunk_size(dfs_t *dfs, dfs_obj_t *obj, daos_size_t csize);

/*
 * Internal routine for the daos fs tool to fix a corrupted entry type in the mode bits. On
 * containers that support hardlinks, a file entry gets the hardlink bit if and only if its OID has
 * a GIT entry: the bit of the corrupted mode is not trusted.
 */
int
dfs_obj_fix_type(dfs_t *dfs, dfs_obj_t *parent, const char *name);

/*
 * Internal routine to recreate a POSIX container if it was ever corrupted as part of a catastrophic
 * recovery event.
 */
int
dfs_recreate_sb(daos_handle_t coh, dfs_attr_t *attr);

/*
 * Internal routine to relink the root object into the SB in case the SB entry was removed as part
 * of a catastrophic recovery event.
 */
int
dfs_relink_root(daos_handle_t coh);

/** Internal routine for async ostat.*/
int
dfs_ostatx(dfs_t *dfs, dfs_obj_t *obj, struct stat *stbuf, daos_event_t *ev);

#if defined(__cplusplus)
}
#endif
#endif /* __DFS_LIB_INT_H__ */
