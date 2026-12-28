/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/arch.h>
#include <uk/crash.h>
#include <uk/lcpu.h>
#include <uk/plat/memory.h>
#include <uk/vmem/process.h>

#if CONFIG_LIBUKVMEM_ANON_COW
#include "cow.h"
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

struct process_vas {
	struct uk_vas vas;
	struct uk_pagetable pt;
};

static void process_vas_free_pt(struct process_vas *process)
{
	int rc;

	/* VMA teardown releases application frames. Other leaves, including
	 * the direct map, still alias kernel-owned memory.
	 */
	rc = uk_paging_pt_free(&process->pt, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	if (unlikely(rc))
		UK_CRASH("Cannot release process page tables: %d\n", rc);
}

static void process_vas_release(struct uk_vas *vas)
{
	struct process_vas *process;
	struct uk_alloc *resident = vas->a;

	process = __containerof(vas, struct process_vas, vas);
	uk_vas_destroy(vas);
#if CONFIG_LIBUKVMEM_ANON_COW
	vmem_cow_fini(vas);
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	process_vas_free_pt(process);
	uk_free(resident, process);
}

static bool process_vas_kernel_layout(struct uk_vas *kernel)
{
	const __vaddr_t heap_base = CONFIG_LIBUKBOOT_HEAP_BASE;
	const __vaddr_t vma_base = CONFIG_LIBUKVMEM_DEFAULT_BASE;

	/* The boot heap backs kernel objects and TLS. The stack and DMA
	 * allocators place VMAs in that same bounded address space.
	 */
	if (!kernel || kernel->range_start ||
	    kernel->range_end != UK_VAS_KERNEL_END ||
	    heap_base >= UK_VAS_KERNEL_END || vma_base >= UK_VAS_KERNEL_END ||
	    uk_arch_read_sp() >= UK_VAS_KERNEL_END ||
	    uk_lcpu_tlsp_get() >= UK_VAS_KERNEL_END)
		return false;
#ifdef CONFIG_LIBUKVMEM_STACK_BASE
	if (CONFIG_LIBUKVMEM_STACK_BASE >= UK_VAS_KERNEL_END)
		return false;
#endif /* CONFIG_LIBUKVMEM_STACK_BASE */
#ifdef CONFIG_LIBUKVMEM_DMA_BASE
	if (CONFIG_LIBUKVMEM_DMA_BASE >= UK_VAS_KERNEL_END)
		return false;
#endif /* CONFIG_LIBUKVMEM_DMA_BASE */
	return true;
}

static int process_vas_drop_reserved(struct uk_pagetable *pt)
{
	struct ukplat_memregion_desc *mrd;
	__vaddr_t addr, end;
	unsigned int level;
	__pte_t pte;
	__sz span;
	int rc;

	ukplat_memregion_foreach(&mrd, UKPLAT_MEMRT_RESERVED, 0, 0) {
		if (mrd->vbase < UK_VAS_PROCESS_BASE ||
		    mrd->vbase >= UK_VAS_PROCESS_END || !mrd->pg_count ||
		    mrd->pg_count > (UK_VAS_PROCESS_END - mrd->vbase) /
				     UK_PAGING_PAGE_SIZE)
			continue;
		end = mrd->vbase + mrd->pg_count * UK_PAGING_PAGE_SIZE;

		/* Remove only the original platform mappings. */
		for (addr = mrd->vbase; addr < end; ) {
			level = UK_PAL_PAGE_LEVEL;
			rc = uk_paging_pt_walk(pt, addr, &level, NULL, &pte);
			if (rc)
				return rc;
			span = UK_PAL_PAGE_Lx_SIZE(level);
			if (!UK_PAL_PT_Lx_PTE_PRESENT(pte, level)) {
				addr = ALIGN_DOWN(addr, span) + span;
				continue;
			}
			if (!UK_PAL_PAGE_Lx_ALIGNED(addr, level) ||
			    span > end - addr ||
			    UK_PAL_PT_Lx_PTE_PADDR(pte, level) !=
			    mrd->pbase + (addr - mrd->vbase))
				return -ENOTSUP;
			addr += span;
		}
		rc = uk_paging_page_unmap(pt, mrd->vbase, mrd->pg_count,
					  UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
		if (rc)
			return rc;
	}
	return 0;
}

int uk_vas_create_process(struct uk_alloc *resident, struct uk_vas **out)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct process_vas *process;
	__vaddr_t addr;
	unsigned int level;
	__pte_t pte;
	int rc;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!resident || !resident->malloc || !resident->free ||
	    !resident->palloc || !resident->pfree)
		return -EINVAL;
	if (uk_lcpu_irqs_disabled())
		return -EWOULDBLOCK;
	if (!process_vas_kernel_layout(kernel))
		return -ENOTSUP;

	process = uk_malloc(resident, sizeof(*process));
	if (!process)
		return -ENOMEM;
	rc = uk_paging_pt_clone_shared(&process->pt, kernel->pt, 0,
				       UK_VAS_KERNEL_END);
	if (rc)
		goto free_object;

	/* Boot reserves platform-specific holes in the application interval. */
	rc = process_vas_drop_reserved(&process->pt);
	if (rc)
		goto free_pt;
	/* Any application mapping other than a platform hole is unexpected. */
	for (addr = UK_VAS_PROCESS_BASE; addr < UK_VAS_PROCESS_END;
	     addr += UK_VAS_PROCESS_BASE) {
		level = UK_PAL_PT_LEVELS - 1;
		rc = uk_paging_pt_walk(&process->pt, addr, &level, NULL, &pte);
		if (rc)
			goto free_pt;
		if (UK_PAL_PT_Lx_PTE_PRESENT(pte, level)) {
			rc = -ENOTSUP;
			goto free_pt;
		}
	}
	rc = uk_vas_init_owned(&process->vas, &process->pt, resident,
			       process_vas_release);
	if (rc)
		goto free_pt;
	rc = uk_vas_set_bounds(&process->vas, UK_VAS_PROCESS_BASE,
			       UK_VAS_PROCESS_END);
	if (rc) {
		uk_vas_put(&process->vas);
		return rc;
	}
#if CONFIG_LIBUKVMEM_ANON_COW
	rc = vmem_cow_init(&process->vas);
	if (rc) {
		uk_vas_put(&process->vas);
		return rc;
	}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	*out = &process->vas;
	return 0;

free_pt:
	process_vas_free_pt(process);
free_object:
	uk_free(resident, process);
	return rc;
}

#if CONFIG_LIBUKVMEM_ANON_COW
int uk_vas_clone_process(struct uk_vas *src, struct uk_vas **out)
{
	struct uk_vas *dst;
	int rc;

	if (!out)
		return -EINVAL;
	*out = NULL;
	if (!src || src->release != process_vas_release)
		return -EINVAL;
	rc = uk_vas_create_process(src->a, &dst);
	if (rc)
		return rc;
	vmem_cow_exclude_transfers(src);
	rc = vmem_cow_clone(src, dst);
	vmem_cow_admit_transfers(src);
	if (rc)
		return rc;
	*out = dst;
	return 0;
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
