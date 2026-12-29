/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/semaphore.h>
#include <uk/test.h>

#include "../../uktimeconv/tests/deadline_probe.h"

static void release_semaphore(struct deadline_probe *probe)
{
	uk_semaphore_up(probe->arg);
}

UK_TESTCASE(uklock_semaphore, timeout_caps_the_scheduler_deadline)
{
	struct deadline_probe probe;
	struct uk_semaphore sem;
	__nsec elapsed;

	uk_semaphore_init(&sem, 0);
	if (!deadline_probe_start(&probe, release_semaphore, &sem)) {
		UK_TEST_EXPECT(false);
		return;
	}
	elapsed = uk_semaphore_down_to(&sem, __SNSEC_MAX);
	deadline_probe_end(&probe);
	UK_TEST_EXPECT_SNUM_EQ(probe.observed, __SNSEC_MAX);
	UK_TEST_EXPECT(elapsed != __NSEC_MAX);
}

uk_testsuite_register(uklock_semaphore, NULL);
