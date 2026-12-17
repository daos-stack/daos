/**
 * (C) Copyright 2019-2024 Intel Corporation.
 * (C) Copyright 2025-2026 Hewlett Packard Enterprise Development LP
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define D_LOGFAC	DD_FAC(tests)

#include "dfs_test.h"
#include <daos/dfs_lib_int.h>
#include <daos/array.h>
#include <daos_types.h>
#include <daos/object.h>
#include <daos/placement.h>
#include <pthread.h>
#include <sys/xattr.h>

/** global DFS mount used for all tests */
static uuid_t		co_uuid;
static daos_handle_t	co_hdl;
static dfs_t		*dfs_mt;

static bool
check_ts(struct timespec l, struct timespec r)
{
	if (l.tv_sec == r.tv_sec) {
		if (l.tv_nsec >= r.tv_nsec)
			print_error("timestamp difference of %09ld nsec\n", l.tv_nsec - r.tv_nsec);
		return l.tv_nsec < r.tv_nsec;
	} else {
		if (l.tv_sec >= r.tv_sec)
			print_error("timestamp difference of %jd sec\n", l.tv_sec - r.tv_sec);
		return l.tv_sec < r.tv_sec;
	}
}

static bool
test_akey_present(dfs_obj_t *parent_dir, const char *file_name, const char *akey_name)
{
	daos_obj_id_t dir_oid;
	daos_handle_t parent_oh = DAOS_HDL_INVAL;
	daos_key_t    dkey;
	daos_iod_t    iod;
	int           rc;

	rc = dfs_obj2id(parent_dir, &dir_oid);
	assert_int_equal(rc, 0);

	rc = daos_obj_open(co_hdl, dir_oid, DAOS_OO_RO, &parent_oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, (void *)file_name, strlen(file_name));
	d_iov_set(&iod.iod_name, (void *)akey_name, strlen(akey_name));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = DAOS_REC_ANY;

	rc = daos_obj_fetch(parent_oh, DAOS_TX_NONE, DAOS_COND_AKEY_FETCH, &dkey, 1, &iod, NULL,
			    NULL, NULL);
	assert_rc_equal(daos_obj_close(parent_oh, NULL), 0);

	if (rc == -DER_NONEXIST)
		return false;

	assert_rc_equal(rc, 0);
	return true;
}

/** Scan a NULL-terminated xattr name list (as returned by dfs_listxattr) for a name. */
static bool
xattr_name_in_list(const char *list, daos_size_t size, const char *name)
{
	const char *p = list;

	while (p < list + size) {
		if (strcmp(p, name) == 0)
			return true;
		p += strlen(p) + 1;
	}
	return false;
}

static void
dfs_test_mount(void **state)
{
	test_arg_t		*arg = *state;
	char			str[37];
	uuid_t			cuuid;
	daos_cont_info_t	co_info;
	daos_handle_t		coh;
	daos_handle_t		poh_tmp, coh_tmp;
	dfs_t			*dfs;
	int			rc;
	dfs_attr_t               attr = {0};
	daos_oclass_id_t         exp_doc, exp_foc;

	if (arg->myrank != 0)
		return;

	/** connect to DFS without calling dfs_init(), should fail. */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "cont0", O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, EACCES);

	rc = dfs_init();
	assert_int_equal(rc, 0);

	/** create & open a non-posix container */
	rc = daos_cont_create_with_label(arg->pool.poh, "non-posix-cont", NULL, &cuuid, NULL);
	assert_rc_equal(rc, 0);
	print_message("Created non-POSIX Container\n");
	uuid_unparse(cuuid, str);
	rc = daos_cont_open(arg->pool.poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	assert_rc_equal(rc, 0);
	/** try to mount DFS on it, should fail. */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, EINVAL);
	/** try to connect DFS, should fail. */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "non-posix-cont", O_RDWR, NULL, &dfs);
	assert_int_equal(rc, EINVAL);
	/** close and destroy non posix container */
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
	assert_rc_equal(rc, 0);
	print_message("Destroyed non-POSIX Container "DF_UUIDF"\n", DP_UUID(cuuid));

	/** Connect to non existing container - should succeed as container will be created  */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "cont0", O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** try to open the container and mount it, should succeed */
	rc = daos_cont_open(arg->pool.poh, "cont0", DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);

	/** check if dir/file oclass is what is expected*/
	rc = dfs_query(dfs, &attr);
	assert_rc_equal(rc, 0);
	rc = daos_obj_get_oclass(coh, DAOS_OT_MULTI_HASHED, 0, 0, &exp_doc);
	assert_rc_equal(rc, 0);
	assert_int_equal(attr.da_dir_oclass_id, exp_doc);
	rc = daos_obj_get_oclass(coh, DAOS_OT_ARRAY_BYTE, 0, 0, &exp_foc);
	assert_rc_equal(rc, 0);
	assert_int_equal(attr.da_file_oclass_id, exp_foc);

	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	/** destroy the container while it's still cached (using dfs_connect) - should fail */
	rc = daos_cont_destroy(arg->pool.poh, "cont0", 0, NULL);
	assert_rc_equal(rc, -DER_BUSY);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, "cont0", 0, NULL);
	assert_rc_equal(rc, 0);

	/** create a DFS container with an invalid label */
	rc = dfs_cont_create_with_label(arg->pool.poh, "invalid:-/label", NULL, &cuuid, NULL, NULL);
	assert_int_equal(rc, EINVAL);

	/** create a DFS container with a valid label and set uuid */
	rc = dfs_cont_create_with_label(arg->pool.poh, "cont1", NULL, &cuuid, NULL, NULL);
	assert_int_equal(rc, 0);
	/** open with label */
	rc = daos_cont_open(arg->pool.poh, "cont1", DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	/** mount */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);
	/** try to disconnect instead of mount - should fail */
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, EINVAL);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);

	/** Connect and disconnect to DFS container */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "cont1", O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	/** try to umount instead of disconnect - should fail */
	rc = dfs_umount(dfs);
	assert_int_equal(rc, EINVAL);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** try to destroy container without force, using the daos API, should fail */
	rc = daos_cont_destroy(arg->pool.poh, "cont1", 0, NULL);
	assert_rc_equal(rc, -DER_BUSY);
	/** dfs_destroy will take the refcount and destroy */
	rc = dfs_destroy(arg->pool.pool_str, arg->group, "cont1", 0, NULL);
	assert_rc_equal(rc, 0);

	rc = dfs_fini();
	assert_int_equal(rc, 0);

	/** create a DFS container with a valid label, no uuid out */
	rc = dfs_cont_create_with_label(arg->pool.poh, "label1", NULL, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	/** destroy with label */
	rc = daos_cont_destroy(arg->pool.poh, "label1", 0, NULL);
	assert_success(rc);

	/** create a DFS container with POSIX layout */
	rc = dfs_cont_create(arg->pool.poh, &cuuid, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	print_message("Created POSIX Container "DF_UUIDF"\n", DP_UUID(cuuid));
	uuid_unparse(cuuid, str);
	rc = daos_cont_open(arg->pool.poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);

	/** get/put poh and coh */
	print_message("Testing dfs_pool/cont_get/put\n");
	rc = dfs_pool_get(dfs, &poh_tmp);
	assert_int_equal(rc, 0);
	assert_int_equal(poh_tmp.cookie, arg->pool.poh.cookie);
	/** try to umount now, should fail */
	rc = dfs_umount(dfs);
	assert_int_equal(rc, EBUSY);
	rc = dfs_pool_put(dfs, poh_tmp);
	assert_int_equal(rc, 0);
	rc = dfs_cont_get(dfs, &coh_tmp);
	assert_int_equal(rc, 0);
	assert_int_equal(coh_tmp.cookie, coh.cookie);
	/** try to umount now, should fail */
	rc = dfs_umount(dfs);
	assert_int_equal(rc, EBUSY);
	rc = dfs_cont_put(dfs, coh_tmp);
	assert_int_equal(rc, 0);

	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
	assert_rc_equal(rc, 0);
	print_message("Destroyed POSIX Container "DF_UUIDF"\n", DP_UUID(cuuid));
}

static void
dfs_test_modes(void **state)
{
	test_arg_t		*arg = *state;
	char			str[37];
	uuid_t			cuuid;
	daos_cont_info_t	co_info;
	daos_handle_t		coh;
	dfs_attr_t		attr = {0};
	dfs_t			*dfs;
	daos_epoch_t             epoch;
	int			rc;

	if (arg->myrank != 0)
		return;

	/** create a DFS container in Relaxed mode */
	attr.da_mode = DFS_RELAXED;
	rc = dfs_cont_create(arg->pool.poh, &cuuid, &attr, NULL, NULL);
	assert_int_equal(rc, 0);
	uuid_unparse(cuuid, str);
	rc = daos_cont_open(arg->pool.poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	assert_success(rc);
	/** mount in Relaxed mode should succeed */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR | DFS_RELAXED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDONLY | DFS_RELAXED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	/** mount in Balanced mode should succeed */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR | DFS_BALANCED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDONLY | DFS_BALANCED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	/** destroy */
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
	assert_success(rc);

	/** create a DFS container in Balanced mode */
	attr.da_mode = DFS_BALANCED;
	rc = dfs_cont_create(arg->pool.poh, &cuuid, &attr, NULL, NULL);
	assert_int_equal(rc, 0);
	uuid_unparse(cuuid, str);
	rc = daos_cont_open(arg->pool.poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	assert_success(rc);
	/** mount without the balanced flag should succeed and use balanced mode */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mkdir(dfs, NULL, "d", S_IFDIR | 0755, 0);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs, NULL, "d", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDONLY, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	/** mount in Balanced mode should succeed */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR | DFS_BALANCED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDONLY | DFS_BALANCED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = daos_cont_create_snap(coh, &epoch, NULL, NULL);
	assert_success(rc);
	rc = dfs_mount_snap(arg->pool.poh, coh, O_RDONLY, epoch, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	/** destroy */
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
	assert_success(rc);

	/** dfs_connect on a balanced container, with and without the balanced flag */
	rc = dfs_init();
	assert_int_equal(rc, 0);
	attr.da_mode = DFS_BALANCED;
	rc = dfs_cont_create_with_label(arg->pool.poh, "bal_cont", &attr, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	/** first connect has no cached container handle and mounts through the retry loop */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "bal_cont", O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** the container handle is now cached */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "bal_cont", O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, "bal_cont", O_RDWR | DFS_BALANCED, NULL,
			 &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, "bal_cont", 0, NULL);
	assert_int_equal(rc, 0);
	/** dfs_connect creating a balanced container */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "bal_cont", O_CREAT | O_RDWR, &attr, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, "bal_cont", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	/** create a DFS container with no mode specified */
	rc = dfs_cont_create(arg->pool.poh, &cuuid, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	uuid_unparse(cuuid, str);
	rc = daos_cont_open(arg->pool.poh, str, DAOS_COO_RW, &coh, &co_info, NULL);
	assert_success(rc);
	/** mount in Relaxed mode should succeed */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR | DFS_RELAXED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_mount(arg->pool.poh, coh, O_RDONLY | DFS_RELAXED, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	/** destroy */
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
	assert_success(rc);
}

static void
dfs_test_lookup_hlpr(const char *name, mode_t mode)
{
	dfs_obj_t		*obj;
	mode_t			actual_mode;
	int			rc;

	rc = dfs_lookup(dfs_mt, name, O_RDWR | O_NOFOLLOW, &obj,
			&actual_mode, NULL);
	print_message("dfs_test_lookup_hlpr(\"%s\") = %d\n", name, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_int_equal(actual_mode & S_IFMT, mode & S_IFMT);
}

static void
dfs_test_lookup_rel_hlpr(dfs_obj_t *parent, const char *name, mode_t mode)
{
	dfs_obj_t		*obj;
	mode_t			actual_mode;
	int			rc;

	rc = dfs_lookup_rel(dfs_mt, parent, name, O_RDWR | O_NOFOLLOW, &obj,
			    &actual_mode, NULL);
	print_message("dfs_test_lookup_rel_hlpr(\"%s\") = %d\n", name, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_int_equal(actual_mode & S_IFMT, mode & S_IFMT);
}

static void
dfs_test_lookup(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*dir;
	dfs_obj_t		*obj;
	char			*filename_file1 = "file1";
	char			*path_file1 = "/file1";
	char			*filename_file2 = "file2";
	char			*path_file2 = "/dir1/file2";
	char			*path_file2_sym_up = "/sym1/dir2/../file2";
	char			*filename_dir1 = "dir1";
	char			*path_dir1 = "/dir1";
	char			*filename_dir2 = "dir2";
	char			*path_dir2 = "/dir1/dir2";
	char			*filename_sym1 = "sym1";
	char			*path_sym1 = "/sym1";
	char			*filename_sym2 = "sym2";
	char			*path_sym2 = "/dir1/sym2";
	char                     long_name[DFS_MAX_NAME + 2];
	mode_t			create_mode = S_IWUSR | S_IRUSR;
	struct stat		stbuf;
	int			create_flags = O_RDWR | O_CREAT | O_EXCL;
	int			rc;

	if (arg->myrank != 0)
		return;

	/** Create /file1 */
	rc = dfs_open(dfs_mt, NULL, filename_file1, create_mode | S_IFREG,
		      create_flags, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);

	/** try chmod to a dir, should fail */
	rc = dfs_chmod(dfs_mt, NULL, filename_file1, S_IFDIR);
	assert_int_equal(rc, EINVAL);

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_lookup_hlpr(path_file1, S_IFREG);
	dfs_test_lookup_rel_hlpr(NULL, filename_file1, S_IFREG);

	/** Create /sym1 -> dir1 */
	rc = dfs_open(dfs_mt, NULL, filename_sym1, create_mode | S_IFLNK,
		      create_flags, 0, 0, filename_dir1, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, obj, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(stbuf.st_mode));
	assert_int_equal(stbuf.st_size, strlen(filename_dir1));
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_lookup_hlpr(path_sym1, S_IFLNK);
	dfs_test_lookup_rel_hlpr(NULL, filename_sym1, S_IFLNK);

	/** Create /dir1 */
	rc = dfs_open(dfs_mt, NULL, filename_dir1, create_mode | S_IFDIR,
		      create_flags, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	rc = dfs_ostatx(dfs_mt, dir, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISDIR(stbuf.st_mode));

	/** try chmod to a symlink, should fail (since chmod resolves link) */
	rc = dfs_chmod(dfs_mt, NULL, filename_sym1, S_IFLNK);
	assert_int_equal(rc, EINVAL);

	/** chmod + IXUSR to dir1 */
	rc = dfs_chmod(dfs_mt, NULL, filename_sym1, create_mode | S_IXUSR);
	assert_int_equal(rc, 0);

	/** verify mode */
	rc = dfs_stat(dfs_mt, NULL, filename_dir1, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, S_IFDIR | create_mode | S_IXUSR);

	dfs_test_lookup_hlpr(path_dir1, S_IFDIR);
	dfs_test_lookup_rel_hlpr(NULL, filename_dir1, S_IFDIR);

	/** Create /dir1/dir2 */
	rc = dfs_open(dfs_mt, dir, filename_dir2, create_mode | S_IFDIR,
		      create_flags, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_lookup_hlpr(path_dir2, S_IFDIR);
	dfs_test_lookup_rel_hlpr(dir, filename_dir2, S_IFDIR);

	/** Create /dir1/file2 */
	rc = dfs_open(dfs_mt, dir, filename_file2, create_mode | S_IFREG,
		      create_flags, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_lookup_hlpr(path_file2, S_IFREG);
	dfs_test_lookup_rel_hlpr(dir, filename_file2, S_IFREG);
	dfs_test_lookup_hlpr(path_file2_sym_up, S_IFREG);

	/** Create /dir1/sym2 -> file2 */
	rc = dfs_open(dfs_mt, dir, filename_sym2, create_mode | S_IFLNK,
		      create_flags, 0, 0, filename_file2, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, obj, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(stbuf.st_mode));
	assert_int_equal(stbuf.st_size, strlen(filename_file2));
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_lookup_hlpr(path_sym2, S_IFLNK);
	dfs_test_lookup_rel_hlpr(dir, filename_sym2, S_IFLNK);

	/** Close dir1 */
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	/** Lookup with a name exceeding the max allowed length */
	memset(long_name, 'a', sizeof(long_name) - 1);
	long_name[sizeof(long_name) - 1] = '\0';
	rc = dfs_lookup_rel(dfs_mt, NULL, long_name, O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, ENAMETOOLONG);
}

static void
dfs_test_syml(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*sym;
	char			*filename = "syml_file";
	char			*val = "SYMLINK VAL 1";
	char			tmp_buf[64];
	struct stat		stbuf;
	daos_size_t		size = 0;
	int			rc;

	if (arg->myrank != 0)
		goto syml_stat;

	rc = dfs_open_stat(dfs_mt, NULL, filename, S_IFLNK | S_IWUSR | S_IRUSR,
			   O_RDWR | O_CREAT | O_EXCL, 0, 0, val, &sym, &stbuf);
	assert_int_equal(rc, 0);

	/* symlink_value uses size plus space for the terminator, so it does not match stbuf */
	rc = dfs_get_symlink_value(sym, NULL, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(val) + 1);
	assert_int_equal(size, stbuf.st_size + 1);

	rc = dfs_get_symlink_value(sym, tmp_buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(val) + 1);
	assert_string_equal(val, tmp_buf);
	rc = dfs_release(sym);
	assert_int_equal(rc, 0);

syml_stat:
	par_barrier(PAR_COMM_WORLD);
	rc = dfs_stat(dfs_mt, NULL, filename, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, strlen(val));
	par_barrier(PAR_COMM_WORLD);
}

static void
dfs_test_syml_follow_hlpr(const char *name, mode_t mode)
{
	dfs_obj_t	*obj;
	mode_t		actual_mode;
	char		path[64];
	int		rc;

	strncpy(path, "/", 2);
	strncat(path, name, 62);

	/** O_NOFOLLOW should open the link itself */
	rc = dfs_lookup(dfs_mt, path, O_RDWR | O_NOFOLLOW, &obj,
			&actual_mode, NULL);
	print_message("dfs_test_syml_follow(\"%s\", O_NOFOLLOW) = %d\n",
		      path, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(actual_mode));

	/** O_NOFOLLOW should open the link itself */
	rc = dfs_lookup_rel(dfs_mt, NULL, name, O_RDWR | O_NOFOLLOW, &obj,
			    &actual_mode, NULL);
	print_message("dfs_test_syml_follow_rel(\"%s\", O_NOFOLLOW) = %d\n",
		      name, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(actual_mode));

	/** Default should follow the link */
	rc = dfs_lookup(dfs_mt, path, O_RDWR, &obj,
			&actual_mode, NULL);
	print_message("dfs_test_syml_follow(\"%s\") = %d\n", path, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_int_equal(actual_mode & S_IFMT, mode & S_IFMT);

	/** Default should follow the link */
	rc = dfs_lookup_rel(dfs_mt, NULL, name, O_RDWR, &obj,
			    &actual_mode, NULL);
	print_message("dfs_test_syml_follow_rel(\"%s\") = %d\n", name, rc);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	assert_int_equal(actual_mode & S_IFMT, mode & S_IFMT);

	/** Default access should follow the link */
	rc = dfs_access(dfs_mt, NULL, name, R_OK | W_OK);
	print_message("dfs_test_syml_follow_access(\"%s\") = %d\n", name, rc);
	assert_int_equal(rc, 0);
}

static void
dfs_test_syml_follow(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*obj;
	char			*name_file = "reg_file";
	char			*name_dir = "test_dir";
	char			*name_sym_to_file = "sym_to_file";
	char			*name_sym_to_dir = "sym_to_dir";
	char			*name_sym_to_sym = "sym_to_sym";
	char			*name_sym_to_self = "sym_to_self";
	char			*path_sym_to_self = "/sym_to_self";
	int			rc;

	if (arg->myrank != 0)
		return;

	/** Create /file */
	rc = dfs_open(dfs_mt, NULL, name_file, S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** Create /sym_to_file -> file */
	rc = dfs_open(dfs_mt, NULL, name_sym_to_file, S_IFLNK,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, name_file, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_syml_follow_hlpr(name_sym_to_file, S_IFREG);

	/** Create /dir */
	rc = dfs_open(dfs_mt, NULL, name_dir, S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** Create /sym_to_dir -> dir */
	rc = dfs_open(dfs_mt, NULL, name_sym_to_dir, S_IFLNK,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, name_dir, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_syml_follow_hlpr(name_sym_to_dir, S_IFDIR);

	/** Create /sym_to_sym -> sym_to_file */
	rc = dfs_open(dfs_mt, NULL, name_sym_to_sym, S_IFLNK,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, name_sym_to_file, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_syml_follow_hlpr(name_sym_to_sym, S_IFREG);

	/** Create /sym_to_self -> sym_to_self */
	rc = dfs_open(dfs_mt, NULL, name_sym_to_self, S_IFLNK,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, name_sym_to_self, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/* Lookup on link with a loop should return ELOOP */
	rc = dfs_lookup(dfs_mt, path_sym_to_self, O_RDWR, &obj, NULL, NULL);
	print_message("dfs_test_syml_follow_eloop(\"%s\") = %d\n",
		      path_sym_to_self, rc);
	assert_int_equal(rc, ELOOP);

	rc = dfs_lookup_rel(dfs_mt, NULL, name_sym_to_self, O_RDWR, &obj,
			    NULL, NULL);
	print_message("dfs_test_syml_follow_eloop_rel(\"%s\") = %d\n",
		      name_sym_to_self, rc);
	assert_int_equal(rc, ELOOP);
}

/* dfs has no notion of the process root, so a symlink with an absolute value cannot be followed
 * and is rejected with EINVAL wherever the link sits, in the container root or below. The link
 * itself is still returned with O_NOFOLLOW, and a relative link that walks the same way works.
 */
static void
dfs_test_syml_abs(void **state)
{
	test_arg_t *arg = *state;
	dfs_obj_t  *dir;
	dfs_obj_t  *obj;
	mode_t      mode;
	char        value[64];
	daos_size_t value_len;
	int         rc;

	if (arg->myrank != 0)
		return;

	/** /abs_dir/target, /abs_root -> /abs_dir/target, /abs_dir/abs_deep -> /abs_dir/target */
	rc = dfs_open(dfs_mt, NULL, "abs_dir", S_IFDIR | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir, "target", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "abs_root", S_IFLNK, O_RDWR | O_CREAT | O_EXCL, 0, 0,
		      "/abs_dir/target", &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir, "abs_deep", S_IFLNK, O_RDWR | O_CREAT | O_EXCL, 0, 0,
		      "/abs_dir/target", &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	/** /abs_dir/rel_deep -> ../abs_dir/target, the same target reached relatively */
	rc = dfs_open(dfs_mt, dir, "rel_deep", S_IFLNK, O_RDWR | O_CREAT | O_EXCL, 0, 0,
		      "../abs_dir/target", &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** following an absolute value fails the same way at both depths */
	rc = dfs_lookup(dfs_mt, "/abs_root", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, EINVAL);
	rc = dfs_lookup(dfs_mt, "/abs_dir/abs_deep", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, EINVAL);
	rc = dfs_lookup_rel(dfs_mt, NULL, "abs_root", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, EINVAL);
	rc = dfs_lookup_rel(dfs_mt, dir, "abs_deep", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, EINVAL);
	rc = dfs_access(dfs_mt, NULL, "abs_root", R_OK);
	assert_int_equal(rc, EINVAL);
	rc = dfs_access(dfs_mt, dir, "abs_deep", R_OK);
	assert_int_equal(rc, EINVAL);
	/** and in the middle of a path */
	rc = dfs_lookup(dfs_mt, "/abs_root/x", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, EINVAL);

	/** the link itself is still accessible */
	rc = dfs_lookup(dfs_mt, "/abs_root", O_RDONLY | O_NOFOLLOW, &obj, &mode, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(mode));
	value_len = sizeof(value);
	rc        = dfs_get_symlink_value(obj, value, &value_len);
	assert_int_equal(rc, 0);
	assert_string_equal(value, "/abs_dir/target");
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_lookup_rel(dfs_mt, dir, "abs_deep", O_RDONLY | O_NOFOLLOW, &obj, &mode, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISLNK(mode));
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_chown(dfs_mt, dir, "abs_deep", geteuid(), getegid(), O_NOFOLLOW);
	assert_int_equal(rc, 0);

	/** a relative value reaching the same target is followed */
	rc = dfs_lookup_rel(dfs_mt, dir, "rel_deep", O_RDONLY, &obj, &mode, NULL);
	assert_int_equal(rc, 0);
	assert_true(S_ISREG(mode));
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	rc = dfs_remove(dfs_mt, dir, "rel_deep", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "abs_deep", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "target", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "abs_root", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "abs_dir", false, NULL);
	assert_int_equal(rc, 0);
}

static int
dfs_test_file_gen(const char *name, daos_size_t chunk_size, daos_oclass_id_t cid,
		  daos_size_t file_size)
{
	dfs_obj_t	*obj;
	char		*buf;
	d_sg_list_t	sgl;
	d_iov_t		iov;
	daos_size_t	buf_size = 128 * 1024;
	daos_size_t	io_size;
	daos_size_t	size = 0;
	struct stat	stbuf;
	int		rc = 0;

	D_ALLOC(buf, buf_size);
	if (buf == NULL)
		return -DER_NOMEM;
	d_iov_set(&iov, buf, buf_size);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	rc = dfs_open(dfs_mt, NULL, name, S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, cid, chunk_size, NULL, &obj);
	assert_int_equal(rc, 0);

	rc = dfs_punch(dfs_mt, obj, 10, DFS_MAX_FSIZE);
	assert_int_equal(rc, 0);
	rc = dfs_ostat(dfs_mt, obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 10);

	/** test for overflow */
	rc = dfs_punch(dfs_mt, obj, 9, DFS_MAX_FSIZE - 1);
	assert_int_equal(rc, 0);
	rc = dfs_ostat(dfs_mt, obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 9);

	rc = dfs_punch(dfs_mt, obj, 0, DFS_MAX_FSIZE);
	assert_int_equal(rc, 0);
	rc = dfs_ostat(dfs_mt, obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 0);

	while (size < file_size) {
		io_size = file_size - size;
		io_size = min(io_size, buf_size);

		sgl.sg_iovs[0].iov_len = io_size;
		dts_buf_render(buf, io_size);
		rc = dfs_write(dfs_mt, obj, &sgl, size, NULL);
		assert_int_equal(rc, 0);
		size += io_size;
	}

	rc = dfs_release(obj);
	D_FREE(buf);
	return rc;
}

static void
dfs_test_rm(const char *name)
{
	int	rc;

	rc = dfs_remove(dfs_mt, NULL, name, 0, NULL);
	assert_int_equal(rc, 0);
}

int dfs_test_thread_nr		= 8;
#define DFS_TEST_MAX_THREAD_NR	(16)
pthread_t dfs_test_tid[DFS_TEST_MAX_THREAD_NR];

struct dfs_test_thread_arg {
	int			thread_idx;
	pthread_barrier_t	*barrier;
	char			*name;
	char			*pool;
	daos_size_t		total_size;
	daos_size_t		stride;
};

struct dfs_test_thread_arg dfs_test_targ[DFS_TEST_MAX_THREAD_NR];

static void *
dfs_test_read_thread(void *arg)
{
	struct dfs_test_thread_arg	*targ = arg;
	dfs_obj_t			*obj;
	char				*buf;
	d_sg_list_t			sgl;
	d_iov_t				iov;
	daos_size_t			buf_size;
	daos_size_t			read_size, got_size;
	daos_size_t			off = 0;
	int				rc;

	print_message("dfs_test_read_thread %d\n", targ->thread_idx);

	buf_size = targ->stride;
	D_ALLOC(buf, buf_size);
	D_ASSERT(buf != NULL);
	d_iov_set(&iov, buf, buf_size);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	pthread_barrier_wait(targ->barrier);
	rc = dfs_open(dfs_mt, NULL, targ->name, S_IFREG, O_RDONLY, 0, 0, NULL, &obj);
	print_message("dfs_test_read_thread %d, dfs_open rc %d.\n", targ->thread_idx, rc);
	assert_int_equal(rc, 0);

	off = targ->thread_idx * targ->stride;
	while (off < targ->total_size) {
		read_size = min(targ->total_size - off, targ->stride);
		sgl.sg_iovs[0].iov_len = read_size;

		rc = dfs_read(dfs_mt, obj, &sgl, off, &got_size, NULL);
		if (rc || read_size != got_size)
			print_message("thread %d: rc %d, got_size %d.\n",
				      targ->thread_idx, rc, (int)got_size);
		assert_int_equal(rc, 0);
		assert_int_equal(read_size, got_size);
		off += targ->stride * dfs_test_thread_nr;
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	D_FREE(buf);

	print_message("dfs_test_read_thread %d succeed.\n", targ->thread_idx);
	pthread_exit(NULL);
}

static void
dfs_test_read_shared_file(void **state)
{
	test_arg_t		*arg = *state;
	daos_size_t		chunk_size = 64;
	daos_size_t		file_size = 256000;
	pthread_barrier_t	barrier;
	char			name[16];
	int			i;
	int			rc;

	par_barrier(PAR_COMM_WORLD);

	sprintf(name, "MTA_file_%d", arg->myrank);
	rc = dfs_test_file_gen(name, chunk_size, OC_S1, file_size);
	assert_int_equal(rc, 0);

	/* usr barrier to all threads start at the same time and start
	 * concurrent test.
	 */
	pthread_barrier_init(&barrier, NULL, dfs_test_thread_nr + 1);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		dfs_test_targ[i].thread_idx = i;
		dfs_test_targ[i].stride = 77;
		dfs_test_targ[i].name = name;
		dfs_test_targ[i].total_size = file_size;
		dfs_test_targ[i].barrier = &barrier;
		rc = pthread_create(&dfs_test_tid[i], NULL,
				    dfs_test_read_thread, &dfs_test_targ[i]);
		assert_int_equal(rc, 0);
	}

	pthread_barrier_wait(&barrier);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		rc = pthread_join(dfs_test_tid[i], NULL);
		assert_int_equal(rc, 0);
	}

	dfs_test_rm(name);
	par_barrier(PAR_COMM_WORLD);
}

static void
dfs_test_lookupx(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t               *obj, *file_obj, *link_obj, *dir2_obj;
	char			*dir1 = "xdir1", *dir2 = "xdir2";
	mode_t			create_mode = S_IWUSR | S_IRUSR;
	int			create_flags = O_RDWR | O_CREAT;
	char			*xnames[] = {"x1", "x2", "x3"};
	int			vals_in[] = {1, 2, 3};
	void			*vals_out[3];
	daos_size_t		*val_sizes;
	mode_t			mode;
	struct stat             stbuf;
	int			i;
	int			rc;

	if (arg->myrank != 0)
		return;

	/** Create dir1 */
	rc = dfs_open(dfs_mt, NULL, dir1, create_mode | S_IFDIR, create_flags,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);

	rc = dfs_setxattr(dfs_mt, obj, xnames[0], &vals_in[0], sizeof(int), 0);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, obj, xnames[1], &vals_in[1], sizeof(int), 0);
	assert_int_equal(rc, 0);

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** Create dir2 */
	rc = dfs_open(dfs_mt, NULL, dir2, create_mode | S_IFDIR, create_flags,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	D_ALLOC_ARRAY(val_sizes, 3);
	D_ASSERT(val_sizes != NULL);

	/** MSC - this is currently not allowed by the DAOS obj API */
#if 0
	/** lookup with xattr first without sink buffer for vals */
	rc = dfs_lookupx(dfs_mt, NULL, dir1, O_RDWR, &obj, &mode, &stbuf, 3,
			 xnames, NULL, val_sizes);
	assert_int_equal(rc, 0);
	assert_int_equal(val_sizes[0], sizeof(int));
	assert_int_equal(val_sizes[1], sizeof(int));
	assert_int_equal(val_sizes[2], 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
#endif

	for (i = 0; i < 3; i++) {
		D_ALLOC(vals_out[i], sizeof(int));
		D_ASSERT(vals_out[i] != NULL);
		*((int *)vals_out[i]) = 5;
		val_sizes[i] = sizeof(int);
	}

	rc = dfs_lookupx(dfs_mt, NULL, dir1, O_RDWR, &obj, &mode, &stbuf, 3,
			 xnames, vals_out, val_sizes);
	assert_int_equal(rc, 0);
	assert_int_equal(val_sizes[0], sizeof(int));
	assert_int_equal(val_sizes[1], sizeof(int));
	assert_int_equal(val_sizes[2], 0);
	assert_int_equal(*((int *)vals_out[0]), vals_in[0]);
	assert_int_equal(*((int *)vals_out[1]), vals_in[1]);
	assert_int_equal(*((int *)vals_out[2]), 5);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** Create a file in dir1, add xattrs, and look up its hardlink from root. */
	rc = dfs_lookup_rel(dfs_mt, NULL, dir1, O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, obj, "xfile", S_IFREG | create_mode, create_flags, 0, 0, NULL,
		      &file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	for (i = 0; i < 3; i++) {
		rc = dfs_setxattr(dfs_mt, file_obj, xnames[i], &vals_in[i], sizeof(int), 0);
		assert_int_equal(rc, 0);
	}
	rc = dfs_lookup_rel(dfs_mt, NULL, dir2, O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, file_obj, obj, "xfile_link", &link_obj, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(link_obj);
	assert_int_equal(rc, 0);
	dir2_obj = obj;

	for (i = 0; i < 3; i++) {
		*((int *)vals_out[i]) = 5;
		val_sizes[i]          = sizeof(int);
	}
	rc = dfs_lookupx(dfs_mt, dir2_obj, "xfile_link", O_RDWR, &obj, &mode, &stbuf, 3, xnames,
			 vals_out, val_sizes);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	for (i = 0; i < 3; i++) {
		assert_int_equal(val_sizes[i], sizeof(int));
		assert_int_equal(*((int *)vals_out[i]), vals_in[i]);
	}
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_lookup_rel(dfs_mt, NULL, dir1, O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, obj, "xfile", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2_obj, "xfile_link", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir2_obj);
	assert_int_equal(rc, 0);

	for (i = 0; i < 3; i++)
		*((int *)vals_out[i]) = 5;

	val_sizes[2] = sizeof(int);
	rc = dfs_lookupx(dfs_mt, NULL, dir2, O_RDWR, &obj, &mode, &stbuf, 3,
			 xnames, vals_out, val_sizes);
	assert_int_equal(rc, 0);
	assert_int_equal(val_sizes[0], 0);
	assert_int_equal(val_sizes[1], 0);
	assert_int_equal(val_sizes[2], 0);
	assert_int_equal(*((int *)vals_out[0]), 5);
	assert_int_equal(*((int *)vals_out[1]), 5);
	assert_int_equal(*((int *)vals_out[2]), 5);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	for (i = 0; i < 3; i++)
		D_FREE(vals_out[i]);
	D_FREE(val_sizes);
}

static void
dfs_test_io_error_code(void **state)
{
	/** enough tiny extents that the dkey IOD gets split into several serialized RPCs */
#define LIST_IO_NR (DAOS_ARRAY_LIST_IO_LIMIT * 16 + 1)
	test_arg_t	*arg = *state;
	dfs_obj_t	*file;
	daos_event_t	ev, *evp;
	daos_range_t     iod_rg;
	daos_range_t    *iod_rgs;
	dfs_iod_t	iod;
	d_sg_list_t	sgl;
	d_iov_t		iov;
	char            *buf;
	daos_size_t	read_size;
	int              i;
	int		rc;

	if (arg->myrank != 0)
		return;

	D_ALLOC_ARRAY(iod_rgs, LIST_IO_NR);
	D_ALLOC_ARRAY(buf, LIST_IO_NR);

	rc = dfs_open(dfs_mt, NULL, "io_error", S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, 0, 0, NULL, &file);
	assert_int_equal(rc, 0);

	/** a long run of tiny extents is supported; the array layer splits and throttles it */
	iod.iod_nr = LIST_IO_NR;
	for (i = 0; i < LIST_IO_NR; i++) {
		iod_rgs[i].rg_idx = i + 2;
		iod_rgs[i].rg_len = 1;
	}
	iod.iod_rgs = iod_rgs;
	d_iov_set(&iov, buf, LIST_IO_NR);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_writex(dfs_mt, file, &iod, &sgl, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_readx(dfs_mt, file, &iod, &sgl, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal(read_size, LIST_IO_NR);

	/*
	 * set an IOD that has writes more data than sgl to trigger error in
	 * array layer.
	 */
	iod.iod_nr = 1;
	iod_rg.rg_idx = 0;
	iod_rg.rg_len = 10;
	iod.iod_rgs   = &iod_rg;
	d_iov_set(&iov, buf, 5);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	/** Write */
	if (arg->async) {
		rc = daos_event_init(&ev, arg->eq, NULL);
		assert_rc_equal(rc, 0);
	}
	rc = dfs_writex(dfs_mt, file, &iod, &sgl, arg->async ? &ev : NULL);
	if (arg->async) {
		/** Wait for completion */
		rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
		assert_rc_equal(rc, 1);
		assert_ptr_equal(evp, &ev);
		assert_int_equal(evp->ev_error, EINVAL);

		rc = daos_event_fini(&ev);
		assert_rc_equal(rc, 0);
	} else {
		assert_int_equal(rc, EINVAL);
	}

	/** Read */
	if (arg->async) {
		rc = daos_event_init(&ev, arg->eq, NULL);
		assert_rc_equal(rc, 0);
	}
	rc = dfs_readx(dfs_mt, file, &iod, &sgl, &read_size,
		       arg->async ? &ev : NULL);
	if (arg->async) {
		/** Wait for completion */
		rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
		assert_rc_equal(rc, 1);
		assert_ptr_equal(evp, &ev);
		assert_int_equal(evp->ev_error, EINVAL);

		rc = daos_event_fini(&ev);
		assert_rc_equal(rc, 0);
	} else {
		assert_int_equal(rc, EINVAL);
	}

	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "io_error", 0, NULL);
	assert_int_equal(rc, 0);
	D_FREE(buf);
	D_FREE(iod_rgs);
#undef LIST_IO_NR
}

int dfs_test_rc[DFS_TEST_MAX_THREAD_NR];

static void *
dfs_test_mkdir_thread(void *arg)
{
	struct dfs_test_thread_arg	*targ = arg;
	int				rc;

	pthread_barrier_wait(targ->barrier);
	rc = dfs_mkdir(dfs_mt, NULL, targ->name, S_IFDIR, OC_S1);
	print_message("dfs_test_mkdir_thread %d, dfs_mkdir rc %d.\n", targ->thread_idx, rc);
	dfs_test_rc[targ->thread_idx] = rc;
	pthread_exit(NULL);
}

static void
dfs_test_mt_mkdir(void **state)
{
	test_arg_t		*arg = *state;
	char			name[16];
	pthread_barrier_t	barrier;
	int			i, one_success;
	int			rc;

	par_barrier(PAR_COMM_WORLD);

	sprintf(name, "MTA_dir_%d", arg->myrank);

	/* usr barrier to all threads start at the same time and start
	 * concurrent test.
	 */
	pthread_barrier_init(&barrier, NULL, dfs_test_thread_nr + 1);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		dfs_test_targ[i].thread_idx = i;
		dfs_test_targ[i].name = name;
		dfs_test_targ[i].barrier = &barrier;
		rc = pthread_create(&dfs_test_tid[i], NULL,
				    dfs_test_mkdir_thread, &dfs_test_targ[i]);
		assert_int_equal(rc, 0);
	}

	pthread_barrier_wait(&barrier);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		rc = pthread_join(dfs_test_tid[i], NULL);
		assert_int_equal(rc, 0);
	}

	one_success = 0;
	for (i = 0; i < dfs_test_thread_nr; i++) {
		if (dfs_test_rc[i] == 0) {
			if (one_success == 0) {
				one_success++;
				continue;
			}
			print_error("mkdir succeeded on more than thread\n");
			assert_int_not_equal(dfs_test_rc[i], 0);
		}
		if (dfs_test_rc[i] != EEXIST)
			print_error("mkdir returned unexpected error: %d\n",
				    dfs_test_rc[i]);
		assert_int_equal(dfs_test_rc[i], EEXIST);
	}

	if (one_success != 1)
		print_error("all mkdirs failed, expected 1 to succeed\n");
	assert_int_equal(one_success, 1);

	dfs_test_rm(name);
	par_barrier(PAR_COMM_WORLD);
}

static void
dfs_test_rename(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t               *obj1, *obj2, *root;
	char			*f1 = "f1";
	char			*f2 = "f2";
	d_sg_list_t		sgl;
	d_iov_t			iov;
	char			buf[64];
	char                     rbuf[64];
	daos_size_t              read_size;
	struct stat		stbuf;
	struct timespec		prev_ts;
	int			rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, f1, S_IFREG | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &obj1);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, f2, S_IFREG | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &obj2);
	assert_int_equal(rc, 0);

	d_iov_set(&iov, buf, 64);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;
	dts_buf_render(buf, 64);
	rc = dfs_write(dfs_mt, obj2, &sgl, 64, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_ostatx(dfs_mt, obj1, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(stbuf.st_size == 0);
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostatx(dfs_mt, obj2, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(stbuf.st_size == 128);
	assert_int_equal(stbuf.st_blksize, DFS_DEFAULT_CHUNK_SIZE);

	rc = dfs_chmod(dfs_mt, NULL, f1, S_IFREG | S_IRUSR | S_IWUSR);
	assert_int_equal(rc, 0);
	rc = dfs_chmod(dfs_mt, NULL, f2, S_IFREG | S_IRUSR | S_IWUSR | S_IXUSR);
	assert_int_equal(rc, 0);

	daos_event_t ev, *evp;

	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_size = 1234;
	rc = daos_event_init(&ev, arg->eq, NULL);
	rc = dfs_ostatx(dfs_mt, obj1, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	/** check ctime updated */
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	assert_true(stbuf.st_size == 0);

	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_size = 1234;
	rc = daos_event_init(&ev, arg->eq, NULL);
	rc = dfs_ostatx(dfs_mt, obj2, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	/** check ctime updated */
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	assert_true(stbuf.st_size == 128);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, NULL, f2, &stbuf);
	assert_int_equal(rc, 0);

	/** renaming / exchanging an entry with itself must succeed and not destroy the file */
	rc = dfs_move(dfs_mt, NULL, f2, NULL, f2, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_exchange(dfs_mt, NULL, f2, NULL, f2);
	assert_int_equal(rc, 0);
	/** same parent dir, but through a different open handle */
	rc = dfs_lookup(dfs_mt, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_move(dfs_mt, root, f2, NULL, f2, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_exchange(dfs_mt, root, f2, NULL, f2);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	/** the entry, its metadata and its data should all be intact */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, NULL, f2, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 128);
	memset(rbuf, 0, 64);
	d_iov_set(&iov, rbuf, 64);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_read(dfs_mt, obj2, &sgl, 64, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal(read_size, 64);
	assert_int_equal(memcmp(buf, rbuf, 64), 0);

	rc = dfs_move(dfs_mt, NULL, f2, NULL, f1, NULL);
	assert_int_equal(rc, 0);

	/** try to stat obj1 corresponding to f1 which was removed, should fail. */
	rc = dfs_ostatx(dfs_mt, obj1, &stbuf, NULL);
	assert_int_equal(rc, ENOENT);
	rc = daos_event_init(&ev, arg->eq, NULL);
	rc = dfs_ostatx(dfs_mt, obj1, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, ENOENT);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);

	rc = dfs_remove(dfs_mt, NULL, f1, 0, NULL);
	assert_int_equal(rc, 0);

	/** try to stat obj2 corresponding to f2 which was renamed, should fail. */
	rc = dfs_ostatx(dfs_mt, obj2, &stbuf, NULL);
	assert_int_equal(rc, ENOENT);
	rc = daos_event_init(&ev, arg->eq, NULL);
	rc = dfs_ostatx(dfs_mt, obj2, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, ENOENT);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);

	rc = dfs_release(obj2);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj1);
	assert_int_equal(rc, 0);
}

static void
dfs_test_compat(void **state)
{
	test_arg_t	*arg = *state;
	uuid_t		uuid;
	daos_handle_t	coh;
	dfs_t		*dfs;
	int		rc;
	char		uuid_str[37];

	uuid_clear(uuid);

	if (arg->myrank != 0)
		return;

	print_message("creating DFS container with a uuid pointer (not set by caller) ...\n");
	rc = dfs_cont_create(arg->pool.poh, &uuid, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	print_message("Created POSIX Container "DF_UUIDF"\n", DP_UUID(uuid));
	uuid_unparse(uuid, uuid_str);
	rc = daos_cont_open(arg->pool.poh, uuid_str, DAOS_COO_RW, &coh, NULL, NULL);
	assert_success(rc);
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, uuid_str, 1, NULL);
	assert_success(rc);
	print_message("Destroyed POSIX Container "DF_UUIDF"\n", DP_UUID(uuid));

	print_message("creating DFS container with a NULL pointer, should fail ...\n");
	rc = dfs_cont_create(arg->pool.poh, NULL, NULL, &coh, &dfs);
	assert_int_equal(rc, EINVAL);
}

static void
dfs_test_handles(void **state)
{
	test_arg_t		*arg = *state;
	dfs_t			*dfs_l, *dfs_g;
	d_iov_t			ghdl = { NULL, 0, 0 };
	dfs_obj_t		*file;
	int			rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_init();
	assert_int_equal(rc, 0);

	/** create and connect to DFS container */
	rc = dfs_connect(arg->pool.pool_str, arg->group, "cont0", O_CREAT | O_RDWR, NULL, &dfs_l);
	assert_int_equal(rc, 0);

	/** create a file with "local" handle */
	rc = dfs_open(dfs_l, NULL, "testfile", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0,
		      NULL, &file);
	assert_int_equal(rc, 0);
	dfs_release(file);

	rc = dfs_local2global_all(dfs_l, &ghdl);
	assert_int_equal(rc, 0);

	D_ALLOC(ghdl.iov_buf, ghdl.iov_buf_len);
	ghdl.iov_len = ghdl.iov_buf_len;

	rc = dfs_local2global_all(dfs_l, &ghdl);
	assert_int_equal(rc, 0);

	rc = dfs_global2local_all(O_RDWR, ghdl, &dfs_g);
	assert_int_equal(rc, 0);

	/** open the file with "global" handle */
	rc = dfs_open(dfs_g, NULL, "testfile", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL,
		      &file);
	assert_int_equal(rc, 0);
	dfs_release(file);

	rc = dfs_disconnect(dfs_l);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs_g);
	assert_int_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
	D_FREE(ghdl.iov_buf);
}

static void *
dfs_test_connect_thread(void *arg)
{
	struct dfs_test_thread_arg	*targ = arg;
	dfs_t				*dfs;
	int				rc;

	pthread_barrier_wait(targ->barrier);
	printf("Thread %d connecting to pool %s cont %s\n", targ->thread_idx, targ->pool,
	       targ->name);
	dfs_init();
	rc = dfs_connect(targ->pool, NULL, targ->name, O_CREAT | O_RDWR, NULL, &dfs);
	dfs_test_rc[targ->thread_idx] = rc;
	if (rc) {
		printf("Thread %d failed to connect %d\n", targ->thread_idx, rc);
		pthread_exit(NULL);
	}

	rc = dfs_disconnect(dfs);
	dfs_test_rc[targ->thread_idx] = rc;
	if (rc) {
		printf("Thread %d failed to disconnect %d\n", targ->thread_idx, rc);
		pthread_exit(NULL);
	}
	dfs_fini();
	pthread_exit(NULL);
}

static void
dfs_test_mt_connect(void **state)
{
	test_arg_t		*arg = *state;
	char			name[16];
	pthread_barrier_t	barrier;
	int			i;
	int			rc;

	par_barrier(PAR_COMM_WORLD);

	sprintf(name, "MTA_cont_%d", arg->myrank);

	pthread_barrier_init(&barrier, NULL, dfs_test_thread_nr + 1);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		dfs_test_targ[i].thread_idx = i;
		dfs_test_targ[i].name = name;
		dfs_test_targ[i].barrier = &barrier;
		dfs_test_targ[i].pool = arg->pool.pool_str;
		rc = pthread_create(&dfs_test_tid[i], NULL, dfs_test_connect_thread,
				    &dfs_test_targ[i]);
		assert_int_equal(rc, 0);
	}
	pthread_barrier_wait(&barrier);
	for (i = 0; i < dfs_test_thread_nr; i++) {
		rc = pthread_join(dfs_test_tid[i], NULL);
		assert_int_equal(rc, 0);
	}

	for (i = 0; i < dfs_test_thread_nr; i++)
		assert_int_equal(dfs_test_rc[i], 0);

	rc = daos_cont_destroy(arg->pool.poh, name, 0, NULL);
	assert_rc_equal(rc, 0);
	par_barrier(PAR_COMM_WORLD);
}

static void
run_chown_tests(dfs_obj_t *obj, char *name, int mode)
{
	dfs_obj_t	*sym;
	char		*s = "sym_chown_test";
	struct stat	stbuf;
	uid_t		orig_uid;
	gid_t		orig_gid;
	struct timespec	prev_ts;
	int		rc;

	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;

	orig_uid = stbuf.st_uid;
	orig_gid = stbuf.st_gid;

	/** should succeed but not change anything */
	rc = dfs_chown(dfs_mt, NULL, name, -1, -1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, orig_uid);
	assert_int_equal(stbuf.st_gid, orig_gid);
	/** check ctime unchanged */
	assert_int_equal(prev_ts.tv_sec, stbuf.st_ctim.tv_sec);
	assert_int_equal(prev_ts.tv_nsec, stbuf.st_ctim.tv_nsec);

	/** set uid to 0 */
	rc = dfs_chown(dfs_mt, NULL, name, 0, -1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 0);
	assert_int_equal(stbuf.st_gid, orig_gid);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;

	/** set gid to 0 */
	rc = dfs_chown(dfs_mt, NULL, name, -1, 0, 0);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 0);
	assert_int_equal(stbuf.st_gid, 0);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;

	/** set uid to 3, gid to 4 - using dfs_osetattr */
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_uid = 3;
	stbuf.st_gid = 4;
	rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_UID | DFS_SET_ATTR_GID);
	assert_int_equal(rc, 0);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;

	/** set uid to 1, gid to 2 */
	rc = dfs_chown(dfs_mt, NULL, name, 1, 2, 0);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 1);
	assert_int_equal(stbuf.st_gid, 2);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	prev_ts.tv_sec = stbuf.st_ctim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_ctim.tv_nsec;

	/** create a symlink to that file/dir */
	rc = dfs_open(dfs_mt, NULL, s, S_IFLNK | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0, 0,
		      name, &sym);
	assert_int_equal(rc, 0);

	/** chown of file/dir through symlink */
	rc = dfs_chown(dfs_mt, NULL, s, 3, 4, 0);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);

	/** chown of symlink itself */
	rc = dfs_chown(dfs_mt, NULL, s, 5, 6, O_NOFOLLOW);
	assert_int_equal(rc, 0);
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	rc = dfs_stat(dfs_mt, NULL, s, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 5);
	assert_int_equal(stbuf.st_gid, 6);

	rc = dfs_release(sym);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, s, 0, NULL);
	assert_int_equal(rc, 0);
}

static void
dfs_test_chown(void **state)
{
	test_arg_t	*arg = *state;
	dfs_obj_t	*file, *dir;
	char		*f = "chown_test_f";
	char		*d = "chown_test_d";
	struct stat	stbuf;
	struct stat	stbuf2;
	char		*filename_file1 = "open_stat1";
	char		*filename_file2 = "open_stat2";
	mode_t		create_mode = S_IWUSR | S_IRUSR;
	int		create_flags = O_RDWR | O_CREAT | O_EXCL;
	struct timespec  ctime_orig, mtime_orig;
	mode_t           orig_mode;
	int		rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_lookup(dfs_mt, "/", O_RDWR, &dir, &orig_mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, geteuid());
	assert_int_equal(stbuf.st_gid, getegid());
	mtime_orig.tv_sec  = stbuf.st_mtim.tv_sec;
	mtime_orig.tv_nsec = stbuf.st_mtim.tv_nsec;
	ctime_orig.tv_sec  = stbuf.st_ctim.tv_sec;
	ctime_orig.tv_nsec = stbuf.st_ctim.tv_nsec;

	/** chown of root and see if visible */
	print_message("Running chown tests on root object...\n");
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_uid          = 3;
	stbuf.st_gid          = 4;
	stbuf.st_mtim.tv_sec  = mtime_orig.tv_sec + 10;
	stbuf.st_mtim.tv_nsec = mtime_orig.tv_nsec;
	stbuf.st_mode         = orig_mode | S_IROTH | S_IWOTH | S_IXOTH;
	rc                    = dfs_osetattr(dfs_mt, dir, &stbuf,
					     DFS_SET_ATTR_UID | DFS_SET_ATTR_GID | DFS_SET_ATTR_MTIME |
						 DFS_SET_ATTR_MODE);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup(dfs_mt, "/", O_RDWR, &dir, NULL, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, orig_mode | S_IROTH | S_IWOTH | S_IXOTH);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_true(check_ts(ctime_orig, stbuf.st_ctim));
	assert_int_equal(mtime_orig.tv_sec + 10, stbuf.st_mtim.tv_sec);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, NULL, f, S_IFREG | S_IWUSR | S_IRUSR | S_IXUSR, create_flags,
		      0, 0, NULL, &file);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, d, S_IFDIR | S_IWUSR | S_IRUSR | S_IXUSR, create_flags,
		      0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	print_message("Running chown tests on file object...\n");
	run_chown_tests(file, f, S_IFREG);
	print_message("done\n");
	print_message("Running chown tests on dir object...\n");
	run_chown_tests(dir, d, S_IFDIR);
	print_message("done\n");

	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, f, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, d, 0, NULL);
	assert_int_equal(rc, 0);

	/* Test the open_stat call with passing in uid/gid */
	/** Create /file1 */
	rc = dfs_open_stat(dfs_mt, NULL, filename_file1, create_mode | S_IFREG,
			   create_flags, 0, 0, NULL, &file, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_release(file);
	assert_int_equal(rc, 0);

	/** verify ownership */
	rc = dfs_stat(dfs_mt, NULL, filename_file1, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, geteuid());
	assert_int_equal(stbuf.st_gid, getegid());

	/* Now do a create with uid/gid set */
	stbuf2.st_uid = 14;
	stbuf2.st_gid = 15;
	rc = dfs_open_stat(dfs_mt, NULL, filename_file2, create_mode | S_IFREG,
			   create_flags, 0, 0, NULL, &file, &stbuf2);
	assert_int_equal(rc, 0);

	assert_int_equal(stbuf2.st_uid, 14);
	assert_int_equal(stbuf2.st_gid, 15);

	rc = dfs_release(file);
	assert_int_equal(rc, 0);

	/** verify ownership */
	rc = dfs_stat(dfs_mt, NULL, filename_file2, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, stbuf2.st_uid);
	assert_int_equal(stbuf.st_gid, stbuf2.st_gid);
}

static void
printtimespec(struct timespec ts)
{
	char buf[128];

	strftime(buf, sizeof(buf), "%D %T", gmtime(&ts.tv_sec));
	print_message("\tTime: %s.%09ld UTC\n", buf, ts.tv_nsec);
	print_message("\tRaw timespec.tv_sec: %jd\n", (intmax_t)ts.tv_sec);
	print_message("\tRaw timespec.tv_nsec: %09ld\n", ts.tv_nsec);
}

static void
run_time_tests(dfs_obj_t *obj, char *name, int mode)
{
	d_sg_list_t		sgl;
	d_iov_t			iov;
	char			buf[64];
	struct stat		stbuf;
	struct timespec          prev_ts, first_ts, now;
	daos_size_t		size;
	dfs_obj_t		*tmp_obj;
	struct tm                tm = {0};
	time_t                   ts;
	char                    *p;
	struct tm               *timeptr;
	char                     time_str[64];
	int			rc;

	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	prev_ts.tv_sec = stbuf.st_mtim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_mtim.tv_nsec;

	/** store the first modification timestamp (at creation time) */
	first_ts.tv_sec = prev_ts.tv_sec;
	first_ts.tv_nsec = prev_ts.tv_nsec;

	printf("Start Time:\n");
	printtimespec(first_ts);
	usleep(10000);
	if (S_ISREG(mode)) {
		d_iov_set(&iov, buf, 64);
		sgl.sg_nr = 1;
		sgl.sg_nr_out = 1;
		sgl.sg_iovs = &iov;
		dts_buf_render(buf, 64);
		rc = dfs_write(dfs_mt, obj, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
	} else {
		rc = dfs_mkdir(dfs_mt, obj, "d1", S_IFDIR, OC_S1);
		assert_int_equal(rc, 0);
	}

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
	assert_int_equal(rc, 0);
	if (S_ISREG(mode))
		assert_int_equal(stbuf.st_size, 64);
	assert_true(check_ts(prev_ts, stbuf.st_mtim));
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	prev_ts.tv_sec = stbuf.st_mtim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_mtim.tv_nsec;

	if (S_ISREG(mode)) {
		rc = dfs_read(dfs_mt, obj, &sgl, 0, &size, NULL);
		assert_int_equal(rc, 0);

		memset(&stbuf, 0, sizeof(stbuf));
		rc = dfs_stat(dfs_mt, NULL, name, &stbuf);
		assert_int_equal(rc, 0);
		assert_int_equal(stbuf.st_size, 64);
		assert_int_equal(prev_ts.tv_sec, stbuf.st_mtim.tv_sec);
		assert_int_equal(prev_ts.tv_nsec, stbuf.st_mtim.tv_nsec);
	}
	usleep(10000);
	/** reset the mtime on the file/dir to the first timestamp */
	print_message("Reset mtime to Start Time at:\n");
	clock_gettime(CLOCK_REALTIME, &now);
	printtimespec(now);
	print_message("prev is:\n");
	printtimespec(prev_ts);
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec = first_ts.tv_sec;
	stbuf.st_mtim.tv_nsec = first_ts.tv_nsec;
	rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	print_message("ctime is:\n");
	printtimespec(stbuf.st_ctim);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	/** verify mtime is now the same as the one we just set */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostatx(dfs_mt, obj, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal(first_ts.tv_sec, stbuf.st_mtim.tv_sec);
	assert_int_equal(first_ts.tv_nsec, stbuf.st_mtim.tv_nsec);
	assert_true(check_ts(prev_ts, stbuf.st_ctim));

	/** truncate the file or remove an entry from the dir */
	if (S_ISREG(mode)) {
		rc = dfs_punch(dfs_mt, obj, 0, DFS_MAX_FSIZE);
		assert_int_equal(rc, 0);
	} else {
		rc = dfs_remove(dfs_mt, obj, "d1", true, NULL);
		assert_int_equal(rc, 0);
	}
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostatx(dfs_mt, obj, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_true(check_ts(prev_ts, stbuf.st_mtim));
	assert_true(check_ts(prev_ts, stbuf.st_ctim));

	usleep(10000);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookupx(dfs_mt, NULL, name, O_RDWR, &tmp_obj, NULL, &stbuf, 0, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	assert_true(check_ts(prev_ts, stbuf.st_mtim));
	assert_true(check_ts(prev_ts, stbuf.st_ctim));
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	prev_ts.tv_sec = stbuf.st_mtim.tv_sec;
	prev_ts.tv_nsec = stbuf.st_mtim.tv_nsec;

	if (S_ISREG(mode)) {
		/** set mtime and size at the same time; mtime should be what we set */
		memset(&stbuf, 0, sizeof(stbuf));
		stbuf.st_size = 1000;
		p             = strptime("2023-12-31", "%Y-%m-%d", &tm);
		assert_non_null(p);
		ts                    = mktime(&tm);
		stbuf.st_mtim.tv_sec  = ts;
		stbuf.st_mtim.tv_nsec = 0;
		rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_SIZE | DFS_SET_ATTR_MTIME);
		assert_int_equal(rc, 0);
		assert_int_equal(stbuf.st_size, 1000);
		/** check the mtime was updated with the setattr */
		assert_int_equal(ts, stbuf.st_mtim.tv_sec);
		timeptr = localtime(&stbuf.st_mtim.tv_sec);
		strftime(time_str, sizeof(time_str), "%Y-%m-%d", timeptr);
		print_message("mtime = %s\n", time_str);
		assert_true(strncmp("2023", time_str, 4) == 0);

		memset(&stbuf, 0, sizeof(stbuf));
		rc = dfs_ostat(dfs_mt, obj, &stbuf);
		assert_int_equal(rc, 0);
		assert_int_equal(stbuf.st_size, 1000);
		timeptr = localtime(&stbuf.st_mtim.tv_sec);
		strftime(time_str, sizeof(time_str), "%Y-%m-%d", timeptr);
		assert_int_equal(ts, stbuf.st_mtim.tv_sec);
		assert_true(strncmp("2023", time_str, 4) == 0);

		memset(&stbuf, 0, sizeof(stbuf));
		stbuf.st_size = 1024;
		rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_SIZE);
		assert_int_equal(rc, 0);
		assert_int_equal(stbuf.st_size, 1024);
		/** check the mtime was updated with the setattr */
		assert_true(check_ts(prev_ts, stbuf.st_mtim));
	}

	/** set the mtime to 2020 */
	p = strptime("2020-12-31", "%Y-%m-%d", &tm);
	assert_non_null(p);
	ts = mktime(&tm);
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec = ts;
	stbuf.st_mtim.tv_nsec = 0;
	rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	/** verify */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(ts, stbuf.st_mtim.tv_sec);
	timeptr = localtime(&stbuf.st_mtim.tv_sec);
	strftime(time_str, sizeof(time_str), "%Y-%m-%d", timeptr);
	print_message("mtime = %s\n", time_str);
	assert_true(strncmp("2020", time_str, 4) == 0);

	/** set the mtime to 1900 */
	memset(&tm, 0, sizeof(struct tm));
	p = strptime("1900-12-31", "%Y-%m-%d", &tm);
	assert_non_null(p);
	ts = mktime(&tm);
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec = ts;
	stbuf.st_mtim.tv_nsec = 0;
	rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	/* verify */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(ts, stbuf.st_mtim.tv_sec);
	timeptr = localtime(&stbuf.st_mtim.tv_sec);
	strftime(time_str, sizeof(time_str), "%Y-%m-%d", timeptr);
	print_message("mtime = %s\n", time_str);
	assert_true(strncmp("1900", time_str, 4) == 0);

	/** set the mtime to 2999 */
	memset(&tm, 0, sizeof(struct tm));
	p = strptime("2999-12-31", "%Y-%m-%d", &tm);
	assert_non_null(p);
	ts = mktime(&tm);
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec = ts;
	stbuf.st_mtim.tv_nsec = 0;
	rc = dfs_osetattr(dfs_mt, obj, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	/* verify */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostatx(dfs_mt, obj, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal(ts, stbuf.st_mtim.tv_sec);
	timeptr = localtime(&stbuf.st_mtim.tv_sec);
	strftime(time_str, sizeof(time_str), "%Y-%m-%d", timeptr);
	print_message("mtime = %s\n", time_str);
	assert_true(strncmp("2999", time_str, 4) == 0);
}

static void
dfs_test_mtime(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*file, *dir;
	char			*f = "test_mtime_f";
	char			*d = "test_mtime_d";
	int			rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, f, S_IFREG | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &file);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, NULL, d, S_IFDIR | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	print_message("Running mtime/ctime tests on file object...\n");
	run_time_tests(file, f, S_IFREG);
	print_message("done\n");
	print_message("Running mtime/ctime tests on dir object...\n");
	run_time_tests(dir, d, S_IFDIR);
	print_message("done\n");

	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, f, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, d, 0, NULL);
	assert_int_equal(rc, 0);
}

#define NUM_IOS 256
#define IO_SIZE 8192

struct dfs_test_async_arg {
	int			thread_idx;
	pthread_barrier_t	*barrier;
	dfs_obj_t		*file;
	d_sg_list_t		sgls[NUM_IOS];
	d_iov_t			iovs[NUM_IOS];
	daos_size_t		read_sizes[NUM_IOS];
	struct daos_event	*events[NUM_IOS];
	char			*bufs[NUM_IOS];
	test_arg_t		*arg;
};

struct dfs_test_async_arg th_arg[DFS_TEST_MAX_THREAD_NR];

static bool	stop_progress;
static int	polled_events;
pthread_mutex_t	eqh_mutex;

static void *
dfs_test_read_async(void *arg)
{
	struct dfs_test_async_arg	*targ = arg;
	struct daos_event		*eps[NUM_IOS] = { 0 };
	int				i, rc;

	print_message("dfs_test_read_thread %d\n", targ->thread_idx);

	for (i = 0; i < NUM_IOS; i++) {
		daos_event_t *ev;
		char *buf;

		D_ALLOC_PTR_NZ(ev);
		D_ASSERT(ev != NULL);

		rc = daos_event_init(ev, targ->arg->eq, NULL);
		assert_rc_equal(rc, 0);

		D_ALLOC(buf, IO_SIZE);
		D_ASSERT(buf != NULL);

		targ->events[i] = ev;
		targ->bufs[i] = buf;

		d_iov_set(&targ->iovs[i], buf, IO_SIZE);
		targ->sgls[i].sg_nr = 1;
		targ->sgls[i].sg_nr_out = 1;
		targ->sgls[i].sg_iovs = &targ->iovs[i];

		rc = dfs_read(dfs_mt, targ->file, &targ->sgls[i], IO_SIZE * i,
			      &targ->read_sizes[i], ev);
		D_ASSERT(rc == 0);
	}

	pthread_barrier_wait(targ->barrier);

	while (1) {
		if (stop_progress)
			pthread_exit(NULL);

		rc = daos_eq_poll(targ->arg->eq, 0, DAOS_EQ_NOWAIT, NUM_IOS, eps);
		if (rc < 0) {
			print_error("EQ poll failed: %d\n", rc);
			rc = -1;
			pthread_exit(NULL);
		}

		if (rc) {
			D_MUTEX_LOCK(&eqh_mutex);
			polled_events += rc;
			D_MUTEX_UNLOCK(&eqh_mutex);
		}
	}

	print_message("dfs_test_read_thread %d succeed.\n", targ->thread_idx);
	pthread_exit(NULL);
}

static void
dfs_test_async_io_th(void **state)
{
	test_arg_t		*arg = *state;
	pthread_barrier_t	barrier;
	char			name[16];
	dfs_obj_t		*obj;
	int			i;
	int			rc;

	par_barrier(PAR_COMM_WORLD);

	rc = D_MUTEX_INIT(&eqh_mutex, NULL);
	assert_int_equal(rc, 0);

	sprintf(name, "file_async_mt_%d", arg->myrank);
	rc = dfs_test_file_gen(name, 0, OC_S1, IO_SIZE * NUM_IOS);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, NULL, name, S_IFREG, O_RDONLY, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);

	stop_progress = false;
	pthread_barrier_init(&barrier, NULL, dfs_test_thread_nr + 1);

	for (i = 0; i < dfs_test_thread_nr; i++) {
		th_arg[i].thread_idx	= i;
		th_arg[i].file		= obj;
		th_arg[i].arg		= arg;
		th_arg[i].barrier	= &barrier;
		rc = pthread_create(&dfs_test_tid[i], NULL, dfs_test_read_async, &th_arg[i]);
		assert_int_equal(rc, 0);
	}

	pthread_barrier_wait(&barrier);

	while (1) {
		rc = daos_eq_query(arg->eq, DAOS_EQR_ALL, 0, NULL);
		if (rc == 0) {
			stop_progress = true;
			break;
		}
	}

	for (i = 0; i < dfs_test_thread_nr; i++) {
		int j;

		rc = pthread_join(dfs_test_tid[i], NULL);
		assert_int_equal(rc, 0);

		for (j = 0; j < NUM_IOS; j++) {
			daos_event_fini(th_arg[i].events[j]);
			D_FREE(th_arg[i].events[j]);
			D_FREE(th_arg[i].bufs[j]);
			D_ASSERT(th_arg[i].read_sizes[j] == IO_SIZE);
		}
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_rm(name);
	D_MUTEX_DESTROY(&eqh_mutex);
	par_barrier(PAR_COMM_WORLD);
}


#define NUM_ABORTS 64
#define IO_SIZE_2 1048576

static void
dfs_test_async_io(void **state)
{
	test_arg_t		*arg = *state;
	char			name[16];
	dfs_obj_t		*obj;
	int			i, j;
	int			rc;

	par_barrier(PAR_COMM_WORLD);

	sprintf(name, "file_async_%d", arg->myrank);
	rc = dfs_test_file_gen(name, 0, OC_SX, IO_SIZE_2 * NUM_IOS);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, NULL, name, S_IFREG, O_RDONLY, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);

	struct daos_event	evs[NUM_IOS];
	d_sg_list_t		sgls[NUM_IOS];
	d_iov_t			iovs[NUM_IOS];
	daos_size_t		read_sizes[NUM_IOS];
	char			*bufs[NUM_IOS];

	for (i = 0; i < NUM_IOS; i++) {
		rc = daos_event_init(&evs[i], arg->eq, NULL);
		assert_rc_equal(rc, 0);

		D_ALLOC(bufs[i], IO_SIZE_2);
		D_ASSERT(bufs[i] != NULL);

		d_iov_set(&iovs[i], bufs[i], IO_SIZE_2);
		sgls[i].sg_nr = 1;
		sgls[i].sg_nr_out = 1;
		sgls[i].sg_iovs = &iovs[i];
	}

	for (j = 0; j < NUM_ABORTS; j++) {
		for (i = 0; i < NUM_IOS; i++) {
			bool flag;
			daos_event_t *ev = &evs[i];

			rc = daos_event_test(ev, DAOS_EQ_NOWAIT, &flag);
			assert_success(rc);

			if (!flag) {
				rc = daos_event_abort(ev);
				assert_int_equal(rc, 0);

				rc = daos_event_test(ev, DAOS_EQ_WAIT, &flag);
				assert_success(rc);
			}
			D_ASSERT(flag == true);

			rc = daos_event_fini(ev);
			assert_success(rc);
			rc = daos_event_init(ev, arg->eq, NULL);
			assert_success(rc);

			rc = dfs_read(dfs_mt, obj, &sgls[i], 0, &read_sizes[i], ev);
			assert_int_equal(rc, 0);
		}
	}

	for (i = 0; i < NUM_IOS; i++) {
		bool flag;

		rc = daos_event_test(&evs[i], DAOS_EQ_WAIT, &flag);
		assert_success(rc);
		D_ASSERT(flag == true);
		daos_event_fini(&evs[i]);
		evs[i].ev_error = INT_MAX;
		evs[i].ev_private.space[0] = ULONG_MAX;
		D_FREE(bufs[i]);
		D_ASSERT(read_sizes[i] == IO_SIZE_2);
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	dfs_test_rm(name);
	par_barrier(PAR_COMM_WORLD);
}

static void
dfs_test_readdir_internal(void **state, daos_oclass_id_t obj_class)
{
	dfs_obj_t		*dir;
	dfs_obj_t		*obj;
	int			nr = 100;
	char                    name[24];
	char                    anchor_name[24];
	daos_anchor_t		anchor = {0};
	uint32_t		num_ents = 10;
	struct dirent		ents[10];
	struct stat		stbufs[10];
	int			num_files = 0;
	int			num_dirs = 0;
	int			total_entries = 0;
	bool			check_first = true;
	char			dir_name[24];
	int			i;
	int			rc;

	sprintf(dir_name, "dir_%d", obj_class);
	rc = dfs_open(dfs_mt, NULL, dir_name, S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT, obj_class, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	/** create 100 files and dirs */
	for (i = 0; i < nr; i++) {
		sprintf(name, "RD_file_%d", i);
		rc = dfs_open(dfs_mt, dir, name, S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT, OC_S1, 0, NULL, &obj);
		assert_int_equal(rc, 0);
		rc = dfs_release(obj);
		assert_int_equal(rc, 0);

		sprintf(name, "RD_dir_%d", i);
		rc = dfs_mkdir(dfs_mt, dir, name, S_IFDIR, OC_S1);
		assert_int_equal(rc, 0);
	}

	/** readdir and stat */
	print_message("start readdirplus and verify statbuf\n");
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_readdirplus(dfs_mt, dir, &anchor, &num_ents, ents, stbufs);
		assert_int_equal(rc, 0);

		for (i = 0; i < num_ents; i++) {
			/** save the 50th entry to restart iteration from there */
			if (num_files+num_dirs == 50)
				strcpy(anchor_name, ents[i].d_name);
			if (strncmp(ents[i].d_name, "RD_file", 7) == 0) {
				assert_true(S_ISREG(stbufs[i].st_mode));
				num_files++;
			} else if (strncmp(ents[i].d_name, "RD_dir", 6) == 0) {
				assert_true(S_ISDIR(stbufs[i].st_mode));
				num_dirs++;
			} else {
				print_error("Found invalid entry: %s\n", ents[i].d_name);
			}
			total_entries++;
		}
		num_ents = 10;
	}

	assert_true(num_files == 100);
	assert_true(num_dirs == 100);
	assert_true(total_entries == 200);

	/** readdir with split anchor */
	uint32_t num_splits = 0, j;

	rc = dfs_obj_anchor_split(dir, &num_splits, NULL);
	assert_int_equal(rc, 0);
	print_message("Anchor split in %u parts\n", num_splits);

	daos_anchor_t *anchors;

	anchors       = malloc(sizeof(daos_anchor_t) * num_splits);
	num_files     = 0;
	num_dirs      = 0;
	total_entries = 0;

	for (j = 0; j < num_splits; j++) {
		daos_anchor_t *split_anchor = &anchors[j];

		memset(split_anchor, 0, sizeof(daos_anchor_t));

		rc = dfs_obj_anchor_set(dir, j, split_anchor);
		assert_int_equal(rc, 0);

		while (!daos_anchor_is_eof(split_anchor)) {
			num_ents = 10;
			rc = dfs_readdirplus(dfs_mt, dir, split_anchor, &num_ents, ents, stbufs);
			assert_int_equal(rc, 0);

			for (i = 0; i < num_ents; i++) {
				/** save the 50th entry to restart iteration from there */
				if (strncmp(ents[i].d_name, "RD_file", 7) == 0) {
					assert_true(S_ISREG(stbufs[i].st_mode));
					num_files++;
				} else if (strncmp(ents[i].d_name, "RD_dir", 6) == 0) {
					assert_true(S_ISDIR(stbufs[i].st_mode));
					num_dirs++;
				} else {
					print_error("Found invalid entry: %s\n", ents[i].d_name);
				}
				total_entries++;
			}
		}
	}

	assert_true(num_files == 100);
	assert_true(num_dirs == 100);
	assert_true(total_entries == 200);

	/** set anchor at the saved entry and restart iteration */
	rc = dfs_dir_anchor_set(dir, anchor_name, &anchor);
	assert_int_equal(rc, 0);
	total_entries = 0;
	print_message("restart readdir with anchor set at: %s\n", anchor_name);
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_readdirplus(dfs_mt, dir, &anchor, &num_ents, ents, stbufs);
		assert_int_equal(rc, 0);
		for (i = 0; i < num_ents; i++) {
			total_entries++;
			if (check_first) {
				assert_true(strcmp(ents[i].d_name, anchor_name) == 0);
				check_first = false;
			}
		}
		num_ents = 10;
	}
	assert_true(total_entries == 150);

	/** set anchor at the saved entry */
	rc = dfs_dir_anchor_set(dir, anchor_name, &anchor);
	assert_int_equal(rc, 0);
	total_entries = 0;

	/** remove the entry of the anchor */
	rc = dfs_remove(dfs_mt, dir, anchor_name, 0, NULL);
	assert_int_equal(rc, 0);

	print_message("restart readdir with anchor set at removed entry: %s\n", anchor_name);
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_readdirplus(dfs_mt, dir, &anchor, &num_ents, ents, stbufs);
		assert_int_equal(rc, 0);
		for (i = 0; i < num_ents; i++)
			total_entries++;
		num_ents = 10;
	}
	assert_true(total_entries == 149);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, dir_name, 1, NULL);
	assert_int_equal(rc, 0);
}

static void
dfs_test_readdir(void **state)
{
	test_arg_t        *arg  = *state;
	struct pl_map_attr attr = {0};
	int                rc;

	print_message("Running readdir test with OC_SX dir..\n");
	dfs_test_readdir_internal(state, OC_SX);
	if (test_runnable(arg, 3)) {
		print_message("Running readdir test with OC_RP_3GX dir..\n");
		dfs_test_readdir_internal(state, OC_RP_3GX);
	}

	rc = pl_map_query(arg->pool.pool_uuid, &attr);
	assert_rc_equal(rc, 0);

	/** set the expect EC object class ID based on domain nr */
	if (attr.pa_domain_nr >= 18) {
		print_message("Running readdir test with OC_EC_16P2GX dir..\n");
		dfs_test_readdir_internal(state, OC_EC_16P2GX);
	} else if (attr.pa_domain_nr >= 10) {
		print_message("Running readdir test with OC_EC_8P2GX dir..\n");
		dfs_test_readdir_internal(state, OC_EC_8P2GX);
	} else if (attr.pa_domain_nr >= 6) {
		print_message("Running readdir test with OC_EC_4P2GX dir..\n");
		dfs_test_readdir_internal(state, OC_EC_4P2GX);
	} else {
		print_message("Running readdir test with OC_EC_2P2GX dir..\n");
		dfs_test_readdir_internal(state, OC_EC_2P2GX);
	}
}

static int
compare_oclass(daos_handle_t coh, daos_oclass_id_t acid, daos_oclass_id_t ecid)
{
	int		rc;
	daos_obj_id_t	oid = {};
	daos_oclass_id_t normalized_ecid;

	/*
	 * get the expected oclass - this is needed to convert things with GX to fit them in current
	 * system.
	 */
	rc = daos_obj_generate_oid(coh, &oid, 0, ecid, 0, 0);
	assert_rc_equal(rc, 0);
	normalized_ecid = daos_obj_id2class(oid);

	if (acid == ecid || acid == normalized_ecid)
		return 0;

	{
		char aname[24] = "?";
		char ename[24] = "?";
		char nname[24] = "?";

		daos_oclass_id2name(acid, aname);
		daos_oclass_id2name(ecid, ename);
		daos_oclass_id2name(normalized_ecid, nname);
		print_message(
		    "oclass mismatch: actual=%s(%u) expected=%s(%u) GX-normalized=%s(%u)\n", aname,
		    acid, ename, ecid, nname, normalized_ecid);
	}
	return 1;
}

static daos_oclass_id_t
expected_dir_oclass(daos_oclass_id_t cid, daos_oclass_id_t fallback)
{
	if (daos_cid_is_ec(cid))
		return fallback;

	return cid;
}

static void
dfs_test_oclass_hints(void **state)
{
	test_arg_t		*arg = *state;
	char			oclass_name[24];
	daos_oclass_id_t	cid;
	daos_handle_t		coh;
	dfs_t			*dfs_l;
	dfs_obj_t               *obj, *dir;
	daos_obj_id_t		oid;
	daos_oclass_id_t	ecidx;
	daos_prop_t             *prop = NULL;
	dfs_attr_t		dattr = {0};
	dfs_obj_info_t           oinfo = {0};
	struct pl_map_attr      attr = {0};
	int			rc;

	/** check invalid hints */
	rc = dfs_suggest_oclass(dfs_mt, "file:single,dir:large", &cid);
	assert_int_equal(rc, EINVAL);
	rc = dfs_suggest_oclass(dfs_mt, "file:singlee", &cid);
	assert_int_equal(rc, EINVAL);

	rc = pl_map_query(arg->pool.pool_uuid, &attr);
	assert_rc_equal(rc, 0);

	strcpy(dattr.da_hints, "file:max,dir:invalid");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, EINVAL);
	strcpy(dattr.da_hints, "file:max;dir:max");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, EINVAL);
	strcpy(dattr.da_hints, "file:max:dir:max");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, EINVAL);
	strcpy(dattr.da_hints, "invalid");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, EINVAL);
	strcpy(dattr.da_hints, "file:single,dir:max,hello:world");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, EINVAL);

	strcpy(dattr.da_hints, "File:single,Dir:max");
	rc = dfs_cont_create_with_label(arg->pool.poh, "h_cont", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, 0);

	/** Create /file1 */
	rc = dfs_open(dfs_l, NULL, "file1", S_IWUSR | S_IRUSR | S_IFREG, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(obj, &oid);
	assert_int_equal(rc, 0);
	cid = daos_obj_id2class(oid);
	rc = compare_oclass(coh, cid, OC_S1);
	assert_rc_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** Create /dir1 */
	rc = dfs_open(dfs_l, NULL, "dir1", S_IWUSR | S_IRUSR | S_IFDIR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(obj, &oid);
	assert_int_equal(rc, 0);
	cid = daos_obj_id2class(oid);
	rc = compare_oclass(coh, cid, OC_SX);
	assert_rc_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	memset(dattr.da_hints, 0, DAOS_CONT_HINT_MAX_LEN);
	rc = dfs_umount(dfs_l);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, "h_cont", 0, NULL);
	assert_success(rc);

	prop = daos_prop_alloc(1);
	assert_non_null(prop);
	dattr.da_props = prop;

	/** create container with RF = 0 */
	print_message("DFS object class hints with container RF0:\n");
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	prop->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RF0;
	rc = dfs_cont_create_with_label(arg->pool.poh, "oc_cont0", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "file:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"file:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_S1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "File:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"File:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_SX);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "dir:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"dir:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_S1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "Directory:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"Directory:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_SX);
	assert_rc_equal(rc, 0);

	rc = dfs_umount(dfs_l);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, "oc_cont0", 0, NULL);
	assert_success(rc);

	/** create container with RF = 1 */
	print_message("DFS object class hints with container RF1:\n");
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	prop->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RF1;
	rc = dfs_cont_create_with_label(arg->pool.poh, "oc_cont1", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, 0);

	/** set the expect EC object class ID based on domain nr */
	if (attr.pa_domain_nr >= 18)
		ecidx = OC_EC_16P1GX;
	else if (attr.pa_domain_nr >= 10)
		ecidx = OC_EC_8P1GX;
	else if (attr.pa_domain_nr >= 6)
		ecidx = OC_EC_4P1GX;
	else
		ecidx = OC_EC_2P1GX;

	rc = dfs_suggest_oclass(dfs_l, "file:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"file:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_2G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "File:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"File:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, ecidx);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "dir:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"dir:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_2G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "Directory:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"Directory:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_2GX);
	assert_rc_equal(rc, 0);

	/** create a directory and set EC to be used on the directory */
	rc = dfs_open(dfs_l, NULL, "d1", S_IFDIR | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0, NULL,
		      &dir);
	assert_int_equal(rc, 0);
	rc = dfs_obj_set_oclass(dfs_l, dir, 0, ecidx);
	assert_int_equal(rc, 0);
	/** get the dir info to query what oclass will be used */
	rc = dfs_obj_get_info(dfs_l, dir, &oinfo);
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_dir_oclass_id, expected_dir_oclass(ecidx, OC_RP_2G1));
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_file_oclass_id, ecidx);
	assert_int_equal(rc, 0);
	dfs_release(dir);

	rc = dfs_umount(dfs_l);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, "oc_cont1", 0, NULL);
	assert_success(rc);

	/** create container with RF = 2 */
	print_message("DFS object class hints with container RF2:\n");
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	prop->dpp_entries[0].dpe_val = DAOS_PROP_CO_REDUN_RF2;
	rc = dfs_cont_create_with_label(arg->pool.poh, "oc_cont2", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, 0);

	/** expected max EC class per domain count; thresholds must match dc_set_oclass() RF2 */
	if (attr.pa_domain_nr >= 20)
		ecidx = OC_EC_16P2GX;
	else if (attr.pa_domain_nr >= 12)
		ecidx = OC_EC_8P2GX;
	else if (attr.pa_domain_nr >= 8)
		ecidx = OC_EC_4P2GX;
	else
		ecidx = OC_EC_2P2GX;

	rc = dfs_suggest_oclass(dfs_l, "file:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"file:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_3G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "File:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"File:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, ecidx);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "dir:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"dir:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_3G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "Directory:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"Directory:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_3GX);
	assert_rc_equal(rc, 0);

	/** create a directory and set EC to be used on the directory */
	rc = dfs_open(dfs_l, NULL, "d1", S_IFDIR | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0, NULL,
		      &dir);
	assert_int_equal(rc, 0);
	rc = dfs_obj_set_oclass(dfs_l, dir, 0, ecidx);
	assert_int_equal(rc, 0);
	/** get the dir info to query what oclass will be used */
	rc = dfs_obj_get_info(dfs_l, dir, &oinfo);
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_dir_oclass_id, expected_dir_oclass(ecidx, OC_RP_3G1));
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_file_oclass_id, ecidx);
	assert_int_equal(rc, 0);
	dfs_release(dir);

	rc = dfs_umount(dfs_l);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, "oc_cont2", 0, NULL);
	assert_success(rc);

	/** create container with RF = 3 */
	print_message("DFS object class hints with container RF3:\n");
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_REDUN_FAC;
	prop->dpp_entries[0].dpe_val  = DAOS_PROP_CO_REDUN_RF3;
	rc = dfs_cont_create_with_label(arg->pool.poh, "oc_cont3", &dattr, NULL, &coh, &dfs_l);
	assert_int_equal(rc, 0);

	/** set the expect EC object class ID based on domain nr */
	if (attr.pa_domain_nr >= 22)
		ecidx = OC_EC_16P3GX;
	else if (attr.pa_domain_nr >= 14)
		ecidx = OC_EC_8P3GX;
	else if (attr.pa_domain_nr >= 10)
		ecidx = OC_EC_4P3GX;
	else
		ecidx = OC_RP_4GX;

	rc = dfs_suggest_oclass(dfs_l, "file:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"file:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_4G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "File:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"File:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, ecidx);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "dir:single", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"dir:single\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_4G1);
	assert_rc_equal(rc, 0);

	rc = dfs_suggest_oclass(dfs_l, "Directory:max", &cid);
	assert_int_equal(rc, 0);
	daos_oclass_id2name(cid, oclass_name);
	print_message("oclass suggested for \"Directory:max\" = %s\n", oclass_name);
	rc = compare_oclass(coh, cid, OC_RP_4GX);
	assert_rc_equal(rc, 0);

	/** create a directory and set EC to be used on the directory */
	rc = dfs_open(dfs_l, NULL, "d1", S_IFDIR | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0, NULL,
		      &dir);
	assert_int_equal(rc, 0);
	rc = dfs_obj_set_oclass(dfs_l, dir, 0, ecidx);
	assert_int_equal(rc, 0);
	/** get the dir info to query what oclass will be used */
	rc = dfs_obj_get_info(dfs_l, dir, &oinfo);
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_dir_oclass_id, expected_dir_oclass(ecidx, OC_RP_4G1));
	assert_int_equal(rc, 0);
	rc = compare_oclass(coh, oinfo.doi_file_oclass_id, ecidx);
	assert_int_equal(rc, 0);
	dfs_release(dir);

	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs_l);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_success(rc);
	rc = daos_cont_destroy(arg->pool.poh, "oc_cont3", 0, NULL);
	assert_success(rc);

	daos_prop_free(prop);
}

static void
dfs_test_multiple_pools(void **state)
{
	test_arg_t		*arg = *state;
	dfs_t			*dfs1, *dfs2;
	uuid_t			uuid1, uuid2;
	daos_handle_t		poh1, poh2;
	daos_handle_t		coh1, coh2;
	char			str1[37], str2[37];
	int			rc;

	rc = ctl_pool_create(dmg_config_file, geteuid(), getegid(), arg->group, NULL,
			     128 * 1024 * 1024, 0, NULL, arg->pool.svc, uuid1);
	assert_rc_equal(rc, 0);
	uuid_unparse_lower(uuid1, str1);

	rc = ctl_pool_create(dmg_config_file, geteuid(), getegid(), arg->group, NULL,
			     128 * 1024 * 1024, 0, NULL, arg->pool.svc, uuid2);
	assert_rc_equal(rc, 0);
	uuid_unparse_lower(uuid2, str2);

	rc = dfs_init();
	assert_int_equal(rc, 0);

	/** try creating the same container label on different pools, should succeed */
	rc = dfs_connect(str1, arg->group, "cont0", O_CREAT | O_RDWR, NULL, &dfs1);
	assert_int_equal(rc, 0);
	rc = dfs_connect(str2, arg->group, "cont0", O_CREAT | O_RDWR, NULL, &dfs2);
	assert_int_equal(rc, 0);

	rc = dfs_disconnect(dfs1);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs2);
	assert_int_equal(rc, 0);

	rc = daos_pool_connect(str1, arg->group, DAOS_PC_RW, &poh1, NULL, NULL);
	assert_success(rc);
	rc = daos_pool_connect(str2, arg->group, DAOS_PC_RW, &poh2, NULL, NULL);
	assert_success(rc);

	rc = daos_cont_open(poh1, "cont0", DAOS_COO_RW, &coh1, NULL, NULL);
	assert_success(rc);
	rc = daos_cont_open(poh2, "cont0", DAOS_COO_RW, &coh2, NULL, NULL);
	assert_success(rc);

	rc = daos_cont_close(coh1, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_close(coh2, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_pool_disconnect(poh1, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_pool_disconnect(poh2, NULL);
	assert_rc_equal(rc, 0);

	rc = dfs_fini();
	assert_int_equal(rc, 0);

	rc = ctl_pool_destroy(dmg_config_file, uuid1, arg->group, 1);
	assert_rc_equal(rc, 0);
	rc = ctl_pool_destroy(dmg_config_file, uuid2, arg->group, 1);
	assert_rc_equal(rc, 0);
}

static void
dfs_test_xattrs(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*obj;
	char			*dir = "xdir";
	mode_t			create_mode = S_IWUSR | S_IRUSR;
	int			create_flags = O_RDWR | O_CREAT;
	const char		*xname1 = "user.empty";
	const char		*xname2 = "user.with_value";
	const char		*xval2  = "some value";
	daos_size_t		size;
	char			buf[32];
	int			rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, dir, create_mode | S_IFDIR, create_flags,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);

	size = 0;
	rc = dfs_getxattr(dfs_mt, obj, xname1, NULL, &size);
	assert_int_equal(rc, ENODATA);

	rc = dfs_setxattr(dfs_mt, obj, xname1, NULL, size, 0);
	assert_int_equal(rc, 0);

	size = sizeof(buf);
	rc = dfs_getxattr(dfs_mt, obj, xname1, buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, 0);

	size = 0;
	rc = dfs_getxattr(dfs_mt, obj, xname2, NULL, &size);
	assert_int_equal(rc, ENODATA);

	size = strlen(xval2) + 1;
	rc = dfs_setxattr(dfs_mt, obj, xname2, xval2, size, 0);
	assert_int_equal(rc, 0);

	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, obj, xname2, buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(xval2) + 1);
	assert_string_equal(xval2, buf);

	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_listxattr(dfs_mt, obj, buf, &size);

	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(xname1) + 1 + strlen(xname2) + 1);
	assert_string_equal(buf, xname1);
	assert_string_equal(buf + strlen(xname1) + 1, xname2);

	rc = dfs_removexattr(dfs_mt, obj, xname1);
	assert_int_equal(rc, 0);

	size = 0;
	rc = dfs_getxattr(dfs_mt, obj, xname1, NULL, &size);
	assert_int_equal(rc, ENODATA);

	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_listxattr(dfs_mt, obj, buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(xname2) + 1);
	assert_string_equal(buf, xname2);

	rc = dfs_removexattr(dfs_mt, obj, xname2);
	assert_int_equal(rc, 0);

	size = 0;
	rc = dfs_getxattr(dfs_mt, obj, xname2, NULL, &size);
	assert_int_equal(rc, ENODATA);

	size = sizeof(buf);
	rc = dfs_listxattr(dfs_mt, obj, buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, 0);

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

#define NR_LIST	128

static void
get_nr_oids(daos_handle_t poh, const char *cont, uint64_t *nr_oids)
{
	daos_epoch_t		snap;
	daos_handle_t		coh, oit;
	daos_obj_id_t		oids[NR_LIST];
	daos_anchor_t		anchor = {0};
	daos_epoch_range_t	epr;
	uint32_t		nr_entries;
	int			rc;

	rc = daos_cont_open(poh, cont, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_create_snap_opt(coh, &snap, NULL, DAOS_SNAP_OPT_CR | DAOS_SNAP_OPT_OIT,
				       NULL);
	assert_rc_equal(rc, 0);
	rc = daos_oit_open(coh, snap, &oit, NULL);
	assert_rc_equal(rc, 0);

	*nr_oids = 0;
	while (!daos_anchor_is_eof(&anchor)) {
		nr_entries = NR_LIST;
		rc = daos_oit_list(oit, oids, &nr_entries, &anchor, NULL);
		assert_rc_equal(rc, 0);
		*nr_oids += nr_entries;
	}

	rc = daos_oit_close(oit, NULL);
	assert_rc_equal(rc, 0);
	epr.epr_hi = epr.epr_lo = snap;
	rc = daos_cont_destroy_snap(coh, epr, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);
}

static void
dfs_test_checker(void **state)
{
	test_arg_t		*arg = *state;
	dfs_t			*dfs;
	int			nr = 100, i;
	dfs_obj_t               *root, *lf, *sym;
	daos_obj_id_t		root_oid;
	daos_handle_t		root_oh;
	daos_handle_t		coh;
	uint64_t		nr_oids = 0;
	char			*cname = "cont_chkr";
	int			rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	/* save the root object ID for later */
	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	/** create 100 files and 100 dirs */
	for (i = 0; i < nr; i++) {
		dfs_obj_t	*dir, *file;
		d_sg_list_t	sgl;
		d_iov_t		iov;
		char		name[24];
		char		buf[1024];

		sprintf(name, "RD_dir_%d", i);
		rc = dfs_open(dfs, NULL, name, S_IFDIR | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT, OC_S1, 0, NULL, &dir);
		assert_int_equal(rc, 0);

		sprintf(name, "RD_file_%d", i);
		rc = dfs_open(dfs, NULL, name, S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT, OC_S1, 0, NULL, &file);
		assert_int_equal(rc, 0);

		d_iov_set(&iov, buf, 1024);
		sgl.sg_nr = 1;
		sgl.sg_nr_out = 1;
		sgl.sg_iovs = &iov;

		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);

		if (i == 0 || i == 10) {
			int j;

			for (j = 1; j < 10 ; j++) {
				rc = dfs_write(dfs, file, &sgl, j * 1048576, NULL);
				assert_int_equal(rc, 0);
			}
		}
		rc = dfs_release(file);
		assert_int_equal(rc, 0);

		/** create an additional file under each dir */
		rc = dfs_open(dfs, dir, "newfile", S_IFREG | S_IWUSR | S_IRUSR,
			      O_RDWR | O_CREAT, OC_S1, 0, NULL, &file);
		assert_int_equal(rc, 0);
		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);

		rc = dfs_release(dir);
		assert_int_equal(rc, 0);
	}

	/** create a symlink with a non-existent target in the container */
	rc = dfs_open(dfs, NULL, "SL1", S_IFLNK | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, "/usr/local", &sym);
	assert_int_equal(rc, 0);
	rc = dfs_release(sym);

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	/*
	 * Using lower level obj API, punch 10 files and 10 directory entries leaving orphaned
	 * directory object and the file that was created under it.
	 */
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_open(coh, root_oid, DAOS_OO_RW, &root_oh, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 10; i++) {
		char		name[24];
		d_iov_t		dkey;

		sprintf(name, "RD_dir_%d", i);
		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(root_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);

		sprintf(name, "RD_file_%d", i);
		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(root_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);
	}
	/** run the checker before the container is closed, without evict - should fail */
	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_REMOVE | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, EBUSY);
	/** close the container */
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);

	/** check how many OIDs in container before invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be 300 + SB + root object */
	assert_int_equal((int)nr_oids, 302);

	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_REMOVE | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, 0);

	/** check how many OIDs in container after invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be 300 - 30 punched objects + SB + root object */
	assert_int_equal((int)nr_oids, 272);

	/*
	 * Using lower level obj API, punch 10 more file and directory entries leaving orphaned
	 * directory objects and the file that was created under it.
	 */
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_open(coh, root_oid, DAOS_OO_RW, &root_oh, NULL);
	assert_rc_equal(rc, 0);
	for (i = 10; i < 20; i++) {
		char		name[24];
		d_iov_t		dkey;

		sprintf(name, "RD_dir_%d", i);
		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(root_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);

		sprintf(name, "RD_file_%d", i);
		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(root_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);
	}

	/** check how many OIDs in container before invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be 270 + SB + root object */
	assert_int_equal((int)nr_oids, 272);

	/** run the checker before the container is closed, with evict - should succeed */
	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_RELINK | DFS_CHECK_EVICT_ALL, "tlf");
	assert_int_equal(rc, 0);

	/** check how many OIDs in container after invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be 274 (270 + SB + root object + LF dir + timestamp dir) */
	assert_int_equal((int)nr_oids, 274);

	/** close the handle - required to avoid resource leak even though it has been evicted */
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);

	/** readdir of /lost+found/tlf confirming there are 10 files and dirs */
	int			num_files = 0;
	int			num_dirs = 0;
	daos_anchor_t		anchor = {0};
	uint32_t		num_ents = 10;
	struct dirent		ents[10];
	struct stat		stbufs[10];

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_lookup(dfs, "/lost+found/tlf", O_RDWR, &lf, NULL, NULL);
	assert_rc_equal(rc, 0);
	while (!daos_anchor_is_eof(&anchor)) {
		rc = dfs_readdirplus(dfs, lf, &anchor, &num_ents, ents, stbufs);
		assert_int_equal(rc, 0);

		for (i = 0; i < num_ents; i++) {
			if (S_ISREG(stbufs[i].st_mode)) {
				print_message("FILE: %s\n", ents[i].d_name);
				num_files++;
			} else if (S_ISDIR(stbufs[i].st_mode)) {
				print_message("DIR: %s\n", ents[i].d_name);
				num_dirs++;
			} else {
				print_error("Found invalid entry: %s\n", ents[i].d_name);
				assert_true(S_ISREG(stbufs[i].st_mode) ||
					    S_ISDIR(stbufs[i].st_mode));
			}
		}
		num_ents = 10;
	}
	assert_true(num_files == 10);
	assert_true(num_dirs == 10);
	rc = dfs_release(lf);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

#define HL_CHK_NLINK 3

/** check the hardlinked file through every name: same link count and same data */
static void
checker_hl_verify(const char *pool_str, const char *group, const char *cname, const char *data,
		  daos_size_t len)
{
	const char *paths[HL_CHK_NLINK] = {"/hl_file", "/hl_dir/hl_file_l2", "/hl_file_l3"};
	dfs_t      *dfs;
	dfs_obj_t  *obj;
	struct stat stbuf;
	d_sg_list_t sgl;
	d_iov_t     iov;
	daos_size_t read_size;
	char        buf[1024];
	int         i;
	int         rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(pool_str, group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	for (i = 0; i < HL_CHK_NLINK; i++) {
		rc = dfs_lookup(dfs, paths[i], O_RDONLY, &obj, NULL, &stbuf);
		assert_int_equal(rc, 0);
		assert_int_equal((int)stbuf.st_nlink, HL_CHK_NLINK);
		assert_int_equal((int)stbuf.st_size, (int)len);

		memset(buf, 0, sizeof(buf));
		d_iov_set(&iov, buf, len);
		sgl.sg_nr     = 1;
		sgl.sg_nr_out = 1;
		sgl.sg_iovs   = &iov;
		rc            = dfs_read(dfs, obj, &sgl, 0, &read_size, NULL);
		assert_int_equal(rc, 0);
		assert_int_equal((int)read_size, (int)len);
		assert_memory_equal(buf, data, len);

		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

/*
 * The GIT object must never be treated as a leaked object by the checker: with remove it would be
 * punched (destroying all hardlink metadata), and with relink it would be linked into lost+found.
 */
static void
dfs_test_checker_hardlink(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *dir, *file, *link_obj, *lf;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	uint64_t      nr_oids_before = 0, nr_oids_after = 0;
	daos_anchor_t anchor   = {0};
	uint32_t      num_ents = 10;
	struct dirent ents[10];
	char         *cname = "cont_chkr_hl";
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs, NULL, "hl_dir", S_IFDIR | S_IWUSR | S_IRUSR | S_IXUSR, O_RDWR | O_CREAT,
		      0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs, NULL, "hl_file", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0,
		      NULL, &file);
	assert_int_equal(rc, 0);

	memset(data, 'h', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_write(dfs, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	/** 3 names for the same file: this writes the GIT object */
	rc = dfs_link(dfs, file, dir, "hl_file_l2", &link_obj, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(link_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs, file, NULL, "hl_file_l3", &link_obj, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(link_obj);
	assert_int_equal(rc, 0);

	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	checker_hl_verify(arg->pool.pool_str, arg->group, cname, data, sizeof(data));

	/** nothing is leaked: remove must not punch anything, in particular not the GIT object */
	get_nr_oids(arg->pool.poh, cname, &nr_oids_before);
	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_REMOVE | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, 0);
	get_nr_oids(arg->pool.poh, cname, &nr_oids_after);
	assert_int_equal((int)nr_oids_after, (int)nr_oids_before);
	checker_hl_verify(arg->pool.pool_str, arg->group, cname, data, sizeof(data));

	/** relink must not link anything (in particular not the GIT object) into lost+found */
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_RELINK, "tlf");
	assert_int_equal(rc, 0);
	checker_hl_verify(arg->pool.pool_str, arg->group, cname, data, sizeof(data));

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_lookup(dfs, "/lost+found/tlf", O_RDONLY, &lf, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_readdir(dfs, lf, &anchor, &num_ents, ents);
	assert_int_equal(rc, 0);
	assert_int_equal((int)num_ents, 0);
	rc = dfs_release(lf);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

/** punch the GIT entry of @file_oid, as a hardlinked file whose GIT entry was lost */
static void
git_entry_punch(daos_handle_t coh, daos_obj_id_t file_oid)
{
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	daos_prop_t               *prop;
	daos_handle_t              git_oh;
	daos_key_t                 dkey;
	int                        rc;

	prop = daos_prop_alloc(1);
	assert_non_null(prop);
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ROOTS;
	rc                            = daos_cont_query(coh, NULL, prop, NULL);
	assert_rc_equal(rc, 0);
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	assert_non_null(entry);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;

	rc = daos_obj_open(coh, roots->cr_oids[2], DAOS_OO_RW, &git_oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, &file_oid, sizeof(file_oid));
	rc = daos_obj_punch_dkeys(git_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(git_oh, NULL);
	assert_rc_equal(rc, 0);
	daos_prop_free(prop);
}

/*
 * The checker walks a hardlinked file by the OID in its entry. A lost GIT entry is reported, and
 * the file object must not be reported as leaked. With fix-hl, the GIT inode is rebuilt.
 */
static void
dfs_test_checker_hardlink_nogit(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *file;
	daos_obj_id_t file_oid;
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	uint64_t      nr_oids = 0, nr_oids_after = 0;
	char         *cname = "cont_chkr_nogit";
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	memset(data, 'w', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** a hardlinked file with 2 names */
	rc = dfs_open(dfs, NULL, "hl_file", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0,
		      NULL, &file);
	assert_int_equal(rc, 0);
	rc = dfs_write(dfs, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs, file, NULL, "hl_file_l2", NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(file, &file_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	/** lose the GIT entry of the hardlinked file */
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	git_entry_punch(coh, file_oid);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_REMOVE | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, EIO);
	get_nr_oids(arg->pool.poh, cname, &nr_oids_after);
	assert_int_equal((int)nr_oids_after, (int)nr_oids);

	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, 0);
	get_nr_oids(arg->pool.poh, cname, &nr_oids_after);
	assert_int_equal((int)nr_oids_after, (int)nr_oids);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

/** mirrors INODE_AKEY_NAME, OID_IDX and LINK_CNT_IDX in dfs_internal.h */
#define TEST_GIT_INODE_AKEY   "DFS_INODE"
#define TEST_GIT_MODE_IDX     0
#define TEST_GIT_OID_IDX      sizeof(mode_t)
#define TEST_GIT_LINK_CNT_IDX 88

/** open the GIT object of the container */
static void
git_obj_open(daos_handle_t coh, daos_handle_t *git_oh)
{
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	daos_prop_t               *prop;
	int                        rc;

	prop = daos_prop_alloc(1);
	assert_non_null(prop);
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ROOTS;
	rc                            = daos_cont_query(coh, NULL, prop, NULL);
	assert_rc_equal(rc, 0);
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	assert_non_null(entry);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	rc    = daos_obj_open(coh, roots->cr_oids[2], DAOS_OO_RW, git_oh, NULL);
	assert_rc_equal(rc, 0);
	daos_prop_free(prop);
}

/** overwrite @len bytes at @idx of the GIT inode of @file_oid, as a corrupted GIT inode */
static void
git_inode_set(daos_handle_t coh, daos_obj_id_t file_oid, uint64_t idx, void *buf, size_t len)
{
	daos_handle_t git_oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	daos_recx_t   recx;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	int           rc;

	git_obj_open(coh, &git_oh);
	d_iov_set(&dkey, &file_oid, sizeof(file_oid));
	d_iov_set(&iod.iod_name, TEST_GIT_INODE_AKEY, sizeof(TEST_GIT_INODE_AKEY) - 1);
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
	rc = daos_obj_update(git_oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl,
			     NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(git_oh, NULL);
	assert_rc_equal(rc, 0);
}

/** punch the GIT inode of @file_oid but keep its xattrs */
static void
git_inode_punch(daos_handle_t coh, daos_obj_id_t file_oid)
{
	daos_handle_t git_oh;
	daos_key_t    dkey, akey;
	int           rc;

	git_obj_open(coh, &git_oh);
	d_iov_set(&dkey, &file_oid, sizeof(file_oid));
	d_iov_set(&akey, TEST_GIT_INODE_AKEY, sizeof(TEST_GIT_INODE_AKEY) - 1);
	rc = daos_obj_punch_akeys(git_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, &dkey, 1, &akey, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(git_oh, NULL);
	assert_rc_equal(rc, 0);
}

/** punch entry @name from directory @dir_oid */
static void
entry_punch(daos_handle_t coh, daos_obj_id_t dir_oid, const char *name)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	int           rc;

	rc = daos_obj_open(coh, dir_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, (void *)name, strlen(name));
	rc = daos_obj_punch_dkeys(oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

#define CHK_GIT_NR 4

/*
 * The checker checks every GIT inode: an invalid mode, a stored OID that differs from the GIT key,
 * a link count of 0 and a GIT key without an inode are reported, and the check returns EIO. They
 * are only reported, unless fix-hl is set: then all of them are fixed.
 */
static void
dfs_test_checker_git(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *file;
	daos_obj_id_t oids[CHK_GIT_NR];
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	char          name[32];
	mode_t        mode;
	uint64_t      link_cnt;
	uint64_t      nr_oids = 0, nr_oids_after = 0;
	char         *cname = "cont_chkr_git";
	int           i;
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	memset(data, 'g', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** hardlinked files with 2 names each; the last one has an xattr, which moves to GIT */
	for (i = 0; i < CHK_GIT_NR; i++) {
		sprintf(name, "file%d", i);
		rc = dfs_open(dfs, NULL, name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0,
			      NULL, &file);
		assert_int_equal(rc, 0);
		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
		if (i == CHK_GIT_NR - 1) {
			rc = dfs_setxattr(dfs, file, "user.chk", "val", 4, 0);
			assert_int_equal(rc, 0);
		}
		sprintf(name, "file%d_l2", i);
		rc = dfs_link(dfs, file, NULL, name, NULL, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_obj2id(file, &oids[i]);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker on a consistent GIT\n");
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, 0);

	print_message("checker on corrupted GIT inodes\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	mode = S_IFREG | S_IRUSR | S_IWUSR;
	git_inode_set(coh, oids[0], TEST_GIT_MODE_IDX, &mode, sizeof(mode));
	git_inode_set(coh, oids[1], TEST_GIT_OID_IDX, &oids[0], sizeof(daos_obj_id_t));
	link_cnt = 0;
	git_inode_set(coh, oids[2], TEST_GIT_LINK_CNT_IDX, &link_cnt, sizeof(link_cnt));
	git_inode_punch(coh, oids[3]);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, EIO);
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_REMOVE, NULL);
	assert_int_equal(rc, EIO);
	get_nr_oids(arg->pool.poh, cname, &nr_oids_after);
	assert_int_equal((int)nr_oids_after, (int)nr_oids);

	print_message("checker with fix-hl on corrupted GIT inodes\n");
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_VERIFY, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}
/** mirrors CSIZE_IDX in dfs_internal.h */
#define TEST_ENTRY_CSIZE_IDX 36

/** overwrite @len bytes at @idx of the inode of entry @name in directory @dir_oid */
static void
entry_inode_set(daos_handle_t coh, daos_obj_id_t dir_oid, const char *name, uint64_t idx, void *buf,
		size_t len)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	daos_recx_t   recx;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	int           rc;

	rc = daos_obj_open(coh, dir_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, (void *)name, strlen(name));
	d_iov_set(&iod.iod_name, TEST_GIT_INODE_AKEY, sizeof(TEST_GIT_INODE_AKEY) - 1);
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
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

/** add an xattr to entry @name in directory @dir_oid, as left by an interrupted link */
static void
entry_xattr_add(daos_handle_t coh, daos_obj_id_t dir_oid, const char *name)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          val[] = "val";
	int           rc;

	rc = daos_obj_open(coh, dir_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, (void *)name, strlen(name));
	d_iov_set(&iod.iod_name, "x:user.chk", strlen("x:user.chk"));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = sizeof(val);
	d_iov_set(&iov, val, sizeof(val));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc = daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

#define CHK_HL_NR 6

/** hardlinked files used by dfs_test_checker_hardlink_names() */
struct chk_hl {
	daos_obj_id_t oid;
	char          name[16];
	char          name2[16];
	bool          git;
	bool          names;
};

/** drop the names and the GIT entry of @hl, leaving its object as a leaked object */
static void
chk_hl_drop(daos_handle_t coh, daos_obj_id_t root_oid, struct chk_hl *hl)
{
	if (hl->names) {
		entry_punch(coh, root_oid, hl->name);
		entry_punch(coh, root_oid, hl->name2);
	}
	if (hl->git)
		git_entry_punch(coh, hl->oid);
}

static void
chk_run(test_arg_t *arg, const char *cname, uint64_t flags, int expected)
{
	int rc;

	rc = dfs_cont_check(arg->pool.poh, cname, flags, NULL);
	assert_int_equal(rc, expected);
}

/*
 * The checker compares every name of a hardlinked file with its GIT inode: entries with the
 * hardlink bit but no GIT inode, names without the hardlink bit, a different chunk size, a wrong
 * link count and GIT inodes without any name are reported, and the check returns EIO. With fix-hl,
 * the link count, the hardlink bit and the chunk size of the names are fixed, and the check returns
 * 0. Xattrs left on a hardlinked name are ignored: the check returns 0. Names inside orphaned
 * directories are counted, unless "remove" punches those directories. Each fault is checked
 * alone: it is applied, the check returns EIO, then the file is dropped and the check returns 0
 * again.
 */
static void
dfs_test_checker_hardlink_names(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *root, *dir, *file;
	struct chk_hl hls[CHK_HL_NR];
	daos_obj_id_t root_oid;
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	mode_t        mode;
	uint64_t      val;
	char         *cname = "cont_chkr_names";
	int           i;
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	memset(data, 'n', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** hardlinked files with 2 names each in the root directory */
	for (i = 0; i < CHK_HL_NR; i++) {
		sprintf(hls[i].name, "hl%d", i);
		sprintf(hls[i].name2, "hl%d_l2", i);
		hls[i].git   = true;
		hls[i].names = true;
		rc = dfs_open(dfs, NULL, hls[i].name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT,
			      0, 0, NULL, &file);
		assert_int_equal(rc, 0);
		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_link(dfs, file, NULL, hls[i].name2, NULL, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_obj2id(file, &hls[i].oid);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
	}

	/** a hardlinked file with one name in the root and one in directory "od" */
	rc = dfs_open(dfs, NULL, "od", S_IFDIR | S_IRWXU, O_RDWR | O_CREAT, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs, NULL, "of", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0, NULL,
		      &file);
	assert_int_equal(rc, 0);
	rc = dfs_write(dfs, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs, file, dir, "of_l2", NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker on consistent hardlinks\n");
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_VERIFY, 0);

#define CHK_FAULT(msg, hl, fixed, fault)                                                           \
	do {                                                                                       \
		print_message("checker on %s\n", msg);                                             \
		rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);          \
		assert_rc_equal(rc, 0);                                                            \
		fault;                                                                             \
		rc = daos_cont_close(coh, NULL);                                                   \
		assert_rc_equal(rc, 0);                                                            \
		chk_run(arg, cname, DFS_CHECK_PRINT, EIO);                                         \
		if (fixed) {                                                                       \
			chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, 0);                \
		} else {                                                                           \
			rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);  \
			assert_rc_equal(rc, 0);                                                    \
			chk_hl_drop(coh, root_oid, hl);                                            \
			rc = daos_cont_close(coh, NULL);                                           \
			assert_rc_equal(rc, 0);                                                    \
		}                                                                                  \
		chk_run(arg, cname, DFS_CHECK_PRINT, 0);                                           \
	} while (0)

	val = 3;
	CHK_FAULT("a wrong link count", &hls[0], true,
		  git_inode_set(coh, hls[0].oid, TEST_GIT_LINK_CNT_IDX, &val, sizeof(val)));

	mode = S_IFREG | S_IWUSR | S_IRUSR;
	CHK_FAULT(
	    "a name without the hardlink bit", &hls[1], true,
	    entry_inode_set(coh, root_oid, hls[1].name2, TEST_GIT_MODE_IDX, &mode, sizeof(mode)));

	val = 4096;
	CHK_FAULT(
	    "a name with a different chunk size", &hls[2], true,
	    entry_inode_set(coh, root_oid, hls[2].name2, TEST_ENTRY_CSIZE_IDX, &val, sizeof(val)));

	print_message("checker on a hardlinked name with leftover xattrs (ignored)\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	entry_xattr_add(coh, root_oid, hls[3].name2);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, 0);

	hls[4].git = false;
	CHK_FAULT("hardlinked names without a GIT inode", &hls[4], false,
		  git_entry_punch(coh, hls[4].oid));

	hls[5].names = false;
	CHK_FAULT(
	    "a GIT inode without any name", &hls[5], false,
	    (entry_punch(coh, root_oid, hls[5].name), entry_punch(coh, root_oid, hls[5].name2)));
#undef CHK_FAULT

	print_message("checker on a hardlinked name inside an orphaned directory\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	entry_punch(coh, root_oid, "od");
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	/** the name in the orphaned directory is counted: the link count of 2 is right */
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);
	/** remove punches the orphaned directory: the link count of 2 is wrong */
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_REMOVE, EIO);
	chk_run(arg, cname, DFS_CHECK_PRINT, EIO);
	/** fix-hl sets the link count to the remaining name */
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}
/** add a GIT key that is not an OID */
static void
git_bad_key_add(daos_handle_t coh)
{
	daos_handle_t git_oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          val[] = "val";
	int           rc;

	git_obj_open(coh, &git_oh);
	d_iov_set(&dkey, "bad", strlen("bad"));
	d_iov_set(&iod.iod_name, "x:user.chk", strlen("x:user.chk"));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = sizeof(val);
	d_iov_set(&iov, val, sizeof(val));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc            = daos_obj_update(git_oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(git_oh, NULL);
	assert_rc_equal(rc, 0);
}

/** check @path: number of names, data and, if @xval is set, the user.chk xattr */
static void
chk_hl_name(dfs_t *dfs, const char *path, int nlink, const char *data, daos_size_t len,
	    const char *xval)
{
	dfs_obj_t  *obj;
	struct stat stbuf;
	d_sg_list_t sgl;
	d_iov_t     iov;
	daos_size_t size;
	char        buf[1024];
	int         rc;

	rc = dfs_lookup(dfs, path, O_RDONLY, &obj, NULL, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, nlink);

	d_iov_set(&iov, buf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_read(dfs, obj, &sgl, 0, &size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)size, (int)len);
	assert_memory_equal(buf, data, len);

	if (xval) {
		size = sizeof(buf);
		rc   = dfs_getxattr(dfs, obj, "user.chk", buf, &size);
		assert_int_equal(rc, 0);
		assert_string_equal(buf, xval);
	}

	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

#define CHK_MISS_NR 7

/*
 * With fix-hl, hardlinked files whose GIT inode is missing are repaired: the GIT inode is rebuilt
 * with link_cnt = number of names, also for a file with one name, which stays a hardlink. A GIT
 * key without an inode keeps its xattrs, even if the only name lost its hardlink bit. A GIT key
 * without an inode nor name is punched, as is a GIT key that is not an OID. A file whose names have
 * different chunk sizes is not repaired.
 */
static void
dfs_test_checker_hardlink_repair(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *root, *file;
	struct chk_hl hls[CHK_MISS_NR];
	daos_obj_id_t root_oid;
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	char          path[32];
	uint64_t      val;
	mode_t        mode;
	char         *cname = "cont_chkr_repair";
	int           i;
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	memset(data, 'r', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** hardlinked files with 2 names each, with an xattr that moves to GIT */
	for (i = 0; i < CHK_MISS_NR; i++) {
		sprintf(hls[i].name, "hl%d", i);
		sprintf(hls[i].name2, "hl%d_l2", i);
		hls[i].git   = false;
		hls[i].names = true;
		rc = dfs_open(dfs, NULL, hls[i].name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT,
			      0, 0, NULL, &file);
		assert_int_equal(rc, 0);
		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_setxattr(dfs, file, "user.chk", "val", 4, 0);
		assert_int_equal(rc, 0);
		rc = dfs_link(dfs, file, NULL, hls[i].name2, NULL, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_obj2id(file, &hls[i].oid);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with fix-hl on hardlinked files without a GIT inode\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	/** no GIT key, one name */
	git_entry_punch(coh, hls[0].oid);
	entry_punch(coh, root_oid, hls[0].name2);
	/** no GIT key, two names */
	git_entry_punch(coh, hls[1].oid);
	/** GIT key without an inode, one name */
	git_inode_punch(coh, hls[2].oid);
	entry_punch(coh, root_oid, hls[2].name2);
	/** GIT key without an inode, two names */
	git_inode_punch(coh, hls[3].oid);
	/** GIT key without an inode nor name */
	git_inode_punch(coh, hls[4].oid);
	entry_punch(coh, root_oid, hls[4].name);
	entry_punch(coh, root_oid, hls[4].name2);
	/** GIT key without an inode, one name without the hardlink bit */
	git_inode_punch(coh, hls[6].oid);
	entry_punch(coh, root_oid, hls[6].name2);
	mode = S_IFREG | S_IWUSR | S_IRUSR;
	entry_inode_set(coh, root_oid, hls[6].name, TEST_GIT_MODE_IDX, &mode, sizeof(mode));
	/** GIT key that is not an OID */
	git_bad_key_add(coh);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	chk_run(arg, cname, DFS_CHECK_PRINT, EIO);
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	/** one name: rebuilt with link_cnt 1; its xattrs were moved to the lost GIT key */
	sprintf(path, "/%s", hls[0].name);
	chk_hl_name(dfs, path, 1, data, sizeof(data), NULL);
	for (i = 1; i < 4; i++) {
		int         nlink = (i == 2) ? 1 : 2;
		/** the xattrs of a GIT key without an inode are kept */
		const char *xval = (i == 1) ? NULL : "val";

		sprintf(path, "/%s", hls[i].name);
		chk_hl_name(dfs, path, nlink, data, sizeof(data), xval);
		if (nlink == 2) {
			sprintf(path, "/%s", hls[i].name2);
			chk_hl_name(dfs, path, nlink, data, sizeof(data), xval);
		}
	}
	/** the GIT inode is rebuilt and the name gets its hardlink bit back */
	sprintf(path, "/%s", hls[6].name);
	chk_hl_name(dfs, path, 1, data, sizeof(data), "val");
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with fix-hl on names with different chunk sizes\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	git_entry_punch(coh, hls[5].oid);
	val = 4096;
	entry_inode_set(coh, root_oid, hls[5].name2, TEST_ENTRY_CSIZE_IDX, &val, sizeof(val));
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_FIX_HL, EIO);
	chk_run(arg, cname, DFS_CHECK_PRINT, EIO);
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	chk_hl_drop(coh, root_oid, &hls[5]);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}
#define CHK_NONAME_NR 3

/*
 * GIT inodes without any name: with "relink", the file is linked in lost+found as a plain file with
 * the mode, data and xattrs of its GIT inode, even if it was never written. With "remove", the file
 * object and its GIT inode are punched.
 */
static void
dfs_test_checker_hardlink_noname(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *root, *file;
	struct chk_hl hls[CHK_NONAME_NR];
	daos_obj_id_t root_oid;
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	struct stat   stbuf;
	char          data[1024];
	char          path[64];
	uint64_t      nr_oids = 0, nr_oids_after = 0;
	char         *cname = "cont_chkr_noname";
	int           i;
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	memset(data, 'u', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** hardlinked files with 2 names and an xattr; the second one is never written */
	for (i = 0; i < CHK_NONAME_NR; i++) {
		sprintf(hls[i].name, "nn%d", i);
		sprintf(hls[i].name2, "nn%d_l2", i);
		hls[i].git   = true;
		hls[i].names = true;
		rc = dfs_open(dfs, NULL, hls[i].name, S_IFREG | S_IWUSR | S_IRUSR | S_IRGRP,
			      O_RDWR | O_CREAT, 0, 0, NULL, &file);
		assert_int_equal(rc, 0);
		if (i != 1) {
			rc = dfs_write(dfs, file, &sgl, 0, NULL);
			assert_int_equal(rc, 0);
		}
		rc = dfs_setxattr(dfs, file, "user.chk", "val", 4, 0);
		assert_int_equal(rc, 0);
		rc = dfs_link(dfs, file, NULL, hls[i].name2, NULL, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_obj2id(file, &hls[i].oid);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with relink on GIT inodes without any name\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	for (i = 0; i < 2; i++) {
		entry_punch(coh, root_oid, hls[i].name);
		entry_punch(coh, root_oid, hls[i].name2);
	}
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	chk_run(arg, cname, DFS_CHECK_PRINT, EIO);
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_RELINK, "tlf");
	assert_int_equal(rc, 0);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	/** the relinked files are plain files with the mode and xattrs of their GIT inode */
	for (i = 0; i < 2; i++) {
		dfs_obj_t  *obj;
		char        xbuf[16];
		daos_size_t xsize = sizeof(xbuf);

		sprintf(path, "/lost+found/tlf/%" PRIu64 ".%" PRIu64, hls[i].oid.hi, hls[i].oid.lo);
		rc = dfs_lookup(dfs, path, O_RDONLY, &obj, NULL, &stbuf);
		assert_int_equal(rc, 0);
		assert_int_equal(stbuf.st_mode, S_IFREG | S_IWUSR | S_IRUSR | S_IRGRP);
		assert_int_equal((int)stbuf.st_nlink, 1);
		assert_int_equal((int)stbuf.st_size, i == 1 ? 0 : (int)sizeof(data));
		rc = dfs_getxattr(dfs, obj, "user.chk", xbuf, &xsize);
		assert_int_equal(rc, 0);
		assert_string_equal(xbuf, "val");
		rc = dfs_release(obj);
		assert_int_equal(rc, 0);
	}
	sprintf(path, "/lost+found/tlf/%" PRIu64 ".%" PRIu64, hls[0].oid.hi, hls[0].oid.lo);
	chk_hl_name(dfs, path, 1, data, sizeof(data), "val");
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with remove on a GIT inode without any name\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	entry_punch(coh, root_oid, hls[2].name);
	entry_punch(coh, root_oid, hls[2].name2);
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	chk_run(arg, cname, DFS_CHECK_PRINT | DFS_CHECK_REMOVE, 0);
	get_nr_oids(arg->pool.poh, cname, &nr_oids_after);
	assert_int_equal((int)nr_oids_after, (int)nr_oids - 1);
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

/*
 * With fix-hl, a GIT inode rebuilt from a name in the namespace also fixes the names of the file
 * inside orphaned directories: they get the hardlink bit back, so that they are consistent once
 * "relink" makes them reachable. Xattrs left on those names are kept and ignored.
 */
static void
dfs_test_checker_hardlink_orphan_fix(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *root, *dir, *file;
	daos_obj_id_t root_oid, dir_oid, file_oid;
	daos_handle_t coh;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[1024];
	char          path[96];
	mode_t        mode;
	char         *cname = "cont_chkr_orphan_fix";
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	memset(data, 'o', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	/** a hardlinked file with one name in the root and one in directory "od" */
	rc = dfs_open(dfs, NULL, "od", S_IFDIR | S_IRWXU, O_RDWR | O_CREAT, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(dir, &dir_oid);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs, NULL, "of", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0, NULL,
		      &file);
	assert_int_equal(rc, 0);
	rc = dfs_write(dfs, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs, file, dir, "of_l2", NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(file, &file_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with fix-hl and relink on a lost GIT entry with an orphaned name\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	/** the GIT entry is lost, the name in "od" lost its bit and has leftover xattrs */
	git_entry_punch(coh, file_oid);
	mode = S_IFREG | S_IWUSR | S_IRUSR;
	entry_inode_set(coh, dir_oid, "of_l2", TEST_GIT_MODE_IDX, &mode, sizeof(mode));
	entry_xattr_add(coh, dir_oid, "of_l2");
	/** "od" becomes an orphaned directory */
	entry_punch(coh, root_oid, "od");
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	chk_run(arg, cname, DFS_CHECK_PRINT, EIO);
	rc = dfs_cont_check(arg->pool.poh, cname,
			    DFS_CHECK_PRINT | DFS_CHECK_FIX_HL | DFS_CHECK_RELINK, "tlf");
	assert_int_equal(rc, 0);
	/** the relinked name has the hardlink bit */
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	chk_hl_name(dfs, "/of", 2, data, sizeof(data), NULL);
	sprintf(path, "/lost+found/tlf/%" PRIu64 ".%" PRIu64 "/of_l2", dir_oid.hi, dir_oid.lo);
	chk_hl_name(dfs, path, 2, data, sizeof(data), NULL);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}

#define CHK_NESTED_NR 128

/*
 * Hardlinked files two levels below an orphaned directory: D1/Dk/f and D1/Dk/f_l2. Pass 1 marks the
 * entries of each orphaned directory it lists, but skips a directory already marked through its
 * parent, so a file can reach Pass 2. Many directories make that listing order likely. "relink"
 * must not add a second, plain entry for such a file: lost+found holds D1 only, and a second run
 * finds the link counts right.
 */
static void
dfs_test_checker_hardlink_nested_orphan(void **state)
{
	test_arg_t   *arg = *state;
	dfs_t        *dfs;
	dfs_obj_t    *root, *d1, *dir, *file;
	daos_obj_id_t root_oid;
	daos_handle_t coh;
	daos_anchor_t anchor = {0};
	struct dirent ents[4];
	uint32_t      nr, total = 0;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	char          data[64];
	char          name[16];
	char         *cname = "cont_chkr_nested";
	int           i;
	int           rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	memset(data, 'n', sizeof(data));
	d_iov_set(&iov, data, sizeof(data));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	rc = dfs_open(dfs, NULL, "D1", S_IFDIR | S_IRWXU, O_RDWR | O_CREAT, 0, 0, NULL, &d1);
	assert_int_equal(rc, 0);
	for (i = 0; i < CHK_NESTED_NR; i++) {
		sprintf(name, "D%d", i + 2);
		rc = dfs_open(dfs, d1, name, S_IFDIR | S_IRWXU, O_RDWR | O_CREAT, 0, 0, NULL, &dir);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs, dir, "f", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, 0, 0,
			      NULL, &file);
		assert_int_equal(rc, 0);
		rc = dfs_write(dfs, file, &sgl, 0, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_link(dfs, file, dir, "f_l2", NULL, NULL);
		assert_int_equal(rc, 0);
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
		rc = dfs_release(dir);
		assert_int_equal(rc, 0);
	}
	rc = dfs_release(d1);
	assert_int_equal(rc, 0);

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	print_message("checker with relink on hardlinks two levels below an orphaned directory\n");
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	entry_punch(coh, root_oid, "D1");
	rc = daos_cont_close(coh, NULL);
	assert_rc_equal(rc, 0);

	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_RELINK, "tlf");
	assert_int_equal(rc, 0);
	/** an extra plain entry would be a name that the link count does not count */
	chk_run(arg, cname, DFS_CHECK_PRINT, 0);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_lookup(dfs, "/lost+found/tlf", O_RDONLY, &dir, NULL, NULL);
	assert_int_equal(rc, 0);
	while (!daos_anchor_is_eof(&anchor)) {
		nr = ARRAY_SIZE(ents);
		rc = dfs_readdir(dfs, dir, &anchor, &nr, ents);
		assert_int_equal(rc, 0);
		total += nr;
	}
	/** D1 only */
	assert_int_equal(total, 1);
	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
}
static void
mwc_sb_root_test(void **state, const char *cname, bool sb_test)
{
	test_arg_t			*arg = *state;
	dfs_t				*dfs;
	daos_handle_t			coh;
	struct daos_prop_entry		*entry;
	struct daos_prop_co_roots	*roots;
	daos_prop_t			*prop = NULL;
	dfs_attr_t			attr = {};
	daos_handle_t			oh;
	int				rc;

	/** create the DFS container */
	rc = dfs_cont_create_with_label(arg->pool.poh, cname, NULL, NULL, NULL, NULL);
	assert_int_equal(rc, 0);

	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);

	prop = daos_prop_alloc(1);
	assert_non_null(prop);
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ROOTS;
	rc = daos_cont_query(coh, NULL, prop, NULL);
	assert_rc_equal(rc, 0);
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	D_ASSERT(entry != NULL);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;

	rc = daos_obj_open(coh, roots->cr_oids[0], DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	if (sb_test) {
		/** punch the SB */
		rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, NULL);
		assert_rc_equal(rc, 0);
	} else {
		/** punch the root entry from the SB */
		char		*name = "/";
		d_iov_t		dkey;

		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);
	}

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);

	/** try to mount the container. should fail */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, ENOENT);

	if (sb_test) {
		/** fix the container by recreating the SB */
		rc = dfs_recreate_sb(coh, &attr);
		assert_int_equal(rc, 0);
	} else {
		/** relink the root object */
		rc = dfs_relink_root(coh);
		assert_int_equal(rc, 0);
	}

	/** try to mount the container. should succeed */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);

	daos_prop_free(prop);
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, cname, 0, NULL);
	assert_rc_equal(rc, 0);
}

static void
dfs_test_fix_sb(void **state)
{
	mwc_sb_root_test(state, "cont_fix_sb", true);
}

static void
dfs_test_relink_root(void **state)
{
	mwc_sb_root_test(state, "cont_relink_root", false);
}

/** read the SB version straight from the SB object, mirrors SB_DKEY / SB_VER_NAME */
static uint16_t
sb_version_get(daos_handle_t coh, daos_obj_id_t sb_oid)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	uint16_t      sb_ver = 0;
	int           rc;

	rc = daos_obj_open(coh, sb_oid, DAOS_OO_RO, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, "DFS_SB_METADATA", strlen("DFS_SB_METADATA"));
	d_iov_set(&iod.iod_name, "DFS_SB_VERSION", strlen("DFS_SB_VERSION"));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = sizeof(sb_ver);
	d_iov_set(&iov, &sb_ver, sizeof(sb_ver));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc            = daos_obj_fetch(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL, NULL);
	assert_rc_equal(rc, 0);
	assert_int_equal((int)iod.iod_size, (int)sizeof(sb_ver));
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
	return sb_ver;
}

/** overwrite the SB version, as a corrupted SB version */
static void
sb_version_set(daos_handle_t coh, daos_obj_id_t sb_oid, uint16_t sb_ver)
{
	daos_handle_t oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	int           rc;

	rc = daos_obj_open(coh, sb_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	d_iov_set(&dkey, "DFS_SB_METADATA", strlen("DFS_SB_METADATA"));
	d_iov_set(&iod.iod_name, "DFS_SB_VERSION", strlen("DFS_SB_VERSION"));
	iod.iod_nr    = 1;
	iod.iod_recxs = NULL;
	iod.iod_type  = DAOS_IOD_SINGLE;
	iod.iod_size  = sizeof(sb_ver);
	d_iov_set(&iov, &sb_ver, sizeof(sb_ver));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc            = daos_obj_update(oh, DAOS_TX_NONE, 0, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

/** run the DFS checker in print mode, with the container handle closed for its exclusive open */
static int
fix_sb_check(test_arg_t *arg, const char *cname, daos_handle_t *coh)
{
	int rc, rc2;

	rc = daos_cont_close(*coh, NULL);
	assert_rc_equal(rc, 0);
	rc2 = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT, NULL);
	rc  = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	return rc2;
}

/** punch the whole SB object, as a damaged SB that fix-sb has to recreate */
static void
sb_punch(daos_handle_t coh, daos_obj_id_t sb_oid)
{
	daos_handle_t oh;
	int           rc;

	rc = daos_obj_open(coh, sb_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_punch(oh, DAOS_TX_NONE, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

/*
 * fix-sb must keep a container created before hardlink support (no GIT root OID) at the pre-GIT
 * SB version, and write the current SB version only when the container has a GIT root OID.
 */
static void
dfs_test_fix_sb_git_version(void **state)
{
	test_arg_t                *arg = *state;
	dfs_t                     *dfs;
	dfs_obj_t                 *file;
	daos_handle_t              coh;
	struct daos_prop_entry    *entry;
	struct daos_prop_co_roots *roots;
	daos_prop_t               *prop;
	dfs_attr_t                 attr  = {};
	char                      *cname = "cont_fix_sb_git";
	int                        rc;

	rc = dfs_cont_create_with_label(arg->pool.poh, cname, NULL, NULL, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);

	prop = daos_prop_alloc(1);
	assert_non_null(prop);
	prop->dpp_entries[0].dpe_type = DAOS_PROP_CO_ROOTS;
	rc                            = daos_cont_query(coh, NULL, prop, NULL);
	assert_rc_equal(rc, 0);
	entry = daos_prop_entry_get(prop, DAOS_PROP_CO_ROOTS);
	assert_non_null(entry);
	roots = (struct daos_prop_co_roots *)entry->dpe_val_ptr;
	assert_false(daos_obj_id_is_nil(roots->cr_oids[2]));

	/** container with a GIT root OID: fix-sb writes the current SB version */
	print_message("fix-sb on a container with a GIT root OID\n");
	sb_punch(coh, roots->cr_oids[0]);
	rc = dfs_recreate_sb(coh, &attr);
	assert_int_equal(rc, 0);
	assert_int_equal(sb_version_get(coh, roots->cr_oids[0]), 3);

	/** the checker refuses a GIT root OID with a pre-GIT SB version, which fix-sb repairs */
	print_message("checker on a corrupted SB version below the hardlink version\n");
	sb_version_set(coh, roots->cr_oids[0], 2);
	rc = fix_sb_check(arg, cname, &coh);
	assert_int_equal(rc, EINVAL);
	sb_punch(coh, roots->cr_oids[0]);
	rc = dfs_recreate_sb(coh, &attr);
	assert_int_equal(rc, 0);
	rc = fix_sb_check(arg, cname, &coh);
	assert_int_equal(rc, 0);

	/** simulate a container created before hardlink support */
	print_message("fix-sb on a container without a GIT root OID\n");
	roots->cr_oids[2] = DAOS_OBJ_NIL;
	rc                = daos_cont_set_prop(coh, prop, NULL);
	assert_rc_equal(rc, 0);

	/** the checker refuses the hardlink SB version without a GIT root OID */
	rc = fix_sb_check(arg, cname, &coh);
	assert_int_equal(rc, EINVAL);

	sb_punch(coh, roots->cr_oids[0]);
	rc = dfs_recreate_sb(coh, &attr);
	assert_int_equal(rc, 0);
	assert_int_equal(sb_version_get(coh, roots->cr_oids[0]), 2);

	/** a container without hardlink support is checked as before */
	rc = fix_sb_check(arg, cname, &coh);
	assert_int_equal(rc, 0);

	/** the container mounts, and hardlinks are not supported on it */
	rc = dfs_mount(arg->pool.poh, coh, O_RDWR, &dfs);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs, NULL, "file", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &file);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs, file, NULL, "file_l2", NULL, NULL);
	assert_int_equal(rc, ENOTSUP);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);
	rc = dfs_umount(dfs);
	assert_int_equal(rc, 0);

	daos_prop_free(prop);
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);
	rc = daos_cont_destroy(arg->pool.poh, cname, 0, NULL);
	assert_rc_equal(rc, 0);
}

#define NR_FILES 5

static void
dfs_test_fix_chunk_size(void **state)
{
	test_arg_t		*arg = *state;
	dfs_t			*dfs;
	dfs_obj_t		*root;
	daos_handle_t		coh;
	daos_obj_id_t		root_oid;
	daos_handle_t		root_oh;
	char			*cname = "cont_csize_fix";
	dfs_obj_t		*files[NR_FILES];
	daos_size_t		csizes[NR_FILES] = {0, 65536, 65536, 2097152, 2097152};
	daos_obj_id_t		foids[NR_FILES] = {0};
	uint64_t		nr_oids = 0;
	d_sg_list_t		sgl;
	d_iov_t			iov;
	char			name[24];
	char			*buf;
	int			i;
	int			rc;

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	/* save the root object ID for later */
	rc = dfs_lookup(dfs, "/", O_RDWR, &root, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(root, &root_oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(root);
	assert_int_equal(rc, 0);

	/** create files with different chunk sizes */
	for (i = 0; i < NR_FILES; i++) {
		sprintf(name, "RD_file_%d", i);
		rc = dfs_open(dfs, NULL, name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT, OC_S1,
			      csizes[i], NULL, &files[i]);
		assert_int_equal(rc, 0);
		rc = dfs_obj2id(files[i], &foids[i]);
		assert_int_equal(rc, 0);
	}

	D_ALLOC(buf, 2 * 1024 * 1024);
	assert_non_null(buf);
	sgl.sg_nr = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs = &iov;

	/** for file with default chunk size, write 1m + 1 */
	d_iov_set(&iov, buf, 1024 * 1024 + 1);
	rc = dfs_write(dfs, files[0], &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	/** for files with chunk size 64k, write 32k to one and 1m to the other */
	d_iov_set(&iov, buf, 32*1024);
	rc = dfs_write(dfs, files[1], &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	d_iov_set(&iov, buf, 1024*1024);
	rc = dfs_write(dfs, files[2], &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	/** for files with chunk size 2m, write 1m - 1 to one and 2m - 3 to the other */
	d_iov_set(&iov, buf, 1024 * 1024 - 1);
	rc = dfs_write(dfs, files[3], &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	d_iov_set(&iov, buf, 2 * 1024 * 1024 - 3);
	rc = dfs_write(dfs, files[4], &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	for (i = 0; i < NR_FILES; i++) {
		rc = dfs_release(files[i]);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	/** have to call fini to release the cached container handle for the checker to work */
	rc = dfs_fini();
	assert_int_equal(rc, 0);

	/** Using lower level obj API, punch all the files created. */
	rc = daos_cont_open(arg->pool.poh, cname, DAOS_COO_RW, &coh, NULL, NULL);
	assert_rc_equal(rc, 0);
	rc = daos_obj_open(coh, root_oid, DAOS_OO_RW, &root_oh, NULL);
	assert_rc_equal(rc, 0);

	for (i = 0; i < NR_FILES; i++) {
		d_iov_t		dkey;

		sprintf(name, "RD_file_%d", i);
		d_iov_set(&dkey, name, strlen(name));
		rc = daos_obj_punch_dkeys(root_oh, DAOS_TX_NONE, DAOS_COND_PUNCH, 1, &dkey, NULL);
		assert_rc_equal(rc, 0);
	}
	rc = daos_cont_close(coh, NULL);
	assert_int_equal(rc, 0);

	/** check how many OIDs in container before invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be NR_FILES + SB + root object */
	assert_int_equal((int)nr_oids, 7);

	/** run the checker and relink leaked files */
	rc = dfs_cont_check(arg->pool.poh, cname, DFS_CHECK_PRINT | DFS_CHECK_RELINK, "tlf");
	assert_int_equal(rc, 0);

	/** check how many OIDs in container after invoking the checker */
	get_nr_oids(arg->pool.poh, cname, &nr_oids);
	/** should be NR_FILES + SB + root object + LF dir + timestamp dir */
	assert_int_equal((int)nr_oids, 9);

	rc = dfs_init();
	assert_int_equal(rc, 0);
	rc = dfs_connect(arg->pool.pool_str, arg->group, cname, O_CREAT | O_RDWR, NULL, &dfs);
	assert_int_equal(rc, 0);

	/** open every file under l+f and check the chunk size */
	for (i = 0; i < NR_FILES; i++) {
		char		fpath[128];
		struct stat	stbuf;
		mode_t		mode;
		daos_size_t	chunk_size, updated;
		dfs_obj_t	*file;

		/** construct the file path */
		sprintf(fpath, "/lost+found/tlf/%"PRIu64".%"PRIu64"", foids[i].hi, foids[i].lo);

		rc = dfs_lookup(dfs, fpath, O_RDWR, &file, &mode, &stbuf);
		assert_int_equal(rc, 0);
		assert_true(S_ISREG(mode));

		rc = dfs_get_chunk_size(file, &chunk_size);
		assert_int_equal(rc, 0);

		switch (i) {
		case 0:
			/** file 0 with default chunk size (1m + 1) - should be correct */
			assert_true(stbuf.st_size == 1024 * 1024 + 1);
			assert_true(chunk_size == DFS_DEFAULT_CHUNK_SIZE);
			break;
		case 1:
			/*
			 * file 1 with 64k chunk size (32k data):
			 *
			 * Since the chunk size is smaller than the default, the chunk size reported
			 * will be the default, 1m. Since we have written originally just 32k (less
			 * than the chunk size) the file size reported will be accurate.
			 */
			assert_true(stbuf.st_size == 32*1024);
			assert_true(chunk_size == DFS_DEFAULT_CHUNK_SIZE);

			/** adjust the chunk size to actual */
			rc = dfs_file_update_chunk_size(dfs, file, csizes[1]);
			assert_int_equal(rc, 0);

			/** query */
			rc = dfs_get_chunk_size(file, &updated);
			assert_int_equal(rc, 0);
			assert_true(updated == csizes[1]);
			break;
		case 2:
			/*
			 * file 2 with 64k chunk size (1m data):
			 *
			 * Since the chunk size is smaller than the default, the chunk size reported
			 * will be the default, 1m. And since we have written originally 1m (64k to
			 * 16 dkeys); the file size reported will be 15 dkeys x 1m + 64k in the last
			 * dkey.
			 */
			assert_true(stbuf.st_size == 15 * 1024 * 1024 + 64 * 1024);
			assert_true(chunk_size == DFS_DEFAULT_CHUNK_SIZE);

			/** adjust the chunk size to actual */
			rc = dfs_file_update_chunk_size(dfs, file, csizes[2]);
			assert_int_equal(rc, 0);
			rc = dfs_get_chunk_size(file, &updated);
			assert_int_equal(rc, 0);
			assert_true(updated == csizes[2]);

			/** size should be accurate now */
			rc = dfs_get_size(dfs, file, &updated);
			assert_int_equal(rc, 0);
			assert_int_equal(updated, 1024 * 1024);
			break;
		case 3:
			/*
			 * file 3 with 2m chunk size (1m - 1 data):
			 *
			 * Since the chunk size is larger than the default, the chunk size reported
			 * will be the larger from the default chunk size and highest offset from
			 * all the dkeys. Since we wrote less than the actual chunk size and less
			 * than the default chunk size, the chunk size reported will be the default
			 * and the file size should still be accurate.
			 */
			assert_true(stbuf.st_size == 1024 * 1024 - 1);
			assert_true(chunk_size == DFS_DEFAULT_CHUNK_SIZE);

			/** adjust the chunk size to actual */
			rc = dfs_file_update_chunk_size(dfs, file, csizes[3]);
			assert_int_equal(rc, 0);
			rc = dfs_get_chunk_size(file, &updated);
			assert_int_equal(rc, 0);
			assert_true(updated == csizes[3]);

			/** size should still be accurate */
			rc = dfs_get_size(dfs, file, &updated);
			assert_int_equal(rc, 0);
			assert_int_equal(updated, 1024 * 1024 - 1);
			break;
		case 4:
			/*
			 * file 4 with 2m chunk size (2m - 3 data):
			 *
			 * Since the chunk size is larger than the default, the chunk size reported
			 * will be the larger from the default chunk size and highest offset from
			 * all the dkeys. Since we wrote less than the actual chunk size but more
			 * than the default chunk size, the chunk size reported will be the largest
			 * offset seen in the dkey (2m -3), which also what will be seen as the file
			 * size.
			 */
			assert_true(stbuf.st_size == 2 * 1024 * 1024 - 3);
			assert_true(chunk_size == 2 * 1024 * 1024 - 3);

			/** adjust the chunk size to actual */
			rc = dfs_file_update_chunk_size(dfs, file, csizes[4]);
			assert_int_equal(rc, 0);
			rc = dfs_get_chunk_size(file, &updated);
			assert_int_equal(rc, 0);
			assert_true(updated == csizes[4]);

			/** size should still be accurate */
			rc = dfs_get_size(dfs, file, &updated);
			assert_int_equal(rc, 0);
			assert_int_equal(updated, 2 * 1024 * 1024 - 3);
			break;
		default:
			D_ASSERT(0);
		}
		rc = dfs_release(file);
		assert_int_equal(rc, 0);
	}

	rc = dfs_disconnect(dfs);
	assert_int_equal(rc, 0);
	rc = dfs_destroy(arg->pool.pool_str, arg->group, cname, 0, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_fini();
	assert_int_equal(rc, 0);
	D_FREE(buf);
}

static void
dfs_test_oflags(void **state)
{
	test_arg_t		*arg = *state;
	dfs_obj_t		*obj;
	char			*filename_file1 = "file1";
	char			*path_file1 = "/file1";
	mode_t			create_mode = S_IWUSR | S_IRUSR;
	mode_t			mode;
	int			create_flags = O_RDWR | O_CREAT | O_EXCL;
	int			rc;
	struct stat		stbuf;

	if (arg->myrank != 0)
		return;

	/** Testing O_APPEND & O_TRUNC in dfs_open/dfs_lookup_rel */

	/** remove /file1 if existing */
	dfs_remove(dfs_mt, NULL, filename_file1, 0, NULL);

	/** Create /file1 with O_APPEND, should fail */
	rc = dfs_open(dfs_mt, NULL, filename_file1, create_mode | S_IFREG,
		      create_flags | O_APPEND, 0, 0, NULL, &obj);
	assert_int_equal(rc, ENOTSUP);

	/** Create /file1 with O_APPEND using dfs_lookup, should fail */
	rc = dfs_lookup(dfs_mt, path_file1, create_flags | O_APPEND, &obj, &mode, NULL);
	assert_int_equal(rc, ENOTSUP);

	/** Create /file1 and write 5 bytes */
	rc = dfs_test_file_gen(filename_file1, 0, OC_S1, 5);
	assert_int_equal(rc, 0);

	/** Create /file1 with O_TRUNC, size should be zero */
	rc = dfs_open(dfs_mt, NULL, filename_file1, create_mode | S_IFREG,
		      O_RDWR | O_TRUNC, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** verify file size after truncating */
	rc = dfs_lookup(dfs_mt, path_file1, O_RDONLY, &obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	rc = dfs_remove(dfs_mt, NULL, filename_file1, 0, NULL);
	assert_int_equal(rc, 0);

	/** Create /file1 and write 5 bytes */
	rc = dfs_test_file_gen(filename_file1, 0, OC_S1, 5);
	assert_int_equal(rc, 0);

	/** Create /file1 with O_TRUNC, size should be zero */
	rc = dfs_lookup(dfs_mt, path_file1, O_RDWR | O_TRUNC, &obj, &mode, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** verify file size after truncating */
	rc = dfs_lookup(dfs_mt, path_file1, O_RDONLY, &obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_size, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	rc = dfs_remove(dfs_mt, NULL, filename_file1, 0, NULL);
	assert_int_equal(rc, 0);
}

#define NUM_ENTRIES	1024
#define NR_ENUM		64

static void
test_pipeline_find(void **state, daos_oclass_id_t dir_oclass)
{
	bool             pipeline_enabled = false;
	dfs_obj_t	*dir1, *f1;
	int		i;
	time_t		ts = 0;
	mode_t		create_mode = S_IWUSR | S_IRUSR;
	int		create_flags = O_RDWR | O_CREAT | O_EXCL;
	char		*dirname = "pipeline_dir";
	uint64_t         expected_matched = 0;
	int		rc;

	d_getenv_bool("DAOS_PIPELINE", &pipeline_enabled);
	if (!pipeline_enabled)
		skip();

	rc = dfs_open(dfs_mt, NULL, dirname, create_mode | S_IFDIR, create_flags, dir_oclass, 0,
		      NULL, &dir1);
	assert_int_equal(rc, 0);

	for (i = 0; i < NUM_ENTRIES; i++) {
		char name[24];

		/* create 1 dir for every 100 files */
		if (i % 100 == 0) {
			sprintf(name, "dir.%d", i);
			rc = dfs_mkdir(dfs_mt, dir1, name, create_mode | S_IFDIR, 0);
			assert_int_equal(rc, 0);
			/** directories are always returned so the tree can be traversed */
			expected_matched++;
		} else {
			daos_obj_id_t oid;

			sprintf(name, "file.%d", i);
			rc = dfs_open(dfs_mt, dir1, name, create_mode | S_IFREG, create_flags, 0, 0,
				      NULL, &f1);
			assert_int_equal(rc, 0);

			dfs_obj2id(f1, &oid);
			/* printf("File %s \t OID: %"PRIu64".%"PRIu64"\n", name, oid.hi, oid.lo); */

			rc = dfs_release(f1);
			assert_int_equal(rc, 0);

			/** files match if created after the timestamp and the name contains ".6" */
			if (i > NUM_ENTRIES / 2 && strstr(name, ".6") != NULL)
				expected_matched++;
		}

		if (i == NUM_ENTRIES / 2) {
			sleep(1);
			ts = time(NULL);
			sleep(1);
		}
	}

	/**
	 * sleep past DTX_COMMIT_THRESHOLD_AGE to avoid DER_INPROGRESS errors since pipeline
	 * currently does not retry.
	 */
	sleep(15);

	dfs_predicate_t pred = {0};
	dfs_pipeline_t *dpipe = NULL;

	strcpy(pred.dp_name, "%.6%");
	pred.dp_newer = ts;
	rc = dfs_pipeline_create(dfs_mt, pred, DFS_FILTER_NAME | DFS_FILTER_NEWER, &dpipe);
	assert_int_equal(rc, 0);

	uint32_t num_split = 0, j;

	rc = dfs_obj_anchor_split(dir1, &num_split, NULL);
	assert_int_equal(rc, 0);
	print_message("Anchor split in %u parts\n", num_split);

	daos_anchor_t *anchors;
	struct dirent *dents = NULL;
	daos_obj_id_t *oids = NULL;
	daos_size_t *csizes = NULL;

	anchors = malloc(sizeof(daos_anchor_t) * num_split);
	dents = malloc (sizeof(struct dirent) * NR_ENUM);
	oids = calloc(NR_ENUM, sizeof(daos_obj_id_t));
	csizes = calloc(NR_ENUM, sizeof(daos_size_t));

	uint64_t nr_total = 0, nr_matched = 0, nr_scanned;

	for (j = 0; j < num_split; j++) {
		daos_anchor_t *anchor = &anchors[j];
		uint32_t nr;

		memset(anchor, 0, sizeof(daos_anchor_t));

		rc = dfs_obj_anchor_set(dir1, j, anchor);
		assert_int_equal(rc, 0);

		while (!daos_anchor_is_eof(anchor)) {
			nr = NR_ENUM;
			rc = dfs_readdir_with_filter(dfs_mt, dir1, dpipe, anchor, &nr, dents, oids,
						     csizes, &nr_scanned);
			if (rc == EINPROGRESS)
				goto skip_inprogress;
			assert_int_equal(rc, 0);

			nr_total += nr_scanned;
			nr_matched += nr;

			for (i = 0; i < nr; i++) {
				print_message("Name: %s\t", dents[i].d_name);
				print_message("OID: %"PRIu64".%"PRIu64"\t", oids[i].hi, oids[i].lo);
				print_message("CSIZE = %zu\n", csizes[i]);
				if (dents[i].d_type == DT_DIR)
					print_message("Type: DIR\n");
				else if (dents[i].d_type == DT_REG)
					print_message("Type: FILE\n");
				else
					assert(0);
			}
		}
	}

	print_message("total entries scanned = %"PRIu64"\n", nr_total);
	print_message("total entries matched = %"PRIu64"\n", nr_matched);
	/** every entry must be scanned exactly once across all splits */
	assert_int_equal(nr_total, NUM_ENTRIES);
	assert_int_equal(nr_matched, expected_matched);

	/** same with a single (non-split) anchor walking all shards */
	daos_anchor_t full_anchor = {0};

	nr_total   = 0;
	nr_matched = 0;
	while (!daos_anchor_is_eof(&full_anchor)) {
		uint32_t nr = NR_ENUM;

		rc = dfs_readdir_with_filter(dfs_mt, dir1, dpipe, &full_anchor, &nr, dents, oids,
					     csizes, &nr_scanned);
		if (rc == EINPROGRESS)
			goto skip_inprogress;
		assert_int_equal(rc, 0);
		nr_total += nr_scanned;
		nr_matched += nr;
	}
	print_message("full enumeration: scanned = %" PRIu64 ", matched = %" PRIu64 "\n", nr_total,
		      nr_matched);
	assert_int_equal(nr_total, NUM_ENTRIES);
	assert_int_equal(nr_matched, expected_matched);

	free(dents);
	free(anchors);
	free(oids);
	free(csizes);
	rc = dfs_pipeline_destroy(dpipe);
	assert_int_equal(rc, 0);
	/** close / finalize */
	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, dirname, true, NULL);
	assert_int_equal(rc, 0);
	return;

skip_inprogress:
	/*
	 * It is still possible to get INPROGRESS even with the sleep, so let's just skip the test
	 * in this case.
	 */
	print_message("dfs_readdir_with_filter() returned EINPROGRESS; skipping test!\n");
	free(dents);
	free(anchors);
	free(oids);
	free(csizes);
	dfs_pipeline_destroy(dpipe);
	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, dirname, true, NULL);
	assert_int_equal(rc, 0);
	skip();
}

static void
dfs_test_pipeline_find(void **state)
{
	print_message("Running Pipeline Find test with Dir oclass OC_SX\n");
	test_pipeline_find(state, OC_SX);
	print_message("Running Pipeline Find test with Dir oclass OC_RP_2GX\n");
	test_pipeline_find(state, OC_RP_2GX);
	print_message("Running Pipeline Find test with Dir oclass OC_RP_3GX\n");
	test_pipeline_find(state, OC_RP_3GX);
}

static void
rh_get_oid(dfs_obj_t *dir, const char *name, daos_obj_id_t *oid);

/**
 * Test dfs_link and dfs_remove covering the following steps:
 *
 *  1.  Create file1 in dir1, write content, add 3 xattrs, and stat into statbuf1.
 *  2.  Run negative dfs_link cases:
 *      existing target (file/dir/symlink), deleted source object, invalid parent,
 *      NULL name, NULL source object, and source object type checks.
 *  3.  Create a hardlink in the same directory, verify nlink/content, then unlink it.
 *  3a. Validate xattr akeys are removed from the parent dkey entry for file1.
 *  4.  Link file1 → file2 in dir2 (new_obj=NULL, statbuf2 returned).
 *  5.  Compare statbuf2 vs statbuf1: mode/ino/size match; nlink == 2.
 *  6.  Link file1 → file3 in dir2 (newobj3 + statbuf3 returned).
 *  7.  Compare statbuf3 vs statbuf1: mode/ino/size match; nlink == 3.
 *  8.  Read via newobj3; content must match buf1.
 *  9.  Link file2 → file4 in dir4 (newobj4 + statbuf4 returned).
 * 10.  Repeat steps 6-7 for statbuf4/newobj4: nlink == 4.
 * 11.  Remove file1.
 * 12.  Read via newobj3; content must still match buf1.
 * 13.  Link file3 → file5 in dir1 (newobj5 + statbuf5 returned).
 * 14.  Compare statbuf5 vs statbuf4: mode/ino match; nlink == 4.
 * 15.  Unlink file3, file4, and file5.
 * 16.  Link file2 → file6 in dir1 (newobj6 + statbuf6 returned).
 * 17.  Compare statbuf6 vs statbuf2: mode/ino match; nlink == 2.
 * 18.  Write new content buf2 via newobj6.
 * 19.  Unlink file6.
 * 20.  Open file2 and verify content matches buf2.
 * 21.  Read content via file2, verify it matches buf2, and st_nlink == 1 (last surviving link).
 * 22.  Link file2 into root by passing parent=NULL, open/read/verify content, and st_nlink == 2.
 * 23.  Unlink file2.
 * 24.  Open an existing hardlink with dfs_open_stat() and check stat info for correctness.
 * 25.  Create a new regular file with dfs_open_stat() and verify st_nlink == 1.
 */
static void
dfs_test_link_remove(void **state)
{
	test_arg_t *arg = *state;
	dfs_obj_t  *dir1, *dir2, *dir4;
	dfs_obj_t  *file1_obj, *file2_obj;
	dfs_obj_t  *source_dir_obj, *source_symlink_obj;
	dfs_obj_t  *existing_file_obj, *existing_dir_obj, *existing_sym_obj;
	dfs_obj_t  *deleted_src_obj;
	dfs_obj_t  *same_dir_link_obj;
	dfs_obj_t  *root_link_obj;
	dfs_obj_t  *open_stat_file_obj, *open_stat_obj;
	dfs_obj_t  *newobj3, *newobj4, *newobj5, *newobj6;
	d_sg_list_t sgl;
	d_iov_t     iov;
	char        buf1[64];
	char        buf2[64];
	char        rbuf[64];
	const char *xnames[3] = {"hl_x1", "hl_x2", "hl_x3"};
	const char *xvals[3]  = {"v1", "v2", "v3"};
	struct stat statbuf1, statbuf2, statbuf3, statbuf4, statbuf5, statbuf6;
	struct stat statbuf_same_dir;
	struct stat statbuf_open_stat;
	daos_obj_id_t oid1, oidx;

	daos_size_t read_size;
	int         rc;

	if (arg->myrank != 0)
		return;

	/** Create directories dir1, dir2, dir4 */
	rc = dfs_open(dfs_mt, NULL, "hl_dir1", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir1);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "hl_dir2", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir2);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "hl_dir4", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir4);
	assert_int_equal(rc, 0);

	/**
	 * Step 1: Create file1 in dir1 and write buf1.
	 */
	print_message("Step 1: Create file1 in dir1 and write content\n");
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &file1_obj);
	assert_int_equal(rc, 0);
	dts_buf_render(buf1, sizeof(buf1));
	d_iov_set(&iov, buf1, sizeof(buf1));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_write(dfs_mt, file1_obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(file1_obj, &oid1);
	assert_int_equal(rc, 0);
	print_message("Step 1a: Add 3 xattrs to dir1/file1\n");
	rc = dfs_setxattr(dfs_mt, file1_obj, xnames[0], xvals[0], strlen(xvals[0]) + 1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, file1_obj, xnames[1], xvals[1], strlen(xvals[1]) + 1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, file1_obj, xnames[2], xvals[2], strlen(xvals[2]) + 1, 0);
	assert_int_equal(rc, 0);

	print_message("Step 2: Stat file1 into statbuf1\n");
	rc = dfs_stat(dfs_mt, dir1, "file1", &statbuf1);
	assert_int_equal(rc, 0);
	assert_true(S_ISREG(statbuf1.st_mode));

	/**
	 * Step 2: Negative tests for dfs_link around destination/source/parent validation.
	 */
	print_message("Step 2: Verify linking into existing file/dir/symlink returns EEXIST\n");
	print_message("Step 2.1: existing file target -> EEXIST\n");
	rc = dfs_open(dfs_mt, dir2, "existing_file", S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &existing_file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(existing_file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, file1_obj, dir2, "existing_file", NULL, NULL);
	assert_int_equal(rc, EEXIST);

	print_message("Step 2.2: existing directory target -> EEXIST\n");
	rc = dfs_open(dfs_mt, dir2, "existing_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &existing_dir_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(existing_dir_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, file1_obj, dir2, "existing_dir", NULL, NULL);
	assert_int_equal(rc, EEXIST);

	print_message("Step 2.3: existing symlink target -> EEXIST\n");
	rc = dfs_open(dfs_mt, dir2, "existing_symlink", S_IFLNK | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, "file1", &existing_sym_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(existing_sym_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, file1_obj, dir2, "existing_symlink", NULL, NULL);
	assert_int_equal(rc, EEXIST);

	print_message("Step 2.4: source file object points to deleted entry -> ENOENT\n");
	rc = dfs_open(dfs_mt, dir1, "deleted_src", S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &deleted_src_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "deleted_src", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, deleted_src_obj, dir2, "deleted_src_link", NULL, NULL);
	assert_int_equal(rc, ENOENT);
	rc = dfs_release(deleted_src_obj);
	assert_int_equal(rc, 0);

	print_message("Step 2.5: parent object is not a directory -> ENOTDIR\n");
	rc = dfs_link(dfs_mt, file1_obj, file1_obj, "bad_parent_not_dir", NULL, NULL);
	assert_int_equal(rc, ENOTDIR);

	print_message("Step 2.6: name is NULL -> EINVAL\n");
	rc = dfs_link(dfs_mt, file1_obj, dir2, NULL, NULL, NULL);
	assert_int_equal(rc, EINVAL);

	print_message("Step 2.7: source file object is NULL -> EINVAL\n");
	rc = dfs_link(dfs_mt, NULL, dir2, "null_file_obj", NULL, NULL);
	assert_int_equal(rc, EINVAL);

	print_message("Step 2.8: source object is a directory -> EPERM\n");
	rc = dfs_open(dfs_mt, dir1, "source_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &source_dir_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, source_dir_obj, dir2, "source_dir_link", NULL, NULL);
	assert_int_equal(rc, EPERM);
	rc = dfs_release(source_dir_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "source_dir", true, NULL);
	assert_int_equal(rc, 0);

	print_message("Step 2.9: source object is a symlink -> EPERM\n");
	rc = dfs_open(dfs_mt, dir1, "source_symlink", S_IFLNK | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, "file1", &source_symlink_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, source_symlink_obj, dir2, "source_symlink_link", NULL, NULL);
	assert_int_equal(rc, EPERM);
	rc = dfs_release(source_symlink_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "source_symlink", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 3: Create a hardlink in the same directory, verify nlink/content, then unlink it.
	 */
	print_message("Step 3: Link file1 -> dir1/file1_same_dir and verify nlink/content\n");
	same_dir_link_obj = NULL;
	memset(&statbuf_same_dir, 0, sizeof(statbuf_same_dir));
	/** sleep so the clock advances and the link's ctime is strictly newer than statbuf1 */
	usleep(10000);
	rc = dfs_link(dfs_mt, file1_obj, dir1, "file1_same_dir", &same_dir_link_obj,
		      &statbuf_same_dir);
	assert_int_equal(rc, 0);
	assert_non_null(same_dir_link_obj);
	assert_int_equal(statbuf1.st_mode, statbuf_same_dir.st_mode);
	rc = dfs_obj2id(same_dir_link_obj, &oidx);
	assert_int_equal(rc, 0);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal(statbuf1.st_size, statbuf_same_dir.st_size);
	assert_int_equal((int)statbuf_same_dir.st_nlink, 2);
	assert_true(
	    (statbuf_same_dir.st_ctim.tv_sec * 1000000000LL + statbuf_same_dir.st_ctim.tv_nsec) >
	    (statbuf1.st_ctim.tv_sec * 1000000000LL + statbuf1.st_ctim.tv_nsec));

	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, same_dir_link_obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf1));
	assert_memory_equal(buf1, rbuf, sizeof(buf1));

	print_message(
	    "Step 3a: Conditionally fetch xattr akeys for dkey=file1 and verify deletion\n");
	{
		char xakey[64];
		int  i;

		for (i = 0; i < 3; i++) {
			snprintf(xakey, sizeof(xakey), "x:%s", xnames[i]);
			assert_false(test_akey_present(dir1, "file1", xakey));
		}
	}

	rc = dfs_release(same_dir_link_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file1_same_dir", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 4: Create link dir2/file2 from file1; new_obj=NULL, statbuf2 passed.
	 * After this call: link_cnt = 2 (file1 + file2).
	 * sleep so the clock advances and the link's ctime is strictly newer.
	 */
	usleep(10000);
	print_message("Step 4: Link file1 -> dir2/file2 (new_obj=NULL)\n");
	memset(&statbuf2, 0, sizeof(statbuf2));
	rc = dfs_link(dfs_mt, file1_obj, dir2, "file2", NULL, &statbuf2);
	assert_int_equal(rc, 0);

	/**
	 * Step 5: Compare statbuf2 vs statbuf1: mode, ino and size must match;
	 * statbuf2.st_nlink must be 2.
	 */
	print_message("Step 5: Verify statbuf2 vs statbuf1 (nlink=2)\n");
	assert_int_equal(statbuf1.st_mode, statbuf2.st_mode);
	rh_get_oid(dir2, "file2", &oidx);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal(statbuf1.st_size, statbuf2.st_size);
	assert_int_equal((int)statbuf2.st_nlink, 2);
	assert_true(
	    (statbuf2.st_ctim.tv_sec * 1000000000LL + statbuf2.st_ctim.tv_nsec) >
	    (statbuf_same_dir.st_ctim.tv_sec * 1000000000LL + statbuf_same_dir.st_ctim.tv_nsec));

	/**
	 * Step 6: Create link dir2/file3 from file1; newobj3 and statbuf3 passed.
	 * After this call: link_cnt = 3 (file1, file2, file3).
	 */
	usleep(10000);
	print_message("Step 6: Link file1 -> dir2/file3\n");
	newobj3 = NULL;
	memset(&statbuf3, 0, sizeof(statbuf3));
	rc = dfs_link(dfs_mt, file1_obj, dir2, "file3", &newobj3, &statbuf3);
	assert_int_equal(rc, 0);
	assert_non_null(newobj3);

	/**
	 * Step 7: Compare statbuf3 vs statbuf1: mode, ino and size must match;
	 * statbuf3.st_nlink must be 3.
	 */
	print_message("Step 7: Verify statbuf3 vs statbuf1 (nlink=3)\n");
	assert_int_equal(statbuf1.st_mode, statbuf3.st_mode);
	rc = dfs_obj2id(newobj3, &oidx);
	assert_int_equal(rc, 0);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal(statbuf1.st_size, statbuf3.st_size);
	assert_int_equal((int)statbuf3.st_nlink, 3);
	assert_true((statbuf3.st_ctim.tv_sec * 1000000000LL + statbuf3.st_ctim.tv_nsec) >
		    (statbuf2.st_ctim.tv_sec * 1000000000LL + statbuf2.st_ctim.tv_nsec));

	/**
	 * Step 8: Read via newobj3; content must match buf1.
	 */
	print_message("Step 8: Read via newobj3, verify content == buf1\n");
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, newobj3, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf1));
	assert_memory_equal(buf1, rbuf, sizeof(buf1));

	/**
	 * Step 9: Open file2 and use it as the source for linking dir4/file4.
	 * newobj4 and statbuf4 are passed.
	 * After this call: link_cnt = 4 (file1, file2, file3, file4).
	 */
	print_message("Step 9: Link dir2/file2 -> dir4/file4\n");
	rc = dfs_open(dfs_mt, dir2, "file2", S_IFREG, O_RDONLY, 0, 0, NULL, &file2_obj);
	assert_int_equal(rc, 0);
	newobj4 = NULL;
	memset(&statbuf4, 0, sizeof(statbuf4));
	rc = dfs_link(dfs_mt, file2_obj, dir4, "file4", &newobj4, &statbuf4);
	assert_int_equal(rc, 0);
	assert_non_null(newobj4);
	rc = dfs_release(file2_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 10: Repeat steps 7-8 for statbuf4/newobj4.
	 * statbuf4 must match statbuf1 with nlink == 4;
	 * content read via newobj4 must equal buf1.
	 */
	print_message("Step 10: Verify statbuf4 vs statbuf1 (nlink=4) and read via newobj4\n");
	assert_int_equal(statbuf1.st_mode, statbuf4.st_mode);
	rc = dfs_obj2id(newobj4, &oidx);
	assert_int_equal(rc, 0);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal(statbuf1.st_size, statbuf4.st_size);
	assert_int_equal((int)statbuf4.st_nlink, 4);

	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, newobj4, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf1));
	assert_memory_equal(buf1, rbuf, sizeof(buf1));

	/**
	 * Step 11: Remove file1.
	 * link_cnt drops to 3 (file2, file3, file4 remain).
	 */
	print_message("Step 11: Remove dir1/file1\n");
	rc = dfs_release(file1_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file1", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 12: Read via newobj3; content must still match buf1.
	 */
	print_message("Step 12: Read via newobj3 after removing file1\n");
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, newobj3, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf1));
	assert_memory_equal(buf1, rbuf, sizeof(buf1));

	/**
	 * Step 13: Link file3 (via newobj3) → dir1/file5; newobj5 and statbuf5 passed.
	 * After this call: link_cnt = 4 (file2, file3, file4, file5).
	 */
	print_message("Step 13: Link dir2/file3 -> dir1/file5\n");
	newobj5 = NULL;
	memset(&statbuf5, 0, sizeof(statbuf5));
	rc = dfs_link(dfs_mt, newobj3, dir1, "file5", &newobj5, &statbuf5);
	assert_int_equal(rc, 0);
	assert_non_null(newobj5);

	/**
	 * Step 14: Compare statbuf5 vs statbuf4: mode and ino must match;
	 * statbuf5.st_nlink must be 4.
	 */
	print_message("Step 14: Verify statbuf5 vs statbuf4 (nlink=4)\n");
	assert_int_equal(statbuf4.st_mode, statbuf5.st_mode);
	rc = dfs_obj2id(newobj5, &oidx);
	assert_int_equal(rc, 0);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal((int)statbuf5.st_nlink, 4);

	/**
	 * Step 15: Unlink file3, file4, and file5.
	 * link_cnt drops to 1 (only file2 remains).
	 */
	print_message("Step 15: Unlink file3, file4, file5\n");
	rc = dfs_release(newobj3);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "file3", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(newobj4);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir4, "file4", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(newobj5);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file5", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 16: Open file2 and link it to dir1/file6; newobj6 and statbuf6 passed.
	 * After this call: link_cnt = 2 (file2 + file6).
	 */
	print_message("Step 16: Link dir2/file2 -> dir1/file6\n");
	rc = dfs_open(dfs_mt, dir2, "file2", S_IFREG, O_RDWR, 0, 0, NULL, &file2_obj);
	assert_int_equal(rc, 0);
	newobj6 = NULL;
	memset(&statbuf6, 0, sizeof(statbuf6));
	rc = dfs_link(dfs_mt, file2_obj, dir1, "file6", &newobj6, &statbuf6);
	assert_int_equal(rc, 0);
	assert_non_null(newobj6);
	rc = dfs_release(file2_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 17: Compare statbuf6 vs statbuf2: mode and ino must match;
	 * statbuf6.st_nlink must be 2.
	 */
	print_message("Step 17: Verify statbuf6 vs statbuf2 (nlink=2)\n");
	assert_int_equal(statbuf2.st_mode, statbuf6.st_mode);
	rc = dfs_obj2id(newobj6, &oidx);
	assert_int_equal(rc, 0);
	assert_int_equal(daos_oid_cmp(oidx, oid1), 0);
	assert_int_equal((int)statbuf6.st_nlink, 2);

	/**
	 * Step 18: Write new content buf2 to the underlying file via newobj6.
	 */
	print_message("Step 18: Write new content buf2 via newobj6\n");
	dts_buf_render(buf2, sizeof(buf2));
	d_iov_set(&iov, buf2, sizeof(buf2));
	rc = dfs_write(dfs_mt, newobj6, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 19: Unlink file6.
	 * link_cnt drops to 1 (only file2 remains).
	 */
	print_message("Step 19: Unlink dir1/file6\n");
	rc = dfs_release(newobj6);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file6", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 20: Open file2.
	 */
	print_message("Step 20: Open dir2/file2\n");
	rc = dfs_open(dfs_mt, dir2, "file2", S_IFREG, O_RDONLY, 0, 0, NULL, &file2_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 21: Content read via file2 must match buf2. file2 is now the last surviving link,
	 * so dfs_ostat() must report st_nlink == 1 (queried from GIT).
	 */
	print_message("Step 21: Verify content == buf2 via file2 and st_nlink == 1\n");
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, file2_obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf2));
	assert_memory_equal(buf2, rbuf, sizeof(buf2));

	memset(&statbuf1, 0, sizeof(statbuf1));
	rc = dfs_ostat(dfs_mt, file2_obj, &statbuf1);
	assert_int_equal(rc, 0);
	assert_int_equal((int)statbuf1.st_nlink, 1);

	/**
	 * Step 22: Link file2 into root by passing parent=NULL and verify content.
	 */
	print_message("Step 22: Link dir2/file2 -> /file2_root_link using parent=NULL\n");
	root_link_obj = NULL;
	rc            = dfs_link(dfs_mt, file2_obj, NULL, "file2_root_link", &root_link_obj, NULL);
	assert_int_equal(rc, 0);
	assert_non_null(root_link_obj);
	rc = dfs_release(root_link_obj);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, NULL, "file2_root_link", S_IFREG, O_RDONLY, 0, 0, NULL,
		      &root_link_obj);
	assert_int_equal(rc, 0);
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, root_link_obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf2));
	assert_memory_equal(buf2, rbuf, sizeof(buf2));

	/** file2 now has two links (file2 + file2_root_link); dfs_ostat() must report st_nlink
	 * == 2. */
	memset(&statbuf1, 0, sizeof(statbuf1));
	rc = dfs_ostat(dfs_mt, root_link_obj, &statbuf1);
	assert_int_equal(rc, 0);
	assert_int_equal((int)statbuf1.st_nlink, 2);

	rc = dfs_release(root_link_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "file2_root_link", 0, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_release(file2_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 23: Unlink file2 — all links now removed.
	 */
	print_message("Step 23: Unlink dir2/file2\n");
	rc = dfs_remove(dfs_mt, dir2, "file2", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 24: Open an existing hardlink with dfs_open_stat(). The returned stat buffer must
	 * contain the metadata from the authoritative GIT entry, including the updated mode and
	 * link count.
	 */
	print_message("Step 24: Open an existing hardlink with dfs_open_stat()\n");
	rc = dfs_open(dfs_mt, dir1, "open_stat_file", S_IFREG | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &open_stat_file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, open_stat_file_obj, dir1, "open_stat_link", NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_chmod(dfs_mt, dir1, "open_stat_file", S_IRUSR);
	assert_int_equal(rc, 0);

	memset(&statbuf_open_stat, 0, sizeof(statbuf_open_stat));
	rc = dfs_open_stat(dfs_mt, dir1, "open_stat_link", S_IFREG, O_RDWR | O_CREAT, 0, 0, NULL,
			   &open_stat_obj, &statbuf_open_stat);
	assert_int_equal(rc, 0);
	assert_int_equal(statbuf_open_stat.st_mode, (mode_t)(S_IFREG | S_IRUSR));
	assert_int_equal((int)statbuf_open_stat.st_nlink, 2);

	rc = dfs_release(open_stat_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "open_stat_link", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(open_stat_file_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "open_stat_file", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 25: Create a new regular file with dfs_open_stat(). A freshly created entry is not
	 * a hardlink, so the returned stat buffer must report st_nlink == 1.
	 */
	print_message("Step 25: Create a regular file with dfs_open_stat()\n");
	memset(&statbuf_open_stat, 0, sizeof(statbuf_open_stat));
	rc = dfs_open_stat(dfs_mt, dir1, "open_stat_create", S_IFREG | S_IWUSR | S_IRUSR,
			   O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &open_stat_obj,
			   &statbuf_open_stat);
	assert_int_equal(rc, 0);
	assert_int_equal((int)statbuf_open_stat.st_nlink, 1);

	rc = dfs_release(open_stat_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "open_stat_create", 0, NULL);
	assert_int_equal(rc, 0);

	/** Cleanup: remove the now-empty directories */
	rc = dfs_remove(dfs_mt, dir2, "existing_file", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "existing_symlink", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "existing_dir", true, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "hl_dir1", true, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir2);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "hl_dir2", true, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir4);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "hl_dir4", true, NULL);
	assert_int_equal(rc, 0);
}

/**
 * Test xattr operations across hardlinks. After a regular file is converted to a
 * hardlink, its xattrs migrate to the GIT object and are keyed by OID, so all
 * links must observe a single shared set of xattrs.
 *
 * Handle usage depends on the mount mode (DFS_USE_DTX): in balanced mode the
 * shared-xattr checks reuse the duplicate handles (simulates remote handle) opened before the
 * conversion, which must be transparently redirected to GIT.
 *
 * Note: the DTX path in dfs_setxattr is covered automatically because the whole
 * suite is re-run with DFS_USE_DTX=1 (see run_dfs_unit_test()).
 *
 * Steps:
 *  1.  Create regular file f and three extra handles (hA write-source, hB, hC).
 *  2.  Set k1=v1, k2=v2 and an empty-value k3 while f is a regular file.
 *  3.  getxattr size-probe (value=NULL) then sized fetch; verify empty k3.
 *  4.  listxattr on the regular file returns {k1,k2,k3}; size-probe (list=NULL).
 *  5.  Convert f to a hardlink via dfs_link (l2_obj returned, nlink=2) and verify
 *      the x: akeys were removed from the parent dentry (migrated to GIT).
 *  6.  get/list via the duplicate handles (stale in balanced mode, reopened in
 *      relaxed mode) and the new l2_obj -> shared data.
 *  7.  set k4 via one link, get via another -> visible (cross-link write).
 *  8.  overwrite k1 via one link, get via another -> last writer wins.
 *  9.  XATTR_CREATE/XATTR_REPLACE flag semantics on a hardlink.
 * 10.  remove k4 via one link, get via another -> ENODATA.
 * 11.  Negative: get a missing xattr on a hardlink -> ENODATA; remove -> ENOENT.
 * 12.  Persistence: release l2_obj, reopen by path, value still present.
 * 13.  Remove all xattrs; listxattr on a hardlink with no entries -> size 0.
 * 14.  After all links are removed (inode destroyed), a get on a surviving handle
 *      returns ENODATA instead of stale data.
 */
static void
dfs_test_xattr_hardlink(void **state)
{
	test_arg_t *arg = *state;
	dfs_obj_t  *dir1;
	dfs_obj_t  *hA, *hB, *hC, *l2_obj, *reopen_obj;
	const char *k1 = "user.k1", *k2 = "user.k2", *k3 = "user.k3", *k4 = "user.k4";
	const char *v1 = "v1", *v2 = "v2", *v4 = "v4", *v1b = "v1_overwritten";
	char        xakey[64];
	char        buf[64];
	char        list[128];
	daos_size_t size;
	struct stat statbuf;
	bool        use_dtx = false;
	int         rc;

	if (arg->myrank != 0)
		return;

	/**
	 * dfs_mt is mounted on a relaxed container, so its balanced (DTX) behavior is driven by the
	 * DFS_USE_DTX environment override. The flag selects how the post-conversion shared-xattr
	 * checks pick their handles (stale duplicates vs handles reopened after the conversion).
	 */
	d_getenv_bool("DFS_USE_DTX", &use_dtx);

	/** Step 1: create directory and a regular file with multiple open handles. */
	rc = dfs_open(dfs_mt, NULL, "xhl_dir1", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir1);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &hA);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hB);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hC);
	assert_int_equal(rc, 0);

	/** Step 2: set two valued xattrs and one empty-value xattr on the regular file. */
	print_message("Step 1-2: set k1, k2 and empty k3 on the regular file\n");
	rc = dfs_setxattr(dfs_mt, hA, k1, v1, strlen(v1) + 1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, hA, k2, v2, strlen(v2) + 1, 0);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, hA, k3, NULL, 0, 0);
	assert_int_equal(rc, 0);

	/** Step 3: getxattr size-probe then sized fetch; verify empty xattr. */
	print_message("Step 3: getxattr size-probe and sized fetch\n");
	size = 0;
	rc   = dfs_getxattr(dfs_mt, hA, k1, NULL, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(v1) + 1);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, hA, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1);
	size = sizeof(buf);
	rc   = dfs_getxattr(dfs_mt, hA, k3, buf, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, 0);

	/** Step 4: list on the regular file returns all three names; size-probe too. */
	print_message("Step 4: listxattr on the regular file\n");
	size = 0;
	rc   = dfs_listxattr(dfs_mt, hA, NULL, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, strlen(k1) + 1 + strlen(k2) + 1 + strlen(k3) + 1);
	size = sizeof(list);
	memset(list, 0, sizeof(list));
	rc = dfs_listxattr(dfs_mt, hA, list, &size);
	assert_int_equal(rc, 0);
	assert_true(xattr_name_in_list(list, size, k1));
	assert_true(xattr_name_in_list(list, size, k2));
	assert_true(xattr_name_in_list(list, size, k3));

	/** Step 5: convert to hardlink and confirm xattrs migrated out of the dentry. */
	print_message("Step 5: convert file1 to a hardlink and verify dentry akeys cleared\n");
	l2_obj = NULL;
	rc     = dfs_link(dfs_mt, hA, dir1, "file1_l2", &l2_obj, &statbuf);
	assert_int_equal(rc, 0);
	assert_non_null(l2_obj);
	assert_int_equal((int)statbuf.st_nlink, 2);
	snprintf(xakey, sizeof(xakey), "x:%s", k1);
	assert_false(test_akey_present(dir1, "file1", xakey));
	snprintf(xakey, sizeof(xakey), "x:%s", k2);
	assert_false(test_akey_present(dir1, "file1", xakey));
	snprintf(xakey, sizeof(xakey), "x:%s", k3);
	assert_false(test_akey_present(dir1, "file1", xakey));

	/**
	 * Handle selection for the shared-xattr checks that follow:
	 *  - Balanced mode (use_dtx): simulate concurrent balanced-mode operation by keeping the
	 *    multiple duplicate handles hA/hB/hC opened to the same file while it was a regular
	 *    file. Once one handle converts the file to a hardlink, the others become stale, which
	 *    mimics a remote client operating on the same file; dfs_{get,list,remove}xattr must
	 *    detect this and transparently redirect these stale handles to GIT.
	 *  - Relaxed mode: stale handles are not supported, so release the duplicates and reopen
	 *    them as valid hardlink handles (opened after the conversion).
	 */
	if (!use_dtx) {
		rc = dfs_release(hA);
		assert_int_equal(rc, 0);
		rc = dfs_release(hB);
		assert_int_equal(rc, 0);
		rc = dfs_release(hC);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hA);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hB);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hC);
		assert_int_equal(rc, 0);
	}

	/** Step 6: stale handles (hB, hC, hA) and the new link see the shared xattrs. */
	print_message("Step 6: get/list via stale handles and the new link\n");
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, hB, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1);
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, l2_obj, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1);
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, hA, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1);
	size = sizeof(list);
	memset(list, 0, sizeof(list));
	rc = dfs_listxattr(dfs_mt, hC, list, &size);
	assert_int_equal(rc, 0);
	assert_true(xattr_name_in_list(list, size, k1));
	assert_true(xattr_name_in_list(list, size, k2));
	assert_true(xattr_name_in_list(list, size, k3));

	/** Step 7: write a new xattr via one link, read it via another. */
	print_message("Step 7: set k4 via l2_obj, get via hA\n");
	rc = dfs_setxattr(dfs_mt, l2_obj, k4, v4, strlen(v4) + 1, 0);
	assert_int_equal(rc, 0);
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, hA, k4, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v4);

	/** Step 8: overwrite an existing xattr via one link, read newest via another. */
	print_message("Step 8: overwrite k1 via hB, get via l2_obj (last writer wins)\n");
	rc = dfs_setxattr(dfs_mt, hB, k1, v1b, strlen(v1b) + 1, 0);
	assert_int_equal(rc, 0);
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, l2_obj, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1b);

	/** Step 9: XATTR_CREATE/XATTR_REPLACE flag semantics on a hardlink. */
	print_message("Step 9: XATTR_CREATE / XATTR_REPLACE semantics on a hardlink\n");
	rc = dfs_setxattr(dfs_mt, l2_obj, k4, v4, strlen(v4) + 1, XATTR_CREATE);
	assert_int_equal(rc, EEXIST);
	rc = dfs_setxattr(dfs_mt, l2_obj, "user.missing", v4, strlen(v4) + 1, XATTR_REPLACE);
	assert_int_equal(rc, ENOENT);
	rc = dfs_setxattr(dfs_mt, l2_obj, k1, v1, strlen(v1) + 1, XATTR_REPLACE);
	assert_int_equal(rc, 0);

	/** Step 10: remove a xattr via one link, confirm it is gone from another. */
	print_message("Step 10: remove k4 via hB, get via hC -> ENODATA\n");
	rc = dfs_removexattr(dfs_mt, hB, k4);
	assert_int_equal(rc, 0);
	size = sizeof(buf);
	rc   = dfs_getxattr(dfs_mt, hC, k4, buf, &size);
	assert_int_equal(rc, ENODATA);

	/** Step 11: missing-xattr negatives on a hardlink. */
	print_message(
	    "Step 11: get a missing xattr -> ENODATA, remove a missing xattr -> ENOENT\n");
	size = sizeof(buf);
	rc   = dfs_getxattr(dfs_mt, l2_obj, "user.none", buf, &size);
	assert_int_equal(rc, ENODATA);
	rc = dfs_removexattr(dfs_mt, l2_obj, "user.none");
	assert_int_equal(rc, ENOENT);

	/** Step 12: persistence across a fresh handle opened by path. */
	print_message("Step 12: reopen by path and verify xattr persists\n");
	rc = dfs_release(l2_obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1_l2", S_IFREG, O_RDWR, 0, 0, NULL, &reopen_obj);
	assert_int_equal(rc, 0);
	size = sizeof(buf);
	memset(buf, 0, sizeof(buf));
	rc = dfs_getxattr(dfs_mt, reopen_obj, k1, buf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(buf, v1);

	/** Step 13: remove all xattrs, then list on a hardlink with no entries. */
	print_message("Step 13: remove all xattrs and verify empty listxattr\n");
	rc = dfs_removexattr(dfs_mt, reopen_obj, k1);
	assert_int_equal(rc, 0);
	rc = dfs_removexattr(dfs_mt, hA, k2);
	assert_int_equal(rc, 0);
	rc = dfs_removexattr(dfs_mt, hB, k3);
	assert_int_equal(rc, 0);
	size = sizeof(list);
	rc   = dfs_listxattr(dfs_mt, reopen_obj, list, &size);
	assert_int_equal(rc, 0);
	assert_int_equal(size, 0);
	rc = dfs_release(reopen_obj);
	assert_int_equal(rc, 0);

	/** Step 14: after all links are removed the inode is gone; get -> ENODATA. */
	print_message("Step 14: handle after full unlink -> ENODATA\n");
	rc = dfs_remove(dfs_mt, dir1, "file1_l2", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file1", 0, NULL);
	assert_int_equal(rc, 0);
	size = sizeof(buf);
	rc   = dfs_getxattr(dfs_mt, hB, "user.none", buf, &size);
	assert_int_equal(rc, ENODATA);

	/** Cleanup */
	rc = dfs_release(hA);
	assert_int_equal(rc, 0);
	rc = dfs_release(hB);
	assert_int_equal(rc, 0);
	rc = dfs_release(hC);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "xhl_dir1", true, NULL);
	assert_int_equal(rc, 0);
}

/**
 * Test attribute set/get across hardlinks. After a regular file is converted to a hardlink, its
 * inode metadata lives in the GIT object keyed by OID. Attributes set through dfs_osetattr on one
 * link must be observable through every link and via all three stat APIs (dfs_ostat, dfs_stat, and
 * dfs_ostatx). Writing via one link and reading via another also proves the update landed in GIT
 * rather than a stale directory entry.
 *
 * In balanced mode (DFS_USE_DTX) the handles opened before the conversion are kept, exercising the
 * transparent redirect of stale handles to GIT; in relaxed mode they are reopened after the
 * conversion.
 *
 * Steps:
 *  1. Create a directory and a regular file with two handles (hA, hB) and convert it to a hardlink.
 *  2. dfs_osetattr mode/uid/gid via one link; verify the returned buffer.
 *  3. Verify via dfs_ostat on the other link.
 *  4. Verify via dfs_stat on both link names.
 *  5. Verify via dfs_ostatx (async).
 *  6. dfs_osetattr size; verify via dfs_ostat, dfs_stat and dfs_ostatx.
 *  7. dfs_osetattr mtime; verify via dfs_ostat and confirm the mode set in step 2 is intact (the
 *     internal hardlink bit was preserved on the mode write).
 *  8. dfs_chmod by one link name; verify via dfs_ostat and dfs_stat on the other link.
 *  9. dfs_chown with uid/gid == -1; verify the hardlink is unchanged and a missing file returns
 *     ENOENT.
 * 10. dfs_chown by the other link name; verify via dfs_ostat and dfs_stat.
 * 11. dfs_chown via file1; verify dfs_lookup_rel on file1_l2 returns updated uid/gid/mode/nlink.
 * 12. dfs_chmod via file1_l2; verify dfs_lookup on /shl_dir1/file1 returns updated mode/nlink.
 * 13. Follow a symlink to the hardlink for dfs_chown and dfs_chmod; verify the target is updated.
 * 14. dfs_access cross-link: chmod to read-only via file1, verify W_OK fails on file1_l2.
 * 15. Add a third link; verify dfs_lookup_rel and dfs_lookup both report st_nlink == 3.
 * 16. Test to validate task reinit called in dfs_ostatx callback.
 */
static void
dfs_test_setattr_hardlink(void **state)
{
	test_arg_t  *arg = *state;
	dfs_obj_t   *dir1;
	dfs_obj_t   *hA, *hB, *l2_obj;
	dfs_obj_t   *tmp_obj, *l3_obj;
	mode_t       mode;
	struct stat  stbuf;
	daos_event_t ev, *evp;
	bool         use_dtx = false;
	int          rc;

	if (arg->myrank != 0)
		return;

	d_getenv_bool("DFS_USE_DTX", &use_dtx);

	/** Step 1: create a directory and a regular file with two open handles. */
	rc = dfs_open(dfs_mt, NULL, "shl_dir1", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir1);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &hA);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hB);
	assert_int_equal(rc, 0);

	/** convert file1 to a hardlink; l2_obj is the second link. */
	print_message("Step 1: convert file1 to a hardlink\n");
	l2_obj = NULL;
	rc     = dfs_link(dfs_mt, hA, dir1, "file1_l2", &l2_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_non_null(l2_obj);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** relaxed mode: reopen the pre-conversion handles as valid hardlink handles. */
	if (!use_dtx) {
		rc = dfs_release(hA);
		assert_int_equal(rc, 0);
		rc = dfs_release(hB);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hA);
		assert_int_equal(rc, 0);
		rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG, O_RDWR, 0, 0, NULL, &hB);
		assert_int_equal(rc, 0);
	}

	/** Step 2: set mode/uid/gid via dfs_osetattr on one link. */
	print_message("Step 2: dfs_osetattr mode/uid/gid on the hardlink\n");
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mode = S_IFREG | S_IRWXU;
	stbuf.st_uid  = 3;
	stbuf.st_gid  = 4;
	rc            = dfs_osetattr(dfs_mt, l2_obj, &stbuf,
				     DFS_SET_ATTR_MODE | DFS_SET_ATTR_UID | DFS_SET_ATTR_GID);
	assert_int_equal(rc, 0);
	/** the returned buffer carries the external mode (internal hardlink bit stripped). */
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 3: verify via dfs_ostat on the *other* link (reads from GIT). */
	print_message("Step 3: verify via dfs_ostat on the other link\n");
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, hB, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 4: verify via dfs_stat on both link names. */
	print_message("Step 4: verify via dfs_stat on both link names\n");
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal((int)stbuf.st_nlink, 2);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1_l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 5: verify via dfs_ostatx (async). */
	print_message("Step 5: verify via dfs_ostatx\n");
	memset(&stbuf, 0, sizeof(stbuf));
	rc = daos_event_init(&ev, arg->eq, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, l2_obj, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 6: set size via dfs_osetattr; verify via dfs_ostat, dfs_stat and dfs_ostatx. */
	print_message("Step 6: dfs_osetattr size, verify via ostat/stat/ostatx\n");
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_size = 4096;
	rc            = dfs_osetattr(dfs_mt, hA, &stbuf, DFS_SET_ATTR_SIZE);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, l2_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = daos_event_init(&ev, arg->eq, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, hB, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);

	/** Step 7: set mtime via dfs_osetattr; verify via dfs_ostat and that the mode is intact. */
	print_message("Step 7: dfs_osetattr mtime, verify via dfs_ostat\n");
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec  = 1000000;
	stbuf.st_mtim.tv_nsec = 500;
	rc                    = dfs_osetattr(dfs_mt, l2_obj, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, hA, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mtim.tv_sec, 1000000);
	assert_int_equal(stbuf.st_mtim.tv_nsec, 500);
	/** mode from step 2 still intact -> the internal hardlink bit was preserved on the write.
	 */
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 8: dfs_chmod by one link name; verify via dfs_ostat and dfs_stat on the other link.
	 */
	print_message("Step 8: dfs_chmod on the hardlink, verify via ostat/stat\n");
	rc = dfs_chmod(dfs_mt, dir1, "file1", S_IRUSR | S_IWUSR);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, l2_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRUSR | S_IWUSR));
	assert_int_equal((int)stbuf.st_nlink, 2);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1_l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRUSR | S_IWUSR));
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** Step 9: dfs_chown with no owner changes; verify the hardlink is unchanged. */
	print_message("Step 9: dfs_chown with uid/gid -1 on the hardlink\n");
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	mode = stbuf.st_mode;
	rc   = dfs_chown(dfs_mt, dir1, "file1", -1, -1, 0);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 3);
	assert_int_equal(stbuf.st_gid, 4);
	assert_int_equal(stbuf.st_mode, mode);
	rc = dfs_chown(dfs_mt, dir1, "missing_file", -1, -1, 0);
	assert_int_equal(rc, ENOENT);

	/** Step 10: dfs_chown by the other link name; verify via dfs_ostat and dfs_stat. */
	print_message("Step 10: dfs_chown on the hardlink, verify via ostat/stat\n");
	rc = dfs_chown(dfs_mt, dir1, "file1_l2", 7, 8, 0);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, hA, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 7);
	assert_int_equal(stbuf.st_gid, 8);
	assert_int_equal((int)stbuf.st_nlink, 2);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 7);
	assert_int_equal(stbuf.st_gid, 8);
	/** mode from step 8 still intact after chown (only owner changed). */
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRUSR | S_IWUSR));
	assert_int_equal((int)stbuf.st_nlink, 2);

	/**
	 * Step 11: Change uid/gid via dfs_chown on file1, then verify dfs_lookup_rel on file1_l2
	 * returns the updated attributes (exercises lookup_rel_int reading from GIT).
	 */
	print_message("Step 11: dfs_chown via file1, verify dfs_lookup_rel on file1_l2\n");
	rc = dfs_chown(dfs_mt, dir1, "file1", 10, 11, 0);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup_rel(dfs_mt, dir1, "file1_l2", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 10);
	assert_int_equal(stbuf.st_gid, 11);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRUSR | S_IWUSR));
	assert_int_equal(mode, (mode_t)(S_IFREG | S_IRUSR | S_IWUSR));
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 12: Change mode via dfs_chmod on file1_l2, then verify dfs_lookup on /shl_dir1/file1
	 * returns the updated mode (exercises lookup_rel_path reading from GIT).
	 */
	print_message("Step 12: dfs_chmod via file1_l2, verify dfs_lookup on /shl_dir1/file1\n");
	rc = dfs_chmod(dfs_mt, dir1, "file1_l2", S_IRWXU);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup(dfs_mt, "/shl_dir1/file1", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal(mode, (mode_t)(S_IFREG | S_IRWXU));
	/** uid/gid from step 10 still intact. */
	assert_int_equal(stbuf.st_uid, 10);
	assert_int_equal(stbuf.st_gid, 11);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);
	/** also verify dfs_lookup on the other path */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup(dfs_mt, "/shl_dir1/file1_l2", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal(mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/** Step 13: follow a symlink to a hardlink for chown and chmod. */
	print_message("Step 13: follow symlink to hardlink for chown and chmod\n");
	rc = dfs_open(dfs_mt, dir1, "file1_sym", S_IFLNK | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, "file1", &tmp_obj);
	assert_int_equal(rc, 0);
	rc = dfs_chown(dfs_mt, dir1, "file1_sym", 20, 21, 0);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 20);
	assert_int_equal(stbuf.st_gid, 21);
	rc = dfs_chmod(dfs_mt, dir1, "file1_sym", S_IRUSR | S_IWUSR | S_IXUSR);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file1_sym", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Step 14: dfs_access cross-link permission verification. First restore ownership to the
	 * running process. Then chmod file1 to read-only and verify W_OK fails on file1_l2.
	 */
	print_message("Step 14: dfs_access cross-link permission check\n");
	rc = dfs_chown(dfs_mt, dir1, "file1", getuid(), getgid(), 0);
	assert_int_equal(rc, 0);
	rc = dfs_access(dfs_mt, dir1, "file1", F_OK);
	assert_int_equal(rc, 0);
	rc = dfs_access(dfs_mt, dir1, "file1_l2", F_OK);
	assert_int_equal(rc, 0);
	/** current mode from step 11 is S_IRWXU; R_OK | W_OK must succeed. */
	rc = dfs_access(dfs_mt, dir1, "file1", R_OK | W_OK);
	assert_int_equal(rc, 0);
	rc = dfs_access(dfs_mt, dir1, "file1_l2", R_OK | W_OK);
	assert_int_equal(rc, 0);
	/** chmod file1 to read-only via one link name. */
	rc = dfs_chmod(dfs_mt, dir1, "file1", S_IRUSR);
	assert_int_equal(rc, 0);
	/** W_OK must now fail on the *other* link (permission fetched from GIT). */
	rc = dfs_access(dfs_mt, dir1, "file1_l2", W_OK);
	assert_int_equal(rc, EACCES);
	/** R_OK must still succeed on the other link. */
	rc = dfs_access(dfs_mt, dir1, "file1_l2", R_OK);
	assert_int_equal(rc, 0);
	/** same checks on the link whose name was used for chmod. */
	rc = dfs_access(dfs_mt, dir1, "file1", W_OK);
	assert_int_equal(rc, EACCES);
	rc = dfs_access(dfs_mt, dir1, "file1", R_OK);
	assert_int_equal(rc, 0);
	/** restore read-write for cleanup. */
	rc = dfs_chmod(dfs_mt, dir1, "file1_l2", S_IRUSR | S_IWUSR);
	assert_int_equal(rc, 0);

	/**
	 * Step 15: Add a third link, verify dfs_lookup_rel and dfs_lookup both report st_nlink
	 * == 3. Then remove the third link and verify nlink drops back to 2.
	 */
	print_message("Step 15: add third link, verify nlink via lookup_rel and lookup\n");
	l3_obj = NULL;
	rc     = dfs_link(dfs_mt, hA, dir1, "file1_l3", &l3_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_non_null(l3_obj);
	assert_int_equal((int)stbuf.st_nlink, 3);

	/** dfs_lookup_rel on file1_l2 must report nlink == 3. */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup_rel(dfs_mt, dir1, "file1_l2", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 3);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/** dfs_lookup on /shl_dir1/file1 must report nlink == 3. */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup(dfs_mt, "/shl_dir1/file1", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 3);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/** remove the third link and verify nlink drops back to 2. */
	rc = dfs_release(l3_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file1_l3", 0, NULL);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_lookup_rel(dfs_mt, dir1, "file1", O_RDWR, &tmp_obj, &mode, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/**
	 * Step 16 test: async dfs_ostatx reinit path. Open a new file, convert it to a
	 * hardlink, update metadata via the hardlink handle, then call async dfs_ostatx on the
	 * stale pre-conversion handle. The parent dentry carries the hardlink bit while the
	 * stale handle does not, triggering the reinit path in ostatx_cb() to re-fetch from GIT
	 * asynchronously.
	 */
	print_message("Step 16: async dfs_ostatx reinit on stale handle\n");
	rc = dfs_open(dfs_mt, dir1, "file2", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &tmp_obj);
	assert_int_equal(rc, 0);
	l3_obj = NULL;
	rc     = dfs_link(dfs_mt, tmp_obj, dir1, "file2_l2", &l3_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_non_null(l3_obj);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** update metadata via the hardlink handle */
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_uid = 50;
	stbuf.st_gid = 60;
	rc           = dfs_osetattr(dfs_mt, l3_obj, &stbuf, DFS_SET_ATTR_UID | DFS_SET_ATTR_GID);
	assert_int_equal(rc, 0);

	/** async dfs_ostatx on the stale handle triggers reinit */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = daos_event_init(&ev, arg->eq, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, tmp_obj, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 50);
	assert_int_equal(stbuf.st_gid, 60);
	assert_int_equal((int)stbuf.st_nlink, 2);

	rc = dfs_release(l3_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file2_l2", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir1, "file2", 0, NULL);
	assert_int_equal(rc, 0);

	/** Cleanup */
	rc = dfs_release(l2_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(hA);
	assert_int_equal(rc, 0);
	rc = dfs_release(hB);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "shl_dir1", true, NULL);
	assert_int_equal(rc, 0);
}

/** Write @len bytes of @buf into a new regular file @dir/@name. */
static void
rh_write_file(dfs_obj_t *dir, const char *name, const char *buf, size_t len)
{
	dfs_obj_t  *obj;
	d_sg_list_t sgl;
	d_iov_t     iov;
	int         rc;

	rc = dfs_open(dfs_mt, dir, name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &obj);
	assert_int_equal(rc, 0);
	d_iov_set(&iov, (void *)buf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_write(dfs_mt, obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

/** Open @dir/@name and verify its first @len bytes match @expected. */
static void
rh_verify_content(dfs_obj_t *dir, const char *name, const char *expected, size_t len)
{
	dfs_obj_t  *obj;
	d_sg_list_t sgl;
	d_iov_t     iov;
	char        rbuf[128];
	daos_size_t read_size;
	int         rc;

	assert_true(len <= sizeof(rbuf));
	rc = dfs_open(dfs_mt, dir, name, S_IFREG | S_IWUSR | S_IRUSR, O_RDONLY, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_read(dfs_mt, obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)len);
	assert_memory_equal(expected, rbuf, len);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

/**
 * Return the DAOS object ID (the inode identity) of the entry @dir/@name. dfs_stat() does not
 * populate st_ino, so tests compare OIDs obtained here to check that two names refer to the same
 * inode. dfs_lookup_rel() does not follow symlinks, so the returned OID is that of the entry
 * itself.
 */
static void
rh_get_oid(dfs_obj_t *dir, const char *name, daos_obj_id_t *oid)
{
	dfs_obj_t *obj;
	int        rc;

	rc = dfs_lookup_rel(dfs_mt, dir, name, O_RDONLY, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_obj2id(obj, oid);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

/**
 * Create a regular file @dir/@name with content @buf, then link it to @link_dir/@link_name so
 * both names become hardlinks to the same inode (link_cnt == 2, tracked in GIT). @dir and
 * @link_dir may be different directories to exercise the cross-parent path.
 */
static void
rh_make_hardlink_pair_x(dfs_obj_t *dir, const char *name, dfs_obj_t *link_dir,
			const char *link_name, const char *buf, size_t len)
{
	dfs_obj_t  *obj, *link_obj = NULL;
	d_sg_list_t sgl;
	d_iov_t     iov;
	struct stat stbuf;
	int         rc;

	rc = dfs_open(dfs_mt, dir, name, S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &obj);
	assert_int_equal(rc, 0);
	d_iov_set(&iov, (void *)buf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_write(dfs_mt, obj, &sgl, 0, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_link(dfs_mt, obj, link_dir, link_name, &link_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);

	rc = dfs_release(link_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

/**
 * Create a regular file @dir/@name with content @buf, then link it to @dir/@link_name so
 * both names become hardlinks to the same inode (link_cnt == 2, tracked in GIT).
 */
static void
rh_make_hardlink_pair(dfs_obj_t *dir, const char *name, const char *link_name, const char *buf,
		      size_t len)
{
	rh_make_hardlink_pair_x(dir, name, dir, link_name, buf, len);
}

/**
 * Test dfs_move / rename behavior with hardlinks across two different parent directories.
 * Covers:
 *  1. Hardlink renamed, destination does not exist.
 *  2. Regular file renamed over an existing hardlink destination.
 *  3. Hardlink renamed over an existing regular file destination.
 *  4. Hardlink renamed over an existing hardlink destination (different inodes).
 *  5. Hardlink renamed over an existing hardlink destination that is the same inode (no-op).
 */
static void
dfs_test_rename_hardlink(void **state)
{
	test_arg_t   *arg = *state;
	dfs_obj_t    *dir;
	dfs_obj_t    *dir2;
	dfs_obj_t    *obj;
	struct stat   stbuf, stbuf2;
	daos_obj_id_t oid_src, oid_dst;
	char          bufA[64], bufB[64];
	char          xval[16];
	daos_size_t   xsize;
	int           rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, "rh_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "rh_dir2", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir2);
	assert_int_equal(rc, 0);

	/**
	 * Case 1: hardlink renamed to another directory, destination does not exist.
	 * After the move the source name is gone, the destination resolves to the same inode
	 * (link_cnt unchanged at 2), content and GIT-resident xattrs are preserved, and the
	 * move refreshes the times stored in GIT.
	 */
	print_message("Case 1: hardlink renamed to another dir, destination does not exist\n");
	dts_buf_render(bufA, sizeof(bufA));
	rh_make_hardlink_pair(dir, "c1_src", "c1_keep", bufA, sizeof(bufA));
	/** set an xattr; for a hardlink it is stored in GIT keyed by OID. */
	rc = dfs_open(dfs_mt, dir, "c1_src", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, obj, "user.k", "v", 2, 0);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "c1_src", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "c1_src", &oid_src);

	/** sleep so the clock advances and post-move times are strictly newer. */
	usleep(10000);
	rc = dfs_move(dfs_mt, dir, "c1_src", dir2, "c1_dst", NULL);
	assert_int_equal(rc, 0);

	/** source name is gone. */
	rc = dfs_stat(dfs_mt, dir, "c1_src", &stbuf2);
	assert_int_equal(rc, ENOENT);

	/** destination resolves to the same inode, link_cnt still 2, content preserved. */
	rc = dfs_stat(dfs_mt, dir2, "c1_dst", &stbuf2);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "c1_dst", &oid_dst);
	assert_int_equal(daos_oid_cmp(oid_dst, oid_src), 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);
	rh_verify_content(dir2, "c1_dst", bufA, sizeof(bufA));

	/** move refreshed the ctime stored in GIT. */
	assert_true((stbuf2.st_ctim.tv_sec * 1000000000LL + stbuf2.st_ctim.tv_nsec) >
		    (stbuf.st_ctim.tv_sec * 1000000000LL + stbuf.st_ctim.tv_nsec));

	/** xattr survived the move (still in GIT under the unchanged OID). */
	rc =
	    dfs_open(dfs_mt, dir2, "c1_dst", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	memset(xval, 0, sizeof(xval));
	xsize = sizeof(xval);
	rc    = dfs_getxattr(dfs_mt, obj, "user.k", xval, &xsize);
	assert_int_equal(rc, 0);
	assert_int_equal((int)xsize, 2);
	assert_memory_equal(xval, "v", 2);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** the other link still reports link_cnt 2. */
	rc = dfs_stat(dfs_mt, dir, "c1_keep", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);

	rc = dfs_remove(dfs_mt, dir2, "c1_dst", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "c1_keep", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 2: regular file renamed over an existing hardlink destination in another dir.
	 * The clobbered destination is a hardlink, so its inode's link_cnt drops from 2 to 1;
	 * the destination name now holds the (regular) source file's content.
	 */
	print_message("Case 2: regular file renamed over an existing hardlink destination\n");
	dts_buf_render(bufA, sizeof(bufA));
	dts_buf_render(bufB, sizeof(bufB));
	rh_write_file(dir, "c2_src", bufA, sizeof(bufA));
	rh_make_hardlink_pair(dir2, "c2_hl", "c2_dst", bufB, sizeof(bufB));

	rc = dfs_move(dfs_mt, dir, "c2_src", dir2, "c2_dst", NULL);
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "c2_src", &stbuf2);
	assert_int_equal(rc, ENOENT);

	/** destination now holds the source (regular) file: link_cnt 1, source content. */
	rc = dfs_stat(dfs_mt, dir2, "c2_dst", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 1);
	rh_verify_content(dir2, "c2_dst", bufA, sizeof(bufA));

	/** the surviving link of the clobbered inode drops to link_cnt 1. */
	rc = dfs_stat(dfs_mt, dir2, "c2_hl", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 1);
	rh_verify_content(dir2, "c2_hl", bufB, sizeof(bufB));

	rc = dfs_remove(dfs_mt, dir2, "c2_dst", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "c2_hl", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 3: hardlink renamed over an existing regular file destination in another dir.
	 * The clobbered regular file is removed; the destination name now resolves to the
	 * hardlink inode (link_cnt stays 2 across the two surviving links).
	 */
	print_message("Case 3: hardlink renamed over an existing regular file destination\n");
	dts_buf_render(bufA, sizeof(bufA));
	dts_buf_render(bufB, sizeof(bufB));
	rh_make_hardlink_pair(dir, "c3_src", "c3_keep", bufA, sizeof(bufA));
	rh_write_file(dir2, "c3_dst", bufB, sizeof(bufB));

	rh_get_oid(dir, "c3_keep", &oid_src);

	rc = dfs_move(dfs_mt, dir, "c3_src", dir2, "c3_dst", NULL);
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "c3_src", &stbuf2);
	assert_int_equal(rc, ENOENT);

	/** destination now resolves to the hardlink inode; link_cnt stays 2. */
	rc = dfs_stat(dfs_mt, dir2, "c3_dst", &stbuf2);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "c3_dst", &oid_dst);
	assert_int_equal(daos_oid_cmp(oid_dst, oid_src), 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);
	rh_verify_content(dir2, "c3_dst", bufA, sizeof(bufA));

	rc = dfs_stat(dfs_mt, dir, "c3_keep", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);

	rc = dfs_remove(dfs_mt, dir2, "c3_dst", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "c3_keep", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 4: hardlink renamed over an existing hardlink destination (different inodes)
	 * in another dir. The source inode gains the destination name (its two links:
	 * source-keep + dst), while the clobbered destination inode's link_cnt drops from 2 to 1.
	 */
	print_message("Case 4: hardlink renamed over a different-inode hardlink destination\n");
	dts_buf_render(bufA, sizeof(bufA));
	dts_buf_render(bufB, sizeof(bufB));
	rh_make_hardlink_pair(dir, "c4_src", "c4_keep", bufA, sizeof(bufA));
	rh_make_hardlink_pair(dir2, "c4_dhl", "c4_dst", bufB, sizeof(bufB));

	rh_get_oid(dir, "c4_keep", &oid_src);

	rc = dfs_move(dfs_mt, dir, "c4_src", dir2, "c4_dst", NULL);
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "c4_src", &stbuf2);
	assert_int_equal(rc, ENOENT);

	/** destination now points at the source inode; link_cnt stays 2. */
	rc = dfs_stat(dfs_mt, dir2, "c4_dst", &stbuf2);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "c4_dst", &oid_dst);
	assert_int_equal(daos_oid_cmp(oid_dst, oid_src), 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);
	rh_verify_content(dir2, "c4_dst", bufA, sizeof(bufA));

	/** source-side surviving link is unchanged at link_cnt 2. */
	rc = dfs_stat(dfs_mt, dir, "c4_keep", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);

	/** clobbered destination inode's surviving link drops to link_cnt 1. */
	rc = dfs_stat(dfs_mt, dir2, "c4_dhl", &stbuf2);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf2.st_nlink, 1);
	rh_verify_content(dir2, "c4_dhl", bufB, sizeof(bufB));

	rc = dfs_remove(dfs_mt, dir2, "c4_dst", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "c4_keep", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "c4_dhl", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 5: hardlink renamed over an existing hardlink destination that is the same inode,
	 * with the two links living in different directories.
	 * POSIX: renaming a link onto another link of the same file is a no-op; both names
	 * survive with link_cnt unchanged.
	 */
	print_message("Case 5: hardlink renamed over a same-inode hardlink destination (no-op)\n");
	dts_buf_render(bufA, sizeof(bufA));
	rh_make_hardlink_pair_x(dir, "c5_src", dir2, "c5_dst", bufA, sizeof(bufA));

	rh_get_oid(dir, "c5_src", &oid_src);

	rc = dfs_move(dfs_mt, dir, "c5_src", dir2, "c5_dst", NULL);
	assert_int_equal(rc, 0);

	/** both names still exist and refer to the same inode; link_cnt still 2. */
	rc = dfs_stat(dfs_mt, dir, "c5_src", &stbuf2);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "c5_src", &oid_dst);
	assert_int_equal(daos_oid_cmp(oid_dst, oid_src), 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);
	rh_verify_content(dir, "c5_src", bufA, sizeof(bufA));

	rc = dfs_stat(dfs_mt, dir2, "c5_dst", &stbuf2);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "c5_dst", &oid_dst);
	assert_int_equal(daos_oid_cmp(oid_dst, oid_src), 0);
	assert_int_equal((int)stbuf2.st_nlink, 2);
	rh_verify_content(dir2, "c5_dst", bufA, sizeof(bufA));

	rc = dfs_remove(dfs_mt, dir, "c5_src", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "c5_dst", 0, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir2);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "rh_dir", true, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "rh_dir2", true, NULL);
	assert_int_equal(rc, 0);
}

/**
 * Test dfs_exchange behavior with hardlinks across two different parent directories. Covers:
 *  1. Exchange two hardlinks referring to different inodes.
 *  2. Exchange a hardlink with a regular file.
 *  3. Exchange two hardlinks referring to the same inode.
 */
static void
dfs_test_exchange_hardlink(void **state)
{
	test_arg_t   *arg = *state;
	dfs_obj_t    *dir;
	dfs_obj_t    *dir2;
	dfs_obj_t    *obj;
	struct stat   inoA, inoB, stbuf;
	daos_obj_id_t oidA, oidB, oid;
	char          bufA[64], bufB[64];
	char          xval[16];
	daos_size_t   xsize;
	int           rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, "eh_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "eh_dir2", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir2);
	assert_int_equal(rc, 0);

	/**
	 * Case 1: exchange two hardlinks in different dirs referring to different inodes.
	 * Each name ends up pointing at the other inode; both link counts stay 2 and the
	 * exchange refreshes the times stored in GIT.
	 */
	print_message("Case 1: exchange two different-inode hardlinks across dirs\n");
	dts_buf_render(bufA, sizeof(bufA));
	dts_buf_render(bufB, sizeof(bufB));
	rh_make_hardlink_pair(dir, "e1_a", "e1_a_keep", bufA, sizeof(bufA));
	rh_make_hardlink_pair(dir2, "e1_b", "e1_b_keep", bufB, sizeof(bufB));

	/** set a distinct xattr on each inode; for a hardlink it is stored in GIT keyed by OID. */
	rc = dfs_open(dfs_mt, dir, "e1_a", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, obj, "user.k", "A", 2, 0);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir2, "e1_b", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, obj, "user.k", "B", 2, 0);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "e1_a", &inoA);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "e1_a", &oidA);
	rc = dfs_stat(dfs_mt, dir2, "e1_b", &inoB);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "e1_b", &oidB);

	/** sleep so post-exchange times are strictly newer. */
	usleep(10000);
	rc = dfs_exchange(dfs_mt, dir, "e1_a", dir2, "e1_b");
	assert_int_equal(rc, 0);

	/** e1_a now refers to inode B; e1_b now refers to inode A. */
	rc = dfs_stat(dfs_mt, dir, "e1_a", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "e1_a", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidB), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rh_verify_content(dir, "e1_a", bufB, sizeof(bufB));
	/** exchange refreshed the ctime stored in GIT. */
	assert_true((stbuf.st_ctim.tv_sec * 1000000000LL + stbuf.st_ctim.tv_nsec) >
		    (inoB.st_ctim.tv_sec * 1000000000LL + inoB.st_ctim.tv_nsec));

	rc = dfs_stat(dfs_mt, dir2, "e1_b", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "e1_b", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rh_verify_content(dir2, "e1_b", bufA, sizeof(bufA));
	assert_true((stbuf.st_ctim.tv_sec * 1000000000LL + stbuf.st_ctim.tv_nsec) >
		    (inoA.st_ctim.tv_sec * 1000000000LL + inoA.st_ctim.tv_nsec));

	/** xattrs live in GIT keyed by OID, so they follow the inode across the exchange. */
	rc = dfs_open(dfs_mt, dir, "e1_a", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	memset(xval, 0, sizeof(xval));
	xsize = sizeof(xval);
	rc    = dfs_getxattr(dfs_mt, obj, "user.k", xval, &xsize);
	assert_int_equal(rc, 0);
	assert_int_equal((int)xsize, 2);
	assert_memory_equal(xval, "B", 2);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir2, "e1_b", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	memset(xval, 0, sizeof(xval));
	xsize = sizeof(xval);
	rc    = dfs_getxattr(dfs_mt, obj, "user.k", xval, &xsize);
	assert_int_equal(rc, 0);
	assert_int_equal((int)xsize, 2);
	assert_memory_equal(xval, "A", 2);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);

	/** the untouched links still resolve to their original inodes with link_cnt 2. */
	rc = dfs_stat(dfs_mt, dir, "e1_a_keep", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "e1_a_keep", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_stat(dfs_mt, dir2, "e1_b_keep", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "e1_b_keep", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidB), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);

	rc = dfs_remove(dfs_mt, dir, "e1_a", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "e1_b", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "e1_a_keep", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "e1_b_keep", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 2: exchange a hardlink (in dir) with a regular file (in dir2).
	 * The names swap inodes; the hardlink inode keeps link_cnt 2, the regular file keeps
	 * link_cnt 1, and both contents follow their inodes.
	 */
	print_message("Case 2: exchange a hardlink with a regular file across dirs\n");
	dts_buf_render(bufA, sizeof(bufA));
	dts_buf_render(bufB, sizeof(bufB));
	rh_make_hardlink_pair(dir, "e2_hl", "e2_keep", bufA, sizeof(bufA));
	rh_write_file(dir2, "e2_reg", bufB, sizeof(bufB));

	rh_get_oid(dir, "e2_hl", &oidA);

	rc = dfs_exchange(dfs_mt, dir, "e2_hl", dir2, "e2_reg");
	assert_int_equal(rc, 0);

	/** e2_hl now holds the regular file (link_cnt 1, regular content). */
	rc = dfs_stat(dfs_mt, dir, "e2_hl", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);
	rh_verify_content(dir, "e2_hl", bufB, sizeof(bufB));

	/** e2_reg now resolves to the hardlink inode (link_cnt 2, hardlink content). */
	rc = dfs_stat(dfs_mt, dir2, "e2_reg", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "e2_reg", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rh_verify_content(dir2, "e2_reg", bufA, sizeof(bufA));

	/** the surviving link of the hardlink inode still reports link_cnt 2. */
	rc = dfs_stat(dfs_mt, dir, "e2_keep", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "e2_keep", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);

	rc = dfs_remove(dfs_mt, dir, "e2_hl", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "e2_reg", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir, "e2_keep", 0, NULL);
	assert_int_equal(rc, 0);

	/**
	 * Case 3: exchange two hardlinks referring to the same inode, one name in each dir.
	 * Both names survive and still refer to the same inode with link_cnt unchanged.
	 */
	print_message("Case 3: exchange two same-inode hardlinks across dirs\n");
	dts_buf_render(bufA, sizeof(bufA));
	rh_make_hardlink_pair_x(dir, "e3_s1", dir2, "e3_s2", bufA, sizeof(bufA));

	rh_get_oid(dir, "e3_s1", &oidA);

	rc = dfs_exchange(dfs_mt, dir, "e3_s1", dir2, "e3_s2");
	assert_int_equal(rc, 0);

	rc = dfs_stat(dfs_mt, dir, "e3_s1", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir, "e3_s1", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rh_verify_content(dir, "e3_s1", bufA, sizeof(bufA));

	rc = dfs_stat(dfs_mt, dir2, "e3_s2", &stbuf);
	assert_int_equal(rc, 0);
	rh_get_oid(dir2, "e3_s2", &oid);
	assert_int_equal(daos_oid_cmp(oid, oidA), 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rh_verify_content(dir2, "e3_s2", bufA, sizeof(bufA));

	rc = dfs_remove(dfs_mt, dir, "e3_s1", 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, dir2, "e3_s2", 0, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir2);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "eh_dir", true, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "eh_dir2", true, NULL);
	assert_int_equal(rc, 0);
}

/**
 * Test that an open handle keeps working after the name it was opened by is removed or renamed,
 * as long as the inode survives through another hardlink. An object handle caches only one of the
 * names an inode is reachable by, so every operation that would resolve that (parent_oid, name)
 * pair has to go to GIT by OID instead.
 *
 * Steps:
 *  1. Create dir1/file1 with content and an xattr, then hardlink it to dir1/file1_l2.
 *  2. Remove file1 and verify that the now nameless handle still serves stat (sync and async),
 *     read, write and all four xattr operations.
 *  3. dfs_osetattr through the nameless handle for mode/uid/gid, mtime and size; each update must
 *     be visible through the surviving link, proving it landed in GIT.
 *  4. Repeat the stat/setattr checks for a handle whose name was renamed away instead of removed.
 *  5. Remove the last link and verify every operation on the handle now returns ENOENT.
 */
static void
dfs_test_orphan_name_hardlink(void **state)
{
	test_arg_t  *arg = *state;
	dfs_obj_t   *dir1, *dir2;
	dfs_obj_t   *hA, *hB;
	dfs_obj_t   *l2_obj = NULL, *l2b_obj = NULL, *tmp_obj = NULL;
	d_sg_list_t  sgl;
	d_iov_t      iov;
	char         buf[64];
	char         buf2[64];
	char         rbuf[64];
	char         xbuf[64];
	char         list[128];
	const char  *k1 = "user.ohl1", *k2 = "user.ohl2";
	const char  *v1 = "ohl_v1", *v2 = "ohl_v2";
	daos_size_t  read_size;
	daos_size_t  size;
	struct stat  stbuf;
	daos_event_t ev, *evp;
	int          rc;

	if (arg->myrank != 0)
		return;

	/** Step 1: dir1/file1 with content and an xattr, plus a second link dir1/file1_l2. */
	print_message("Step 1: create file1, write content, set k1, link to file1_l2\n");
	rc = dfs_open(dfs_mt, NULL, "ohl_dir1", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir1);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, NULL, "ohl_dir2", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir2);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, dir1, "file1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &hA);
	assert_int_equal(rc, 0);
	dts_buf_render(buf, sizeof(buf));
	d_iov_set(&iov, buf, sizeof(buf));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_write(dfs_mt, hA, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_setxattr(dfs_mt, hA, k1, v1, strlen(v1) + 1, 0);
	assert_int_equal(rc, 0);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_link(dfs_mt, hA, dir1, "file1_l2", &l2_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_non_null(l2_obj);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/**
	 * Step 2: drop the name hA was opened by. The inode stays alive through file1_l2, so every
	 * operation on hA has to resolve through GIT rather than the dentry that no longer exists.
	 */
	print_message("Step 2: remove file1, verify stat/read/write/xattr through hA\n");
	rc = dfs_remove(dfs_mt, dir1, "file1", false, NULL);
	assert_int_equal(rc, 0);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, hA, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);
	assert_int_equal((int)stbuf.st_size, (int)sizeof(buf));

	/** the nameless handle and the surviving link must agree */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1_l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IWUSR | S_IRUSR));

	/** sync dfs_ostatx() falls back to dfs_ostat() */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostatx(dfs_mt, hA, &stbuf, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);

	/** async dfs_ostatx() never opens a parent handle for a hardlink */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = daos_event_init(&ev, arg->eq, NULL);
	assert_rc_equal(rc, 0);
	rc = dfs_ostatx(dfs_mt, hA, &stbuf, &ev);
	assert_int_equal(rc, 0);
	rc = daos_eq_poll(arg->eq, 0, DAOS_EQ_WAIT, 1, &evp);
	assert_rc_equal(rc, 1);
	assert_ptr_equal(evp, &ev);
	assert_int_equal(evp->ev_error, 0);
	rc = daos_event_fini(&ev);
	assert_rc_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);
	assert_int_equal((int)stbuf.st_size, (int)sizeof(buf));

	/** data is still reachable through the nameless handle */
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, hA, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf));
	assert_memory_equal(buf, rbuf, sizeof(buf));

	/** write through the nameless handle, read it back through the surviving link */
	dts_buf_render(buf2, sizeof(buf2));
	d_iov_set(&iov, buf2, sizeof(buf2));
	rc = dfs_write(dfs_mt, hA, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, sizeof(rbuf));
	rc = dfs_read(dfs_mt, l2_obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)sizeof(buf2));
	assert_memory_equal(buf2, rbuf, sizeof(buf2));

	/** xattrs are keyed by OID in GIT, so they survive the name going away */
	size = sizeof(xbuf);
	memset(xbuf, 0, sizeof(xbuf));
	rc = dfs_getxattr(dfs_mt, hA, k1, xbuf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(xbuf, v1);
	rc = dfs_setxattr(dfs_mt, hA, k2, v2, strlen(v2) + 1, 0);
	assert_int_equal(rc, 0);
	size = sizeof(xbuf);
	memset(xbuf, 0, sizeof(xbuf));
	rc = dfs_getxattr(dfs_mt, l2_obj, k2, xbuf, &size);
	assert_int_equal(rc, 0);
	assert_string_equal(xbuf, v2);
	size = sizeof(list);
	memset(list, 0, sizeof(list));
	rc = dfs_listxattr(dfs_mt, hA, list, &size);
	assert_int_equal(rc, 0);
	assert_true(xattr_name_in_list(list, size, k1));
	assert_true(xattr_name_in_list(list, size, k2));
	rc = dfs_removexattr(dfs_mt, hA, k2);
	assert_int_equal(rc, 0);
	size = sizeof(xbuf);
	rc   = dfs_getxattr(dfs_mt, l2_obj, k2, xbuf, &size);
	assert_int_equal(rc, ENODATA);

	/** Step 3: attribute updates through the nameless handle must land in GIT. */
	print_message("Step 3: dfs_osetattr through hA, verify through file1_l2\n");
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mode = S_IFREG | S_IRWXU;
	stbuf.st_uid  = 11;
	stbuf.st_gid  = 12;
	rc            = dfs_osetattr(dfs_mt, hA, &stbuf,
				     DFS_SET_ATTR_MODE | DFS_SET_ATTR_UID | DFS_SET_ATTR_GID);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1_l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));
	assert_int_equal(stbuf.st_uid, 11);
	assert_int_equal(stbuf.st_gid, 12);

	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_mtim.tv_sec  = 1000000;
	stbuf.st_mtim.tv_nsec = 500;
	rc                    = dfs_osetattr(dfs_mt, hA, &stbuf, DFS_SET_ATTR_MTIME);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, l2_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_mtim.tv_sec, 1000000);
	assert_int_equal(stbuf.st_mtim.tv_nsec, 500);
	/** the mode set above is intact -> the internal hardlink bit survived the mode write */
	assert_int_equal(stbuf.st_mode, (mode_t)(S_IFREG | S_IRWXU));

	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_size = 4096;
	rc            = dfs_osetattr(dfs_mt, hA, &stbuf, DFS_SET_ATTR_SIZE);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir1, "file1_l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_size, 4096);

	/** Step 4: same checks for a handle whose name was renamed away rather than removed. */
	print_message("Step 4: rename file2 to dir2/file2_moved, verify through hB\n");
	rc = dfs_open(dfs_mt, dir1, "file2", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &hB);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, hB, dir1, "file2_l2", &l2b_obj, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_move(dfs_mt, dir1, "file2", dir2, "file2_moved", NULL);
	assert_int_equal(rc, 0);

	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_ostat(dfs_mt, hB, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);

	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_uid = 21;
	stbuf.st_gid = 22;
	rc           = dfs_osetattr(dfs_mt, hB, &stbuf, DFS_SET_ATTR_UID | DFS_SET_ATTR_GID);
	assert_int_equal(rc, 0);
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_stat(dfs_mt, dir2, "file2_moved", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal(stbuf.st_uid, 21);
	assert_int_equal(stbuf.st_gid, 22);
	assert_int_equal((int)stbuf.st_nlink, 2);

	/** linking from the renamed-away handle keeps working and bumps the count */
	memset(&stbuf, 0, sizeof(stbuf));
	rc = dfs_link(dfs_mt, hB, dir2, "file2_l3", &tmp_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 3);
	rc = dfs_release(tmp_obj);
	assert_int_equal(rc, 0);

	/** Step 5: once the last link is gone the handle must report ENOENT again. */
	print_message("Step 5: remove the last link of file1, expect ENOENT through hA\n");
	rc = dfs_remove(dfs_mt, dir1, "file1_l2", false, NULL);
	assert_int_equal(rc, 0);

	rc = dfs_ostat(dfs_mt, hA, &stbuf);
	assert_int_equal(rc, ENOENT);
	rc = dfs_ostatx(dfs_mt, hA, &stbuf, NULL);
	assert_int_equal(rc, ENOENT);
	memset(&stbuf, 0, sizeof(stbuf));
	stbuf.st_uid = 31;
	rc           = dfs_osetattr(dfs_mt, hA, &stbuf, DFS_SET_ATTR_UID);
	assert_int_equal(rc, ENOENT);
	rc = dfs_link(dfs_mt, hA, dir1, "file1_l3", NULL, NULL);
	assert_int_equal(rc, ENOENT);

	rc = dfs_release(l2_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(l2b_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(hA);
	assert_int_equal(rc, 0);
	rc = dfs_release(hB);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir1);
	assert_int_equal(rc, 0);
	rc = dfs_release(dir2);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "ohl_dir1", true, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "ohl_dir2", true, NULL);
	assert_int_equal(rc, 0);
}

/*
 * Test the "deleted" out-parameter of dfs_remove_internal(), which reports whether the underlying
 * file object was actually destroyed.  It must be false while other hardlinks remain, and true for
 * a regular file, the last surviving hardlink, a directory, or a symlink.
 */
static void
dfs_test_remove_deleted_flag(void **state)
{
	test_arg_t   *arg = *state;
	dfs_obj_t    *dir;
	dfs_obj_t    *reg_obj;
	dfs_obj_t    *l1_obj, *l2_obj, *l3_obj;
	dfs_obj_t    *sub_dir;
	dfs_obj_t    *sym_obj;
	struct stat   stbuf;
	daos_obj_id_t oid;
	bool          deleted;
	int           rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, "df_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	/* A regular (non-hardlinked) file: removal destroys the object. */
	print_message("Step 1: remove a regular file -> deleted == true\n");
	rc = dfs_open(dfs_mt, dir, "reg", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &reg_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(reg_obj);
	assert_int_equal(rc, 0);
	deleted = false;
	rc      = dfs_remove_internal(dfs_mt, dir, "reg", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);

	/* Build a hardlink chain of three names (link_cnt == 3). */
	print_message("Step 2: create l1 and hardlinks l2, l3 (link_cnt == 3)\n");
	rc = dfs_open(dfs_mt, dir, "l1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &l1_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, l1_obj, dir, "l2", &l2_obj, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, l1_obj, dir, "l3", &l3_obj, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 3);

	/* Removing a link while others remain must report deleted == false. */
	print_message("Step 3: remove l1 -> deleted == false, nlink == 2\n");
	deleted = true;
	rc      = dfs_remove_internal(dfs_mt, dir, "l1", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_false(deleted);
	rc = dfs_stat(dfs_mt, dir, "l2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);

	print_message("Step 4: remove l2 -> deleted == false, nlink == 1\n");
	deleted = true;
	rc      = dfs_remove_internal(dfs_mt, dir, "l2", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_false(deleted);
	rc = dfs_stat(dfs_mt, dir, "l3", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);

	/* Removing the last surviving link destroys the object. */
	print_message("Step 5: remove l3 (last link) -> deleted == true\n");
	deleted = false;
	rc      = dfs_remove_internal(dfs_mt, dir, "l3", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);
	rc = dfs_stat(dfs_mt, dir, "l3", &stbuf);
	assert_int_equal(rc, ENOENT);

	rc = dfs_release(l1_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(l2_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(l3_obj);
	assert_int_equal(rc, 0);

	/* A directory: removal reports deleted == true. */
	print_message("Step 6: remove a directory -> deleted == true\n");
	rc = dfs_open(dfs_mt, dir, "sub", S_IFDIR | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &sub_dir);
	assert_int_equal(rc, 0);
	rc = dfs_release(sub_dir);
	assert_int_equal(rc, 0);
	deleted = false;
	rc      = dfs_remove_internal(dfs_mt, dir, "sub", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);

	/* A symlink: removal reports deleted == true. */
	print_message("Step 7: remove a symlink -> deleted == true\n");
	rc = dfs_open(dfs_mt, dir, "sym", S_IFLNK | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, "target", &sym_obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(sym_obj);
	assert_int_equal(rc, 0);
	deleted = false;
	rc      = dfs_remove_internal(dfs_mt, dir, "sym", false, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "df_dir", true, NULL);
	assert_int_equal(rc, 0);
}

/*
 * Test the "deleted" out-parameter of dfs_move_internal(), which reports whether the clobbered
 * rename destination object was actually destroyed.  It stays false when the rename clobbers
 * nothing, is false when the clobbered destination still has surviving hardlinks, and is true when
 * a regular destination or the last surviving hardlink is clobbered.
 */
static void
dfs_test_move_deleted_flag(void **state)
{
	test_arg_t   *arg = *state;
	dfs_obj_t    *dir;
	dfs_obj_t    *obj;
	dfs_obj_t    *hl_obj;
	struct stat   stbuf;
	daos_obj_id_t oid;
	bool          deleted;
	int           rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, "mv_dir", S_IFDIR | S_IWUSR | S_IRUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	/* Rename with no existing destination: nothing is clobbered, deleted stays false. */
	print_message("Step 1: rename with no clobber -> deleted == false\n");
	rc = dfs_open(dfs_mt, dir, "src", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	deleted = true;
	oid.lo = oid.hi = 0;
	rc = dfs_move_internal(dfs_mt, 0, dir, "src", dir, "dst", NULL, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_false(deleted);
	assert_true(oid.lo == 0 && oid.hi == 0);

	/* Rename clobbering a regular (single-link) file: the destination object is destroyed. */
	print_message("Step 2: rename clobbering a regular file -> deleted == true\n");
	rc = dfs_open(dfs_mt, dir, "src2", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	rc = dfs_open(dfs_mt, dir, "victim", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	deleted = false;
	rc      = dfs_move_internal(dfs_mt, 0, dir, "src2", dir, "victim", NULL, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);

	/* Build a hardlinked destination (hl1, hl2) with link_cnt == 2. */
	print_message("Step 3: rename clobbering a surviving hardlink -> deleted == false\n");
	rc = dfs_open(dfs_mt, dir, "hl1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL, 0,
		      0, NULL, &hl_obj);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, hl_obj, dir, "hl2", NULL, &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 2);
	rc = dfs_release(hl_obj);
	assert_int_equal(rc, 0);

	/* Clobber hl1 by renaming another file onto it: hl2 still refers to the object. */
	rc = dfs_open(dfs_mt, dir, "mover", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	deleted = true;
	rc      = dfs_move_internal(dfs_mt, 0, dir, "mover", dir, "hl1", NULL, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_false(deleted);
	rc = dfs_stat(dfs_mt, dir, "hl2", &stbuf);
	assert_int_equal(rc, 0);
	assert_int_equal((int)stbuf.st_nlink, 1);

	/* Clobber the last surviving link (hl2): the object is destroyed. */
	print_message("Step 4: rename clobbering the last hardlink -> deleted == true\n");
	rc = dfs_open(dfs_mt, dir, "mover2", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	deleted = false;
	rc      = dfs_move_internal(dfs_mt, 0, dir, "mover2", dir, "hl2", NULL, &oid, &deleted);
	assert_int_equal(rc, 0);
	assert_true(deleted);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "mv_dir", true, NULL);
	assert_int_equal(rc, 0);
}

/** mirrors INODE_AKEY_NAME, MODE_IDX and DFS_MODE_HARDLINK in dfs_internal.h */
#define TEST_INODE_AKEY_NAME   "DFS_INODE"
#define TEST_INODE_MODE_IDX    0
#define TEST_DFS_MODE_HARDLINK ((mode_t)(1U << 31))

/** overwrite the raw mode of entry @name in directory @dir, as a corrupted entry */
static void
entry_mode_corrupt(dfs_obj_t *dir, const char *name, mode_t mode)
{
	daos_obj_id_t dir_oid;
	daos_handle_t oh;
	daos_key_t    dkey;
	daos_iod_t    iod;
	daos_recx_t   recx;
	d_sg_list_t   sgl;
	d_iov_t       iov;
	int           rc;

	rc = dfs_obj2id(dir, &dir_oid);
	assert_int_equal(rc, 0);
	rc = daos_obj_open(co_hdl, dir_oid, DAOS_OO_RW, &oh, NULL);
	assert_rc_equal(rc, 0);

	d_iov_set(&dkey, (void *)name, strlen(name));
	d_iov_set(&iod.iod_name, TEST_INODE_AKEY_NAME, sizeof(TEST_INODE_AKEY_NAME) - 1);
	recx.rx_idx   = TEST_INODE_MODE_IDX;
	recx.rx_nr    = sizeof(mode_t);
	iod.iod_nr    = 1;
	iod.iod_recxs = &recx;
	iod.iod_type  = DAOS_IOD_ARRAY;
	iod.iod_size  = 1;
	d_iov_set(&iov, &mode, sizeof(mode));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 0;
	sgl.sg_iovs   = &iov;
	rc = daos_obj_update(oh, DAOS_TX_NONE, DAOS_COND_DKEY_UPDATE, &dkey, 1, &iod, &sgl, NULL);
	assert_rc_equal(rc, 0);

	rc = daos_obj_close(oh, NULL);
	assert_rc_equal(rc, 0);
}

/** stat @name in @dir, check that it is a regular file with @nlink names and read its data */
static void
fix_entry_check(dfs_obj_t *dir, const char *name, int nlink, const char *data, daos_size_t len)
{
	dfs_obj_t  *obj;
	struct stat stbuf;
	d_sg_list_t sgl;
	d_iov_t     iov;
	daos_size_t read_size;
	char        rbuf[64];
	int         rc;

	rc = dfs_stat(dfs_mt, dir, name, &stbuf);
	assert_int_equal(rc, 0);
	assert_true(S_ISREG(stbuf.st_mode));
	assert_int_equal((int)stbuf.st_nlink, nlink);

	rc = dfs_lookup_rel(dfs_mt, dir, name, O_RDONLY, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	memset(rbuf, 0, sizeof(rbuf));
	d_iov_set(&iov, rbuf, len);
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;
	rc            = dfs_read(dfs_mt, obj, &sgl, 0, &read_size, NULL);
	assert_int_equal(rc, 0);
	assert_int_equal((int)read_size, (int)len);
	assert_memory_equal(rbuf, data, len);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
}

/** chunk size of @name as used by a plain open, i.e. the one stored in its entry */
static daos_size_t
entry_chunk_size(dfs_obj_t *dir, const char *name)
{
	dfs_obj_t  *obj;
	daos_size_t csize;
	int         rc;

	rc = dfs_open(dfs_mt, dir, name, S_IFREG, O_RDONLY, 0, 0, NULL, &obj);
	assert_int_equal(rc, 0);
	rc = dfs_get_chunk_size(obj, &csize);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	return csize;
}

/** chunk size of @name as reported by stat, i.e. the one stored in its GIT inode */
static daos_size_t
git_chunk_size(dfs_obj_t *dir, const char *name)
{
	struct stat stbuf;
	int         rc;

	rc = dfs_stat(dfs_mt, dir, name, &stbuf);
	assert_int_equal(rc, 0);
	return stbuf.st_blksize;
}

/*
 * The daos fs fix-entry routines on hardlinked files: fixing the entry type keeps the hardlink bit,
 * and updating the chunk size changes the GIT inode and the entry of the given name only.
 */
static void
dfs_test_fix_entry_hardlink(void **state)
{
	test_arg_t *arg = *state;
	dfs_obj_t  *dir, *file, *obj;
	d_sg_list_t sgl;
	d_iov_t     iov;
	daos_size_t old_csize;
	char        buf[64];
	int         rc;

	if (arg->myrank != 0)
		return;

	rc = dfs_open(dfs_mt, NULL, "fe_dir", S_IFDIR | S_IWUSR | S_IRUSR | S_IXUSR,
		      O_RDWR | O_CREAT | O_EXCL, 0, 0, NULL, &dir);
	assert_int_equal(rc, 0);

	memset(buf, 'f', sizeof(buf));
	d_iov_set(&iov, buf, sizeof(buf));
	sgl.sg_nr     = 1;
	sgl.sg_nr_out = 1;
	sgl.sg_iovs   = &iov;

	rc = dfs_open(dfs_mt, dir, "file1", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &file);
	assert_int_equal(rc, 0);
	rc = dfs_write(dfs_mt, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_link(dfs_mt, file, dir, "file1_l2", NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);

	rc = dfs_open(dfs_mt, dir, "plain", S_IFREG | S_IWUSR | S_IRUSR, O_RDWR | O_CREAT | O_EXCL,
		      0, 0, NULL, &file);
	assert_int_equal(rc, 0);
	rc = dfs_write(dfs_mt, file, &sgl, 0, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_release(file);
	assert_int_equal(rc, 0);

	print_message("chunk size update through one of 2 names of a hardlinked file\n");
	old_csize = entry_chunk_size(dir, "file1");
	assert_int_not_equal((int)old_csize, 4096);
	rc = dfs_lookup_rel(dfs_mt, dir, "file1_l2", O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_file_update_chunk_size(dfs_mt, obj, 4096);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	/** GIT and the given name changed; the other name waits for the DFS checker */
	assert_int_equal((int)git_chunk_size(dir, "file1"), 4096);
	assert_int_equal((int)entry_chunk_size(dir, "file1_l2"), 4096);
	assert_int_equal((int)entry_chunk_size(dir, "file1"), (int)old_csize);
	fix_entry_check(dir, "file1_l2", 2, buf, sizeof(buf));

	rc = dfs_lookup_rel(dfs_mt, dir, "plain", O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_file_update_chunk_size(dfs_mt, obj, 4096);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "plain", 1, buf, sizeof(buf));

	print_message("fix type keeps the hardlink bit of an intact hardlinked entry\n");
	rc = dfs_obj_fix_type(dfs_mt, dir, "file1_l2");
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "file1_l2", 2, buf, sizeof(buf));

	print_message("fix type restores a hardlinked file whose type bits were corrupted\n");
	entry_mode_corrupt(dir, "file1", S_IFDIR | S_IRWXU | TEST_DFS_MODE_HARDLINK);
	rc = dfs_obj_fix_type(dfs_mt, dir, "file1");
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "file1", 2, buf, sizeof(buf));
	fix_entry_check(dir, "file1_l2", 2, buf, sizeof(buf));

	print_message("fix type does not add the hardlink bit to a plain file\n");
	entry_mode_corrupt(dir, "plain", S_IFDIR | S_IRWXU);
	rc = dfs_obj_fix_type(dfs_mt, dir, "plain");
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "plain", 1, buf, sizeof(buf));

	print_message("fix type drops a corrupted hardlink bit on a plain file\n");
	entry_mode_corrupt(dir, "plain", S_IFDIR | S_IRWXU | TEST_DFS_MODE_HARDLINK);
	rc = dfs_obj_fix_type(dfs_mt, dir, "plain");
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "plain", 1, buf, sizeof(buf));

	print_message("fix type restores the hardlink bit lost by a hardlinked entry\n");
	entry_mode_corrupt(dir, "file1", S_IFDIR | S_IRWXU);
	rc = dfs_obj_fix_type(dfs_mt, dir, "file1");
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "file1", 2, buf, sizeof(buf));

	print_message("chunk size update through the last name of a hardlinked file\n");
	rc = dfs_remove(dfs_mt, dir, "file1_l2", false, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_lookup_rel(dfs_mt, dir, "file1", O_RDWR, &obj, NULL, NULL);
	assert_int_equal(rc, 0);
	rc = dfs_file_update_chunk_size(dfs_mt, obj, 8192);
	assert_int_equal(rc, 0);
	rc = dfs_release(obj);
	assert_int_equal(rc, 0);
	fix_entry_check(dir, "file1", 1, buf, sizeof(buf));
	assert_int_equal((int)git_chunk_size(dir, "file1"), 8192);
	assert_int_equal((int)entry_chunk_size(dir, "file1"), 8192);

	rc = dfs_release(dir);
	assert_int_equal(rc, 0);
	rc = dfs_remove(dfs_mt, NULL, "fe_dir", true, NULL);
	assert_int_equal(rc, 0);
}

static const struct CMUnitTest dfs_unit_tests[] = {
    {"DFS_UNIT_TEST1: DFS mount / umount", dfs_test_mount, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST2: DFS container modes", dfs_test_modes, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST3: DFS lookup / lookup_rel", dfs_test_lookup, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST4: Simple Symlinks", dfs_test_syml, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST5: Symlinks with / without O_NOFOLLOW", dfs_test_syml_follow, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST6: multi-threads read shared file", dfs_test_read_shared_file, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST7: DFS lookupx", dfs_test_lookupx, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST8: DFS IO sync error code", dfs_test_io_error_code, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST9: DFS IO async error code", dfs_test_io_error_code, async_enable,
     test_case_teardown},
    {"DFS_UNIT_TEST10: multi-threads mkdir same dir", dfs_test_mt_mkdir, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST11: Simple rename", dfs_test_rename, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST12: DFS API compat", dfs_test_compat, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST13: DFS l2g/g2l_all", dfs_test_handles, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST14: multi-threads connect to same container", dfs_test_mt_connect, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST15: DFS chown", dfs_test_chown, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST16: DFS stat mtime", dfs_test_mtime, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST17: multi-threads async IO", dfs_test_async_io_th, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST18: async IO", dfs_test_async_io, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST19: DFS readdir", dfs_test_readdir, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST20: dfs oclass hints", dfs_test_oclass_hints, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST21: dfs multiple pools", dfs_test_multiple_pools, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST22: dfs extended attributes", dfs_test_xattrs, test_case_teardown},
    {"DFS_UNIT_TEST23: dfs MWC container checker", dfs_test_checker, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST24: dfs MWC SB fix", dfs_test_fix_sb, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST25: dfs MWC root fix", dfs_test_relink_root, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST26: dfs MWC chunk size fix", dfs_test_fix_chunk_size, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST27: dfs pipeline find", dfs_test_pipeline_find, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST28: dfs open/lookup flags", dfs_test_oflags, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST29: Symlinks with an absolute value", dfs_test_syml_abs, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST30: dfs hard link and remove", dfs_test_link_remove, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST31: dfs xattr hardlink", dfs_test_xattr_hardlink, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST32: dfs setattr hardlink", dfs_test_setattr_hardlink, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST33: dfs rename hardlink", dfs_test_rename_hardlink, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST34: dfs exchange hardlink", dfs_test_exchange_hardlink, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST35: dfs hardlink orphaned name", dfs_test_orphan_name_hardlink, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST36: dfs remove deleted flag", dfs_test_remove_deleted_flag, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST37: dfs move deleted flag", dfs_test_move_deleted_flag, async_disable,
     test_case_teardown},
    {"DFS_UNIT_TEST38: dfs MWC container checker with hardlinks", dfs_test_checker_hardlink,
     async_disable, test_case_teardown},
    {"DFS_UNIT_TEST39: dfs MWC SB fix keeps the pre-GIT SB version", dfs_test_fix_sb_git_version,
     async_disable, test_case_teardown},
    {"DFS_UNIT_TEST40: dfs fix entry type and chunk size on hardlinks", dfs_test_fix_entry_hardlink,
     async_disable, test_case_teardown},
    {"DFS_UNIT_TEST41: dfs MWC container checker with a lost GIT entry",
     dfs_test_checker_hardlink_nogit, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST42: dfs MWC container checker with corrupted GIT inodes", dfs_test_checker_git,
     async_disable, test_case_teardown},
    {"DFS_UNIT_TEST43: dfs MWC container checker with inconsistent hardlink names",
     dfs_test_checker_hardlink_names, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST44: dfs MWC container checker repair of missing GIT inodes",
     dfs_test_checker_hardlink_repair, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST45: dfs MWC container checker relink or remove of nameless GIT inodes",
     dfs_test_checker_hardlink_noname, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST46: dfs MWC container checker repair of orphaned hardlink names",
     dfs_test_checker_hardlink_orphan_fix, async_disable, test_case_teardown},
    {"DFS_UNIT_TEST47: dfs MWC container checker relink of hardlinks below nested orphaned dirs",
     dfs_test_checker_hardlink_nested_orphan, async_disable, test_case_teardown},
};

static int
dfs_setup(void **state)
{
	test_arg_t	*arg;
	int		rc = 0;

	rc = test_setup(state, SETUP_POOL_CONNECT, true, DEFAULT_POOL_SIZE, 0, NULL);
	if (rc != 0)
		return rc;

	arg = *state;

	if (arg->myrank == 0) {
		bool	use_dtx = false;

		d_getenv_bool("DFS_USE_DTX", &use_dtx);
		if (use_dtx)
			print_message("Running DFS Serial tests with DTX enabled\n");
		else
			print_message("Running DFS Serial tests with DTX disabled\n");

		rc = dfs_cont_create(arg->pool.poh, &co_uuid, NULL, &co_hdl, &dfs_mt);
		assert_int_equal(rc, 0);
		print_message("Created DFS Container "DF_UUIDF"\n", DP_UUID(co_uuid));
	}

	handle_share(&co_hdl, HANDLE_CO, arg->myrank, arg->pool.poh, 0);
	dfs_test_share(arg->pool.poh, co_hdl, arg->myrank, &dfs_mt);

	return rc;
}

static int
dfs_teardown(void **state)
{
	test_arg_t	*arg = *state;
	int		rc;

	rc = dfs_umount(dfs_mt);
	assert_int_equal(rc, 0);
	rc = daos_cont_close(co_hdl, NULL);
	assert_success(rc);

	par_barrier(PAR_COMM_WORLD);
	if (arg->myrank == 0) {
		char str[37];

		uuid_unparse(co_uuid, str);
		rc = daos_cont_destroy(arg->pool.poh, str, 0, NULL);
		assert_rc_equal(rc, 0);
		print_message("Destroyed DFS Container "DF_UUIDF"\n", DP_UUID(co_uuid));
	}
	par_barrier(PAR_COMM_WORLD);

	return test_teardown(state);
}

int
run_dfs_unit_test(int rank, int size, int *sub_tests, int sub_tests_size)
{
	int rc = 0;
	int selected = sub_tests_size;

	if (sub_tests_size == 0) {
		sub_tests = NULL;
		selected  = ARRAY_SIZE(dfs_unit_tests);
	}

	par_barrier(PAR_COMM_WORLD);
	rc = run_daos_sub_tests("DAOS_FileSystem_DFS_Unit", dfs_unit_tests,
				ARRAY_SIZE(dfs_unit_tests), sub_tests, selected, dfs_setup,
				dfs_teardown);
	par_barrier(PAR_COMM_WORLD);

	/** run tests again with DTX */
	d_setenv("DFS_USE_DTX", "1", 1);

	par_barrier(PAR_COMM_WORLD);
	rc += run_daos_sub_tests("DAOS_FileSystem_DFS_Unit_DTX", dfs_unit_tests,
				 ARRAY_SIZE(dfs_unit_tests), sub_tests, selected, dfs_setup,
				 dfs_teardown);
	par_barrier(PAR_COMM_WORLD);
	return rc;
}
