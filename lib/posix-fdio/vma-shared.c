/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>

#include <uk/alloc.h>
#include <uk/arch/limits.h>
#include <uk/paging.h>
#include <uk/posix-file-vma.h>
#include <uk/refcount.h>
#include <uk/vmem/vma_ops.h>

#include "fdio-impl.h"

struct file_pin {
	struct uk_alloc *a;
	const struct uk_file *file;
	__atomic refs;
	__sz offset;
	__sz len;
	__paddr_t frames[];
};

struct shared_file_vma {
	struct uk_vma base;
	struct file_pin *pin;
	__sz first;
	bool writable;
};

#ifdef CONFIG_LIBUKVMEM_FILE_BASE
static __vaddr_t shared_file_base(struct uk_vas *vas __unused,
				  void *data __unused,
				  unsigned long flags __unused)
{
	return CONFIG_LIBUKVMEM_FILE_BASE;
}
#else
#define shared_file_base __NULL
#endif

/* The file write lock keeps the size and backing stable during acquisition. */
static int file_pin_acquire(struct file_pin *pin, __sz len)
{
	const struct uk_file *f = pin->file;
	struct iovec iov;
	__sz count;
	__ssz rc;

	while (pin->len < len) {
		rc = uk_file_mem(f, UKFILE_MEM_PIN, pin->offset + pin->len,
				 len - pin->len, NULL, 0);
		if (unlikely(rc <= 0))
			return rc ? rc : -ENXIO;
		UK_ASSERT(UK_PAGING_PAGE_ALIGNED(rc));
		UK_ASSERT((__sz)rc <= len - pin->len);
		pin->len += rc;
	}

	for (__sz off = 0; off < len; off += count * UK_PAGING_PAGE_SIZE) {
		rc = uk_file_mem(f, UKFILE_MEM_RETRIEVE, pin->offset + off,
				 len - off, &iov, 1);
		if (unlikely(rc <= 0))
			return rc ? rc : -EIO;
		if (unlikely(!iov.iov_base || !iov.iov_len ||
			     !UK_PAGING_PAGE_ALIGNED((__vaddr_t)iov.iov_base)))
			return -EIO;
		count = DIV_ROUND_UP(MIN(iov.iov_len, len - off),
				     UK_PAGING_PAGE_SIZE);
		for (__sz i = 0; i < count; i++)
			pin->frames[off / UK_PAGING_PAGE_SIZE + i] =
				uk_paging_virt_to_phys((__vaddr_t)iov.iov_base +
						       i * UK_PAGING_PAGE_SIZE);
	}
	return 0;
}

static void file_pin_unpin(const struct file_pin *pin)
{
	if (pin->len)
		uk_file_mem(pin->file, UKFILE_MEM_UNPIN, pin->offset, pin->len,
			    NULL, 0);
}

static int shared_file_new(struct uk_vas *vas, __vaddr_t addr __unused,
			   __sz len, void *data, unsigned long attr,
			   unsigned long *flags __unused, struct uk_vma **out)
{
	const struct uk_fdio_vma_args *args = data;
	const struct uk_file *f = args->of->file;
	const __sz pages = len / UK_PAGING_PAGE_SIZE;
	const unsigned int mode = args->of->mode;
	struct shared_file_vma *vma;
	struct file_pin *pin;
	int rc;

	if (!_CAN_READ(mode) ||
	    ((attr & UK_PAGING_PAGE_ATTR_PROT_WRITE) && !_CAN_WRITE(mode)))
		return -EACCES;
	if (!_SHOULD_LOCK(mode))
		return -ENODEV;
	if (args->offset < 0 || !UK_PAGING_PAGE_ALIGNED(args->offset))
		return -EINVAL;
	if (len > (__sz)(__OFF_MAX - args->offset))
		return -EOVERFLOW;
	if (pages > __U32_MAX)
		return -EOVERFLOW;
	if (pages > (__SZ_MAX - sizeof(*pin)) / sizeof(*pin->frames))
		return -ENOMEM;

	vma = uk_malloc(vas->a, sizeof(*vma));
	if (unlikely(!vma))
		return -ENOMEM;
	pin = uk_malloc(vas->a, sizeof(*pin) + pages * sizeof(*pin->frames));
	if (unlikely(!pin)) {
		uk_free(vas->a, vma);
		return -ENOMEM;
	}

	pin->a = vas->a;
	pin->file = f;
	pin->offset = args->offset;
	pin->len = 0;
	uk_file_wlock(f);
	rc = file_pin_acquire(pin, len);
	if (unlikely(rc))
		file_pin_unpin(pin);
	else if (!f->state->mmap_id)
		f->state->mmap_id = uk_vma_shared_id_new();
	uk_file_wunlock(f);
	if (unlikely(rc)) {
		uk_free(vas->a, pin);
		uk_free(vas->a, vma);
		return rc;
	}

	uk_refcount_init(&pin->refs, 1);
	uk_file_acquire(f);
	vma->pin = pin;
	vma->first = 0;
	vma->writable = _CAN_WRITE(mode);
	/* The open description can be closed while the mapping survives. */
	vma->base.name = "shared file";
	*out = &vma->base;
	return 0;
}

static void shared_file_destroy(struct uk_vma *vma)
{
	struct file_pin *pin =
		__containerof(vma, struct shared_file_vma, base)->pin;

	if (!uk_refcount_release(&pin->refs))
		return;
	uk_file_wlock(pin->file);
	file_pin_unpin(pin);
	uk_file_wunlock(pin->file);
	uk_file_release(pin->file);
	uk_free(pin->a, pin);
}

static int shared_file_fault(struct uk_vma *vma, struct uk_vm_fault *fault)
{
	struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);
	const __sz page = (fault->vbase - vma->start) / UK_PAGING_PAGE_SIZE;

	UK_ASSERT(fault->len == UK_PAGING_PAGE_SIZE);
	UK_ASSERT(file->first + page < file->pin->len / UK_PAGING_PAGE_SIZE);
	if (!(fault->type & UK_VMA_FAULT_NONPRESENT))
		return -EFAULT;
	if (vma->attr & UK_PAGING_PAGE_ATTR_PROT_WRITE)
		uk_file_state_mmap_mark_writable(file->pin->file->state);
	fault->paddr = file->pin->frames[file->first + page];
	return 0;
}

static int shared_file_unmap(struct uk_vma *vma, __vaddr_t addr, __sz len)
{
	return uk_paging_page_unmap(vma->vas->pt, addr,
				    len / UK_PAGING_PAGE_SIZE,
				    UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
}

static int shared_file_copy(struct uk_vma *vma, __vaddr_t addr,
			    struct uk_alloc *a, struct uk_vma **out)
{
	const struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);
	struct shared_file_vma *right = uk_malloc(a, sizeof(*right));

	if (unlikely(!right))
		return -ENOMEM;
	uk_refcount_acquire(&file->pin->refs);
	right->pin = file->pin;
	right->first = file->first + (addr - vma->start) / UK_PAGING_PAGE_SIZE;
	right->writable = file->writable;
	*out = &right->base;
	return 0;
}

static int shared_file_split(struct uk_vma *vma, __vaddr_t addr,
			     struct uk_vma **out)
{
	return shared_file_copy(vma, addr, vma->vas->a, out);
}

#if CONFIG_LIBPOSIX_FDIO_VMA_FILE_COW
static int shared_file_clone(struct uk_vma *vma, struct uk_vas *dst,
			     struct uk_vma **out)
{
	return shared_file_copy(vma, vma->start, dst->a, out);
}
#endif

static int shared_file_merge(struct uk_vma *vma, struct uk_vma *next)
{
	const struct shared_file_vma *left =
		__containerof(vma, struct shared_file_vma, base);
	const struct shared_file_vma *right =
		__containerof(next, struct shared_file_vma, base);

	if (left->pin != right->pin || left->writable != right->writable ||
	    left->first + uk_vma_len(vma) / UK_PAGING_PAGE_SIZE != right->first)
		return -EPERM;
	return 0;
}

static int shared_file_check_attr(struct uk_vma *vma, unsigned long attr)
{
	const struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);

	if ((attr & UK_PAGING_PAGE_ATTR_PROT_WRITE) && !file->writable)
		return -EACCES;
	return 0;
}

static int shared_file_set_attr(struct uk_vma *vma, unsigned long attr)
{
	const struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);

	if (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE)
		uk_file_state_mmap_mark_writable(file->pin->file->state);
	return uk_vma_op_set_attr(vma, attr);
}

static int shared_file_advise(struct uk_vma *vma, __vaddr_t addr, __sz len,
			      unsigned long advice)
{
	if (!(advice & UK_VMA_ADV_WILLNEED) && (advice & UK_VMA_ADV_DONTNEED))
		return shared_file_unmap(vma, addr, len);
	return uk_vma_op_advise(vma, addr, len, advice);
}

static int shared_file_sync(const void *target)
{
	const struct uk_file *f = target;
	int rc;

	uk_file_wlock(f);
	rc = uk_file_mmap_sync(f, 1);
	uk_file_wunlock(f);
	return rc;
}

static void shared_file_sync_release(const void *target)
{
	uk_file_release(target);
}

static void shared_file_sync_prepare(struct uk_vma *vma,
				     struct uk_vma_sync *sync)
{
	const struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);
	const struct uk_file *f = file->pin->file;

	uk_file_acquire(f);
	*sync = (struct uk_vma_sync) {
		.target = f,
		.writeback = shared_file_sync,
		.release = shared_file_sync_release,
	};
}

/*
 * Every mapping has its own pin, but all pins of a file page refer to the
 * same frame. It stays allocated while a mapping exists, also if the file
 * is truncated.
 */
static void shared_file_id(struct uk_vma *vma, __vaddr_t vaddr,
			   struct uk_vma_shared_id *id)
{
	const struct shared_file_vma *file =
		__containerof(vma, struct shared_file_vma, base);
	const struct file_pin *pin = file->pin;

	id->memory = pin->file->state->mmap_id;
	id->offset = pin->offset + file->first * UK_PAGING_PAGE_SIZE +
		     (vaddr - vma->start);
}

const struct uk_vma_ops uk_fdio_vma_shared_ops = {
#if CONFIG_LIBPOSIX_FDIO_VMA_FILE_COW
	.clone_cow = shared_file_clone,
#endif
	.get_base = shared_file_base,
	.new = shared_file_new,
	.destroy = shared_file_destroy,
	.fault = shared_file_fault,
	.unmap = shared_file_unmap,
	.split = shared_file_split,
	.merge = shared_file_merge,
	.check_attr = shared_file_check_attr,
	.sync_prepare = shared_file_sync_prepare,
	.shared_id = shared_file_id,
	.set_attr = shared_file_set_attr,
	.advise = shared_file_advise,
};
