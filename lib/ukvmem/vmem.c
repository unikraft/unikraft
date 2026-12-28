/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <errno.h>

#include "vmem.h"
#if CONFIG_LIBUKVMEM_ANON_COW
#include "cow.h"
#include <uk/vmem/vma_ops.h>
#include <uk/vmem/vma_types.h>

#define VMEM_FAULT_DMA 0x40
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

#include <uk/essentials.h>
#include <uk/arch/limits.h>
#ifdef CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif /* CONFIG_LIBUKPAGING */
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/list.h>
#include <uk/config.h>
#include <uk/isr/string.h>

#define VMEM_PREFILL (CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING || \
		      CONFIG_LIBUKVMEM_FILE_RELOAD)

#if VMEM_PREFILL
#include <uk/falloc.h>
#include <uk/lcpu.h>
#endif
#if CONFIG_HAVE_SMP
#include <uk/paging/batch.h>
#include <uk/pcpuvar.h>
#include <uk/plat/spinlock.h>
#endif /* CONFIG_HAVE_SMP */
#if CONFIG_LIBUKVMEM_THREAD_VAS
#include <uk/lcpu.h>
#include <uk/pcpuvar.h>
#include <uk/plat/config.h>
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

#if CONFIG_HAVE_SMP
static __uk_pcpuvar struct uk_vas *vmem_active_vas;
static __uk_pcpuvar struct uk_vas *vmem_no_paging_vas;
#else /* !CONFIG_HAVE_SMP */
static struct uk_vas *vmem_active_vas;
#endif /* !CONFIG_HAVE_SMP */

/* Forward declarations */
static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len);
static void vmem_vma_unlink_and_free(struct uk_vma *vma);
static void vmem_vma_destroy(struct uk_vma *vma);

#if CONFIG_LIBUKVMEM_ANON_COW
static bool vmem_vma_private_cow(const struct uk_vma_ops *ops)
{
#if CONFIG_LIBUKVMEM_FILE_COW
	if (ops->cow_pages)
		return true;
#endif
	return ops == &uk_vma_cow_anon_ops;
}

static bool vmem_vma_shared_anon(const struct uk_vma_ops *ops)
{
	return ops == &uk_vma_shared_anon_ops ||
	       ops == &uk_vma_shared_anon_attachment_ops;
}
#endif

struct vmem_update {
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING || \
	CONFIG_LIBUKVMEM_ANON_COW
	unsigned long irqf;
#endif
#if CONFIG_HAVE_SMP
	struct uk_paging_batch batch;
#endif
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING
	struct uk_list_head retired;
#endif
#if !CONFIG_HAVE_SMP && CONFIG_LIBUKVMEM_FILE_BACKING
	struct vmem_update *outer;
#endif
};

#if CONFIG_HAVE_SMP
static inline void vmem_fault_enable_irqs(bool enable)
{
	if (enable) {
		uk_lcpu_except_push_nested();
		uk_lcpu_enable_irq();
	}
}

static inline void vmem_fault_restore_irqs(bool enabled)
{
	if (enabled) {
		uk_lcpu_disable_irq();
		uk_lcpu_except_pop_nested();
	}
}
#endif /* CONFIG_HAVE_SMP */

/* Begin a change of the address space. The address ranges and frames of a
 * change stay reserved until the other CPUs have confirmed its TLB
 * invalidation, so a new change waits for that. The other CPUs may be waiting
 * for this one to confirm, which it cannot do with IRQs disabled.
 *
 * Faults on absent pages only add translations and may proceed with IRQs
 * masked, even during TLB completion. COW write faults on present pages
 * wait outside the VAS lock while IRQs are enabled.
 */
static void vmem_update_begin(struct uk_vas *vas __maybe_unused,
			      struct vmem_update *update __maybe_unused,
			      bool fault __maybe_unused)
{
#if CONFIG_HAVE_SMP
	for (;;) {
		ukplat_spin_lock_irqsave(&vas->lock, update->irqf);
#if CONFIG_LIBUKVMEM_ANON_COW
		if (fault || (!vas->completing && !vmem_cow_pending(vas)))
#else /* !CONFIG_LIBUKVMEM_ANON_COW */
		if (fault || !vas->completing)
#endif /* !CONFIG_LIBUKVMEM_ANON_COW */
			break;
		ukplat_spin_unlock_irqrestore(&vas->lock, update->irqf);
		UK_ASSERT(!uk_lcpu_irqs_disabled());
		uk_arch_spinwait();
	}

	UK_ASSERT(!vas->update);
	UK_INIT_LIST_HEAD(&update->retired);
	vas->update = update;
	uk_paging_batch_begin(&update->batch, vas->pt);
#elif CONFIG_LIBUKVMEM_FILE_BACKING
	update->irqf = uk_lcpu_save_irqf();
	UK_INIT_LIST_HEAD(&update->retired);
	/* Splitting a VMA allocates memory. The heap can be mapped on demand
	 * in the same address space, so its page faults nest here.
	 */
	update->outer = vas->update;
	vas->update = update;
#elif CONFIG_LIBUKVMEM_ANON_COW
	if (vas->cow)
		update->irqf = uk_lcpu_save_irqf();
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
}

static void vmem_update_end(struct uk_vas *vas __maybe_unused,
			    struct vmem_update *update __maybe_unused,
			    bool fault_irqs __maybe_unused)
{
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING
	struct uk_vma *vma, *next;
#endif
#if CONFIG_HAVE_SMP
#if CONFIG_ARCH_X86_64
	bool completing = update->batch.full_flush ||
			  update->batch.start < update->batch.end;
#else /* !CONFIG_ARCH_X86_64 */
	bool completing = false;
#endif /* !CONFIG_ARCH_X86_64 */
	unsigned long irqf;

	UK_ASSERT(vas->update == update);
	if (completing)
		vas->completing++;
	vas->update = __NULL;
	uk_paging_batch_end(&update->batch);
	ukplat_spin_unlock_irqrestore(&vas->lock, update->irqf);

	vmem_fault_enable_irqs(completing && fault_irqs);
	uk_paging_batch_finish(&update->batch);
	vmem_fault_restore_irqs(completing && fault_irqs);

	if (completing) {
		ukplat_spin_lock_irqsave(&vas->lock, irqf);
		vas->completing--;
		ukplat_spin_unlock_irqrestore(&vas->lock, irqf);
	}
#elif CONFIG_LIBUKVMEM_FILE_BACKING
	UK_ASSERT(vas->update == update);
	vas->update = update->outer;
	uk_lcpu_restore_irqf(update->irqf);
#elif CONFIG_LIBUKVMEM_ANON_COW
	if (vas->cow)
		uk_lcpu_restore_irqf(update->irqf);
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING
	uk_list_for_each_entry_safe(vma, next, &update->retired, vma_list) {
		uk_list_del(&vma->vma_list);
		vmem_vma_destroy(vma);
	}
#endif
}

struct uk_vas *uk_vas_get_active(void)
{
#if CONFIG_HAVE_SMP
	return uk_pcpuvar_current_get(vmem_active_vas);
#else /* !CONFIG_HAVE_SMP */
	return vmem_active_vas;
#endif /* !CONFIG_HAVE_SMP */
}

#if CONFIG_LIBUKVMEM_THREAD_VAS
static struct uk_vas *vmem_kernel_vas;

static int vmem_check_kernel_range(struct uk_pagetable *pt,
				   __vaddr_t start, __vaddr_t end)
{
	unsigned int level;
	__vaddr_t addr;
	__pte_t pte;
	int rc;

	if (end <= start || end > UK_VAS_KERNEL_END)
		return -EINVAL;
	for (addr = UK_PAGING_PAGE_ALIGN_DOWN(start); addr < end;
	     addr += UK_PAGING_PAGE_SIZE) {
		level = UK_PAL_PAGE_LEVEL;
		rc = uk_paging_pt_walk(pt, addr, &level, NULL, &pte);
		if (unlikely(rc))
			return rc;
		if (!UK_PAL_PT_Lx_PTE_PRESENT(pte, level))
			return -EFAULT;
	}
	return 0;
}

struct uk_vas *uk_vas_get_kernel(void)
{
	return __atomic_load_n(&vmem_kernel_vas, __ATOMIC_ACQUIRE);
}

int uk_vas_set_kernel(struct uk_vas *vas)
{
	const __vaddr_t stacks = uk_pal_except_get_except_stack_base();
	const __sz stack_size = 3UL * CPU_EXCEPT_STACK_SIZE *
				CONFIG_UKPLAT_CPU_MAXCOUNT;
	int rc;

	/* Exception entry cannot demand-page its own stack or CPU state. */
	if (!vas || uk_vas_get_kernel())
		return -EINVAL;
	rc = vmem_check_kernel_range(vas->pt, stacks, stacks + stack_size);
	if (rc)
		return rc;
	rc = vmem_check_kernel_range(vas->pt, (__vaddr_t)_uk_pcpuvar_base,
				     (__vaddr_t)_uk_pcpuvar_end);
	if (rc)
		return rc;
	__atomic_store_n(&vmem_kernel_vas, vas, __ATOMIC_RELEASE);
	return 0;
}

struct uk_vas *uk_vas_get_owner(struct uk_vas *vas, __vaddr_t vaddr)
{
	struct uk_vas *kernel = uk_vas_get_kernel();

	if (vas && kernel &&
	    uk_paging_pt_get_owner(vas->pt, vaddr) == kernel->pt)
		return kernel;
	return vas;
}
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

#if CONFIG_HAVE_SMP
unsigned long uk_vas_paging_savef(struct uk_vas *vas)
{
	struct uk_vas *saved = uk_pcpuvar_current_get(vmem_no_paging_vas);

	uk_pcpuvar_current_set(vmem_no_paging_vas, vas);
	return (unsigned long)saved;
}

void uk_vas_paging_restoref(struct uk_vas *vas __maybe_unused,
			    unsigned long state)
{
	UK_ASSERT(uk_pcpuvar_current_get(vmem_no_paging_vas) == vas);
	uk_pcpuvar_current_set(vmem_no_paging_vas, (struct uk_vas *)state);
}

bool uk_vas_paging_enabled(struct uk_vas *vas)
{
	return vas && uk_pcpuvar_current_get(vmem_no_paging_vas) != vas &&
	       !(UK_READ_ONCE(vas->flags) & UK_VAS_FLAG_NO_PAGING);
}
#endif /* CONFIG_HAVE_SMP */

static inline void vmem_set_active(struct uk_vas *vas)
{
#if CONFIG_HAVE_SMP
	uk_pcpuvar_current_set(vmem_active_vas, vas);
#else /* !CONFIG_HAVE_SMP */
	vmem_active_vas = vas;
#endif /* !CONFIG_HAVE_SMP */
}

int uk_vas_set_active(struct uk_vas *vas)
{
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_THREAD_VAS
	unsigned long irqf = uk_lcpu_save_irqf();
#endif
	int rc = 0;

#ifdef CONFIG_LIBUKPAGING
	rc = uk_paging_pt_set_active(vas->pt);
#endif /* CONFIG_LIBUKPAGING */
	if (!rc)
		vmem_set_active(vas);
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_THREAD_VAS
	uk_lcpu_restore_irqf(irqf);
#endif
	return rc;
}

int uk_vas_init(struct uk_vas *vas, struct uk_pagetable *pt __maybe_unused,
		struct uk_alloc *a)
{
	UK_ASSERT(vas);
	UK_ASSERT(pt);
	UK_ASSERT(a);

	vas->a = a;
#if CONFIG_LIBUKVMEM_THREAD_VAS
	vas->release = NULL;
	vas->range_start = 0;
	vas->range_end = 0;
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

#ifdef CONFIG_LIBUKPAGING
	vas->pt = pt;

	vas->vma_base = UK_PAGING_PAGE_ALIGN_UP(CONFIG_LIBUKVMEM_DEFAULT_BASE);
	UK_ASSERT(uk_paging_vaddr_isvalid(vas->vma_base));
#endif /* CONFIG_LIBUKPAGING */

	vas->flags = 0;
#if CONFIG_LIBUKVMEM_ANON_COW
	vas->cow = __NULL;
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
#if CONFIG_HAVE_SMP
	ukarch_spin_init(&vas->lock);
	vas->completing = 0;
#endif /* CONFIG_HAVE_SMP */
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING
	vas->update = __NULL;
#endif

#if CONFIG_LIBUKVMEM_FILE_RELOAD
	UK_INIT_LIST_HEAD(&vas->reloads);
#endif
	UK_INIT_LIST_HEAD(&vas->vma_list);

	return 0;
}

#if CONFIG_LIBUKVMEM_THREAD_VAS
int uk_vas_set_bounds(struct uk_vas *vas, __vaddr_t start, __vaddr_t end)
{
	struct vmem_update update;
	int rc = 0;

	if (!vas || end <= start || !UK_PAGING_PAGE_ALIGNED(start) ||
	    !UK_PAGING_PAGE_ALIGNED(end) ||
	    !uk_paging_vaddr_range_isvalid(start, end - start))
		return -EINVAL;
	if (vas == uk_vas_get_active() ||
	    (uk_vas_is_owned(vas) && uk_refcount_read(&vas->refs) != 1))
		return -EBUSY;

	vmem_update_begin(vas, &update, false);
	if (!uk_list_empty(&vas->vma_list)) {
		rc = -EBUSY;
	} else {
		vas->range_start = start;
		vas->range_end = end;
		if (vas->vma_base < start || vas->vma_base >= end)
			vas->vma_base = start;
	}
	vmem_update_end(vas, &update, false);
	return rc;
}

int uk_vas_init_owned(struct uk_vas *vas, struct uk_pagetable *pt,
		      struct uk_alloc *a, void (*release)(struct uk_vas *))
{
	int rc;

	if (!release)
		return -EINVAL;
	rc = uk_vas_init(vas, pt, a);
	if (rc)
		return rc;
	uk_refcount_init(&vas->refs, 1);
	vas->release = release;
	return 0;
}

struct uk_vas *uk_vas_get(struct uk_vas *vas)
{
	if (uk_vas_is_owned(vas))
		uk_refcount_acquire(&vas->refs);
	return vas;
}

void uk_vas_put(struct uk_vas *vas)
{
	if (!uk_vas_is_owned(vas) || !uk_refcount_release(&vas->refs))
		return;
	if (unlikely(uk_lcpu_irqs_disabled() || uk_vas_get_active() == vas))
		UK_CRASH("Unsafe final address space release\n");
	vas->release(vas);
}
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

void uk_vas_destroy(struct uk_vas *vas)
{
	struct uk_vma *vma, *next;
	struct vmem_update update;

	vmem_update_begin(vas, &update, false);

	uk_list_for_each_entry_safe(vma, next, &vas->vma_list, vma_list) {
		vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
		vmem_vma_unlink_and_free(vma);
	}

	UK_ASSERT(uk_list_empty(&vas->vma_list));

	if (uk_vas_get_active() == vas)
		vmem_set_active(__NULL);
	vmem_update_end(vas, &update, false);
}

static void vmem_vma_destroy(struct uk_vma *vma)
{
	UK_ASSERT(vma);

	if (vma->ops->destroy)
		vma->ops->destroy(vma);

	uk_free(vma->vas->a, vma);
}

#if CONFIG_LIBUKVMEM_FILE_RELOAD
/* A page of a file mapping that is read while the VAS is unlocked. It becomes
 * stale if its VMA leaves the address space before the page is updated.
 */
struct vmem_reload {
	struct uk_list_head list;
	__vaddr_t addr;
	bool stale;
};

static void vmem_reload_invalidate(struct uk_vma *vma)
{
	struct vmem_reload *reload;

	uk_list_for_each_entry(reload, &vma->vas->reloads, list) {
		if (reload->addr >= vma->start && reload->addr < vma->end)
			reload->stale = true;
	}
}
#endif /* CONFIG_LIBUKVMEM_FILE_RELOAD */

static inline void vmem_vma_retire(struct uk_vma *vma)
{
#if CONFIG_LIBUKVMEM_FILE_RELOAD
	vmem_reload_invalidate(vma);
#endif
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_FILE_BACKING
	UK_ASSERT(vma->vas->update);
	uk_list_add_tail(&vma->vma_list, &vma->vas->update->retired);
#else
	vmem_vma_destroy(vma);
#endif
}

static void vmem_vma_unlink_and_free(struct uk_vma *vma)
{
	UK_ASSERT(vma);
	UK_ASSERT(!uk_list_empty(&vma->vma_list));

	uk_list_del(&vma->vma_list);
	vmem_vma_retire(vma);
}

#if CONFIG_LIBUKVMEM_ANON_COW
int vmem_cow_clone(struct uk_vas *src, struct uk_vas *dst)
{
	struct vmem_update update;
	struct uk_vma *vma, *copy;
	int rc;

	vmem_update_begin(src, &update, false);
	vmem_cow_set_pending(src, true);
	/* The destination is private to the cloner. Only src needs locking. */
	if (src->range_start < dst->range_start ||
	    src->range_end > dst->range_end) {
		rc = -ENOTSUP;
		goto finish;
	}
	dst->range_start = src->range_start;
	dst->range_end = src->range_end;
	dst->vma_base = src->vma_base;
	uk_list_for_each_entry(vma, &src->vma_list, vma_list) {
		if (!vma->ops->clone_cow ||
		    vma->page_lvl > UK_PAGING_PAGE_LEVEL ||
		    vma->start < dst->range_start ||
		    vma->end > dst->range_end) {
			rc = -ENOTSUP;
			goto finish;
		}
	}
	uk_list_for_each_entry(vma, &src->vma_list, vma_list) {
		copy = NULL;
		rc = vma->ops->clone_cow(vma, dst, &copy);
		if (rc)
			goto finish;
		if (!copy) {
			copy = uk_malloc(dst->a, sizeof(*copy));
			if (!copy) {
				rc = -ENOMEM;
				goto finish;
			}
		}
		memcpy_isr(copy, vma, sizeof(*copy));
		copy->vas = dst;
		uk_list_add_tail(&copy->vma_list, &dst->vma_list);
	}
	rc = vmem_cow_clone_frames(src, dst);
finish:
	vmem_update_end(src, &update, false);
	if (rc)
		uk_vas_put(dst);
	vmem_cow_set_pending(src, false);
	return rc;
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

static struct uk_vma *vmem_vma_find(struct uk_vas *vas, __vaddr_t vaddr,
				    __sz len)
{
	struct uk_vma *vma;
	__vaddr_t vstart = vaddr;
	__vaddr_t vend = vaddr + MAX(len, (__sz)1);

	UK_ASSERT(vas);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);

	uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
		if ((vend > vma->start) && (vstart < vma->end))
			return vma;
	}

	return __NULL;
}

const struct uk_vma *uk_vma_find(struct uk_vas *vas, __vaddr_t vaddr)
{
#if CONFIG_HAVE_SMP
	unsigned long irqf;
	const struct uk_vma *vma;

	ukplat_spin_lock_irqsave(&vas->lock, irqf);
	vma = vmem_vma_find(vas, vaddr, 0);
	ukplat_spin_unlock_irqrestore(&vas->lock, irqf);
	return vma;
#else /* !CONFIG_HAVE_SMP */
	return vmem_vma_find(vas, vaddr, 0);
#endif /* !CONFIG_HAVE_SMP */
}

#if CONFIG_LIBUKVMEM_SHARED_ID
bool uk_vma_shared_id(struct uk_vas *vas, __vaddr_t vaddr,
		      struct uk_vma_shared_id *id)
{
	struct uk_vma *vma;
	bool shared;
#if CONFIG_HAVE_SMP
	unsigned long irqf;
#endif /* CONFIG_HAVE_SMP */

	UK_ASSERT(id);

#if CONFIG_HAVE_SMP
	ukplat_spin_lock_irqsave(&vas->lock, irqf);
#endif /* CONFIG_HAVE_SMP */
	vma = vmem_vma_find(vas, vaddr, 0);
	shared = vma && vma->ops->shared_id;
	if (shared)
		vma->ops->shared_id(vma, vaddr, id);
#if CONFIG_HAVE_SMP
	ukplat_spin_unlock_irqrestore(&vas->lock, irqf);
#endif /* CONFIG_HAVE_SMP */
	UK_ASSERT(!shared || id->object);
	return shared;
}
#endif /* CONFIG_LIBUKVMEM_SHARED_ID */

static int vmem_vma_find_range(struct uk_vas *vas, __vaddr_t *vaddr, __sz *len,
			       struct uk_vma **start, struct uk_vma **end,
			       int strict)
{
	struct uk_vma *vma_start, *vma_end, *next;
	__vaddr_t vstart, vend;
	__sz vl;
	int algn_lvl;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	UK_ASSERT(vaddr);
	vstart = *vaddr;

	UK_ASSERT(len);
	vl = *len;

	UK_ASSERT(vstart <= __VADDR_MAX - vl);
	vend = vstart + vl;

	if (!*start) {
		vma_start = vmem_vma_find(vas, vstart, vl);
		if (unlikely(!vma_start))
			return -ENOENT;
	} else {
		vma_start = *start;
	}

	/* Adjust vstart to make sure it is within the VMA. We expect
	 * vstart to be properly aligned by the caller.
	 */
	UK_ASSERT(vstart < vma_start->end);
	if (vstart < vma_start->start) {
		if (strict)
			return -ENOENT;

		vstart = vma_start->start;
	} else if (vstart > vma_start->start) {
		algn_lvl = MAX(vma_start->page_lvl, UK_PAGING_PAGE_LEVEL);
		if (!UK_PAGING_PAGE_Lx_ALIGNED(vstart, algn_lvl))
			return -EINVAL;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vstart, MAX(vma_start->page_lvl,
							UK_PAGING_PAGE_LEVEL)));

	/* Find the end VMA */
	vma_end = vma_start;
	if (likely(vl > 0)) {
		while (vma_end->vma_list.next != &vas->vma_list) {
			if (vend > vma_end->start && vend <= vma_end->end)
				break;

			/* In strict mode, we do not allow the specified
			 * address range to contain holes between VMAs
			 */
			next = uk_list_next_entry(vma_end, vma_list);
			if (strict && vma_end->end != next->start)
				return -ENOENT;

			if (vend <= next->start)
				break;

			vma_end = next;
		}

		/* Adjust vend to make sure it is within the VMA. We expect
		 * vend to be properly aligned by the caller (via len).
		 */
		if (vend > vma_end->end) {
			if (strict)
				return -ENOENT;

			vend = vma_end->end;
		} else if (vend < vma_end->end) {
			algn_lvl = MAX(vma_end->page_lvl, UK_PAGING_PAGE_LEVEL);
			if (!UK_PAGING_PAGE_Lx_ALIGNED(vend, algn_lvl))
				return -EINVAL;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vend, MAX(vma_end->page_lvl,
						      UK_PAGING_PAGE_LEVEL)));

	UK_ASSERT(vend > vstart);
	UK_ASSERT(vstart >= vma_start->start && vstart < vma_start->end);
	UK_ASSERT(vend > vma_end->start && vend <= vma_end->end);
	UK_ASSERT(uk_paging_vaddr_range_isvalid(vstart, vl));

	*vaddr = vstart;
	*len   = vend - vstart;
	*start = vma_start;
	*end   = vma_end;

	return 0;
}

static void vmem_vma_insert(struct uk_vas *vas, struct uk_vma *vma)
{
	struct uk_list_head *prev;
	struct uk_vma *cur;

	UK_ASSERT(vas);
	UK_ASSERT(uk_list_empty(&vma->vma_list));
	UK_ASSERT(!vmem_vma_find(vas, vma->start, vma->end - vma->start));

	prev = &vas->vma_list;
	uk_list_for_each_entry(cur, &vas->vma_list, vma_list) {
		if (vma->start < cur->end) {
			UK_ASSERT(vma->end <= cur->start);

			uk_list_add(&vma->vma_list, prev);
			return;
		}

		prev = &cur->vma_list;
	}

	uk_list_add_tail(&vma->vma_list, &vas->vma_list);
}

static inline int vmem_vma_can_merge(struct uk_vma *vma, struct uk_vma *next)
{
	UK_ASSERT(vma);
	UK_ASSERT(next);
	UK_ASSERT(vma->vas == next->vas);

	return ((vma->end == next->start) &&
		(vma->ops == next->ops) &&
		(vma->attr == next->attr) &&
		(vma->flags == next->flags) &&
		(vma->page_lvl == next->page_lvl) &&
		(vma->name == next->name));
}

static int vmem_vma_do_try_merge_with_next(struct uk_vma *vma)
{
	struct uk_vma *next;
	int rc;

	UK_ASSERT(vma);

	if (vma->vma_list.next == &vma->vas->vma_list)
		return -ENOENT;

	next = uk_list_next_entry(vma, vma_list);

	if (!vmem_vma_can_merge(vma, next))
		return -EPERM;

	rc = VMA_MERGE(vma, next);
	if (unlikely(rc))
		return rc;

	/* Expand the VMA to include the next VMA */
	vma->end = next->end;

	/* Remove and destroy the next VMA. However, we keep the mapping! */
	vmem_vma_unlink_and_free(next);

	return 0;
}

static struct uk_vma *vmem_vma_try_merge_with_next(struct uk_vma *vma)
{
	vmem_vma_do_try_merge_with_next(vma);
	return vma;
}

static struct uk_vma *vmem_vma_try_merge_with_prev(struct uk_vma *vma)
{
	struct uk_vma *prev;

	if (vma->vma_list.prev == &vma->vas->vma_list)
		return vma;

	prev = uk_list_prev_entry(vma, vma_list);
	return (vmem_vma_do_try_merge_with_next(prev) == 0) ? prev : vma;
}

static struct uk_vma *vmem_vma_try_merge(struct uk_vma *vma)
{
	vmem_vma_try_merge_with_next(vma);
	return vmem_vma_try_merge_with_prev(vma);
}

static int vmem_vma_split(struct uk_vma *vma, __vaddr_t vaddr,
			  struct uk_vma **new_vma)
{
	struct uk_vma *v = __NULL;
	int rc;

	UK_ASSERT(vma);
	UK_ASSERT(new_vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vma->end - vaddr,
					    MAX(vma->page_lvl,
						UK_PAGING_PAGE_LEVEL)));

	rc = VMA_SPLIT(vma, vaddr, &v);
	if (unlikely(rc))
		return rc;

	if (!v) {
		v = uk_malloc(vma->vas->a, sizeof(struct uk_vma));
		if (unlikely(!v))
			return -ENOMEM;
	}

	UK_ASSERT(v);

	UK_INIT_LIST_HEAD(&v->vma_list);
	v->start	= vaddr;
	v->end		= vma->end;
	v->vas		= vma->vas;
	v->ops		= vma->ops;
	v->attr		= vma->attr;
	v->flags	= vma->flags;
	v->page_lvl	= vma->page_lvl;
	v->name		= vma->name;

	vma->end	= vaddr;

	uk_list_add(&v->vma_list, &vma->vma_list);

	*new_vma = v;
	return 0;
}

static inline int vmem_vma_need_split(struct uk_vma *vma, __sz len,
				      unsigned long *attr)
{
	UK_ASSERT(vma);

	return (len > 0) && (!attr || (vma->attr != *attr));
}

#if CONFIG_LIBUKVMEM_FILE_BACKING || CONFIG_LIBUKVMEM_ANON_COW
static int vmem_vma_check_attr(struct uk_vma *start, struct uk_vma *end,
			       unsigned long attr)
{
	struct uk_vma *vma;
	int rc;

	for (vma = start; ; vma = uk_list_next_entry(vma, vma_list)) {
		if (vma->attr != attr && vma->ops->check_attr) {
			rc = vma->ops->check_attr(vma, attr);
			if (unlikely(rc))
				return rc;
		}
		if (vma == end)
			return 0;
	}
}
#endif

static int vmem_vma_split_vmas(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
			       unsigned long *attr, struct uk_vma **start,
			       struct uk_vma **end, int strict)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	__vaddr_t vend;
	__sz left, right;
	int rc;

	UK_ASSERT(vas);
	UK_ASSERT(start);
	UK_ASSERT(end);

	/*
	 * We can have the following cases:
	 *
	 * AAAAAAAAA        AAAAAAAAA         AAAAAAAAA         AAAAAAAAA
	 * ^-------^        ^---^                 ^---^           ^---^
	 *
	 * AAA C BBB        AAA C BBB         AAA C BBB         AAA C BBB
	 * ^-------^         ^------^         ^------^           ^-----^
	 */
	rc = vmem_vma_find_range(vas, &vaddr, &len, &vma_start, &vma_end,
				 strict);
	if (unlikely(rc))
		return rc;

#if CONFIG_LIBUKVMEM_FILE_BACKING || CONFIG_LIBUKVMEM_ANON_COW
	if (attr) {
		rc = vmem_vma_check_attr(vma_start, vma_end, *attr);
		if (unlikely(rc))
			return rc;
	}
#endif

	vend  = vaddr + len;
	left  = vaddr - vma_start->start;
	right = vma_end->end - vend;

	if (vmem_vma_need_split(vma_start, left, attr)) {
		rc = vmem_vma_split(vma_start, vaddr, &vma);
		if (unlikely(rc))
			return rc;

		UK_ASSERT(vma);

		if (vma_start == vma_end)
			vma_end = vma;

		vma_start = vma;
	}

	if (likely(len > 0)) {
		if (vmem_vma_need_split(vma_end, right, attr)) {
			rc = vmem_vma_split(vma_end, vend, &vma);
			if (unlikely(rc)) {
				vmem_vma_try_merge(vma_start);
				return rc;
			}

			UK_ASSERT(vma);
		}
	} else {
		UK_ASSERT(vma_start == vma_end);
	}

	*start = vma_start;
	*end   = vma_end;

	return 0;
}

/* Argument list is empty to accept (and ignore) any number of args.
 *
 * Do not convert to `uk_vma_op_deny(void)` no matter how much your static code
 * checker screams at you.
 */
int uk_vma_op_deny()
{
	return -EPERM;
}

int uk_vma_op_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	UK_ASSERT(vaddr >= vma->start);
	UK_ASSERT(vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(len));

	return uk_paging_page_unmap(vma->vas->pt, vaddr,
				    len / UK_PAGING_PAGE_SIZE, 0);
}

static void vmem_vma_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len)
{
	int rc;

	UK_ASSERT(vma);

	UK_ASSERT(vaddr >= vma->start && vaddr < vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT((vaddr + len) > vma->start && (vaddr + len) <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(len > 0);

	rc = VMA_UNMAP(vma, vaddr, len);
	if (unlikely(rc)) {
		/* We consider a failure to unmap an address range as fatal
		 * to simplify error handling.
		 */
		UK_CRASH("Failed to unmap address range 0x%" __PRIvaddr
			 "-0x%" __PRIvaddr ": %d", vaddr, vaddr + len, rc);
	}
}

static void vmem_vma_unmap_and_free(struct uk_vma *vma)
{
	vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
	vmem_vma_retire(vma);
}

static void vmem_vma_unmap_and_free_vmas(struct uk_vma *start,
					 struct uk_vma *end)
{
	struct uk_vma *vma = start, *next;

	UK_ASSERT(start);
	UK_ASSERT(end);

	/* It is safe now to unmap and free the VMAs */
	while (vma != end) {
		next = uk_list_next_entry(vma, vma_list);
		vmem_vma_unmap_and_free(vma);

		vma = next;
	}

	vmem_vma_unmap_and_free(end);
}

static int vmem_unmap(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		      unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_split_vmas(vas, vaddr, len, __NULL,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	/* Unlink all VMAs starting from vma_start to vma_end */
	vma_start->vma_list.prev->next = vma_end->vma_list.next;
	vma_end->vma_list.next->prev   = vma_start->vma_list.prev;

	vmem_vma_unmap_and_free_vmas(vma_start, vma_end);

	return 0;
}

int uk_vma_unmap(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		 unsigned long flags)
{
	struct vmem_update update;
	int rc;

	if (unlikely(!len))
		return 0;
	vmem_update_begin(vas, &update, false);
	rc = vmem_unmap(vas, vaddr, len, flags);
	vmem_update_end(vas, &update, false);
	return rc;
}

#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW
static int vmem_unmap_at(struct uk_vas *vas, __vaddr_t addr,
			 const struct uk_vma_ops *ops)
{
	struct vmem_update update;
	struct uk_vma *vma;
	int rc;

	vmem_update_begin(vas, &update, false);
	vma = vmem_vma_find(vas, addr, 0);
	if (!vma)
		rc = -ENOENT;
	else if (ops && (addr != vma->start || vma->ops != ops))
		rc = -EINVAL;
	else
		rc = vmem_unmap(vas, vma->start, uk_vma_len(vma),
				UK_VMA_FLAG_STRICT_VMA_CHECK);
	vmem_update_end(vas, &update, false);
	return rc;
}
#endif /* CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW */

#if CONFIG_HAVE_SMP
int uk_vma_unmap_at(struct uk_vas *vas, __vaddr_t addr)
{
	return vmem_unmap_at(vas, addr, NULL);
}
#endif /* CONFIG_HAVE_SMP */

#if CONFIG_LIBUKVMEM_ANON_COW
int uk_vma_unmap_at_exact(struct uk_vas *vas, __vaddr_t addr,
			  const struct uk_vma_ops *ops)
{
	UK_ASSERT(ops);
	return vmem_unmap_at(vas, addr, ops);
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

static __vaddr_t vmem_first_fit(struct uk_vas *vas, __vaddr_t base, __sz align,
				__sz len)
{
	__vaddr_t vaddr = base;
	struct uk_vma *cur;

	UK_ASSERT(vas);

	/* Since we are scanning the VAS for an empty address range, we need
	 * to be careful not to overflow. Checks are thus always active and not
	 * just asserts.
	 */
	uk_list_for_each_entry(cur, &vas->vma_list, vma_list) {
		if (unlikely(vaddr > __VADDR_MAX - align))
			return UK_PAGING_VADDR_INV;

		vaddr = ALIGN_UP(vaddr, align);

		if (unlikely(vaddr > __VADDR_MAX - len))
			return UK_PAGING_VADDR_INV;

		if (vaddr + len <= cur->start)
			return vaddr;

		vaddr = MAX(cur->end, base);
	}

	if (unlikely(vaddr > __VADDR_MAX - align))
		return UK_PAGING_VADDR_INV;

	return ALIGN_UP(vaddr, align);
}

struct mapx_pagefault_ctx {
	/** Faulting virtual address */
	__vaddr_t vaddr;
	/** Type of the fault */
	unsigned int type;
	/** Trap frame */
	struct uk_lcpu_regs *regs;
	/** VMA in which the fault happens */
	struct uk_vma *vma;
#if CONFIG_LIBUKVMEM_ANON_COW
	struct uk_vm_fault_op *operation;
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
};

#if CONFIG_LIBUKVMEM_ANON_COW
static void vmem_mapx_result(struct uk_pagetable *pt __maybe_unused,
			     __vaddr_t vaddr __unused,
			     __vaddr_t table __unused,
			     unsigned int level __unused, int status, void *arg)
{
	struct mapx_pagefault_ctx *ctx = arg;
	struct uk_vm_fault_op *op = ctx->operation;
	struct uk_paging_batch *batch = __NULL;

	ctx->operation = __NULL;
	if (!op)
		return;
#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
	batch = uk_paging_batch_current(pt);
	UK_ASSERT(batch);
	if (unlikely(!batch))
		UK_CRASH("Cannot stage a VMA mapping outside a paging batch\n");
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */
	op->result(op, status, batch);
}

#define VMEM_MAPX_VMA(vma_) (&(struct mapx_pagefault_ctx){ .vma = (vma_) })
#else /* !CONFIG_LIBUKVMEM_ANON_COW */
#define VMEM_MAPX_VMA(vma) (vma)
#endif /* !CONFIG_LIBUKVMEM_ANON_COW */

static int vmem_mapx_populate(struct uk_pagetable *pt __unused,
			      __vaddr_t vaddr, __vaddr_t pt_vaddr __unused,
			      unsigned int level, __pte_t *pte, void *user)
{
#if CONFIG_LIBUKVMEM_ANON_COW
	struct mapx_pagefault_ctx *ctx = user;
	struct uk_vma *vma = ctx->vma;
#else /* !CONFIG_LIBUKVMEM_ANON_COW */
	struct uk_vma *vma = (struct uk_vma *)user;
#endif /* !CONFIG_LIBUKVMEM_ANON_COW */
	struct uk_vm_fault fault = {
		.vaddr = vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = UK_VMA_FAULT_SOFT | UK_VMA_FAULT_NONPRESENT,
		.pte   = *pte,
		.level = level,
		.regs  = __NULL,
#if CONFIG_LIBUKVMEM_ANON_COW
		.operation = &ctx->operation,
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	};
	int rc;

	UK_ASSERT(vma->ops);
	UK_ASSERT(vma->ops->fault);

	rc = vma->ops->fault(vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

#if CONFIG_LIBUKVMEM_THREAD_VAS
static inline bool vmem_range_allowed(struct uk_vas *vas,
				      __vaddr_t va, __sz len)
{
	if (!vas->range_end)
		return true;
	return va >= vas->range_start && va < vas->range_end &&
	       len <= vas->range_end - va;
}
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

/* Find the address range for a new mapping without changing the VAS. Returns
 * the VMAs to replace, if any, in vma_start and vma_end.
 */
static int vmem_map_range(struct uk_vas *vas, __vaddr_t *vaddr, __sz *length,
			  unsigned long flags, const struct uk_vma_ops *ops,
			  void *args, int algn_lvl, struct uk_vma **vma_start,
			  struct uk_vma **vma_end)
{
	__vaddr_t va = *vaddr, base, start;
	__sz len = *length;
	int rc, strict;

	*vma_start = __NULL;
	*vma_end = __NULL;

	if (va == UK_PAGING_VADDR_ANY) {
		/* Select the first virtual address range starting at the
		 * mapping base that can accommodate the requested VMA.
		 */
		base = (ops->get_base) ? ops->get_base(vas, args, flags) :
					 vas->vma_base;
#if CONFIG_LIBUKVMEM_THREAD_VAS
		base = MAX(base, vas->range_start);
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

		va = vmem_first_fit(vas, base, UK_PAGING_PAGE_Lx_SIZE(algn_lvl),
				    len);
		if (unlikely(va == UK_PAGING_VADDR_INV))
			return -ENOMEM;
	} else {
		if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl)))
			return -EINVAL;
#if CONFIG_LIBUKVMEM_THREAD_VAS
		if (!vmem_range_allowed(vas, va, len))
			return -ENOMEM;
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

		/* The caller specified an exact address to map to. We only
		 * allow this if the mapping does not collide with other
		 * mappings. However, we enforce the new mapping if the replace
		 * flag is provided by unmapping everything in the range first.
		 */
		if ((*vma_start = vmem_vma_find(vas, va, len))) {
			if (unlikely(!(flags & UK_VMA_MAP_REPLACE)))
				return -EEXIST;

			strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
			start = va;
			rc = vmem_vma_find_range(vas, &start, &len, vma_start,
						 vma_end, strict);
			if (unlikely(rc))
				return rc;
		}
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(va, algn_lvl));
	UK_ASSERT(va <= __VADDR_MAX - len);

	/* Applications can request invalid memory ranges in mmap. In case the
	 * address is not valid, then ENOMEM is the specfied error code.
	 * This should only happen rarely in practice, for example when JS
	 * engines (mozjs) do weird stuff to figure out the available address
	 * bits.
	 */
	if (unlikely(!uk_paging_vaddr_range_isvalid(va, len)))
		return -ENOMEM;
#if CONFIG_LIBUKVMEM_THREAD_VAS
	if (!vmem_range_allowed(vas, va, len))
		return -ENOMEM;
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

	*vaddr = va;
	*length = len;
	return 0;
}

#if VMEM_PREFILL
struct vmem_prefill {
	__paddr_t *frames;
#if CONFIG_LIBUKVMEM_FILE_COW
	struct cow_slot **slots;
#endif
	__sz count;
	__sz transferred;
	unsigned int level;
};

static void vmem_prefill_release(struct uk_vas *vas, struct vmem_prefill *fill)
{
	struct uk_falloc *fa = vas->pt->fa;
	unsigned long pages = UK_PAGING_PAGE_Lx_SIZE(fill->level) /
			      UK_PAGING_PAGE_SIZE;
	__sz i;

	if (!fill->frames)
		return;
	for (i = fill->transferred; i < fill->count; i++) {
#if CONFIG_LIBUKVMEM_FILE_COW
		if (fill->slots) {
			vmem_cow_discard_page(fill->slots[i]);
			continue;
		}
#endif
		fa->ffree(fa, fill->frames[i], pages);
	}
#if CONFIG_LIBUKVMEM_FILE_COW
	uk_free(vas->a, fill->slots);
#endif
	uk_free(vas->a, fill->frames);
	*fill = (struct vmem_prefill){ 0 };
}

static int vmem_prefill_alloc_page(struct uk_vas *vas,
				   struct vmem_prefill *fill __maybe_unused,
				   __sz i __maybe_unused, unsigned long pages,
				   __paddr_t *paddr)
{
	struct uk_falloc *fa = vas->pt->fa;

#if CONFIG_LIBUKVMEM_FILE_COW
	if (fill->slots) {
		fill->slots[i] = vmem_cow_prepare_page(vas, paddr);
		return fill->slots[i] ? 0 : -ENOMEM;
	}
#endif
	return fa->falloc(fa, paddr, pages, FALLOC_FLAG_ALIGNED);
}

static int vmem_prefill_read(struct uk_vma *vma, struct vmem_prefill *fill,
			     __sz len, unsigned int level)
{
	__sz size = UK_PAGING_PAGE_Lx_SIZE(level);
	unsigned long pages = size / UK_PAGING_PAGE_SIZE;
	__sz count = len / size;
	__sz i;
	int rc;

	if (unlikely(!count || count > __SZ_MAX / sizeof(*fill->frames)))
		return -ENOMEM;

	fill->level = level;
	fill->frames = uk_malloc(vma->vas->a, count * sizeof(*fill->frames));
	if (unlikely(!fill->frames))
		return -ENOMEM;

#if CONFIG_LIBUKVMEM_FILE_COW
	if (vma->ops->cow_pages) {
		UK_ASSERT(level == UK_PAGING_PAGE_LEVEL);
		fill->slots = uk_malloc(vma->vas->a,
					count * sizeof(*fill->slots));
		if (unlikely(!fill->slots))
			return -ENOMEM;
	}
#endif
	for (i = 0; i < count; i++) {
		__paddr_t paddr = UK_PAGING_PADDR_ANY;
		void *dst;

		rc = vmem_prefill_alloc_page(vma->vas, fill, i, pages, &paddr);
		if (unlikely(rc))
			return rc;
		fill->frames[fill->count++] = paddr;
		dst = (void *)uk_pt_frame_vaddr(paddr);
		rc = vma->ops->populate_read(vma, dst, size, i * size);
		if (unlikely(rc))
			return rc;
	}

	return 0;
}

#if CONFIG_LIBUKVMEM_FILE_COW
static void vmem_prefill_install_cow(struct vmem_prefill *fill,
				     __vaddr_t first, __sz count)
{
	for (__sz i = 0; i < count; i++)
		vmem_cow_install_page(fill->slots[i],
				      first + i * UK_PAGING_PAGE_SIZE);
	fill->transferred = count;
}
#endif

static int vmem_prefill_map(struct uk_vma *vma, struct vmem_prefill *fill)
{
	struct uk_pagetable *pt = vma->vas->pt;
	__sz size = UK_PAGING_PAGE_Lx_SIZE(fill->level);
	__sz count = uk_vma_len(vma) / size;
	unsigned long flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE |
			      UK_PAGING_PAGE_FLAG_SIZE(fill->level);
	__sz i;
	int rc;

	UK_ASSERT(count <= fill->count);
#if CONFIG_LIBUKVMEM_FILE_COW
	if (fill->slots && !(vma->attr & (UK_PAGING_PAGE_ATTR_PROT_READ |
					  UK_PAGING_PAGE_ATTR_PROT_WRITE |
					  UK_PAGING_PAGE_ATTR_PROT_EXEC))) {
		vmem_prefill_install_cow(fill, vma->start, count);
		return 0;
	}
#endif
	for (i = 0; i < count; i++) {
		rc = uk_paging_page_map(pt, vma->start + i * size,
					fill->frames[i], 1, vma->attr, flags);
		if (unlikely(rc)) {
			if (i)
				vmem_vma_unmap(vma, vma->start, i * size);
#if CONFIG_LIBUKVMEM_FILE_COW
			if (fill->slots)
				return rc;
#endif
			fill->transferred = i;
			return rc;
		}
	}
#if CONFIG_LIBUKVMEM_FILE_COW
	if (fill->slots)
		vmem_prefill_install_cow(fill, vma->start, count);
#endif
	fill->transferred = count;
	return 0;
}
#endif /* VMEM_PREFILL */

int uk_vma_map(struct uk_vas *vas, __vaddr_t *vaddr, __sz len,
	       unsigned long attr, unsigned long flags, const char *name,
	       const struct uk_vma_ops *ops, void *args)
{
	unsigned int order = UK_VMA_MAP_SIZE_TO_ORDER(flags);
	int rc, to_lvl, algn_lvl;
	const unsigned long req_flags = flags;
	const __sz req_len = len;
	struct uk_vma *vma_start;
	struct uk_vma *vma_end;
	struct uk_vma *vma;
	struct vmem_update update;
	unsigned long extf;
	unsigned long flgs;
	__vaddr_t va;
#if VMEM_PREFILL
	struct vmem_prefill fill = { 0 };
	__vaddr_t new_va;
	__sz new_len;
#endif /* VMEM_PREFILL */

	UK_ASSERT(vas);
	UK_ASSERT(vaddr);
	UK_ASSERT(ops);
	UK_ASSERT(len > 0);

	if (order > 0) {
		UK_ASSERT(order >= 12);

		to_lvl   = UK_PAGING_PAGE_SHIFT_Lx(order);
		algn_lvl = to_lvl;

		UK_ASSERT(UK_PAGING_PAGE_Lx_HAS(algn_lvl));
	} else {
		to_lvl   = -1;
		algn_lvl = UK_PAGING_PAGE_LEVEL;
	}

#if CONFIG_LIBUKVMEM_ANON_COW
	if (vmem_vma_private_cow(ops) || vmem_vma_shared_anon(ops)) {
		if (!vas->cow || (order && algn_lvl != UK_PAGING_PAGE_LEVEL))
			return -ENOTSUP;
		to_lvl = UK_PAGING_PAGE_LEVEL;
	}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	if (unlikely(!UK_PAGING_PAGE_Lx_ALIGNED(len, algn_lvl)))
		return -EINVAL;

#if VMEM_PREFILL
retry:
#endif /* VMEM_PREFILL */
	va = *vaddr;
	len = req_len;
	flags = req_flags;
	vmem_update_begin(vas, &update, false);
	rc = vmem_map_range(vas, &va, &len, flags, ops, args, algn_lvl,
			    &vma_start, &vma_end);
	vmem_update_end(vas, &update, false);
	if (unlikely(rc))
		return rc;

	/* Create a new VMA for the requested range. */
	if (ops->new) {
		/* Split also needs to allocate a new VMA */
		UK_ASSERT(ops->split);

		vma = __NULL;
		rc = ops->new(vas, va, len, args, attr, &flags, &vma);
		if (unlikely(rc))
			return rc;
	} else {
		vma = uk_malloc(vas->a, sizeof(struct uk_vma));
		if (unlikely(!vma))
			return -ENOMEM;

		vma->name = __NULL;
	}

	UK_ASSERT(vma);

	/* Extract extended flags */
	extf = flags & (UK_VMA_MAP_EXTF_MASK << UK_VMA_MAP_EXTF_SHIFT);

	UK_INIT_LIST_HEAD(&vma->vma_list);
	vma->start	= va;
	vma->end	= va + len;
	vma->vas	= vas;
	vma->ops	= ops;
	vma->attr	= attr;
	vma->flags	= extf;
	vma->page_lvl	= to_lvl;
	if (name)
		vma->name = name;

	if (flags & UK_VMA_MAP_UNINITIALIZED)
		vma->flags |= UK_VMA_FLAG_UNINITIALIZED;

#if VMEM_PREFILL
	/* Reading file contents may sleep, so this happens without the lock
	 * and before any previous mapping is removed.
	 */
	if ((flags & UK_VMA_MAP_POPULATE) && ops->populate_read) {
		rc = vmem_prefill_read(vma, &fill, len, algn_lvl);
		if (unlikely(rc))
			goto destroy;
	}
#endif /* VMEM_PREFILL */

	vmem_update_begin(vas, &update, false);
#if VMEM_PREFILL
	/* The VAS may have changed in the meantime. */
	new_va = *vaddr;
	new_len = req_len;
	rc = vmem_map_range(vas, &new_va, &new_len, flags, ops, args, algn_lvl,
			    &vma_start, &vma_end);
	if (unlikely(rc))
		goto unlock;

	/* The contents that were read do not depend on the address. All other
	 * VMAs are created for one particular range.
	 */
	if (unlikely(fill.frames ? new_len > len :
				   ops->new && (new_va != va ||
						new_len != len))) {
		vmem_update_end(vas, &update, false);
		vmem_prefill_release(vas, &fill);
		vmem_vma_destroy(vma);
		goto retry;
	}
	va = new_va;
	len = new_len;
	vma->start = va;
	vma->end = va + len;
#endif /* VMEM_PREFILL */

	/* If this mapping replaces existing VMAs we now have to unmap them
	 * before we attempt to map the new VMA because this entail changes to
	 * the page table.
	 */
	if (vma_start) {
		rc = vmem_vma_split_vmas(vas, va, req_len, __NULL, &vma_start,
					 &vma_end,
					 flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
		if (unlikely(rc))
			goto unlock;

		UK_ASSERT(vma_end->end - vma_start->start == len);

		/* Unlink all VMAs starting from vma_start to vma_end */
		vma_start->vma_list.prev->next = vma_end->vma_list.next;
		vma_end->vma_list.next->prev   = vma_start->vma_list.prev;

		vmem_vma_unmap_and_free_vmas(vma_start, vma_end);
	}

	UK_ASSERT(vmem_vma_find(vas, va, len) == __NULL);

#if VMEM_PREFILL
	if (fill.frames) {
		rc = vmem_prefill_map(vma, &fill);
		if (unlikely(rc))
			goto unlock;
		flags &= ~UK_VMA_MAP_POPULATE;
	}
#endif /* VMEM_PREFILL */
	if (flags & UK_VMA_MAP_POPULATE) {
		unsigned long pages = len >> UK_PAGING_PAGE_Lx_SHIFT(algn_lvl);
		struct uk_paging_page_mapx mapx = {
			.map = vmem_mapx_populate,
#if CONFIG_LIBUKVMEM_ANON_COW
			.result = vmem_mapx_result,
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
			.ctx = VMEM_MAPX_VMA(vma),
		};

		UK_ASSERT(vma->ops->fault);

		if (vma->page_lvl >= 0) {
			/* Enforce desired page size when populating the VMA */
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
		} else {
			flgs = 0;
		}

		rc = uk_paging_page_mapx(vas->pt, vma->start, 0, pages,
					 vma->attr, flgs, &mapx);
		if (unlikely(rc)) {
			/* If the address range replaces existing mappings, we
			 * have an unrecoverable error and the address range
			 * will be empty!
			 */
#if VMEM_PREFILL
			vmem_vma_unmap(vma, vma->start, uk_vma_len(vma));
#elif CONFIG_LIBUKVMEM_ANON_COW
			if (vmem_vma_private_cow(vma->ops) ||
			    vmem_vma_shared_anon(vma->ops))
				vmem_vma_unmap(vma, va, len);
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
			goto unlock;
		}
	}

	vmem_vma_insert(vas, vma);
	vmem_vma_try_merge(vma);
	vmem_update_end(vas, &update, false);
#if VMEM_PREFILL
	vmem_prefill_release(vas, &fill);
#endif /* VMEM_PREFILL */

	*vaddr = va;
	return 0;

unlock:
	vmem_update_end(vas, &update, false);
#if VMEM_PREFILL
destroy:
	vmem_prefill_release(vas, &fill);
#endif /* VMEM_PREFILL */
	vmem_vma_destroy(vma);
	return rc;
}

int uk_vma_op_set_attr(struct uk_vma *vma, unsigned long attr)
{
	unsigned long pgs = uk_vma_len(vma) / UK_PAGING_PAGE_SIZE;

	return uk_paging_page_set_attr(vma->vas->pt, vma->start, pgs, attr, 0);
}

static int vmem_vma_set_attr(struct uk_vma *vma, unsigned long attr)
{
	int rc;

	UK_ASSERT(vma);

	if (vma->attr == attr)
		return 0;

	/* Do not change attributes if there is no VMA handler for this */
	if (!vma->ops->set_attr)
		return 0;

	rc = VMA_SETATTR(vma, attr);
	if (unlikely(rc)) {
#if CONFIG_LIBUKVMEM_FILE_BACKING
		return rc;
#else
		/* We consider a failure to set attributes in an address range
		 * as fatal to simplify error handling. In contrast to unmap(),
		 * this can be changed if necessary.
		 */
		UK_CRASH("Failed to set attributes in address range "
			 "0x%" __PRIvaddr "-0x%" __PRIvaddr " to 0x%lx: %d",
			 vma->start, vma->end, attr, rc);
#endif
	}

	vma->attr = attr;
	return 0;
}

static int vmem_vma_set_attr_vmas(struct uk_vma *start, struct uk_vma *end,
				  unsigned long attr)
{
	struct uk_vma *vma;
	int rc;

	UK_ASSERT(start);
	UK_ASSERT(end);

	for (vma = start; ; vma = uk_list_next_entry(vma, vma_list)) {
		rc = vmem_vma_set_attr(vma, attr);
		if (unlikely(rc))
			return rc;
		if (vma == end)
			break;
	}

	/* Do a second pass and try to merge VMAs */
	vma = vmem_vma_try_merge_with_next(end);
	UK_ASSERT(vma == end);

	vma = start;
	while (vma != end) {
		vma = vmem_vma_try_merge_with_prev(vma);
		vma = uk_list_next_entry(vma, vma_list);
	}

	vmem_vma_try_merge_with_prev(end);
	return 0;
}

int uk_vma_set_attr(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		    unsigned long attr, unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	struct vmem_update update;
	int rc;

	if (unlikely(len == 0))
		return 0;

	vmem_update_begin(vas, &update, false);
	rc = vmem_vma_split_vmas(vas, vaddr, len, &attr,
				 &vma_start, &vma_end, strict);
	if (!rc)
		rc = vmem_vma_set_attr_vmas(vma_start, vma_end, attr);
	vmem_update_end(vas, &update, false);
	return (rc == -ENOENT && !strict) ? 0 : rc;
}

#if CONFIG_LIBUKVMEM_FILE_BACKING
static __sz vmem_sync_range(struct uk_vas *vas, struct uk_vma *vma,
			    __vaddr_t addr, __vaddr_t end, bool *hole)
{
	__sz count = 0;

	*hole = false;
	while (vma && vma->start < end) {
		if (addr < vma->start)
			*hole = true;
		if (vma->ops->sync_prepare)
			count++;
		addr = vma->end;
		if (addr >= end || vma->vma_list.next == &vas->vma_list)
			break;
		vma = uk_list_next_entry(vma, vma_list);
	}
	*hole |= addr < end;
	return count;
}

int uk_vma_sync(struct uk_vas *vas, __vaddr_t addr, __sz len)
{
	struct uk_vma_sync *sync = NULL;
	struct uk_vma *first, *vma;
	struct vmem_update update;
	__vaddr_t end = addr + len;
	__sz capacity = 0, count, used = 0;
	bool hole;
	int rc = 0;

	if (!len)
		return 0;
	if (end < addr)
		return -ENOMEM;

retry:
	vmem_update_begin(vas, &update, false);
	first = vmem_vma_find(vas, addr, len);
	count = vmem_sync_range(vas, first, addr, end, &hole);
	if (!count) {
		vmem_update_end(vas, &update, false);
		uk_free(vas->a, sync);
		return hole ? -ENOMEM : 0;
	}
	if (count > capacity) {
		vmem_update_end(vas, &update, false);
		uk_free(vas->a, sync);
		sync = uk_malloc(vas->a, count * sizeof(*sync));
		if (unlikely(!sync))
			return -ENOMEM;
		capacity = count;
		goto retry;
	}
	for (vma = first; vma->start < end;
	     vma = uk_list_next_entry(vma, vma_list)) {
		if (vma->ops->sync_prepare)
			vma->ops->sync_prepare(vma, &sync[used++]);
		if (vma->end >= end || vma->vma_list.next == &vas->vma_list)
			break;
	}
	vmem_update_end(vas, &update, false);

	for (__sz i = 0; i < used; i++) {
		int result = 0;

		if (!i || sync[i].target != sync[i - 1].target ||
		    sync[i].writeback != sync[i - 1].writeback)
			result = sync[i].writeback(sync[i].target);
		if (!rc)
			rc = result;
	}
	for (__sz i = 0; i < used; i++)
		sync[i].release(sync[i].target);
	uk_free(vas->a, sync);
	return rc ? rc : (hole ? -ENOMEM : 0);
}
#endif /* CONFIG_LIBUKVMEM_FILE_BACKING */

static int vmem_mapx_advise(struct uk_pagetable *pt,
			    __vaddr_t vaddr, __vaddr_t pt_vaddr,
			    unsigned int level, __pte_t *pte, void *user)
{
	__pte_t opte;
	int rc;

	/* With advise it can happen that we get calls for pages already
	 * present. Just ignore these.
	 */
	rc = uk_paging_pte_read(pt_vaddr, level,
				UK_PAGING_PT_Lx_IDX(vaddr, level), &opte);
	if (unlikely(rc))
		return rc;

	if (UK_PAGING_PT_Lx_PTE_PRESENT(opte, level))
		return UK_PAGING_PAGE_MAPX_ESKIP;

	return vmem_mapx_populate(pt, vaddr, pt_vaddr, level, pte, user);
}

int uk_vma_op_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
		     unsigned long advice)
{
	unsigned int lvl;
	unsigned long flgs;
	int rc;

	/* WILLNEED takes precedence over DONTNEED */
	if (advice & UK_VMA_ADV_WILLNEED) {
		struct uk_paging_page_mapx mapx = {
			.map = vmem_mapx_advise,
#if CONFIG_LIBUKVMEM_ANON_COW
			.result = vmem_mapx_result,
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
			.ctx = VMEM_MAPX_VMA(vma),
		};

		if (vma->page_lvl >= 0) {
			flgs = UK_PAGING_PAGE_FLAG_SIZE(vma->page_lvl) |
				UK_PAGING_PAGE_FLAG_FORCE_SIZE;
			lvl  = vma->page_lvl;
		} else {
			flgs = 0;
			lvl  = UK_PAGING_PAGE_LEVEL;
		}

		rc = uk_paging_page_mapx(vma->vas->pt, vaddr, 0,
					 len >> UK_PAGING_PAGE_Lx_SHIFT(lvl),
					 vma->attr, flgs, &mapx);
		if (unlikely(rc))
			return rc;
	} else if (advice & UK_VMA_ADV_DONTNEED) {
		/* Note: We are using the same semantic as Linux here, where
		 * DONTNEED means we will actually free the physical memory and
		 * not only swap it out.
		 */
		rc = uk_vma_op_unmap(vma, vaddr, len);
		if (unlikely(rc))
			return rc;
	}

	/* Add further advices here */

	return 0;
}

static int vmem_vma_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
			   unsigned long advice)
{
	UK_ASSERT(vma);
	UK_ASSERT(vaddr <= __VADDR_MAX - len);
	UK_ASSERT(vaddr >= vma->start && vaddr + len <= vma->end);
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(vaddr, MAX(vma->page_lvl,
						       UK_PAGING_PAGE_LEVEL)));
	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(len, MAX(vma->page_lvl,
						     UK_PAGING_PAGE_LEVEL)));

	return VMA_ADVISE(vma, vaddr, len, advice);
}

static int vmem_advise(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		       unsigned long advice, unsigned long flags)
{
	struct uk_vma *vma_start = __NULL, *vma_end, *vma;
	int strict = (flags & UK_VMA_FLAG_STRICT_VMA_CHECK);
	__vaddr_t vend;
	int rc;

	if (unlikely(len == 0))
		return 0;

	rc = vmem_vma_find_range(vas, &vaddr, &len,
				 &vma_start, &vma_end, strict);
	if (unlikely(rc)) {
		if (rc == -ENOENT && !strict)
			return 0;

		return rc;
	}

	vend = vaddr + len;
	vma  = vma_start;
	while (vma != vma_end) {
		rc = vmem_vma_advise(vma, vaddr, vma->end - vaddr, advice);
		if (unlikely(rc))
			return rc;

		vma   = uk_list_next_entry(vma, vma_list);
		vaddr = vma->start;
	}

	return vmem_vma_advise(vma, vaddr, vend - vaddr, advice);
}

#if CONFIG_LIBUKVMEM_FILE_RELOAD
static int vmem_reload_apply(struct uk_vas *vas, __vaddr_t addr,
			     const void *buffer)
{
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__paddr_t frame;
	__vaddr_t dest;
	__pte_t pte;
	int rc;

	rc = uk_paging_pt_walk(vas->pt, addr, &level, NULL, &pte);
	if (unlikely(rc))
		return rc;
	if (unlikely(!UK_PAGING_PT_Lx_PTE_PRESENT(pte, level)))
		return -ENOMEM;
	frame = UK_PAGING_PT_Lx_PTE_PADDR(pte, level) +
		(addr - UK_PAGING_PAGE_Lx_ALIGN_DOWN(addr, level));
	dest = uk_paging_page_kmap(vas->pt, frame, 1, 0);
	if (unlikely(dest == UK_PAGING_VADDR_INV))
		return -ENOMEM;
	memcpy_isr((void *)dest, buffer, UK_PAGING_PAGE_SIZE);
	uk_paging_page_kunmap(vas->pt, dest, 1, 0);
	return 0;
}

static int vmem_advise_reload(struct uk_vas *vas, __vaddr_t addr, __sz len,
			      unsigned long advice, unsigned long flags)
{
	const int strict = flags & UK_VMA_FLAG_STRICT_VMA_CHECK;
	const __vaddr_t end = addr + len;
	struct uk_vma_file_read source;
	struct vmem_reload reload;
	struct vmem_update update;
	struct uk_vma *vma, *last;
	__vaddr_t start, next;
	__sz span;
	void *buffer = NULL;
	int rc = 0;

	if (unlikely(end < addr))
		return -EINVAL;
	while (addr < end) {
		bool private_cow = false;
		void *destination;
#if CONFIG_LIBUKVMEM_FILE_COW
		struct cow_slot *slot = NULL;
		__paddr_t frame;
#endif

		vma = NULL;
		start = addr;
		span = end - addr;
		vmem_update_begin(vas, &update, false);
		rc = vmem_vma_find_range(vas, &start, &span, &vma, &last,
					 strict);
		if (unlikely(rc)) {
			vmem_update_end(vas, &update, false);
			if (rc == -ENOENT && !strict)
				rc = 0;
			break;
		}

		if (!vma->ops->read_prepare) {
			next = MIN(start + span, vma->end);
			rc = vmem_vma_advise(vma, start, next - start, advice);
			vmem_update_end(vas, &update, false);
			if (unlikely(rc))
				break;
			addr = next;
			continue;
		}

#if CONFIG_LIBUKVMEM_FILE_COW
		private_cow = vma->ops->cow_pages;
#endif
		if (!private_cow && !buffer) {
			vmem_update_end(vas, &update, false);
			buffer = uk_malloc(vas->a, UK_PAGING_PAGE_SIZE);
			if (unlikely(!buffer)) {
				rc = -ENOMEM;
				break;
			}
			continue;
		}
		rc = vma->ops->read_prepare(vma, start - vma->start, &source);
		if (unlikely(rc)) {
			vmem_update_end(vas, &update, false);
			break;
		}
		reload.addr = start;
		reload.stale = false;
		uk_list_add(&reload.list, &vas->reloads);
		vmem_update_end(vas, &update, false);

		destination = buffer;
#if CONFIG_LIBUKVMEM_FILE_COW
		if (private_cow) {
			slot = vmem_cow_prepare_page(vas, &frame);
			if (slot)
				destination = (void *)uk_pt_frame_vaddr(frame);
			else
				rc = -ENOMEM;
		}
#endif
		if (!rc)
			rc = source.read(source.file, destination,
					  UK_PAGING_PAGE_SIZE, source.offset);
		vmem_update_begin(vas, &update, false);
		uk_list_del(&reload.list);
		if (reload.stale) {
			vmem_update_end(vas, &update, false);
#if CONFIG_LIBUKVMEM_FILE_COW
			if (slot)
				vmem_cow_discard_page(slot);
#endif
			source.release(source.file);
			continue;
		}
		if (!rc) {
#if CONFIG_LIBUKVMEM_FILE_COW
			if (slot) {
				/* The VMA may have been split meanwhile */
				vma = vmem_vma_find(vas, start, 0);
				UK_ASSERT(vma);
				rc = uk_vma_op_cow_unmap(vma, start,
							 UK_PAGING_PAGE_SIZE);
				if (!rc) {
					vmem_cow_install_page(slot, start);
					slot = NULL;
				}
			}
			if (!private_cow)
#endif
				rc = vmem_reload_apply(vas, start, buffer);
		}
		vmem_update_end(vas, &update, false);
#if CONFIG_LIBUKVMEM_FILE_COW
		if (slot)
			vmem_cow_discard_page(slot);
#endif
		source.release(source.file);
		if (unlikely(rc))
			break;
		addr = start + UK_PAGING_PAGE_SIZE;
	}
	uk_free(vas->a, buffer);
	return rc;
}
#endif /* CONFIG_LIBUKVMEM_FILE_RELOAD */

int uk_vma_advise(struct uk_vas *vas, __vaddr_t vaddr, __sz len,
		  unsigned long advice, unsigned long flags)
{
	struct vmem_update update;
	int rc;

	if (unlikely(!len))
		return 0;
#if CONFIG_LIBUKVMEM_FILE_RELOAD
	if ((advice & UK_VMA_ADV_DONTNEED) && !(advice & UK_VMA_ADV_WILLNEED))
		return vmem_advise_reload(vas, vaddr, len, advice, flags);
#endif
	vmem_update_begin(vas, &update, false);
	rc = vmem_advise(vas, vaddr, len, advice, flags);
	vmem_update_end(vas, &update, false);
	return rc;
}

#ifdef CONFIG_LIBUKPAGING
static inline int vmem_largest_level(__vaddr_t vaddr, __sz len,
				   unsigned int max_lvl)
{
	unsigned int lvl = max_lvl;

	while (lvl > UK_PAGING_PAGE_LEVEL) {
		if (UK_PAGING_PAGE_Lx_HAS(lvl) &&
		    UK_PAGING_PAGE_Lx_ALIGNED(vaddr, lvl) &&
		    UK_PAGING_PAGE_Lx_SIZE(lvl) <= len)
			return lvl;

		lvl--;
	}

	return lvl;
}

static inline int vmem_access_allowed(unsigned long attr,
				      unsigned int faulttype)
{
	switch (faulttype & UK_VMA_FAULT_ACCESSTYPE) {
	case UK_VMA_FAULT_READ:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_READ);
	case UK_VMA_FAULT_WRITE:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE);
	case UK_VMA_FAULT_EXEC:
		return (attr & UK_PAGING_PAGE_ATTR_PROT_EXEC);
	}

	return 0;
}

static int vmem_mapx_pagefault(struct uk_pagetable *pt __unused,
			       __vaddr_t vaddr,
			       __vaddr_t pt_vaddr __maybe_unused,
			       unsigned int level, __pte_t *pte, void *user)
{
	struct mapx_pagefault_ctx *ctx = (struct mapx_pagefault_ctx *)user;
	int rc;

	UK_ASSERT(ctx->vma->ops);
	UK_ASSERT(ctx->vma->ops->fault);

	struct uk_vm_fault fault = {
		.vaddr = ctx->vaddr,
		.vbase = vaddr,
		.len   = UK_PAGING_PAGE_Lx_SIZE(level),
		.paddr = UK_PAGING_PT_Lx_PTE_PADDR(*pte, level),
		.type  = ctx->type,
		.pte   = *pte,
		.level = level,
		.regs  = ctx->regs,
#if CONFIG_LIBUKVMEM_ANON_COW
		.operation = &ctx->operation,
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	};

	rc = ctx->vma->ops->fault(ctx->vma, &fault);
	if (unlikely(rc)) {
		if (rc == -ENOMEM)
			return UK_PAGING_PAGE_MAPX_ETOOBIG;

		return rc;
	}

	UK_ASSERT(UK_PAGING_PAGE_Lx_ALIGNED(fault.paddr, fault.level));

	*pte = UK_PAGING_PT_Lx_PTE_SET_PADDR(fault.pte, fault.level,
					     fault.paddr);

	return 0;
}

static int vmem_handle_fault(struct uk_vas *vas, __vaddr_t vaddr,
			     unsigned int type, struct uk_lcpu_regs *regs)
{
	const unsigned int demand_lvl =
		UK_PAGING_PAGE_SHIFT_Lx(CONFIG_LIBUKVMEM_DEMAND_PAGE_IN_SIZE);
	struct uk_pagetable *pt;
	struct mapx_pagefault_ctx ctx = {
		.vaddr = vaddr,
		.type  = type,
		.regs  = regs,
	};
	struct uk_paging_page_mapx mapx = {
		.map = vmem_mapx_pagefault,
#if CONFIG_LIBUKVMEM_ANON_COW
		.result = vmem_mapx_result,
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
		.ctx = &ctx,
	};
	__vaddr_t vbase;
	unsigned int lvl = UK_PAGING_PAGE_LEVEL;
	unsigned long flags;
#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW
	__pte_t pte;
#endif /* CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW */
	int rc;

	/* If the page fault was caused by an access to a region not covered by
	 * a virtual memory area, fail early.
	 */
	ctx.vma = vmem_vma_find(vas, vaddr, 0);
	if (unlikely(!ctx.vma))
		return -EFAULT;

	UK_ASSERT(vaddr >= ctx.vma->start && vaddr < ctx.vma->end);

	/* Fail if the access is not compatible with the VMA's settings */
#if CONFIG_LIBUKVMEM_ANON_COW
	if (!(type & VMEM_FAULT_DMA) &&
	    unlikely(!vmem_access_allowed(ctx.vma->attr, type)))
#else /* !CONFIG_LIBUKVMEM_ANON_COW */
	if (unlikely(!vmem_access_allowed(ctx.vma->attr, type)))
#endif /* !CONFIG_LIBUKVMEM_ANON_COW */
		return -EFAULT;

	UK_ASSERT(ctx.vma->vas);
	UK_ASSERT(ctx.vma->vas->pt);
	pt = ctx.vma->vas->pt;

#if CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW
	/* Another CPU may have resolved the fault in the meantime or have
	 * changed a translation that this CPU still has in its TLB. There is
	 * nothing to do if the current translation permits the access.
	 */
	if (!(type & UK_VMA_FAULT_MISCONFIG)) {
		rc = uk_paging_pt_walk(pt, vaddr, &lvl, __NULL, &pte);
		if (unlikely(rc))
			return rc;

		if (UK_PAGING_PT_Lx_PTE_PRESENT(pte, lvl)) {
#if CONFIG_LIBUKVMEM_ANON_COW
			if (!(type & VMEM_FAULT_DMA) &&
			    vmem_access_allowed(uk_pal_attr_from_pte(pte, lvl),
						type))
#else /* !CONFIG_LIBUKVMEM_ANON_COW */
			if (vmem_access_allowed(uk_pal_attr_from_pte(pte, lvl),
						type))
#endif /* !CONFIG_LIBUKVMEM_ANON_COW */
				return 0;
			ctx.type &= ~UK_VMA_FAULT_NONPRESENT;
#if CONFIG_LIBUKVMEM_ANON_COW
		} else if (vas->cow) {
			ctx.type |= UK_VMA_FAULT_NONPRESENT;
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
		}
		lvl = UK_PAGING_PAGE_LEVEL;
	}
#endif /* CONFIG_HAVE_SMP || CONFIG_LIBUKVMEM_ANON_COW */

	/* Fail early if the VMA does not have a fault handler */
	if (unlikely(!ctx.vma->ops->fault))
		return -EFAULT;

	/* Find the page level at which we want to page-in. If the VMA does not
	 * enforce a specific page size and the configuration allows to page-in
	 * large pages, we first check up to which level we find page tables.
	 * We cannot create pages larger than that. Afterwards, we adjust
	 * according to alignment and VMA boundaries.
	 */
	if (ctx.vma->page_lvl < 0 && demand_lvl > UK_PAGING_PAGE_LEVEL) {
		rc = uk_paging_pt_walk(pt, vaddr, &lvl, __NULL, __NULL);
		if (unlikely(rc))
			return rc;

		vbase = MAX(UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl),
			    ctx.vma->start);

		lvl = vmem_largest_level(vbase, ctx.vma->end - vbase,
					 MIN(lvl, demand_lvl));

		flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE;
	} else {
		lvl   = MAX(ctx.vma->page_lvl, UK_PAGING_PAGE_LEVEL);
		flags = 0;
	}

	vbase = UK_PAGING_PAGE_Lx_ALIGN_DOWN(vaddr, lvl);

	UK_ASSERT(vbase >= ctx.vma->start &&
		  vbase < ctx.vma->end);
	UK_ASSERT(vbase <= __VADDR_MAX - UK_PAGING_PAGE_Lx_SIZE(lvl));
	UK_ASSERT(vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) >= ctx.vma->start &&
		  vbase + UK_PAGING_PAGE_Lx_SIZE(lvl) <= ctx.vma->end);

	rc = uk_paging_page_mapx(pt, vbase, 0, 1, ctx.vma->attr,
				 UK_PAGING_PAGE_FLAG_SIZE(lvl) | flags, &mapx);
#if CONFIG_LIBUKVMEM_ANON_COW
	if (rc && (ctx.type & UK_VMA_FAULT_NONPRESENT) &&
	    (type & UK_VMA_FAULT_IRQS_ENABLED) &&
	    (vmem_vma_private_cow(ctx.vma->ops) ||
	     vmem_vma_shared_anon(ctx.vma->ops))) {
		/* Reclaim empty tables only when we can wait for shootdown. */
		lvl = UK_PAGING_PAGE_LEVEL;
		if (!uk_paging_pt_walk(pt, vbase, &lvl, NULL, &pte) &&
		    !UK_PAL_PT_Lx_PTE_PRESENT(pte, lvl))
			uk_paging_page_unmap(pt, vbase, 1,
					     UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	return rc;
}

#if CONFIG_LIBUKVMEM_ANON_COW
int uk_vas_prepare_dma(struct uk_vas *vas, __vaddr_t addr, __sz len)
{
	const unsigned int type = UK_VMA_FAULT_WRITE | UK_VMA_FAULT_SOFT |
				  UK_VMA_FAULT_IRQS_ENABLED | VMEM_FAULT_DMA;
	struct vmem_update update;
	struct uk_vma *vma;
	int rc;

	if (uk_lcpu_irqs_disabled())
		return -EWOULDBLOCK;
	if (!vas || !vas->cow || !UK_PAGING_PAGE_ALIGNED(addr) ||
	    !UK_PAGING_PAGE_ALIGNED(len) || len > __VADDR_MAX - addr)
		return -EINVAL;
	rc = uk_vma_advise(vas, addr, len, UK_VMA_ADV_WILLNEED,
			   UK_VMA_FLAG_UNINITIALIZED);
	if (rc)
		return rc;
	for (; len; len -= UK_PAGING_PAGE_SIZE, addr += UK_PAGING_PAGE_SIZE) {
		vmem_update_begin(vas, &update, false);
		vma = vmem_vma_find(vas, addr, 0);
		if (vma && vmem_vma_private_cow(vma->ops)) {
			rc = vmem_cow_copy_needed(vas, addr);
			if (rc > 0)
				rc = vmem_handle_fault(vas, addr, type, NULL);
		}
		vmem_update_end(vas, &update, false);
		if (rc)
			return rc;
	}
	return 0;
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

#if CONFIG_LIBUKVMEM_ANON_COW && CONFIG_HAVE_SMP
static bool vmem_fault_waits_for_cow(struct uk_vas *vas, __vaddr_t addr,
				     unsigned int type)
{
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__pte_t pte;

	if (!vmem_cow_pending(vas) || type & UK_VMA_FAULT_MISCONFIG ||
	    (type & UK_VMA_FAULT_ACCESSTYPE) != UK_VMA_FAULT_WRITE)
		return false;
	if (uk_paging_pt_walk(vas->pt, addr, &level, NULL, &pte))
		return false;
	/* A writable PTE can still have an older cached translation. */
	return UK_PAL_PT_Lx_PTE_PRESENT(pte, level);
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW && CONFIG_HAVE_SMP */

int vmem_pagefault(__vaddr_t vaddr, unsigned int type,
		   struct uk_lcpu_regs *regs, bool fault_irqs)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct vmem_update update;
	int rc;

	if (unlikely(!uk_vas_paging_enabled(vas)))
		return -EFAULT;
#if CONFIG_LIBUKVMEM_THREAD_VAS
	/* A nofault probe disables paging on the active VAS, not the owner. */
	vas = uk_vas_get_owner(vas, vaddr);
	if (unlikely(!uk_vas_paging_enabled(vas)))
		return -EFAULT;
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */
#if CONFIG_LIBUKVMEM_ANON_COW
	if (fault_irqs)
		type |= UK_VMA_FAULT_IRQS_ENABLED;
#endif /* CONFIG_LIBUKVMEM_ANON_COW */
	vmem_update_begin(vas, &update, true);
#if CONFIG_LIBUKVMEM_ANON_COW && CONFIG_HAVE_SMP
	while (vmem_fault_waits_for_cow(vas, vaddr, type)) {
		vmem_update_end(vas, &update, false);
		if (!fault_irqs)
			return -EWOULDBLOCK;
		vmem_fault_enable_irqs(true);
		while (vmem_cow_pending(vas))
			uk_arch_spinwait();
		vmem_fault_restore_irqs(true);
		vmem_update_begin(vas, &update, true);
	}
#endif /* CONFIG_LIBUKVMEM_ANON_COW && CONFIG_HAVE_SMP */
	rc = vmem_handle_fault(vas, vaddr, type, regs);
	vmem_update_end(vas, &update, fault_irqs);
	return rc;
}
#endif /* CONFIG_LIBUKPAGING */
