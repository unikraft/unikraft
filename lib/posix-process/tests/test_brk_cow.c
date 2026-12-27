/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/atomic.h>
#include <uk/test.h>
#include <uk/vmem/process.h>

#include "../process.h"

static void brk_test_activate(struct uk_vas *vas)
{
	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot switch brk test address space\n");
}

UK_TESTCASE(posix_brk_cow, clone_heap_mapping)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	struct posix_process process = { 0 };
	unsigned int *words;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	brk_test_activate(src);
	rc = pprocess_brk_init_zone(&process);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc) {
		brk_test_activate(kernel);
		goto put;
	}
	words = process.brk_ctx.base;
	uk_store_n(&words[0], 11);
	uk_store_n(&words[1], 22);
	brk_test_activate(kernel);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	brk_test_activate(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&words[0]), 11);
	uk_store_n(&words[0], 33);
	brk_test_activate(src);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&words[0]), 11);
	uk_store_n(&words[1], 44);
	brk_test_activate(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&words[0]), 33);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&words[1]), 22);
	brk_test_activate(kernel);
	uk_vas_put(dst);
put:
	uk_vas_put(src);
}

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(posix_brk_cow, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
