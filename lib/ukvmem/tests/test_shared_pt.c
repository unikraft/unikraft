/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/paging.h>
#include <uk/test.h>

UK_TESTCASE(shared_pt, follow_shared_root_updates)
{
	struct uk_pagetable *active = uk_paging_pt_get_active();
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz span = UK_PAL_PAGE_Lx_SIZE(UK_PAL_PT_LEVELS - 1);
	const __vaddr_t first = span;
	const __vaddr_t second = first + UK_PAGING_PAGE_SIZE;
	struct uk_pagetable source, shared, copy;
	unsigned int level;
	__pte_t pte;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(active);
	if (!active)
		return;
	rc = uk_paging_pt_clone(&source, active, UK_PAGING_PAGE_FLAG_CLONE_NEW);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_paging_page_map(&source, first, UK_PAGING_PADDR_ANY, 1, rw, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_source;
	rc = uk_paging_pt_clone_shared(&shared, &source, first, span);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_source;
	rc = uk_paging_pt_clone(&copy, &source, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_shared;

	/* A deep copy made at the same time does not see later mappings. */
	rc = uk_paging_page_map(&source, second, UK_PAGING_PADDR_ANY, 1, rw, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc) {
		level = UK_PAL_PAGE_LEVEL;
		rc = uk_pt_walk(&shared.pt, second, &level, NULL, &pte);
		UK_TEST_EXPECT_ZERO(rc);
		UK_TEST_EXPECT(!rc && UK_PAL_PT_Lx_PTE_PRESENT(pte, level));
		level = UK_PAL_PAGE_LEVEL;
		rc = uk_pt_walk(&copy.pt, second, &level, NULL, &pte);
		UK_TEST_EXPECT_ZERO(rc);
		UK_TEST_EXPECT(!rc && !UK_PAL_PT_Lx_PTE_PRESENT(pte, level));
	}
	rc = uk_paging_pt_free(&copy, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_PTR_EQ(uk_paging_pt_get_owner(&shared, first), &source);
	rc = uk_paging_page_unmap(&shared, first, 1, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EXDEV);

	/* Removing the leaves must leave the shared root link in place. */
	rc = uk_paging_page_unmap(&source, first, 2, 0);
	UK_TEST_EXPECT_ZERO(rc);
	level = UK_PAL_PT_LEVELS - 1;
	rc = uk_pt_walk(&source.pt, first, &level, NULL, &pte);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(!rc && UK_PAL_PT_Lx_PTE_PRESENT(pte, level));

	rc = uk_paging_pt_free(&source, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EBUSY);
	if (!rc)
		return;
free_shared:
	rc = uk_paging_pt_free(&shared, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	UK_TEST_EXPECT_ZERO(rc);
free_source:
	UK_TEST_EXPECT_ZERO(uk_paging_pt_free(&source, 0));
}

UK_TESTCASE(shared_pt, free_final_shared_root_entry)
{
	const unsigned int root = UK_PAL_PT_LEVELS - 1;
	const __sz span = UK_PAL_PAGE_Lx_SIZE(root);
	const __vaddr_t last =
		UK_PAL_PAGE_Lx_ALIGN_DOWN(UK_PAL_DIRECTMAP_AREA_END, root);
	const unsigned int slots = UK_PAL_PT_Lx_PTES(root);
	struct uk_pagetable *active = uk_paging_pt_get_active();
	struct uk_pagetable source, shared;
	unsigned int level = UK_PAL_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(active);
	if (!active)
		return;
	UK_TEST_EXPECT(UK_PAL_PT_Lx_IDX(last, root) == slots - 1);
	rc = uk_paging_pt_clone(&source, active, UK_PAGING_PAGE_FLAG_CLONE_NEW);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_paging_page_map(&source, last, UK_PAGING_PADDR_ANY, 1,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_source;
	rc = uk_paging_pt_clone_shared(&shared, &source, last, span);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_source;

	/* With assertions enabled, reading past the root fails in libukpt. */
	rc = uk_paging_pt_free(&shared, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_pt_walk(&source.pt, last, &level, NULL, &pte);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(!rc && UK_PAL_PT_Lx_PTE_PRESENT(pte, level));

free_source:
	UK_TEST_EXPECT_ZERO(uk_paging_pt_free(&source, 0));
}

/* Run before the legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(shared_pt, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
