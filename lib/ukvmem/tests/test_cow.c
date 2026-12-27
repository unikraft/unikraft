/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/atomic.h>
#include <uk/falloc.h>
#include <uk/lcpu.h>
#include <uk/nofault.h>
#include <uk/paging.h>
#include <uk/test.h>
#include <uk/vmem/process.h>
#include <uk/vmem/vma_types.h>

#include "../cow.h"
#include "../vmem.h"

UK_TESTCASE(anon_cow, exclusive_frame_and_irq_state)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *vas;
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned int *word;
	unsigned int level;
	__pte_t before, after;
	__sz free_memory;
	unsigned long irqf;
	int rc;

	rc = uk_vas_create_process(kernel->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(vas, &addr, UK_PAGING_PAGE_SIZE, rw,
			UK_VMA_MAP_POPULATE, NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	rc = uk_vas_set_active(vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;

	word = (unsigned int *)addr;
	UK_TEST_EXPECT_ZERO(uk_load_n(word));
	uk_store_n(word, 27);
	rc = uk_paging_page_set_attr(vas->pt, addr, 1,
				     UK_PAGING_PAGE_ATTR_PROT_READ, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto restore;
	level = UK_PAGING_PAGE_LEVEL;
	rc = uk_paging_pt_walk(vas->pt, addr, &level, NULL, &before);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto restore;

	irqf = uk_lcpu_save_irqf();
	free_memory = vas->pt->fa->free_memory;
	rc = vmem_pagefault(addr, UK_VMA_FAULT_WRITE, NULL, false);
	uk_lcpu_restore_irqf(irqf);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EWOULDBLOCK);
	UK_TEST_EXPECT_SNUM_EQ(vas->pt->fa->free_memory, free_memory);
	level = UK_PAGING_PAGE_LEVEL;
	rc = uk_paging_pt_walk(vas->pt, addr, &level, NULL, &after);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(!rc && before == after);

	uk_store_n(word, 38);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(word), 38);
	level = UK_PAGING_PAGE_LEVEL;
	rc = uk_paging_pt_walk(vas->pt, addr, &level, NULL, &after);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(!rc && UK_PAL_PT_Lx_PTE_PADDR(before, level) ==
		       UK_PAL_PT_Lx_PTE_PADDR(after, level));
	UK_TEST_EXPECT_SNUM_EQ(vas->pt->fa->free_memory, free_memory);

restore:
	if (unlikely(uk_vas_set_active(kernel)))
		UK_CRASH("Cannot restore kernel address space\n");
put:
	uk_vas_put(vas);
}

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(anon_cow, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
