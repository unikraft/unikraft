/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Tests that the heap set up by ukboot with LIBUKBOOT_HEAP_BACKED_SIZE grows on
 * demand through all free physical memory, and that every block it hands out
 * is backed. See https://github.com/unikraft/unikraft/issues/1989
 */

#include <uk/alloc.h>
#include <uk/falloc.h>
#include <uk/nofault.h>
#include <uk/paging.h>
#include <uk/print.h>
#include <uk/test.h>

/* Same block size as the reproducer in issue #1989 */
#define HEAP_TEST_BLOCK		((1UL << 20) - UK_PAGING_PAGE_SIZE)
#define HEAP_TEST_BACKED	((__sz)CONFIG_LIBUKBOOT_HEAP_BACKED_SIZE << 20)

/* Memory the heap cannot use: allocator metadata, the last growth that does
 * not fit anymore, the free memory margin of heap growth, and page tables
 */
#define HEAP_TEST_SLACK(reachable)	((reachable) / 10 + (16UL << 20))

UK_TESTCASE(ukboot_heap, test_heap_grow_until_oom)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	struct uk_alloc *a = _uk_alloc_head;	/* the heap of ukboot */
	void **blocks = __NULL, **b;
	__sz reachable, got = 0, probed;
	int unbacked = 0;

	UK_TEST_EXPECT_NOT_NULL(a);
	UK_TEST_EXPECT_NOT_NULL(pt);
	if (!a || !pt)
		return;

	/* ukboot must have installed its grow callback on the heap */
	UK_TEST_EXPECT_NOT_NULL(a->grow);

	/* What the heap can reach: its own free memory plus all free frames */
	reachable = (__sz)uk_alloc_availmem(a) + pt->fa->free_memory;

	/* Fill the heap. Probe each block instead of writing it directly, so
	 * that an unbacked block makes the test fail instead of crashing.
	 */
	for (;;) {
		b = uk_malloc(a, HEAP_TEST_BLOCK);
		if (!b)
			break;

		probed = uk_nofault_probe_rw((__vaddr_t)b, HEAP_TEST_BLOCK, 0);
		if (probed != HEAP_TEST_BLOCK) {
			unbacked = 1;
			uk_free(a, b);
			break;
		}

		/* Chain the blocks through their (backed) first word */
		*b = blocks;
		blocks = b;
		got += HEAP_TEST_BLOCK;
	}

	/* Give memory back before reporting, printing may need some */
	while (blocks) {
		b = blocks;
		blocks = *b;
		uk_free(a, b);
	}

	uk_pr_info("Heap grew to %" __PRIsz " MiB of %" __PRIsz
		   " MiB reachable (%" __PRIsz " MiB backed at boot)%s\n",
		   got >> 20, reachable >> 20, HEAP_TEST_BACKED >> 20,
		   unbacked ? ", then returned unbacked memory" : "");

	/* Every block must have been backed */
	UK_TEST_EXPECT_ZERO(unbacked);

	/* The heap must have grown through (almost) all reachable memory */
	UK_TEST_EXPECT(got + HEAP_TEST_SLACK(reachable) >= reachable);

	/* ...which is beyond its initial size, if there was enough memory */
	if (reachable > 2 * HEAP_TEST_BACKED)
		UK_TEST_EXPECT(got > HEAP_TEST_BACKED);
}

uk_testsuite_register(ukboot_heap, NULL);
