/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/atomic.h>
#include <uk/falloc.h>
#include <uk/lcpu.h>
#include <uk/nofault.h>
#include <uk/paging.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/thread.h>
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

UK_TESTCASE(anon_cow, first_touch_with_irqs_masked)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *vas;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned long irqf;
	unsigned int *word, value = 42;
	bool written, still_masked;
	int rc;

	rc = uk_vas_create_process(kernel->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(vas, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	rc = uk_vas_set_active(vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	word = (unsigned int *)addr;
	/* Reproduce the unlocked completion phase of a clone. */
	vmem_cow_set_pending(vas, true);
	irqf = uk_lcpu_save_irqf();
	written = uk_nofault_try_write(value, word);
	still_masked = uk_lcpu_irqs_disabled();
	uk_lcpu_restore_irqf(irqf);
	vmem_cow_set_pending(vas, false);
	UK_TEST_EXPECT(written);
	UK_TEST_EXPECT(still_masked);
	if (written)
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(word), value);
	if (unlikely(uk_vas_set_active(kernel)))
		UK_CRASH("Cannot restore kernel address space\n");
put:
	uk_vas_put(vas);
}

static void cow_test_activate(struct uk_vas *vas)
{
	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot switch to test address space\n");
}

static __pte_t cow_test_pte(struct uk_vas *vas, __vaddr_t addr)
{
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	rc = uk_paging_pt_walk(vas->pt, addr, &level, NULL, &pte);
	if (rc || level != UK_PAGING_PAGE_LEVEL)
		return UK_PAL_PT_Lx_PTE_INVALID(UK_PAGING_PAGE_LEVEL);
	return pte;
}

UK_TESTCASE(anon_cow, clone_writes_in_both_directions)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz size = UK_PAGING_PAGE_SIZE;
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned int *first, *second, *untouched;
	__pte_t src_pte, dst_pte;
	__paddr_t src_frame, dst_frame;
	bool present;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &addr, 3 * size, rw, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	first = (unsigned int *)addr;
	second = (unsigned int *)(addr + size);
	untouched = (unsigned int *)(addr + 2 * size);
	cow_test_activate(src);
	uk_store_n(first, 17);
	uk_store_n(second, 23);
	cow_test_activate(kernel);

	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	src_pte = cow_test_pte(src, addr);
	dst_pte = cow_test_pte(dst, addr);
	UK_TEST_EXPECT(UK_PAL_PT_Lx_PTE_PRESENT(src_pte, UK_PAGING_PAGE_LEVEL));
	UK_TEST_EXPECT(UK_PAL_PT_Lx_PTE_PRESENT(dst_pte, UK_PAGING_PAGE_LEVEL));
	src_frame = UK_PAL_PT_Lx_PTE_PADDR(src_pte, UK_PAGING_PAGE_LEVEL);
	dst_frame = UK_PAL_PT_Lx_PTE_PADDR(dst_pte, UK_PAGING_PAGE_LEVEL);
	UK_TEST_EXPECT_SNUM_EQ(src_frame, dst_frame);

	rc = uk_vma_set_attr(dst, addr, size, UK_PAGING_PAGE_ATTR_PROT_READ, 0);
	UK_TEST_EXPECT_ZERO(rc);
	rc = uk_vma_set_attr(dst, addr, size, rw, 0);
	UK_TEST_EXPECT_ZERO(rc);
	cow_test_activate(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(first), 17);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(second), 23);
	uk_store_n(first, 71);
	uk_store_n(untouched, 51);
	cow_test_activate(src);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(first), 17);
	UK_TEST_EXPECT_ZERO(uk_load_n(untouched));
	uk_store_n(second, 32);
	cow_test_activate(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(first), 71);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(second), 23);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(untouched), 51);
	cow_test_activate(kernel);

	rc = uk_vma_unmap(dst, addr + size, size, 0);
	UK_TEST_EXPECT_ZERO(rc);
	dst_pte = cow_test_pte(dst, addr + size);
	present = UK_PAL_PT_Lx_PTE_PRESENT(dst_pte, UK_PAGING_PAGE_LEVEL);
	UK_TEST_EXPECT(!present);
	cow_test_activate(src);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(second), 32);
	cow_test_activate(kernel);
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
}

struct clone_alloc_probe {
	struct uk_alloc alloc;
	struct uk_alloc *backing;
	unsigned int calls;
	unsigned int fail_at;
};

static void *clone_probe_malloc(struct uk_alloc *alloc, __sz size)
{
	struct clone_alloc_probe *probe;

	probe = __containerof(alloc, struct clone_alloc_probe, alloc);
	if (++probe->calls == probe->fail_at)
		return NULL;
	return uk_malloc(probe->backing, size);
}

static void clone_probe_free(struct uk_alloc *alloc, void *ptr)
{
	struct clone_alloc_probe *probe;

	probe = __containerof(alloc, struct clone_alloc_probe, alloc);
	uk_free(probe->backing, ptr);
}

static void *clone_probe_palloc(struct uk_alloc *alloc, unsigned long pages)
{
	struct clone_alloc_probe *probe;

	probe = __containerof(alloc, struct clone_alloc_probe, alloc);
	if (++probe->calls == probe->fail_at)
		return NULL;
	return uk_palloc(probe->backing, pages);
}

static void clone_probe_pfree(struct uk_alloc *alloc, void *ptr,
			      unsigned long pages)
{
	struct clone_alloc_probe *probe;

	probe = __containerof(alloc, struct clone_alloc_probe, alloc);
	uk_pfree(probe->backing, ptr, pages);
}

UK_TESTCASE(anon_cow, clone_allocation_rollback)
{
	const __sz size = UK_PAGING_PAGE_SIZE;
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	struct clone_alloc_probe probe = {
		.alloc = {
			.malloc = clone_probe_malloc,
			.free = clone_probe_free,
			.palloc = clone_probe_palloc,
			.pfree = clone_probe_pfree,
		},
		.backing = kernel->a,
	};
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__pte_t before;
	__sz free_memory;
	unsigned int fail;
	int rc;

	rc = uk_vas_create_process(&probe.alloc, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &addr, 2 * size, rw, UK_VMA_MAP_POPULATE,
			NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	before = cow_test_pte(src, addr);
	free_memory = src->pt->fa->free_memory;
	for (fail = 1; fail <= 32; fail++) {
		probe.calls = 0;
		probe.fail_at = fail;
		rc = uk_vas_clone_process(src, &dst);
		if (!rc) {
			uk_vas_put(dst);
			break;
		}
		UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
		UK_TEST_EXPECT_NULL(dst);
		UK_TEST_EXPECT_SNUM_EQ(cow_test_pte(src, addr), before);
		UK_TEST_EXPECT_SNUM_EQ(src->pt->fa->free_memory, free_memory);
	}
	UK_TEST_EXPECT(fail > 1 && fail <= 32);
put_src:
	uk_vas_put(src);
}

#ifdef UK_PAGING_PAGE_LARGE_SHIFT
UK_TESTCASE(anon_cow, clone_rejects_large_mapping)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz size = UK_PAGING_PAGE_SIZE;
	const unsigned long large = UK_VMA_MAP_SIZE(UK_PAGING_PAGE_LARGE_SHIFT);
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__vaddr_t big_addr = UK_PAGING_VADDR_ANY;
	__pte_t before;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &addr, size, rw, UK_VMA_MAP_POPULATE,
			NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	rc = uk_vma_map_anon(src, &big_addr, UK_PAGING_PAGE_LARGE_SIZE, rw,
			     large, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	before = cow_test_pte(src, addr);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOTSUP);
	UK_TEST_EXPECT_NULL(dst);
	if (dst)
		uk_vas_put(dst);
	UK_TEST_EXPECT_SNUM_EQ(cow_test_pte(src, addr), before);
put:
	uk_vas_put(src);
}
#endif /* UK_PAGING_PAGE_LARGE_SHIFT */

struct frame_alloc_probe {
	struct uk_falloc fa;
	struct uk_falloc *backing;
	unsigned int calls;
	unsigned int fail_at;
};

static int probe_falloc(struct uk_falloc *fa, __paddr_t *addr,
			unsigned long frames, unsigned long flags)
{
	struct frame_alloc_probe *probe;

	probe = __containerof(fa, struct frame_alloc_probe, fa);
	if (++probe->calls == probe->fail_at)
		return -ENOMEM;
	return probe->backing->falloc(probe->backing, addr, frames, flags);
}

static int probe_ffree(struct uk_falloc *fa, __paddr_t addr,
		       unsigned long frames)
{
	struct frame_alloc_probe *probe;

	probe = __containerof(fa, struct frame_alloc_probe, fa);
	return probe->backing->ffree(probe->backing, addr, frames);
}

/* After a fault, a wider guarded write is retried bytewise and would get past
 * a single injected failure.
 */
static bool try_write_byte(__vaddr_t addr)
{
	char value = 27;

	return uk_nofault_try_write(value, (char *)addr);
}

static int check_first_touch_failures(const struct uk_vma_ops *ops)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *vas;
	struct frame_alloc_probe probe = {
		.fa = { .falloc = probe_falloc, .ffree = probe_ffree },
	};
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__sz free_memory;
	__pte_t pte;
	unsigned int fail;
	int rc;

	rc = uk_vas_create_process(kernel->a, &vas);
	if (rc)
		return rc;
	rc = uk_vma_map(vas, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL, ops, NULL);
	if (rc)
		goto put;
	probe.backing = vas->pt->fa;
	free_memory = probe.backing->free_memory;
	vas->pt->fa = &probe.fa;
	cow_test_activate(vas);
	for (fail = 1; fail <= UK_PAL_PT_LEVELS + 1; fail++) {
		probe.calls = 0;
		probe.fail_at = fail;
		if (try_write_byte(addr))
			break;
		pte = cow_test_pte(vas, addr);
		if (probe.calls != fail ||
		    probe.backing->free_memory != free_memory ||
		    UK_PAL_PT_Lx_PTE_PRESENT(pte, UK_PAGING_PAGE_LEVEL)) {
			rc = -EFAULT;
			goto restore;
		}
	}
	if (fail <= 1 || fail > UK_PAL_PT_LEVELS + 1)
		rc = -EFAULT;
restore:
	cow_test_activate(kernel);
	vas->pt->fa = probe.backing;
put:
	uk_vas_put(vas);
	return rc;
}

UK_TESTCASE(anon_cow, private_first_touch_frame_failures)
{
	UK_TEST_EXPECT_ZERO(check_first_touch_failures(&uk_vma_cow_anon_ops));
}

UK_TESTCASE(anon_cow, clone_page_table_and_copy_failures)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	struct frame_alloc_probe probe = {
		.fa = { .falloc = probe_falloc, .ffree = probe_ffree },
	};
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	__sz free_memory;
	__pte_t before;
	unsigned int fail;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	before = cow_test_pte(src, addr);
	probe.backing = src->pt->fa;
	free_memory = probe.backing->free_memory;
	for (fail = 1; fail <= UK_PAL_PT_LEVELS; fail++) {
		rc = uk_vas_create_process(kernel->a, &dst);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto put_src;
		probe.calls = 0;
		probe.fail_at = fail;
		dst->pt->fa = &probe.fa;
		/* Inject faults only in the unpublished destination. */
		rc = vmem_cow_clone(src, dst);
		if (!rc)
			break;
		UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
		UK_TEST_EXPECT_SNUM_EQ(cow_test_pte(src, addr), before);
		UK_TEST_EXPECT_SNUM_EQ(probe.backing->free_memory, free_memory);
	}
	UK_TEST_EXPECT(fail > 1 && fail <= UK_PAL_PT_LEVELS);
	if (rc)
		goto put_src;

	/* Allocation failure while replacing a present shared frame. */
	before = cow_test_pte(dst, addr);
	free_memory = probe.backing->free_memory;
	probe.calls = 0;
	probe.fail_at = 1;
	cow_test_activate(dst);
	rc = try_write_byte(addr) ? 0 : -ENOMEM;
	cow_test_activate(kernel);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(cow_test_pte(dst, addr), before);
	UK_TEST_EXPECT_SNUM_EQ(probe.backing->free_memory, free_memory);
	dst->pt->fa = probe.backing;
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
}

UK_TESTCASE(anon_cow, shared_write_with_irqs_masked)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned int *word, value = 23;
	unsigned long irqf;
	__pte_t before;
	__sz free_memory;
	bool written;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put;
	word = (unsigned int *)addr;
	cow_test_activate(dst);
	before = cow_test_pte(dst, addr);
	free_memory = dst->pt->fa->free_memory;
	irqf = uk_lcpu_save_irqf();
	written = uk_nofault_try_write(value, word);
	uk_lcpu_restore_irqf(irqf);
	UK_TEST_EXPECT(!written);
	UK_TEST_EXPECT_SNUM_EQ(cow_test_pte(dst, addr), before);
	UK_TEST_EXPECT_SNUM_EQ(dst->pt->fa->free_memory, free_memory);
	UK_TEST_EXPECT_ZERO(uk_load_n(word));
	uk_store_n(word, value);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(word), value);
	cow_test_activate(src);
	UK_TEST_EXPECT_ZERO(uk_load_n(word));
	cow_test_activate(kernel);
	uk_vas_put(dst);
put:
	uk_vas_put(src);
}

UK_TESTCASE(anon_cow, shared_first_touch_with_irqs_masked)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *vas;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned long irqf;
	bool written;
	int rc;

	rc = uk_vas_create_process(kernel->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(vas, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
			&uk_vma_shared_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc) {
		cow_test_activate(vas);
		irqf = uk_lcpu_save_irqf();
		written = try_write_byte(addr);
		uk_lcpu_restore_irqf(irqf);
		UK_TEST_EXPECT(written);
		cow_test_activate(kernel);
	}
	uk_vas_put(vas);
}

UK_TESTCASE(anon_cow, shared_first_touch_frame_failures)
{
	int rc = check_first_touch_failures(&uk_vma_shared_anon_ops);

	UK_TEST_EXPECT_ZERO(rc);
}

UK_TESTCASE(anon_cow, shared_memory_identity)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __sz size = UK_PAGING_PAGE_SIZE;
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	__vaddr_t shared = UK_PAGING_VADDR_ANY;
	__vaddr_t other = UK_PAGING_VADDR_ANY;
	__vaddr_t private = UK_PAGING_VADDR_ANY;
	struct uk_vma_shared_id a, b;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &shared, 3 * size, rw, 0, NULL,
			&uk_vma_shared_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = uk_vma_map(src, &other, size, rw, 0, NULL,
			&uk_vma_shared_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = uk_vma_map(src, &private, size, rw, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;

	UK_TEST_EXPECT(!uk_vma_shared_id(src, private, &a));
	UK_TEST_EXPECT(!uk_vma_shared_id(kernel, shared, &a));
	UK_TEST_EXPECT(uk_vma_shared_id(src, shared, &a));
	UK_TEST_EXPECT(uk_vma_shared_id(src, other, &b));
	UK_TEST_EXPECT(a.object != b.object);

	/* The hole splits the mapping of the clone only. */
	rc = uk_vma_unmap(dst, shared + size, size, 0);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(!uk_vma_shared_id(dst, shared + size, &b));
	UK_TEST_EXPECT(uk_vma_shared_id(src, shared + 2 * size + 4, &a));
	UK_TEST_EXPECT(uk_vma_shared_id(dst, shared + 2 * size + 4, &b));
	UK_TEST_EXPECT_PTR_EQ(a.object, b.object);
	UK_TEST_EXPECT_SNUM_EQ(a.offset, 2 * size + 4);
	UK_TEST_EXPECT_SNUM_EQ(b.offset, 2 * size + 4);
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
}

struct transfer_probe {
	struct uk_vas *src;
	struct uk_vas *dst;
	const void *buffer;
	int rc;
	bool done;
};

static void transfer_probe_clone(void *arg) __noreturn;
static void transfer_probe_clone(void *arg)
{
	struct transfer_probe *probe = arg;

	probe->rc = uk_vas_clone_process(probe->src, &probe->dst);
	__atomic_store_n(&probe->done, true, __ATOMIC_RELEASE);
	uk_sched_thread_exit();
}

static void transfer_probe_begin(void *arg) __noreturn;
static void transfer_probe_begin(void *arg)
{
	struct transfer_probe *probe = arg;
	struct uk_vas *vas;

	probe->rc = uk_thread_set_vas(uk_thread_current(), probe->src);
	if (!probe->rc) {
		vas = uk_vas_transfer_begin(probe->buffer, 1);
		if (vas != probe->src)
			probe->rc = -EINVAL;
		uk_vas_transfer_end(vas);
	}
	if (uk_thread_set_vas(uk_thread_current(), NULL))
		UK_CRASH("Cannot leave test address space\n");
	__atomic_store_n(&probe->done, true, __ATOMIC_RELEASE);
	uk_sched_thread_exit();
}

static void transfer_probe_wait(struct transfer_probe *probe)
{
	__nsec stop = ukplat_monotonic_clock() + 5000000000ULL;

	while (!__atomic_load_n(&probe->done, __ATOMIC_ACQUIRE)) {
		if (unlikely(ukplat_monotonic_clock() >= stop))
			UK_CRASH("Clone and transfer block each other\n");
		uk_sched_thread_sleep(1000000ULL);
	}
}

UK_TESTCASE(anon_cow, transfers_and_clone_exclude_each_other)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	struct uk_vas *kernel = uk_vas_get_kernel(), *first, *second;
	struct transfer_probe probe = { .done = false };
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	struct uk_thread *t;
	int rc;

	rc = uk_vas_create_process(kernel->a, &probe.src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(probe.src, &addr, UK_PAGING_PAGE_SIZE, rw, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	probe.buffer = (const void *)addr;

	cow_test_activate(probe.src);
	first = uk_vas_transfer_begin(probe.buffer, UK_PAGING_PAGE_SIZE);
	/* Kernel buffers are not copied, so they do not hold off a clone. */
	second = uk_vas_transfer_begin(&probe, sizeof(probe));
	cow_test_activate(kernel);
	UK_TEST_EXPECT_PTR_EQ(first, probe.src);
	UK_TEST_EXPECT_NULL(second);

	t = uk_sched_thread_create(uk_sched_current(), transfer_probe_clone,
				   &probe, "cow-clone-test");
	UK_TEST_EXPECT_NOT_NULL(t);
	if (!t) {
		uk_vas_transfer_end(first);
		goto put_src;
	}
	uk_sched_thread_sleep(10000000ULL);
	UK_TEST_EXPECT(!__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE));

	/* A clone that still waits must not hold off further transfers. */
	cow_test_activate(probe.src);
	second = uk_vas_transfer_begin(probe.buffer, 1);
	cow_test_activate(kernel);
	UK_TEST_EXPECT_PTR_EQ(second, probe.src);
	uk_vas_transfer_end(first);
	uk_sched_thread_sleep(10000000ULL);
	UK_TEST_EXPECT(!__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE));
	uk_vas_transfer_end(second);
	transfer_probe_wait(&probe);
	UK_TEST_EXPECT_ZERO(probe.rc);
	if (!probe.rc)
		uk_vas_put(probe.dst);

	/* A running clone holds off new transfers. */
	probe.done = false;
	vmem_cow_exclude_transfers(probe.src);
	t = uk_sched_thread_create(uk_sched_current(), transfer_probe_begin,
				   &probe, "cow-transfer-test");
	UK_TEST_EXPECT_NOT_NULL(t);
	if (t) {
		uk_sched_thread_sleep(10000000ULL);
		UK_TEST_EXPECT(!__atomic_load_n(&probe.done,
						__ATOMIC_ACQUIRE));
	}
	vmem_cow_admit_transfers(probe.src);
	if (t) {
		transfer_probe_wait(&probe);
		UK_TEST_EXPECT_ZERO(probe.rc);
	}
put_src:
	uk_vas_put(probe.src);
}

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(anon_cow, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
