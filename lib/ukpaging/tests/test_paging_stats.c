/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/paging.h>
#include <uk/test.h>

static int keep_frame(struct uk_pagetable *pt __unused,
		      __vaddr_t vaddr __unused, __vaddr_t pt_vaddr __unused,
		      unsigned int level __unused, __pte_t *pte __unused,
		      void *ctx __unused)
{
	return 0;
}

UK_TESTCASE(ukpaging, mapped_leaf_count_on_replacement)
{
	const unsigned int level = UK_PAGING_PAGE_LEVEL;
	const unsigned long flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE |
		UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL);
	const __vaddr_t addr = UK_PAGING_PAGE_SIZE;
	struct uk_paging_page_mapx mapx = { .map = keep_frame };
	struct uk_pagetable *active = uk_paging_pt_get_active();
	struct uk_pagetable pt;
	unsigned int i;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(active);
	if (!active)
		return;
	/* Use the active frame allocator with an empty, inactive page table. */
	rc = uk_paging_pt_clone(&pt, active, UK_PAGING_PAGE_FLAG_CLONE_NEW);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_paging_page_map(&pt, addr, UK_PAGING_PADDR_ANY, 1,
				UK_PAGING_PAGE_ATTR_PROT_RW, flags);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_pt;
	UK_TEST_EXPECT_SNUM_EQ(pt.nr_lx_pages[level], 1);
	for (i = 0; i < 64; i++) {
		unsigned long attr = UK_PAGING_PAGE_ATTR_PROT_READ;

		if (i % 2)
			attr = UK_PAGING_PAGE_ATTR_PROT_RW;
		rc = uk_paging_page_mapx(&pt, addr, UK_PAGING_PADDR_ANY, 1,
					 attr, flags, &mapx);
		if (rc)
			break;
	}
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(pt.nr_lx_pages[level], 1);
	rc = uk_paging_page_unmap(&pt, addr, 1, 0);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_ZERO(pt.nr_lx_pages[level]);

free_pt:
	UK_TEST_EXPECT_ZERO(uk_paging_pt_free(&pt, 0));
}

uk_testsuite_register(ukpaging, NULL);
