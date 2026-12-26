/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/intctlr.h>
#include <uk/test.h>

#if CONFIG_LIBUKINTCTLR_XPIC
/* The first 32 of the 256 vectors are reserved for exceptions. */
#define FIRST_INVALID_IRQ	(256U - 32U)
#elif CONFIG_LIBUKINTCTLR_GIC
/* INTIDs 1020 through 1023 are reserved on GIC. */
#define FIRST_INVALID_IRQ	1020U
#endif

static int test_handler(void *arg __unused)
{
	return 0;
}

UK_TESTCASE(ukintctlr_irq_limits, reject_first_invalid_irq)
{
	int rc;

	rc = uk_intctlr_irq_unregister(FIRST_INVALID_IRQ, test_handler);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EINVAL);
	if (rc != -EINVAL)
		return;

	rc = uk_intctlr_irq_register(FIRST_INVALID_IRQ, test_handler, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EINVAL);
}

UK_TESTCASE(ukintctlr_irq_limits, accept_last_valid_irq)
{
	int rc;

	/* A valid IRQ with no matching handler reports an absent handler. */
	rc = uk_intctlr_irq_unregister(FIRST_INVALID_IRQ - 1, test_handler);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOENT);
}

uk_testsuite_register(ukintctlr_irq_limits, NULL);
