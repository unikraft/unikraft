/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/posix-time.h>
#include <uk/test.h>
#include <uk/timeutil.h>

#include "../../uktimeconv/tests/deadline_probe.h"

static void wake_sleeper(struct deadline_probe *probe)
{
	uk_thread_wake(probe->target);
}

UK_TESTCASE(posix_time, nanosleep_caps_large_deadlines)
{
	const struct timespec requests[] = {
		{ .tv_sec = __SNSEC_MAX },
		{ .tv_sec = 1ULL << 55 },
		uk_time_spec_from_nsec(__SNSEC_MAX),
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(requests); i++) {
		struct deadline_probe probe;
		struct timespec remaining = { 0 };
		int ret;

		if (!deadline_probe_start(&probe, wake_sleeper, NULL)) {
			UK_TEST_EXPECT(false);
			return;
		}
		ret = uk_sys_nanosleep(&requests[i], &remaining);
		deadline_probe_end(&probe);
		UK_TEST_EXPECT_SNUM_EQ(probe.observed, __SNSEC_MAX);
		UK_TEST_EXPECT_SNUM_EQ(ret, -EINTR);
		UK_TEST_EXPECT(uk_time_spec_canonical(&remaining));
		UK_TEST_EXPECT_SNUM_GT(remaining.tv_sec, 0);
	}
}

uk_testsuite_register(posix_time, NULL);
