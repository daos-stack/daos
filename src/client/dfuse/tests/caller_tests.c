/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <cmocka.h>
#include <pthread.h>
#include <sys/syscall.h>

/* Use GURT's log facility so the test does not load the DAOS transport stack. */
#include <gurt/debug.h>
#include "dfuse_caller.h"

/* Simulate the credentials sent with an ioctl after negotiating FUSE_ALLOW_IDMAP. */
static struct fuse_ctx
idmap_context(void)
{
	return (struct fuse_ctx){.uid = (uid_t)-1, .gid = (gid_t)-1, .pid = syscall(SYS_gettid)};
}

static void
request_ids(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = {.uid = getuid(), .gid = getgid(), .pid = 0};

	/* With valid credentials no PID lookup is needed. */
	assert_true(caller_matches(&info, &ctx, getuid(), getgid()));
	assert_false(caller_matches(&info, &ctx, getuid() ^ 1, getgid()));
	assert_false(caller_matches(&info, &ctx, getuid(), getgid() ^ 1));
}

static void
matching_caller(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = idmap_context();

	assert_true(caller_matches(&info, &ctx, getuid(), getgid()));
}

static void
different_uid(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = idmap_context();

	assert_false(caller_matches(&info, &ctx, getuid() ^ 1, getgid()));
}

static void
different_gid(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = idmap_context();

	assert_false(caller_matches(&info, &ctx, getuid(), getgid() ^ 1));
}

static void
missing_pid(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = idmap_context();

	ctx.pid = 0;
	assert_false(caller_matches(&info, &ctx, getuid(), getgid()));
}

static void
unreadable_status(void **state)
{
	struct dfuse_info info = {0};
	struct fuse_ctx   ctx  = idmap_context();

	/* Linux PIDs cannot exceed the kernel limit of 2^22. */
	ctx.pid = INT_MAX;
	assert_false(caller_matches(&info, &ctx, getuid(), getgid()));
}

static void
fd_mount(void **state)
{
	struct dfuse_info info = {.di_fd_mount = true};
	struct fuse_ctx   ctx  = idmap_context();

	assert_false(caller_matches(&info, &ctx, getuid(), getgid()));
}

static bool
matches_status(const char *text)
{
	FILE *fp = fmemopen((void *)text, strlen(text), "r");
	bool  match;

	assert_non_null(fp);
	match = proc_matches_pidns(fp, 42);
	fclose(fp);
	return match;
}

static void
pid_namespace(void **state)
{
	assert_true(matches_status("Name:\tdfuse\nNStgid:\t42\n"));
	assert_false(matches_status("NStgid:\t41\n"));
	assert_false(matches_status("NStgid:\t42\t42\n"));
	assert_false(matches_status("NStgid:\t123\t42\n"));
	assert_false(matches_status("NSpid:\t42\n"));
	assert_false(matches_status("NStgid:\t42"));
	assert_false(matches_status("NStgid:\t42 garbage\n"));
}

static void
filesystem_ids(void **state)
{
	char  text[] = "Uid:\t10 11 12 13\nGid:\t20 21 22 23\n";
	FILE *fp     = fmemopen(text, strlen(text), "r");
	uid_t uid;
	gid_t gid;

	assert_non_null(fp);
	assert_true(read_fs_ids(fp, &uid, &gid));
	fclose(fp);
	assert_int_equal(uid, 13);
	assert_int_equal(gid, 23);
}

static void
incomplete_ids(void **state)
{
	char  text[] = "Uid:\t0 0 0 0\nGid:\t0 0 0\n";
	FILE *fp     = fmemopen(text, strlen(text), "r");
	uid_t uid;
	gid_t gid;

	assert_non_null(fp);
	assert_false(read_fs_ids(fp, &uid, &gid));
	fclose(fp);
}

static void *
check_thread(void *arg)
{
	struct dfuse_info info    = {0};
	struct fuse_ctx   ctx     = idmap_context();
	bool             *matched = arg;

	*matched = ctx.pid != getpid() && caller_matches(&info, &ctx, getuid(), getgid());
	return NULL;
}

static void
worker_tid(void **state)
{
	pthread_t thread;
	bool      matched = false;

	assert_int_equal(pthread_create(&thread, NULL, check_thread, &matched), 0);
	assert_int_equal(pthread_join(thread, NULL), 0);
	assert_true(matched);
}

int
main(void)
{
	const struct CMUnitTest tests[] = {
	    cmocka_unit_test(request_ids),    cmocka_unit_test(matching_caller),
	    cmocka_unit_test(different_uid),  cmocka_unit_test(different_gid),
	    cmocka_unit_test(missing_pid),    cmocka_unit_test(unreadable_status),
	    cmocka_unit_test(fd_mount),       cmocka_unit_test(pid_namespace),
	    cmocka_unit_test(filesystem_ids), cmocka_unit_test(incomplete_ids),
	    cmocka_unit_test(worker_tid),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
