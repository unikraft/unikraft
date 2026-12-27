/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <string.h>

#include <uk/config.h>
#include <uk/assert.h>
#include <uk/posix-fdtab.h>
#include <uk/posix-file-vma.h>
#include <uk/vmem/vma_ops.h>
#include <uk/arch/limits.h>
#include <uk/paging.h>

#include "fdio-impl.h"

struct file_vma {
	struct uk_vma base;

	/** Open file description mapped by this VMA */
	struct uk_ofile *of;
	/** Start offset describing what position in the file is mapped */
	__off offset;
};

#ifdef CONFIG_LIBUKVMEM_FILE_BASE
static
__vaddr_t file_vma_op_get_base(struct uk_vas *vas __unused,
			       void *data __unused,
			       unsigned long flags __unused)
{
	return CONFIG_LIBUKVMEM_FILE_BASE;
}
#else /* !CONFIG_LIBUKVMEM_FILE_BASE */
#define file_vma_op_get_base __NULL
#endif /* !CONFIG_LIBUKVMEM_FILE_BASE */

static
int file_vma_op_new(struct uk_vas *vas, __vaddr_t vaddr __unused,
		    __sz len __unused, void *data, unsigned long attr,
		    unsigned long *flags, struct uk_vma **vma)
{
	struct uk_fdio_vma_args *args = data;
	struct file_vma *fvma;
	unsigned int mode;

	UK_ASSERT(data);
	UK_ASSERT(args->of);
	UK_ASSERT(args->offset >= 0);
	UK_ASSERT(UK_PAGING_PAGE_ALIGNED(args->offset));
	UK_ASSERT(vma);

	/* Writable shared mappings are not supported.
	 * Read-only shared mappings are partially supported.
	 *
	 * We treat read-only shared mappings as private. Note that any writes
	 * to the underlying file while the mapping is established will not be
	 * reflected in memory.
	 */
	if ((*flags & UK_VMA_FILE_SHARED) &&
	    (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
		return -ENOTSUP;

	/* Since we cannot do ISR-safe file accesses in the fault handler,
	 * we enforce full load at mapping time for now.
	 *
	 * TODO: Remove this restriction if possible.
	 */
	*flags |= UK_VMA_MAP_POPULATE;

	mode = args->of->mode;
	/* We only check for read permission, as changes are not written back */
	if ((attr & UK_PAGING_PAGE_ATTR_PROT_READ) && !_CAN_READ(mode))
		return -EACCES;

	fvma = uk_malloc(vas->a, sizeof(*fvma));
	if (unlikely(!fvma))
		return -ENOMEM;
	uk_ofile_acquire(args->of);
	fvma->of = args->of;
	fvma->offset = args->offset;
	fvma->base.name = uk_ofile_name(args->of, "file");

	*vma = &fvma->base;
	return 0;
}

static
void file_vma_op_destroy(struct uk_vma *vma)
{
	struct file_vma *fvma = (struct file_vma *)vma;

	UK_ASSERT(fvma->of);
	uk_ofile_release(fvma->of);
}

static inline
__ssz file_vma_readin(const struct uk_file *f, __vaddr_t buf, __sz len,
		      __off offset)
{
	__ssz read = 0;
	__ssz r;

	uk_file_rlock(f);
	/* Read up until done, error, or confirmed EOF */
	do {
		r = uk_file_read(f, &(struct iovec){ (void *)buf, len }, 1,
				 offset, 0);
		if (unlikely(r <= 0))
			break;
		buf += r;
		len -= r;
		offset += r;
		read += r;
	} while (len);
	uk_file_runlock(f);
	/* Only return success if done reading or EOF */
	if (!len || !r)
		return read;
	/* We should only get here on I/O error */
	UK_ASSERT(r < 0);
	return r;
}

static int file_vma_read_copy(const void *file, void *dst, __sz len,
			      __off offset)
{
	__ssz read;

	if (len > (__sz)(__OFF_MAX - offset))
		return -EOVERFLOW;
	read = file_vma_readin(file, (__vaddr_t)dst, len, offset);
	if (unlikely(read < 0))
		return read;
	memset((char *)dst + read, 0, len - read);
	return 0;
}

static int file_vma_populate_read(struct uk_vma *vma, void *dst,
				  __sz len, __sz off)
{
	struct file_vma *file = (struct file_vma *)vma;

	if (off > (__sz)(__OFF_MAX - file->offset))
		return -EOVERFLOW;
	return file_vma_read_copy(file->of->file, dst, len,
				   file->offset + (__off)off);
}

static void file_vma_read_release(const void *file)
{
	uk_file_release(file);
}

static int file_vma_read_prepare(struct uk_vma *vma, __sz off,
				 struct uk_vma_file_read *read)
{
	struct file_vma *file = (struct file_vma *)vma;

	if (off > (__sz)(__OFF_MAX - file->offset))
		return -EOVERFLOW;
	uk_file_acquire(file->of->file);
	*read = (struct uk_vma_file_read) {
		.file = file->of->file,
		.offset = file->offset + (__off)off,
		.read = file_vma_read_copy,
		.release = file_vma_read_release,
	};
	return 0;
}

static int file_vma_copy(struct uk_vma *vma, __vaddr_t vaddr,
			 struct uk_alloc *a, struct uk_vma **new_vma)
{
	struct file_vma *fvma = (struct file_vma *)vma;
	struct file_vma *v;
	__off off = vaddr - vma->start;

	UK_ASSERT(vaddr >= vma->start);
	UK_ASSERT(fvma->offset <= __OFF_MAX - off);
	UK_ASSERT(new_vma);

	v = uk_malloc(a, sizeof(*v));
	if (unlikely(!v))
		return -ENOMEM;

	v->offset = fvma->offset + off;
	uk_ofile_acquire(fvma->of);
	v->of = fvma->of;

	*new_vma = &v->base;
	return 0;
}

static int file_vma_op_split(struct uk_vma *vma, __vaddr_t vaddr,
			     struct uk_vma **new_vma)
{
	return file_vma_copy(vma, vaddr, vma->vas->a, new_vma);
}

static
int file_vma_op_merge(struct uk_vma *vma, struct uk_vma *next)
{
	struct file_vma *fvma = (struct file_vma *)vma;
	struct file_vma *nvma = (struct file_vma *)next;
	__off off;

	UK_ASSERT(next->start == vma->end);
	UK_ASSERT(next->start > vma->start);

	/* Only merge if this is the same open file description ... */
	if (fvma->of != nvma->of)
		return -EPERM;
	/* ... and the VMAs map contiguous file ranges */
	off = next->start - vma->start;
	if (nvma->offset != fvma->offset + off)
		return -EPERM;
	/* We release the file in the destructor */
	return 0;
}

static int file_vma_check_attr(struct uk_vma *vma, unsigned long attr)
{
	struct file_vma *fvma = (struct file_vma *)vma;

	if ((vma->flags & UK_VMA_FILE_SHARED) &&
	    (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE)) {
#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED
		return _CAN_WRITE(fvma->of->mode) ? -ENOTSUP : -EACCES;
#else
		return -EACCES;
#endif
	}
	if ((attr & UK_PAGING_PAGE_ATTR_PROT_READ) &&
	    !_CAN_READ(fvma->of->mode))
		return -EACCES;
	return 0;
}

static int file_vma_op_set_attr(struct uk_vma *vma, unsigned long attr)
{
	int rc = file_vma_check_attr(vma, attr);

	return rc ? rc : uk_vma_op_set_attr(vma, attr);
}

/* We only support private mappings. Changes are not carried through to the
 * underlying file. So we can just use the default unmap handler that unmaps
 * the memory and forgets about it.
 */
const struct uk_vma_ops uk_fdio_vma_ops = {
	.get_base	= file_vma_op_get_base,
	.new		= file_vma_op_new,
	.destroy	= file_vma_op_destroy,
	.populate_read	= file_vma_populate_read,
	.read_prepare	= file_vma_read_prepare,
	.unmap		= uk_vma_op_unmap,	/* default */
	.split		= file_vma_op_split,
	.merge		= file_vma_op_merge,
#if CONFIG_LIBUKVMEM_FILE_BACKING
	.check_attr	= file_vma_check_attr,
#endif
	.set_attr	= file_vma_op_set_attr,
};

#if CONFIG_LIBPOSIX_FDIO_VMA_FILE_COW
static int file_vma_cow_new(struct uk_vas *vas, __vaddr_t vaddr,
			    __sz len, void *data, unsigned long attr,
			    unsigned long *flags, struct uk_vma **out)
{
	const struct uk_fdio_vma_args *args = data;

	if (!_CAN_READ(args->of->mode))
		return -EACCES;
	return file_vma_op_new(vas, vaddr, len, data, attr, flags, out);
}

static int file_vma_cow_clone(struct uk_vma *vma, struct uk_vas *dst,
			      struct uk_vma **out)
{
	return file_vma_copy(vma, vma->start, dst->a, out);
}

static int file_vma_cow_advise(struct uk_vma *vma, __vaddr_t addr, __sz len,
			       unsigned long advice)
{
	if (!(advice & UK_VMA_ADV_WILLNEED) ||
	    !(vma->attr & (UK_PAGING_PAGE_ATTR_PROT_READ |
			   UK_PAGING_PAGE_ATTR_PROT_WRITE |
			   UK_PAGING_PAGE_ATTR_PROT_EXEC)))
		return 0;
	return uk_vma_op_advise(vma, addr, len, UK_VMA_ADV_WILLNEED);
}

const struct uk_vma_ops uk_fdio_vma_cow_ops = {
	.clone_cow = file_vma_cow_clone,
	.cow_pages = true,
	.get_base = file_vma_op_get_base,
	.new = file_vma_cow_new,
	.destroy = file_vma_op_destroy,
	.fault = uk_vma_op_cow_fault,
	.populate_read = file_vma_populate_read,
	.read_prepare = file_vma_read_prepare,
	.unmap = uk_vma_op_cow_unmap,
	.split = file_vma_op_split,
	.merge = file_vma_op_merge,
	.check_attr = file_vma_check_attr,
	.set_attr = uk_vma_op_cow_set_attr,
	.advise = file_vma_cow_advise,
};
#endif
