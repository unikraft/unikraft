/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/isr/mbox.h>
#include <uk/lcpu.h>
#include <uk/mbox.h>
#include <uk/test.h>

UK_TESTCASE(ukmpi_mbox, thread_and_isr_share_fifo)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_mbox *mbox;
	unsigned int first, second;
	unsigned long irqf;
	void *message = NULL;
	int rc;

	mbox = uk_mbox_create(a, 2);
	UK_TEST_EXPECT_NOT_NULL(mbox);
	if (!mbox)
		return;

	UK_TEST_EXPECT_SNUM_EQ(uk_mbox_recv_try(mbox, &message), -ENOMSG);
	UK_TEST_EXPECT_ZERO(uk_mbox_post_try(mbox, &first));
	irqf = uk_lcpu_save_irqf();
	rc = uk_mbox_post_try_isr(mbox, &second);
	uk_lcpu_restore_irqf(irqf);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(uk_mbox_post_try(mbox, &first), -ENOBUFS);

	irqf = uk_lcpu_save_irqf();
	rc = uk_mbox_recv_try_isr(mbox, &message);
	uk_lcpu_restore_irqf(irqf);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_PTR_EQ(message, &first);
	UK_TEST_EXPECT_ZERO(uk_mbox_recv_try(mbox, &message));
	UK_TEST_EXPECT_PTR_EQ(message, &second);
	UK_TEST_EXPECT_SNUM_EQ(uk_mbox_recv_try(mbox, &message), -ENOMSG);

	uk_mbox_free(a, mbox);
}

uk_testsuite_register(ukmpi_mbox, NULL);
