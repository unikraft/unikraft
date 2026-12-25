/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <stdbool.h>
#include <uk/bus.h>
#include <uk/essentials.h>
#include <uk/paging.h>
#include <uk/plat/native/paging.h>
#if CONFIG_ARCH_X86_64
#include <uk/arch/x86_64.h>
#endif
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#include <uk/vmem/vma_types.h>
#endif

static int map_identity_gap(struct uk_pagetable *pt __unused,
			    __vaddr_t vaddr, __vaddr_t pt_vaddr,
			    unsigned int lvl, __pte_t *pte __unused, void *ctx)
{
	unsigned int index = UK_PAGING_PT_Lx_IDX(vaddr, lvl);
	bool *reuse = ctx;
	__pte_t existing;
	int rc;

	rc = uk_paging_pte_read(pt_vaddr, lvl, index, &existing);
	if (rc)
		return rc;
	if (!UK_PAGING_PT_Lx_PTE_PRESENT(existing, lvl))
		return 0;
	if (UK_PAGING_PT_Lx_PTE_PADDR(existing, lvl) != vaddr)
		return -EEXIST;

	*reuse = true;
	return UK_PAGING_PAGE_MAPX_ESKIP;
}

/* The address space hands out addresses from vma_base on without a look at
 * the page table. A device page there could end up inside of a later VMA.
 */
static bool reaches_vma_area(__vaddr_t vend __maybe_unused)
{
#if CONFIG_LIBUKVMEM
	struct uk_vas *vas = uk_vas_get_active();

	return vas && vend > vas->vma_base;
#else /* !CONFIG_LIBUKVMEM */
	return false;
#endif /* !CONFIG_LIBUKVMEM */
}

__vaddr_t uk_bus_devmap(__paddr_t base, __sz size)
{
	unsigned long attr = UK_PAGING_PAGE_ATTR_PROT_RW;
	__sz offset = base & (__PAGE_SIZE - 1);
	__paddr_t paddr = base - offset;
	struct uk_pagetable *pt;
	bool reuse = false;
	struct uk_paging_page_mapx map = {
		.map = map_identity_gap,
		.ctx = &reuse,
	};
	unsigned long pages;
	__sz length;
	int rc;

	if (!size || size > __SZ_MAX - offset - (__PAGE_SIZE - 1))
		return -EINVAL;
	length = ALIGN_UP(size + offset, __PAGE_SIZE);
	if (paddr > __PADDR_MAX - length ||
	    !uk_paging_paddr_range_isvalid(paddr, length))
		return -ERANGE;

#if CONFIG_ARCH_ARM_64
	attr |= UK_PLAT_NATIVE_PAGE_ATTR_TYPE_DEVICE_nGnRnE;
#elif CONFIG_ARCH_X86_64
	/* PCD | PWT selects UC in the native platform's PAT. */
	attr |= UK_ARCH_X86_64_PAGE_ATTR_WRITECOMBINE;
#endif

	pt = uk_paging_pt_get_active();
	if (!pt)
		return -ENODEV;
	pages = length >> UK_PAGING_PAGE_SHIFT;
	rc = -ERANGE;
	if (uk_paging_vaddr_range_isvalid(paddr, length) &&
	    !reaches_vma_area(paddr + length)) {
		rc = uk_paging_page_mapx(pt, paddr, paddr, pages, attr, 0,
					 &map);
		if (!rc && reuse)
			rc = uk_paging_page_set_attr(pt, paddr, pages, attr, 0);
		if (!rc)
			return (__vaddr_t)base;
	}

#if CONFIG_LIBUKVMEM
	if (rc == -ERANGE || rc == -EEXIST) {
		struct uk_vas *vas = uk_vas_get_active();
		__vaddr_t vaddr = UK_PAGING_VADDR_ANY;

		/* Early platform devices can only use the page tables. */
		if (vas) {
			rc = uk_vma_map_dma(vas, &vaddr, length, attr,
					    UK_VMA_MAP_POPULATE, "Device MMIO",
					    paddr);
			if (!rc)
				return vaddr + offset;
		}
	}
#endif
	return rc;
}
