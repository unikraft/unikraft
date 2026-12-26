/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/test.h>

#include "../process.h"

UK_TESTCASE(posix_process, pid_lookup_bounds)
{
	UK_TEST_EXPECT_NULL(pid2pprocess(-1));
	UK_TEST_EXPECT_NULL(pid2pprocess(TIDMAP_SIZE));
}

uk_testsuite_register(posix_process, NULL);
