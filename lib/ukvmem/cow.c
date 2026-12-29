/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/alloc.h>
#include <uk/falloc.h>
#include <uk/isr/string.h>
#include <uk/lcpu.h>
#include <uk/paging.h>
#include <uk/refcount.h>
#include <uk/tree.h>
#include <uk/vmem/vma_ops.h>
#include <uk/vmem/vma_types.h>
#include <uk/wait.h>
#if CONFIG_HAVE_SMP
#include <uk/paging/batch.h>
#include <uk/plat/spinlock.h>
#endif /* CONFIG_HAVE_SMP */

#include "cow.h"
#include "cow_alloc.h"

#define COW_PAGE_FLAGS (UK_PAGING_PAGE_FLAG_FORCE_SIZE | \
			UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL))

struct cow_pool {
	struct uk_alloc *parent;
	struct uk_alloc *objects;
	__atomic refs;
};

struct cow_frame {
	struct cow_pool *pool;
	struct uk_falloc *fa;
	__paddr_t paddr;
	__atomic refs;
};

struct cow_slot {
	UK_RB_ENTRY(cow_slot) node;
	__vaddr_t addr;
	struct uk_vas *vas;
	struct cow_frame *frame;
	struct uk_vm_fault_op operation;
	unsigned long attr;
#if CONFIG_HAVE_SMP
	struct uk_paging_deferred_call retire;
	struct cow_slot *replaced;
#endif /* CONFIG_HAVE_SMP */
};

UK_RB_HEAD(cow_slots, cow_slot);

/* Value of vmem_cow.transfers while the VAS is being cloned */
#define COW_TRANSFERS_EXCLUDED -1

struct vmem_cow {
	struct cow_pool *pool;
	struct cow_slots slots;
	/* Number of device transfers that use private pages of the VAS */
	int transfers;
	struct uk_waitq transfer_wait;
#if CONFIG_HAVE_SMP
	bool pending;
#endif /* CONFIG_HAVE_SMP */
};

static int cow_slot_compare(struct cow_slot *left, struct cow_slot *right)
{
	return (left->addr > right->addr) - (left->addr < right->addr);
}

UK_RB_GENERATE_STATIC(cow_slots, cow_slot, node, cow_slot_compare)

static void cow_pool_put(struct cow_pool *pool)
{
	int rc;

	if (!uk_refcount_release(&pool->refs))
		return;
	rc = vmem_cow_alloc_destroy(pool->objects);
	UK_ASSERT(!rc);
	if (unlikely(rc))
		UK_CRASH("Live COW objects at pool teardown\n");
	uk_free(pool->parent, pool);
}

int vmem_cow_init(struct uk_vas *vas)
{
	struct cow_pool *pool;
	struct vmem_cow *cow;

	cow = uk_malloc(vas->a, sizeof(*cow));
	if (!cow)
		return -ENOMEM;
	pool = uk_malloc(vas->a, sizeof(*pool));
	if (!pool)
		goto free_cow;
	pool->objects = vmem_cow_alloc_create(vas->a,
					      MAX(sizeof(struct cow_slot),
						  sizeof(struct cow_frame)));
	if (!pool->objects)
		goto free_pool;
	pool->parent = vas->a;
	uk_refcount_init(&pool->refs, 1);
	cow->pool = pool;
	UK_RB_INIT(&cow->slots);
	cow->transfers = 0;
	uk_waitq_init(&cow->transfer_wait);
#if CONFIG_HAVE_SMP
	cow->pending = false;
#endif /* CONFIG_HAVE_SMP */
	vas->cow = cow;
	return 0;

free_pool:
	uk_free(vas->a, pool);
free_cow:
	uk_free(vas->a, cow);
	return -ENOMEM;
}

void vmem_cow_fini(struct uk_vas *vas)
{
	struct vmem_cow *cow = vas->cow;

	if (!cow)
		return;
	UK_ASSERT(UK_RB_EMPTY(&cow->slots));
	UK_ASSERT(!vmem_cow_pending(vas));
	UK_ASSERT(!cow->transfers);
	cow_pool_put(cow->pool);
	uk_free(vas->a, cow);
	vas->cow = NULL;
}

bool vmem_cow_pending(struct uk_vas *vas __maybe_unused)
{
#if CONFIG_HAVE_SMP
	return vas->cow &&
	       __atomic_load_n(&vas->cow->pending, __ATOMIC_ACQUIRE);
#else /* !CONFIG_HAVE_SMP */
	return false;
#endif /* !CONFIG_HAVE_SMP */
}

void vmem_cow_set_pending(struct uk_vas *vas __maybe_unused,
			  bool pending __maybe_unused)
{
#if CONFIG_HAVE_SMP
	__atomic_store_n(&vas->cow->pending, pending, __ATOMIC_RELEASE);
#endif /* CONFIG_HAVE_SMP */
}

static bool cow_transfer_try_begin(struct vmem_cow *cow)
{
	int count = __atomic_load_n(&cow->transfers, __ATOMIC_RELAXED);

	while (count != COW_TRANSFERS_EXCLUDED)
		if (__atomic_compare_exchange_n(&cow->transfers, &count,
						count + 1, false,
						__ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED))
			return true;
	return false;
}

static bool cow_transfer_try_exclude(struct vmem_cow *cow)
{
	int count = 0;

	return __atomic_compare_exchange_n(&cow->transfers, &count,
					   COW_TRANSFERS_EXCLUDED, false,
					   __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

struct uk_vas *uk_vas_transfer_begin(const void *addr, __sz len)
{
	struct uk_vas *vas;

	if (!len)
		return NULL;
	vas = uk_vas_get_owner(uk_vas_get_active(), (__vaddr_t)addr);
	if (!vas || !vas->cow)
		return NULL;
	/* Do not queue behind a clone that still waits for other transfers:
	 * these may need a lock that the caller holds, for example to read a
	 * file page that is mapped into their buffer.
	 */
	uk_waitq_wait_event(&vas->cow->transfer_wait,
			    cow_transfer_try_begin(vas->cow));
	return vas;
}

void uk_vas_transfer_end(struct uk_vas *vas)
{
	int count;

	if (!vas)
		return;
	count = __atomic_sub_fetch(&vas->cow->transfers, 1, __ATOMIC_RELEASE);
	UK_ASSERT(count >= 0);
	if (!count)
		uk_waitq_wake_up(&vas->cow->transfer_wait);
}

void vmem_cow_exclude_transfers(struct uk_vas *vas)
{
	uk_waitq_wait_event(&vas->cow->transfer_wait,
			    cow_transfer_try_exclude(vas->cow));
}

void vmem_cow_admit_transfers(struct uk_vas *vas)
{
	UK_ASSERT(vas->cow->transfers == COW_TRANSFERS_EXCLUDED);
	__atomic_store_n(&vas->cow->transfers, 0, __ATOMIC_RELEASE);
	uk_waitq_wake_up(&vas->cow->transfer_wait);
}

static void cow_frame_put(struct cow_frame *frame)
{
	struct cow_pool *pool = frame->pool;

	if (!uk_refcount_release(&frame->refs))
		return;
	frame->fa->ffree(frame->fa, frame->paddr, 1);
	uk_free(pool->objects, frame);
	cow_pool_put(pool);
}

static void cow_slot_free(void *arg)
{
	struct cow_slot *slot = arg;
	struct uk_alloc *objects = slot->vas->cow->pool->objects;

	cow_frame_put(slot->frame);
	uk_free(objects, slot);
}

static struct cow_slot *cow_slot_alloc(struct uk_vas *vas, __vaddr_t addr)
{
	struct cow_pool *pool = vas->cow->pool;
	struct cow_slot *slot;
	struct cow_frame *frame;
	__paddr_t paddr;

	slot = uk_malloc(pool->objects, sizeof(*slot));
	if (!slot)
		return NULL;
	frame = uk_malloc(pool->objects, sizeof(*frame));
	if (!frame)
		goto free_slot;
	paddr = uk_falloc(vas->pt->fa, 1);
	if (paddr == UK_PAGING_PADDR_INV)
		goto free_frame;
	uk_refcount_acquire(&pool->refs);
	frame->pool = pool;
	frame->fa = vas->pt->fa;
	frame->paddr = paddr;
	uk_refcount_init(&frame->refs, 1);
	memset_isr(slot, 0, sizeof(*slot));
	slot->addr = addr;
	slot->vas = vas;
	slot->frame = frame;
	return slot;

free_frame:
	uk_free(pool->objects, frame);
free_slot:
	uk_free(pool->objects, slot);
	return NULL;
}

#if CONFIG_LIBUKVMEM_FILE_COW
struct cow_slot *vmem_cow_prepare_page(struct uk_vas *vas, __paddr_t *paddr)
{
	struct cow_slot *slot = cow_slot_alloc(vas, 0);

	if (slot)
		*paddr = slot->frame->paddr;
	return slot;
}

void vmem_cow_discard_page(struct cow_slot *slot)
{
	cow_slot_free(slot);
}

void vmem_cow_install_page(struct cow_slot *slot, __vaddr_t addr)
{
	struct cow_slot *existing __maybe_unused;

	slot->addr = addr;
	existing = UK_RB_INSERT(cow_slots, &slot->vas->cow->slots, slot);
	UK_ASSERT(!existing);
}
#endif

#if CONFIG_HAVE_SMP
static void cow_finish_copy(void *arg)
{
	struct cow_slot *slot = arg;
	struct uk_vas *vas = slot->vas;
	struct uk_paging_batch batch;
	unsigned long irqf;
	int rc;

	/* No CPU still has a translation to the previous frame. */
	cow_slot_free(slot->replaced);
	slot->replaced = NULL;
	ukplat_spin_lock_irqsave(&vas->lock, irqf);
	UK_ASSERT(vmem_cow_pending(vas));
	uk_paging_batch_begin(&batch, vas->pt);
	rc = uk_paging_page_set_attr(vas->pt, slot->addr, 1, slot->attr,
				     COW_PAGE_FLAGS);
	uk_paging_batch_end(&batch);
	ukplat_spin_unlock_irqrestore(&vas->lock, irqf);
	uk_paging_batch_finish(&batch);
	if (unlikely(rc))
		UK_CRASH("Cannot enable writes to COW frame: %d\n", rc);
	vmem_cow_set_pending(vas, false);
}
#endif /* CONFIG_HAVE_SMP */

static void cow_fault_result(struct uk_vm_fault_op *op, int status,
			     struct uk_paging_batch *batch __maybe_unused)
{
	struct cow_slot *slot = __containerof(op, struct cow_slot, operation);
	struct vmem_cow *cow = slot->vas->cow;
	struct cow_slot *old;

	if (status) {
		cow_slot_free(slot);
		return;
	}
	old = UK_RB_FIND(cow_slots, &cow->slots, slot);
	if (old)
		UK_RB_REMOVE(cow_slots, &cow->slots, old);
	UK_RB_INSERT(cow_slots, &cow->slots, slot);
	if (!old)
		return;
#if CONFIG_HAVE_SMP
	UK_ASSERT(batch);
	if (!slot->attr) {
		uk_paging_batch_defer(batch, &old->retire, cow_slot_free, old);
		return;
	}
	slot->replaced = old;
	vmem_cow_set_pending(slot->vas, true);
	uk_paging_batch_defer(batch, &slot->retire, cow_finish_copy, slot);
#else /* !CONFIG_HAVE_SMP */
	cow_slot_free(old);
#endif /* !CONFIG_HAVE_SMP */
}

int vmem_cow_copy_needed(struct uk_vas *vas, __vaddr_t addr)
{
	struct cow_slot key = { .addr = addr };
	struct cow_slot *slot;

	slot = UK_RB_FIND(cow_slots, &vas->cow->slots, &key);
	if (!slot)
		return -EFAULT;
	return uk_refcount_read(&slot->frame->refs) != 1;
}

int uk_vma_op_cow_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct uk_vas *vas = vma->vas;
	struct cow_slot key = { .addr = fault->vbase };
	struct cow_slot *old, *slot;
	unsigned long attr = vma->attr;
	bool present = !(fault->type & UK_VMA_FAULT_NONPRESENT);
	bool write = (fault->type & UK_VMA_FAULT_ACCESSTYPE) ==
		     UK_VMA_FAULT_WRITE;
	void *dst;

	if (fault->level != UK_PAGING_PAGE_LEVEL)
		return -ENOMEM;
	if (present && (!write || fault->type & UK_VMA_FAULT_MISCONFIG))
		return -EFAULT;
	if (present && !(fault->type & UK_VMA_FAULT_IRQS_ENABLED))
		return -EWOULDBLOCK;
	old = UK_RB_FIND(cow_slots, &vas->cow->slots, &key);
#if CONFIG_LIBUKVMEM_FILE_COW
	if (unlikely(!old && vma->ops->cow_pages))
		return -EFAULT;
#endif
	if (unlikely(present && !old))
		return -EFAULT;
	if (old && uk_refcount_read(&old->frame->refs) == 1) {
		slot = old;
	} else if (old && !write) {
		slot = old;
		attr &= ~UK_PAGING_PAGE_ATTR_PROT_WRITE;
	} else {
		UK_ASSERT(fault->operation && !*fault->operation);
		slot = cow_slot_alloc(vas, fault->vbase);
		if (!slot)
			return -ENOMEM;
		dst = (void *)uk_pt_frame_vaddr(slot->frame->paddr);
		if (old) {
			memcpy_isr(dst,
				   (void *)uk_pt_frame_vaddr(old->frame->paddr),
				   UK_PAGING_PAGE_SIZE);
#if CONFIG_HAVE_SMP
			/* Keep the new PTE read-only until TLB completion. An
			 * absent page has no older translation to wait for.
			 */
			if (present) {
				slot->attr = attr;
				attr &= ~UK_PAGING_PAGE_ATTR_PROT_WRITE;
			}
#endif /* CONFIG_HAVE_SMP */
		} else if (!(vma->flags & UK_VMA_FLAG_UNINITIALIZED)) {
			memset_isr(dst, 0, UK_PAGING_PAGE_SIZE);
		}
		slot->operation.result = cow_fault_result;
		*fault->operation = &slot->operation;
	}
	fault->paddr = slot->frame->paddr;
	fault->pte = uk_pal_pte_create(fault->paddr, attr, fault->level,
				       fault->pte, fault->level);
	return 0;
}

int uk_vma_op_cow_unmap(struct uk_vma *vma, __vaddr_t addr, __sz len)
{
	struct uk_vas *vas = vma->vas;
	struct cow_slot key = { .addr = addr };
	struct cow_slot *slot, *next;
#if CONFIG_HAVE_SMP
	struct uk_paging_batch *batch = uk_paging_batch_current(vas->pt);
#endif /* CONFIG_HAVE_SMP */
	int rc;

	rc = uk_paging_page_unmap(vas->pt, addr, len / UK_PAGING_PAGE_SIZE,
				  UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	if (rc)
		return rc;
	next = UK_RB_NFIND(cow_slots, &vas->cow->slots, &key);
	UK_RB_FOREACH_FROM(slot, cow_slots, next) {
		if (slot->addr - addr >= len)
			break;
		UK_RB_REMOVE(cow_slots, &vas->cow->slots, slot);
#if CONFIG_HAVE_SMP
		UK_ASSERT(batch);
		uk_paging_batch_defer(batch, &slot->retire, cow_slot_free,
				      slot);
#else /* !CONFIG_HAVE_SMP */
		cow_slot_free(slot);
#endif /* !CONFIG_HAVE_SMP */
	}
	return 0;
}

int uk_vma_op_cow_set_attr(struct uk_vma *vma, unsigned long attr)
{
	struct uk_vas *vas = vma->vas;
	struct cow_slot key = { .addr = vma->start };
	struct cow_slot *slot;
#if CONFIG_LIBUKVMEM_FILE_COW
	const __sz pages = uk_vma_len(vma) / UK_PAGING_PAGE_SIZE;
#endif
	unsigned long effective;
	int rc;

#if CONFIG_LIBUKVMEM_FILE_COW
	if (vma->ops->cow_pages &&
	    !(attr & (UK_PAGING_PAGE_ATTR_PROT_READ |
		      UK_PAGING_PAGE_ATTR_PROT_WRITE |
		      UK_PAGING_PAGE_ATTR_PROT_EXEC)))
		return uk_paging_page_unmap(vas->pt, vma->start, pages,
					    UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
#endif

	for (slot = UK_RB_NFIND(cow_slots, &vas->cow->slots, &key);
	     slot && slot->addr < vma->end;
	     slot = UK_RB_NEXT(cow_slots, &vas->cow->slots, slot)) {
		effective = attr;
		if (uk_refcount_read(&slot->frame->refs) != 1)
			effective &= ~UK_PAGING_PAGE_ATTR_PROT_WRITE;
		rc = uk_paging_page_set_attr(vas->pt, slot->addr, 1, effective,
					     COW_PAGE_FLAGS);
		if (rc)
			return rc;
	}
	return 0;
}

static int cow_anon_advise(struct uk_vma *vma, __vaddr_t addr, __sz len,
			   unsigned long advice)
{
	if ((advice & UK_VMA_ADV_DONTNEED) && !(advice & UK_VMA_ADV_WILLNEED))
		return uk_vma_op_cow_unmap(vma, addr, len);
	return uk_vma_op_advise(vma, addr, len, advice);
}

static int cow_anon_clone(struct uk_vma *vma __unused,
			  struct uk_vas *dst __unused, struct uk_vma **out)
{
	*out = NULL;
	return 0;
}

const struct uk_vma_ops uk_vma_cow_anon_ops = {
	.clone_cow = cow_anon_clone,
	.fault = uk_vma_op_cow_fault,
	.unmap = uk_vma_op_cow_unmap,
	.set_attr = uk_vma_op_cow_set_attr,
	.advise = cow_anon_advise,
};

int vmem_cow_clone_frames(struct uk_vas *src, struct uk_vas *dst)
{
	struct cow_slots *src_slots = &src->cow->slots;
	struct cow_slots *dst_slots = &dst->cow->slots;
	struct cow_slot *slot, *copy, *failed;
	unsigned int level;
	unsigned long ro;
	__pte_t pte;
	bool present;
	int rc;

	/* Fully prepare the unpublished clone before touching source PTEs. */
	UK_RB_FOREACH(slot, cow_slots, src_slots) {
		level = UK_PAGING_PAGE_LEVEL;
		rc = uk_paging_pt_walk(src->pt, slot->addr, &level, NULL, &pte);
		if (rc)
			return rc;
		present = UK_PAL_PT_Lx_PTE_PRESENT(pte, level);
#if !CONFIG_LIBUKVMEM_FILE_COW
		if (!present)
			return -EFAULT;
#endif
		if (present && level != UK_PAGING_PAGE_LEVEL)
			return -EFAULT;
		if (present && UK_PAL_PT_Lx_PTE_PADDR(pte, level) !=
		    slot->frame->paddr)
			return -EFAULT;

		copy = uk_malloc(dst->cow->pool->objects, sizeof(*copy));
		if (!copy)
			return -ENOMEM;
		memset_isr(copy, 0, sizeof(*copy));
		copy->addr = slot->addr;
		copy->vas = dst;
		copy->frame = slot->frame;
		if (present)
			copy->attr = uk_pal_attr_from_pte(pte, level);
		uk_refcount_acquire(&copy->frame->refs);
		UK_RB_INSERT(cow_slots, dst_slots, copy);
		if (!present)
			continue;
		ro = copy->attr & ~UK_PAGING_PAGE_ATTR_PROT_WRITE;
		rc = uk_paging_page_map(dst->pt, copy->addr, copy->frame->paddr,
					1, ro, COW_PAGE_FLAGS);
		if (rc)
			return rc;
	}

	UK_RB_FOREACH(copy, cow_slots, dst_slots) {
		if (!(copy->attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
			continue;
		ro = copy->attr & ~UK_PAGING_PAGE_ATTR_PROT_WRITE;
		rc = uk_paging_page_set_attr(src->pt, copy->addr, 1, ro,
					     COW_PAGE_FLAGS);
		if (rc)
			goto restore_source;
	}
	return 0;

restore_source:
	failed = copy;
	UK_RB_FOREACH(copy, cow_slots, dst_slots) {
		if (copy == failed)
			break;
		if (!(copy->attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
			continue;
		if (uk_paging_page_set_attr(src->pt, copy->addr, 1, copy->attr,
					    COW_PAGE_FLAGS))
			UK_CRASH("Cannot roll back COW protection at %#lx\n",
				 copy->addr);
	}
	return rc;
}
