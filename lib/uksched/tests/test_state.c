/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/thread.h>
#include <uk/test.h>

UK_TESTCASE(uksched_state, blocked_flags)
{
	struct uk_thread thread = { .flags = UK_THREADF_AUXSP };
	int blocked;

	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_NOT_ZERO(blocked);

	thread.flags |= UK_THREADF_RUNNABLE;
	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_ZERO(blocked);

	thread.flags = UK_THREADF_EXITED;
	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_ZERO(blocked);
}

uk_testsuite_register(uksched_state, NULL);
