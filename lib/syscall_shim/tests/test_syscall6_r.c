/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <sys/utsname.h>

#include <uk/syscall.h>
#include <uk/test.h>

UK_TESTCASE(syscall6_r, dispatch_c)
{
	struct utsname name = { 0 };
	long rc;

	rc = uk_syscall6_r(SYS_uname, (long)(&name), 0, 0, 0, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(name.sysname[0] != '\0');
}

UK_TESTCASE(syscall6_r, raw_errors)
{
	int saved_errno = errno;
	long missing = uk_syscall_r(-1);
	long unsupported, invalid;
	int syscall_errno;

	errno = EINTR;
	unsupported = uk_syscall6_r(-1, 0, 0, 0, 0, 0, 0);
	invalid = uk_syscall6_r(SYS_uname, 0, 0, 0, 0, 0, 0);
	syscall_errno = errno;
	errno = saved_errno;
	UK_TEST_EXPECT_SNUM_EQ(unsupported, missing);
	UK_TEST_EXPECT_SNUM_EQ(invalid, -EFAULT);
	UK_TEST_EXPECT_SNUM_EQ(syscall_errno, EINTR);
}

UK_TESTCASE(syscall6_r, dispatch_execenv)
{
	struct ukarch_execenv execenv = { 0 };
	struct utsname name = { 0 };
	long rc;

	_UK_EXECENV_REGS_SET(&execenv, __syscall_rsyscall, SYS_uname);
	_UK_EXECENV_REGS_SET(&execenv, __syscall_rarg0, (__uptr)(&name));
	rc = uk_syscall6_r_e(&execenv);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(name.sysname[0] != '\0');
}

uk_testsuite_register(syscall6_r, NULL);
