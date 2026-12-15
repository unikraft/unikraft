/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/mman.h>
#include <errno.h>

#include <uk/test.h>
#include <uk/list.h>
#include <uk/paging.h>
#include <uk/vmem.h>

#define pr_info(fmt, ...)						\
	_uk_printk(UK_PRINT_KLVL_INFO, __NULL, __NULL, 0x0, fmt, ##__VA_ARGS__)

#define pm_bug_on(cond)							\
	do {								\
		if (unlikely(cond))					\
			UK_CRASH("'%s' during test execution.\n",	\
				 STRINGIFY(cond));			\
	} while (0)

static struct uk_vas *vas_init(void)
{
	struct uk_vas *vas = uk_vas_get_active();

	pm_bug_on(vas == __NULL);
	return vas;
}

static void vas_clean(struct uk_vas *vas)
{
	struct uk_vma *vma;
	int restart, rc;

	do {
		restart = 0;
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
			if (vma->name && strcmp("heap", vma->name) == 0)
				continue;

			rc = uk_vma_unmap(vas, vma->start,
					  vma->end - vma->start, 0);
			pm_bug_on(rc != 0);

			restart = 1;
			break;
		}
	} while (restart);
}

UK_TESTCASE(posix_mmap, test_mmap)
{
	struct uk_vas *vas = vas_init();
	void *addr;
	int rc;

	addr = mmap(NULL, 2 * UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	rc = munmap(addr, 2 * UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_ZERO(rc);

	vas_clean(vas);
}

#if CONFIG_LIBPOSIX_MMAP_TEST_OOM
#include <stdlib.h>
#include <uk/falloc.h>
#include <uk/nofault.h>
#include <uk/print.h>

/* Same block size as the reproducer in issue #1989 */
#define OOM_TEST_BLOCK		((1UL << 20) - UK_PAGING_PAGE_SIZE)

/**
 * Case 2 of https://github.com/unikraft/unikraft/issues/1989: once a touched
 * anonymous mapping has taken physical memory, malloc() must not hand out
 * memory that cannot be backed. It has to return NULL instead.
 */
UK_TESTCASE(posix_mmap, test_mmap_then_heap_oom)
{
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	void **blocks = __NULL, **b;
	__sz map_len, probed, heap_len = 0;
	int unbacked = 0;
	void *map;
	int rc;

	pm_bug_on(!pt || !pt->fa);

	map_len = UK_PAGING_PAGE_ALIGN_DOWN(pt->fa->free_memory / 2);
	map = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(map != MAP_FAILED);
	if (map == MAP_FAILED)
		return;

	probed = uk_nofault_probe_rw((__vaddr_t)map, map_len, 0);
	UK_TEST_EXPECT_SNUM_EQ(probed, map_len);

	/* Fill the heap. Probe each block instead of writing it directly, so
	 * that an unbacked block makes the test fail instead of crashing.
	 */
	for (;;) {
		b = malloc(OOM_TEST_BLOCK);
		if (!b)
			break;

		probed = uk_nofault_probe_rw((__vaddr_t)b, OOM_TEST_BLOCK, 0);
		if (probed != OOM_TEST_BLOCK) {
			unbacked = 1;
			free(b);
			break;
		}

		/* Chain the blocks through their (backed) first word */
		*b = blocks;
		blocks = b;
		heap_len += OOM_TEST_BLOCK;
	}

	/* Give memory back before reporting, printing may need some */
	while (blocks) {
		b = blocks;
		blocks = *b;
		free(b);
	}
	rc = munmap(map, map_len);

	uk_pr_info("Touched %" __PRIsz " MiB of mmap(), then got %" __PRIsz
		" MiB of backed heap%s\n", map_len >> 20, heap_len >> 20,
		unbacked ? " before malloc() returned unbacked memory" : "");

	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_ZERO(unbacked);
}
#endif /* CONFIG_LIBPOSIX_MMAP_TEST_OOM */

uk_testsuite_register(posix_mmap, NULL);
