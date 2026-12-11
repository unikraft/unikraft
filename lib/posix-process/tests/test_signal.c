/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <signal.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"

/* Signal 0 only checks that the target exists and may be signaled, nothing
 * must be queued. Queueing it used to write through the uninitialized
 * sigqueue.list_head[0].
 *
 * The test runner is not a POSIX thread, so target the init process and its
 * main thread instead of the calling ones.
 */

UK_TESTCASE(posix_process_signal, kill_init_pid_with_signal_0)
{
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_kill, UK_PID_INIT, 0), 0);
}

UK_TESTCASE(posix_process_signal, kill_pid_0_with_signal_0)
{
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_kill, 0, 0), 0);
}

UK_TESTCASE(posix_process_signal, kill_all_with_signal_0)
{
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_kill, -1, 0), 0);
}

UK_TESTCASE(posix_process_signal, kill_negative_pid_with_signal_0)
{
	/* Process groups are not supported, so this falls back to every
	 * process. Linux would return -ESRCH for a nonexistent group.
	 */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_kill, -99999, 0), 0);
}

static int init_tid(void)
{
	struct posix_process *pproc = pid2pprocess(UK_PID_INIT);
	struct posix_thread *pthread, *pthreadn;

	if (!pproc)
		return -1;

	uk_pprocess_foreach_pthread(pproc, pthread, pthreadn)
		return pthread->tid;

	return -1;
}

UK_TESTCASE(posix_process_signal, tkill_init_thread_with_signal_0)
{
	int tid = init_tid();

	UK_TEST_EXPECT_SNUM_GT(tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_tkill, tid, 0), 0);
}

UK_TESTCASE(posix_process_signal, tkill_rejects_invalid_signal)
{
	int tid = init_tid();

	UK_TEST_EXPECT_SNUM_GT(tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_tkill, tid, -1), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_tkill, tid, SIGRTMAX + 1),
			       -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_tkill, tid, 1000), -EINVAL);
}

UK_TESTCASE(posix_process_signal, tgkill_rejects_invalid_signal)
{
	int tid = init_tid();

	UK_TEST_EXPECT_SNUM_GT(tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r(SYS_tgkill, UK_PID_INIT, tid,
					    SIGRTMAX + 1), -EINVAL);
}

uk_testsuite_register(posix_process_signal, NULL);
