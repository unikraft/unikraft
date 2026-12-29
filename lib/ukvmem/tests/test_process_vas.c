/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/crash.h>
#include <uk/falloc.h>
#include <uk/nofault.h>
#include <uk/plat/memory.h>
#include <uk/test.h>
#include <uk/vmem/process.h>

static __paddr_t test_backing(struct uk_vas *vas, __vaddr_t addr)
{
	unsigned int level = UK_PAL_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	rc = uk_pt_walk(&vas->pt->pt, addr, &level, NULL, &pte);
	if (rc || !UK_PAL_PT_Lx_PTE_PRESENT(pte, level))
		return UK_PAGING_PADDR_INV;
	return UK_PAL_PT_Lx_PTE_PADDR(pte, level);
}

UK_TESTCASE(process_vas, omit_reserved_platform_mappings)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct ukplat_memregion_desc *mrd;
	struct uk_vas *child;
	bool reserved_holes = true;
	__vaddr_t last;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	if (!kernel)
		return;
	rc = uk_vas_create_process(kernel->a, &child);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_RESERVED, 0, 0) {
		if (mrd->vbase < UK_VAS_PROCESS_BASE ||
		    mrd->vbase >= UK_VAS_PROCESS_END || !mrd->pg_count ||
		    mrd->pg_count > (UK_VAS_PROCESS_END - mrd->vbase) /
				     UK_PAGING_PAGE_SIZE)
			continue;
		last = mrd->vbase + (mrd->pg_count - 1) * UK_PAGING_PAGE_SIZE;
		reserved_holes &= test_backing(child, mrd->vbase) ==
				  UK_PAGING_PADDR_INV;
		reserved_holes &= test_backing(child, last) ==
				  UK_PAGING_PADDR_INV;
		reserved_holes &= test_backing(kernel, mrd->vbase) ==
				  mrd->pbase;
	}
	UK_TEST_EXPECT(reserved_holes);
	uk_vas_put(child);
}

UK_TESTCASE(process_vas, fixed_and_automatic_bounds)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz size = 3 * UK_PAGING_PAGE_SIZE;
	const __vaddr_t end = UK_VAS_PROCESS_BASE + size;
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_vas *vas;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__paddr_t backing;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	if (!kernel)
		return;
	rc = uk_vas_create_process(kernel->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vas_set_bounds(vas, UK_VAS_PROCESS_BASE, end);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	rc = uk_vma_map_anon(vas, &addr, size, rw, UK_VMA_MAP_POPULATE, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	UK_TEST_EXPECT(addr == UK_VAS_PROCESS_BASE);
	backing = test_backing(vas, addr);
	UK_TEST_EXPECT(backing != UK_PAGING_PADDR_INV);

	addr = UK_PAGING_VADDR_ANY;
	rc = uk_vma_reserve(vas, &addr, UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	addr = UK_VAS_PROCESS_BASE - UK_PAGING_PAGE_SIZE;
	rc = uk_vma_map_anon(vas, &addr, 2 * UK_PAGING_PAGE_SIZE, rw,
			     UK_VMA_MAP_REPLACE, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	addr = end - UK_PAGING_PAGE_SIZE;
	rc = uk_vma_map_anon(vas, &addr, 2 * UK_PAGING_PAGE_SIZE, rw,
			     UK_VMA_MAP_REPLACE, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	UK_TEST_EXPECT(test_backing(vas, UK_VAS_PROCESS_BASE) == backing);
	UK_TEST_EXPECT(test_backing(vas, end - UK_PAGING_PAGE_SIZE) !=
		       UK_PAGING_PADDR_INV);
	rc = uk_vas_set_bounds(vas, UK_VAS_PROCESS_BASE, end);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EBUSY);
put:
	uk_vas_put(vas);
}

struct process_alloc_probe {
	struct uk_alloc allocator;
	struct uk_alloc *backing;
	unsigned int allocations, frees;
	bool fail;
};

static void *process_probe_malloc(struct uk_alloc *a, __sz size)
{
	struct process_alloc_probe *probe;
	void *ptr;

	probe = __containerof(a, struct process_alloc_probe, allocator);
	if (probe->fail)
		return NULL;
	ptr = uk_malloc(probe->backing, size);
	if (ptr)
		probe->allocations++;
	return ptr;
}

static void process_probe_free(struct uk_alloc *a, void *ptr)
{
	struct process_alloc_probe *probe;

	probe = __containerof(a, struct process_alloc_probe, allocator);
	uk_free(probe->backing, ptr);
	probe->frees++;
}

static void *process_probe_palloc(struct uk_alloc *a, unsigned long pages)
{
	struct process_alloc_probe *probe;

	probe = __containerof(a, struct process_alloc_probe, allocator);
	return uk_palloc(probe->backing, pages);
}

static void process_probe_pfree(struct uk_alloc *a, void *ptr,
				unsigned long pages)
{
	struct process_alloc_probe *probe;

	probe = __containerof(a, struct process_alloc_probe, allocator);
	uk_pfree(probe->backing, ptr, pages);
}

UK_TESTCASE(process_vas, reject_occupied_application_branch)
{
	struct process_alloc_probe probe = {
		.allocator = {
			.malloc = process_probe_malloc,
			.free = process_probe_free,
			.palloc = process_probe_palloc,
			.pfree = process_probe_pfree,
		},
		.fail = true,
	};
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_vas *result;
	unsigned int users;
	__paddr_t saved;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	if (!kernel)
		return;
	probe.backing = kernel->a;
	rc = uk_vas_create_process(&probe.allocator, &result);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	UK_TEST_EXPECT_NULL(result);
	if (result)
		uk_vas_put(result);
	probe.fail = false;

	/* A raw leaf in the source forces rollback after cloning the root. */
	rc = uk_paging_page_map(kernel->pt, UK_VAS_PROCESS_BASE,
				UK_PAGING_PADDR_ANY, 1,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	saved = test_backing(kernel, UK_VAS_PROCESS_BASE);
	users = kernel->pt->shared_users;
	rc = uk_vas_create_process(&probe.allocator, &result);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOTSUP);
	UK_TEST_EXPECT_NULL(result);
	if (result)
		uk_vas_put(result);
	UK_TEST_EXPECT_SNUM_EQ(probe.allocations, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, 1);
	UK_TEST_EXPECT_SNUM_EQ(kernel->pt->shared_users, users);
	UK_TEST_EXPECT(test_backing(kernel, UK_VAS_PROCESS_BASE) == saved);
	rc = uk_paging_page_unmap(kernel->pt, UK_VAS_PROCESS_BASE, 1, 0);
	UK_TEST_EXPECT_ZERO(rc);
}

UK_TESTCASE(process_vas, invalidate_shared_local_translation)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz size = UK_PAGING_PAGE_SIZE;
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_vas *child;
	struct uk_falloc *fa;
	__u64 *word;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__paddr_t first, second;
	__u64 value = 0;
	bool mapped = false;
	int rc;

	UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
	if (!kernel || uk_vas_get_active() != kernel)
		return;
	rc = uk_vas_create_process(kernel->a, &child);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	fa = kernel->pt->fa;
	first = uk_falloc(fa, 1);
	second = uk_falloc(fa, 1);
	UK_TEST_EXPECT(first != UK_PAGING_PADDR_INV);
	UK_TEST_EXPECT(second != UK_PAGING_PADDR_INV);
	if (first == UK_PAGING_PADDR_INV || second == UK_PAGING_PADDR_INV)
		goto free_frames;
	*(__u64 *)uk_pt_frame_vaddr(first) = 1;
	*(__u64 *)uk_pt_frame_vaddr(second) = 2;
	rc = uk_vma_map_dma(kernel, &addr, size, rw, UK_VMA_MAP_POPULATE,
			    NULL, first);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_frames;
	mapped = true;
	word = (__u64 *)addr;
	rc = uk_vas_set_active(child);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto unmap;
	UK_TEST_EXPECT(uk_nofault_try_read_nopaging(value, word));
	UK_TEST_EXPECT_SNUM_EQ(value, 1);
	rc = uk_vma_unmap(kernel, addr, size, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc) {
		rc = uk_vma_map_dma(kernel, &addr, size, rw,
				    UK_VMA_MAP_POPULATE, NULL, second);
		UK_TEST_EXPECT_ZERO(rc);
		mapped = !rc;
		if (mapped) {
			bool read = uk_nofault_try_read_nopaging(value, word);

			UK_TEST_EXPECT(read);
			UK_TEST_EXPECT_SNUM_EQ(value, 2);
		}
	}
	if (unlikely(uk_vas_set_active(kernel)))
		UK_CRASH("Cannot restore kernel address space\n");
unmap:
	if (mapped) {
		rc = uk_vma_unmap(kernel, addr, size, 0);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto put;
	}
free_frames:
	if (first != UK_PAGING_PADDR_INV)
		uk_ffree(fa, first, 1);
	if (second != UK_PAGING_PADDR_INV)
		uk_ffree(fa, second, 1);
put:
	uk_vas_put(child);
}

/* Run before the legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(process_vas, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
