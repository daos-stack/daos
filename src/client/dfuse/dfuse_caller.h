/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#ifndef DFUSE_CALLER_H
#define DFUSE_CALLER_H

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

#include "dfuse.h"

/* NStgid lists process IDs from the PID namespace of the procfs mount down to
 * the process's own namespace. Even equal numbers in two columns mean different
 * namespaces. Check dfuse itself, since callers may live in nested namespaces.
 */
static bool
proc_matches_pidns(FILE *fp, pid_t pid)
{
	char line[256];
	int  tgid;
	char extra;

	while (fgets(line, sizeof(line), fp) != NULL) {
		if (strncmp(line, "NStgid:", 7) == 0)
			return strchr(line, '\n') != NULL &&
			       sscanf(line, "NStgid: %d %c", &tgid, &extra) == 1 && tgid == pid;
	}
	return false;
}

/* The fourth fields are the filesystem IDs used by FUSE. */
static bool
read_fs_ids(FILE *fp, uid_t *uid, gid_t *gid)
{
	char         line[256];
	unsigned int id[4];
	bool         have_uid = false;
	bool         have_gid = false;

	while (fgets(line, sizeof(line), fp) != NULL) {
		if (sscanf(line, "Uid: %u %u %u %u", &id[0], &id[1], &id[2], &id[3]) == 4) {
			*uid     = id[3];
			have_uid = true;
		} else if (sscanf(line, "Gid: %u %u %u %u", &id[0], &id[1], &id[2], &id[3]) == 4) {
			*gid     = id[3];
			have_gid = true;
		}
		if (have_uid && have_gid)
			return true;
	}
	return false;
}

static FILE *
open_proc_status(struct dfuse_info *dfuse_info, int proc, const char *path)
{
	int   fd = openat(proc, path, O_RDONLY | O_CLOEXEC);
	FILE *fp = fd < 0 ? NULL : fdopen(fd, "r");

	if (fp == NULL) {
		DFUSE_TRA_DEBUG(dfuse_info, "Cannot read /proc/%s: %d", path, errno);
		if (fd >= 0)
			close(fd);
	}
	return fp;
}

/* Resolve the requesting thread's IDs relative to the same procfs we checked. */
static bool
caller_fs_ids(struct dfuse_info *dfuse_info, pid_t tid, uid_t *uid, gid_t *gid)
{
	struct statfs fs;
	char          path[64];
	FILE         *fp;
	int           proc;
	bool          ok = false;

	proc = open("/proc", O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (proc < 0) {
		DFUSE_TRA_DEBUG(dfuse_info, "Cannot read /proc: %d", errno);
		return false;
	}
	if (fstatfs(proc, &fs) != 0 || fs.f_type != PROC_SUPER_MAGIC) {
		DFUSE_TRA_DEBUG(dfuse_info, "Cannot verify /proc filesystem");
		goto out;
	}

	fp = open_proc_status(dfuse_info, proc, "self/status");
	if (fp == NULL)
		goto out;
	ok = proc_matches_pidns(fp, getpid());
	fclose(fp);
	if (!ok) {
		DFUSE_TRA_DEBUG(dfuse_info, "Cannot verify /proc PID namespace for dfuse");
		goto out;
	}

	snprintf(path, sizeof(path), "%d/task/%d/status", tid, tid);
	fp = open_proc_status(dfuse_info, proc, path);
	if (fp == NULL) {
		ok = false;
		goto out;
	}
	ok = read_fs_ids(fp, uid, gid);
	fclose(fp);
	if (!ok)
		DFUSE_TRA_DEBUG(dfuse_info, "Cannot read filesystem IDs from /proc/%s", path);
out:
	close(proc);
	return ok;
}

/* With ID mapping enabled the kernel omits IDs from ioctl requests. The TID
 * is relative to the mounting process's PID namespace, which is unknown for
 * a pre-mounted device. Never share pool or container handles on uncertainty.
 */
static bool
caller_matches(struct dfuse_info *dfuse_info, const struct fuse_ctx *fc, uid_t uid, gid_t gid)
{
	uid_t fsuid = fc->uid;
	gid_t fsgid = fc->gid;

	if (fsuid == (uid_t)-1 || fsgid == (gid_t)-1) {
		if (dfuse_info->di_fd_mount) {
			DFUSE_TRA_DEBUG(dfuse_info,
					"Callers of a /dev/fd/N mount cannot be identified");
			return false;
		}
		if (fc->pid <= 0) {
			DFUSE_TRA_DEBUG(dfuse_info, "Caller is outside the pid namespace of dfuse");
			return false;
		}
		if (!caller_fs_ids(dfuse_info, fc->pid, &fsuid, &fsgid))
			return false;
	}
	if (fsuid == uid && fsgid == gid)
		return true;

	DFUSE_TRA_DEBUG(dfuse_info, "pid %d does not run as %u:%u (filesystem IDs %u:%u)", fc->pid,
			uid, gid, fsuid, fsgid);
	return false;
}

#endif /* DFUSE_CALLER_H */
