/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <uk/essentials.h>
#include <uk/list.h>
#include <uk/mutex.h>
#include <uk/posix-fdtab.h>
#include <uk/test.h>
#include <vfscore/dentry.h>
#include <vfscore/file.h>
#include <vfscore/vnode.h>

extern int fdalloc(struct vfscore_file *fp, int *newfd);

struct close_test_state {
	int fsync_err;
	int close_err;
	int close_calls;
};

static int mock_vop_fsync(struct vnode *vp, struct vfscore_file *fp __unused)
{
	struct close_test_state *st = vp->v_data;

	return st->fsync_err;
}

static int mock_vop_close(struct vnode *vp, struct vfscore_file *fp __unused)
{
	struct close_test_state *st = vp->v_data;

	st->close_calls++;
	return st->close_err;
}

static struct vnops mock_vnops = {
	.vop_fsync = mock_vop_fsync,
	.vop_close = mock_vop_close,
};

struct close_test_fixture {
	struct close_test_state st;
	struct vnode vp;
	struct dentry dp;
};

static struct vfscore_file *make_test_file(struct close_test_fixture *fix,
					   int fsync_err, int close_err)
{
	struct vfscore_file *fp;

	memset(fix, 0, sizeof(*fix));
	fix->st.fsync_err = fsync_err;
	fix->st.close_err = close_err;

	uk_mutex_init(&fix->vp.v_lock);
	fix->vp.v_op = &mock_vnops;
	fix->vp.v_data = &fix->st;

	/* Hold an extra ref so drele() decrements without freeing fix->dp */
	fix->dp.d_vnode = &fix->vp;
	fix->dp.d_refcnt = 2;

	fp = calloc(1, sizeof(*fp));
	if (!fp)
		return NULL;

	fp->f_count = 1;
	fp->f_dentry = &fix->dp;
	uk_mutex_init(&fp->f_lock);
	UK_INIT_LIST_HEAD(&fp->f_ep);

	return fp;
}

UK_TESTCASE(vfscore_close, close_success)
{
	struct close_test_fixture fix;
	struct vfscore_file *fp = make_test_file(&fix, 0, 0);
	int fd = -1;
	int rc;

	UK_TEST_EXPECT_ZERO(fdalloc(fp, &fd));
	rc = uk_sys_close(fd);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(fix.st.close_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_close(fd), -EBADF);
}

UK_TESTCASE(vfscore_close, close_propagates_fsync_error)
{
	struct close_test_fixture fix;
	struct vfscore_file *fp = make_test_file(&fix, EIO, 0);
	int fd = -1;
	int rc;

	UK_TEST_EXPECT_ZERO(fdalloc(fp, &fd));
	rc = uk_sys_close(fd);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EIO);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_close(fd), -EBADF);
}

UK_TESTCASE(vfscore_close, close_propagates_vop_close_error)
{
	struct close_test_fixture fix;
	struct vfscore_file *fp = make_test_file(&fix, 0, EIO);
	int fd = -1;
	int rc;

	UK_TEST_EXPECT_ZERO(fdalloc(fp, &fd));
	rc = uk_sys_close(fd);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EIO);
	UK_TEST_EXPECT_SNUM_EQ(fix.st.close_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_close(fd), -EBADF);
}

UK_TESTCASE(vfscore_close, close_dup_reports_error_on_last_fd)
{
	struct close_test_fixture fix;
	struct vfscore_file *fp = make_test_file(&fix, 0, EIO);
	int fd1 = -1;
	int fd2;

	UK_TEST_EXPECT_ZERO(fdalloc(fp, &fd1));
	fd2 = uk_sys_dup(fd1);
	UK_TEST_EXPECT_SNUM_GE(fd2, 0);

	UK_TEST_EXPECT_ZERO(uk_sys_close(fd1));
	UK_TEST_EXPECT_SNUM_EQ(fix.st.close_calls, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_close(fd2), -EIO);
	UK_TEST_EXPECT_SNUM_EQ(fix.st.close_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);
}

UK_TESTCASE(vfscore_close, fdrop_return_values)
{
	struct close_test_fixture fix;
	struct vfscore_file *fp = make_test_file(&fix, 0, 0);

	fhold(fp);
	UK_TEST_EXPECT_SNUM_EQ(fdrop(fp), 0);
	UK_TEST_EXPECT_SNUM_EQ(fdrop(fp), 1);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);

	/* EPERM (1) must be returned negated so it never collides with 1 */
	fp = make_test_file(&fix, 0, EPERM);
	UK_TEST_EXPECT_SNUM_EQ(fdrop(fp), -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(fix.dp.d_refcnt, 1);
}

uk_testsuite_register(vfscore_close, NULL);
