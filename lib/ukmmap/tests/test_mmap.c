/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE

#include <sys/mman.h>
#include <uk/vmem.h>
#include <uk/test.h>

UK_TESTCASE(ukmmap, test_mmap)
{
	void *addr;
	int rc;

	addr = mmap(NULL, 2 * UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	rc = munmap(addr, 2 * UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_ZERO(rc);
}

/* mmap() returns the hint if it lies in a region that is still mapped */
static int is_mapped(void *addr)
{
	void *ret;

	ret = mmap(addr, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ret != addr && ret != MAP_FAILED)
		munmap(ret, UK_PAGING_PAGE_SIZE);

	return ret == addr;
}

UK_TESTCASE(ukmmap, test_munmap_keeps_other_regions)
{
	void *addr[3];
	unsigned int i;

	for (i = 0; i < 3; i++) {
		addr[i] = mmap(NULL, 2 * UK_PAGING_PAGE_SIZE,
			       PROT_READ | PROT_WRITE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		UK_TEST_ASSERT(addr[i] != MAP_FAILED);
	}

	/* Remove the region in the middle, then the last one */
	UK_TEST_EXPECT_ZERO(munmap(addr[1], 2 * UK_PAGING_PAGE_SIZE));
	UK_TEST_EXPECT(is_mapped(addr[0]));
	UK_TEST_EXPECT(is_mapped(addr[2]));

	UK_TEST_EXPECT_ZERO(munmap(addr[2], 2 * UK_PAGING_PAGE_SIZE));
	UK_TEST_EXPECT(is_mapped(addr[0]));

	UK_TEST_EXPECT_ZERO(munmap(addr[0], 2 * UK_PAGING_PAGE_SIZE));
}

uk_testsuite_register(ukmmap, NULL);
