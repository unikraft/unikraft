/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/alloc.h>
#include <uk/falloc.h>
#include <uk/isr/string.h>
#include <uk/paging.h>
#include <uk/refcount.h>
#include <uk/vmem/vma_ops.h>
#include <uk/vmem/vma_types.h>
#if CONFIG_HAVE_SMP
#include <uk/plat/spinlock.h>
#endif /* CONFIG_HAVE_SMP */

struct uk_vma_shared_anon {
	struct uk_alloc *a;
	struct uk_falloc *fa;
	__atomic refs;
	__sz count;
	bool uninitialized;
	struct uk_vm_fault_op operation;
	__sz pending_index;
	__paddr_t pending_frame;
#if CONFIG_HAVE_SMP
	struct __spinlock lock;
	unsigned long irqf;
#endif /* CONFIG_HAVE_SMP */
	__paddr_t pages[];
};

struct shared_anon_vma {
	struct uk_vma vma;
	struct uk_vma_shared_anon *backing;
	__sz first;
};

void uk_vma_shared_anon_release(struct uk_vma_shared_anon *backing)
{
	__sz i;

	if (!uk_refcount_release(&backing->refs))
		return;
	for (i = 0; i < backing->count; i++) {
		if (backing->pages[i] != UK_PAGING_PADDR_INV)
			uk_ffree(backing->fa, backing->pages[i], 1);
	}
	uk_free(backing->a, backing);
}

static void shared_anon_destroy(struct uk_vma *vma)
{
	struct shared_anon_vma *shared;

	shared = __containerof(vma, struct shared_anon_vma, vma);
	uk_vma_shared_anon_release(shared->backing);
}

static void shared_anon_result(struct uk_vm_fault_op *op, int status,
			       struct uk_paging_batch *batch __unused)
{
	struct uk_vma_shared_anon *backing;

	backing = __containerof(op, struct uk_vma_shared_anon, operation);
	if (status)
		uk_ffree(backing->fa, backing->pending_frame, 1);
	else
		backing->pages[backing->pending_index] = backing->pending_frame;
#if CONFIG_HAVE_SMP
	ukplat_spin_unlock_irqrestore(&backing->lock, backing->irqf);
#endif /* CONFIG_HAVE_SMP */
}

static int shared_anon_alloc(struct uk_vas *vas, __sz len, bool uninitialized,
			     struct uk_vma_shared_anon **out)
{
	const __sz count = len / UK_PAGING_PAGE_SIZE;
	struct uk_vma_shared_anon *backing;
	__sz i;

	if (!len || !UK_PAGING_PAGE_ALIGNED(len))
		return -EINVAL;
	if (count > (__SZ_MAX - sizeof(*backing)) / sizeof(backing->pages[0]))
		return -ENOMEM;
	backing = uk_malloc(vas->a, sizeof(*backing) +
				    count * sizeof(backing->pages[0]));
	if (!backing)
		return -ENOMEM;
	backing->a = vas->a;
	backing->fa = vas->pt->fa;
	backing->count = count;
	backing->uninitialized = uninitialized;
	backing->operation.result = shared_anon_result;
	uk_refcount_init(&backing->refs, 1);
#if CONFIG_HAVE_SMP
	ukarch_spin_init(&backing->lock);
#endif /* CONFIG_HAVE_SMP */
	for (i = 0; i < count; i++)
		backing->pages[i] = UK_PAGING_PADDR_INV;
	*out = backing;
	return 0;
}

int uk_vma_shared_anon_create(struct uk_vas *vas, __sz len,
			      struct uk_vma_shared_anon **out)
{
	return shared_anon_alloc(vas, len, false, out);
}

static int shared_anon_new(struct uk_vas *vas, __vaddr_t addr __unused,
			   __sz len, void *data __unused,
			   unsigned long attr __unused, unsigned long *flags,
			   struct uk_vma **out)
{
	struct shared_anon_vma *shared;
	int rc;

	shared = uk_malloc(vas->a, sizeof(*shared));
	if (!shared)
		return -ENOMEM;
	rc = shared_anon_alloc(vas, len, *flags & UK_VMA_MAP_UNINITIALIZED,
			       &shared->backing);
	if (rc) {
		uk_free(vas->a, shared);
		return rc;
	}
	shared->vma.name = NULL;
	shared->first = 0;
	*out = &shared->vma;
	return 0;
}

static int shared_anon_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct shared_anon_vma *shared;
	struct uk_vma_shared_anon *backing;
	__sz index;
	__paddr_t paddr;
	int rc = 0;
#if CONFIG_HAVE_SMP
	unsigned long irqf;
#endif /* CONFIG_HAVE_SMP */

	if (fault->level != UK_PAGING_PAGE_LEVEL)
		return -ENOMEM;
	if (!(fault->type & UK_VMA_FAULT_NONPRESENT))
		return -EFAULT;
	shared = __containerof(vma, struct shared_anon_vma, vma);
	backing = shared->backing;
	index = (fault->vbase - vma->start) / UK_PAGING_PAGE_SIZE;
	index += shared->first;
	UK_ASSERT(index < backing->count);
#if CONFIG_HAVE_SMP
	ukplat_spin_lock_irqsave(&backing->lock, irqf);
#endif /* CONFIG_HAVE_SMP */
	paddr = backing->pages[index];
	if (paddr != UK_PAGING_PADDR_INV) {
		fault->paddr = paddr;
		goto unlock;
	}
	paddr = uk_falloc(backing->fa, 1);
	if (unlikely(paddr == UK_PAGING_PADDR_INV)) {
		rc = -ENOMEM;
		goto unlock;
	}
	if (!backing->uninitialized)
		memset_isr((void *)uk_pt_frame_vaddr(paddr), 0,
			   UK_PAGING_PAGE_SIZE);
	/* Keep the slot private until the mapper reports the PTE outcome. */
	UK_ASSERT(fault->operation && !*fault->operation);
	fault->paddr = paddr;
	backing->pending_frame = paddr;
	backing->pending_index = index;
#if CONFIG_HAVE_SMP
	backing->irqf = irqf;
#endif /* CONFIG_HAVE_SMP */
	*fault->operation = &backing->operation;
	return 0;

unlock:
#if CONFIG_HAVE_SMP
	ukplat_spin_unlock_irqrestore(&backing->lock, irqf);
#endif /* CONFIG_HAVE_SMP */
	return rc;
}

static int shared_anon_unmap(struct uk_vma *vma, __vaddr_t addr, __sz len)
{
	return uk_paging_page_unmap(vma->vas->pt, addr,
				     len / UK_PAGING_PAGE_SIZE,
				     UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
}

static int shared_anon_copy(struct uk_vma *vma, struct uk_alloc *alloc,
			    __sz offset, struct uk_vma **out)
{
	struct shared_anon_vma *shared, *copy;

	copy = uk_malloc(alloc, sizeof(*copy));
	if (!copy)
		return -ENOMEM;
	shared = __containerof(vma, struct shared_anon_vma, vma);
	copy->backing = shared->backing;
	copy->first = shared->first + offset;
	uk_refcount_acquire(&copy->backing->refs);
	*out = &copy->vma;
	return 0;
}

static int shared_anon_split(struct uk_vma *vma, __vaddr_t addr,
			     struct uk_vma **out)
{
	__sz offset = (addr - vma->start) / UK_PAGING_PAGE_SIZE;

	return shared_anon_copy(vma, vma->vas->a, offset, out);
}

static int shared_anon_clone(struct uk_vma *vma, struct uk_vas *dst,
			     struct uk_vma **out)
{
	return shared_anon_copy(vma, dst->a, 0, out);
}

static int shared_anon_merge(struct uk_vma *vma, struct uk_vma *next)
{
	struct shared_anon_vma *left, *right;

	left = __containerof(vma, struct shared_anon_vma, vma);
	right = __containerof(next, struct shared_anon_vma, vma);
	if (left->backing != right->backing ||
	    left->first + uk_vma_len(vma) / UK_PAGING_PAGE_SIZE != right->first)
		return -EPERM;
	return 0;
}

static int shared_anon_advise(struct uk_vma *vma, __vaddr_t addr, __sz len,
			      unsigned long advice)
{
	if ((advice & UK_VMA_ADV_DONTNEED) && !(advice & UK_VMA_ADV_WILLNEED))
		return shared_anon_unmap(vma, addr, len);
	return uk_vma_op_advise(vma, addr, len, advice);
}

static void shared_anon_id(struct uk_vma *vma, __vaddr_t vaddr,
			   struct uk_vma_shared_id *id)
{
	const struct shared_anon_vma *shared;

	shared = __containerof(vma, struct shared_anon_vma, vma);
	id->object = shared->backing;
	id->offset = (__u64)shared->first * UK_PAGING_PAGE_SIZE +
		     (vaddr - vma->start);
}

const struct uk_vma_ops uk_vma_shared_anon_ops = {
	.clone_cow = shared_anon_clone,
	.shared_id = shared_anon_id,
	.new = shared_anon_new,
	.destroy = shared_anon_destroy,
	.fault = shared_anon_fault,
	.unmap = shared_anon_unmap,
	.split = shared_anon_split,
	.merge = shared_anon_merge,
	.set_attr = uk_vma_op_set_attr,
	.advise = shared_anon_advise,
};

struct shared_anon_attachment_vma {
	struct shared_anon_vma shared;
	struct uk_vma_shared_anon_attachment attachment;
};

static struct shared_anon_attachment_vma *
shared_anon_attachment(struct uk_vma *vma)
{
	struct shared_anon_vma *shared;

	shared = __containerof(vma, struct shared_anon_vma, vma);
	return __containerof(shared, struct shared_anon_attachment_vma, shared);
}

static int attachment_alloc(struct uk_alloc *alloc,
			    const struct uk_vma_shared_anon_attachment *args,
			    struct uk_vma **out)
{
	struct shared_anon_attachment_vma *vma;

	vma = uk_malloc(alloc, sizeof(*vma));
	if (!vma)
		return -ENOMEM;
	vma->shared.vma.name = NULL;
	vma->shared.backing = args->backing;
	vma->shared.first = 0;
	vma->attachment = *args;
	uk_refcount_acquire(&args->backing->refs);
	args->attach(args->arg);
	*out = &vma->shared.vma;
	return 0;
}

static int attachment_new(struct uk_vas *vas, __vaddr_t addr __unused,
			  __sz len, void *data, unsigned long attr,
			  unsigned long *flags __unused, struct uk_vma **out)
{
	const struct uk_vma_shared_anon_attachment *args = data;

	if (len / UK_PAGING_PAGE_SIZE != args->backing->count)
		return -EINVAL;
	if (args->readonly && (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
		return -EACCES;
	return attachment_alloc(vas->a, args, out);
}

static int attachment_clone(struct uk_vma *vma, struct uk_vas *dst,
			    struct uk_vma **out)
{
	struct shared_anon_attachment_vma *map = shared_anon_attachment(vma);

	return attachment_alloc(dst->a, &map->attachment, out);
}

static void attachment_destroy(struct uk_vma *vma)
{
	struct shared_anon_attachment_vma *map = shared_anon_attachment(vma);

	map->attachment.detach(map->attachment.arg);
	shared_anon_destroy(vma);
}

static int attachment_check_attr(struct uk_vma *vma, unsigned long attr)
{
	struct shared_anon_attachment_vma *map = shared_anon_attachment(vma);

	if (map->attachment.readonly && (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
		return -EACCES;
	return 0;
}

const struct uk_vma_ops uk_vma_shared_anon_attachment_ops = {
	.clone_cow = attachment_clone,
	.shared_id = shared_anon_id,
	.new = attachment_new,
	.destroy = attachment_destroy,
	.fault = shared_anon_fault,
	.unmap = shared_anon_unmap,
	.split = uk_vma_op_deny,
	.merge = uk_vma_op_deny,
	.check_attr = attachment_check_attr,
	.set_attr = uk_vma_op_set_attr,
	.advise = shared_anon_advise,
};
