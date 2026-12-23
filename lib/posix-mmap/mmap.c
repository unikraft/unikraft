/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>

#include <uk/config.h>
#include <uk/syscall.h>
#include <uk/essentials.h>
#include <uk/arch/limits.h>
#include <uk/lcpu.h>
#include <uk/vmem.h>
#include <uk/falloc.h>

#if CONFIG_LIBPOSIX_FDTAB
#include <uk/posix-fdtab.h>

#if CONFIG_LIBVFSCORE
#include <vfscore/vma.h>
#include <vfscore/file.h>
#endif /* CONFIG_LIBVFSCORE */

#if CONFIG_LIBPOSIX_FDIO
#include <uk/posix-file-vma.h>
#endif /* CONFIG_LIBPOSIX_FDIO */

#endif /* CONFIG_LIBPOSIX_FDTAB */

#ifndef MAP_UNINITIALIZED
#define MAP_UNINITIALIZED 0x4000000
#endif /* !MAP_UNINITIALIZED */

#define VALID_PROT_MASK		(PROT_READ | PROT_WRITE | PROT_EXEC)

static inline unsigned long prot_to_attr(int prot)
{
	unsigned long attr = UK_PAGING_PAGE_ATTR_PROT_NONE;

	/* Note that specifying invalid values is not an error for mmap. You
	 * just don't get any meaningful permissions on the area.
	 */

	if (prot & PROT_READ)
		attr |= UK_PAGING_PAGE_ATTR_PROT_READ;
	if (prot & PROT_WRITE)
		attr |= UK_PAGING_PAGE_ATTR_PROT_WRITE;
	if (prot & PROT_EXEC)
		attr |= UK_PAGING_PAGE_ATTR_PROT_EXEC;

	return attr;
}

/* Set by mlockall(MCL_FUTURE): mmap() faults new mappings into RAM */
static int mlock_future;
static int do_mmap(void **addr, size_t len, int prot, int flags, int fd,
		   off_t offset)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vattr = prot_to_attr(prot);
	unsigned long vflags = 0;
	__vaddr_t vaddr;
#if CONFIG_LIBPOSIX_FDTAB
#if CONFIG_LIBVFSCORE
	struct uk_vma_file_args vfscore_vma_args;
#endif /* CONFIG_LIBVFSCORE */
#if CONFIG_LIBPOSIX_FDIO
	struct uk_fdio_vma_args fdio_vma_args;
#endif /* CONFIG_LIBPOSIX_FDIO */
#endif /* CONFIG_LIBPOSIX_FDTAB */
	void *vargs;
	const struct uk_vma_ops *vops;
	unsigned int order, lvl = UK_PAGING_PAGE_LEVEL;
	int rc;

	if (unlikely(len == 0))
		return -EINVAL;

	/* len will overflow when aligning it to page size */
	if (unlikely(len > __SZ_MAX - UK_PAGING_PAGE_SIZE))
		return -ENOMEM;

	if (unlikely(offset < 0 || !UK_PAGING_PAGE_ALIGNED(offset)))
		return -EINVAL;

	if (unlikely((__sz)offset > __OFF_MAX - len))
		return -EOVERFLOW;

	if (*addr) {
		if (flags & MAP_FIXED)
			vflags |= UK_VMA_MAP_REPLACE;

		vaddr = (__vaddr_t)*addr;
	} else {
		/* Linux returns -EPERM if addr is NULL for a fixed mapping */
		if (unlikely(flags & MAP_FIXED))
			return -EPERM;

		if (unlikely(flags & MAP_FIXED_NOREPLACE))
			return -EPERM;

		vaddr = UK_PAGING_VADDR_ANY;
	}

	if (flags & MAP_ANONYMOUS) {
		if ((flags & MAP_SHARED) ||
		    (flags & MAP_SHARED_VALIDATE) == MAP_SHARED_VALIDATE) {
			/* MAP_SHARED(_VALIDATE): Note, we ignore it for
			 * anonymous memory since we only have a single
			 * process. There is no one to share the mapping with.
			 * It is thus fine to create a private mapping.
			 */
		} else if (unlikely(!(flags & MAP_PRIVATE)))
			return -EINVAL;

		/* We do not support unrestricted VMAs */
		if (unlikely(flags & MAP_GROWSDOWN))
			return -ENOTSUP;

		if (flags & MAP_UNINITIALIZED)
			vflags |= UK_VMA_MAP_UNINITIALIZED;

		if (flags & MAP_HUGETLB) {
#ifdef UK_PAGING_PAGE_LARGE_SHIFT
			order = (flags >> MAP_HUGE_SHIFT) & MAP_HUGE_MASK;
			if (order == 0)
				order = UK_PAGING_PAGE_LARGE_SHIFT;

			lvl = UK_PAGING_PAGE_SHIFT_Lx(order);

			if (unlikely(!UK_PAGING_PAGE_Lx_HAS(lvl)))
				return -EINVAL;

			vflags |= UK_VMA_MAP_SIZE(order);
#else
			return -EINVAL;
#endif /* UK_PAGING_PAGE_LARGE_SHIFT */
		}

		vargs = NULL;
		vops  = &uk_vma_anon_ops;
	} else {
#if CONFIG_LIBPOSIX_FDTAB
		union uk_shim_file sf;

		if ((flags & MAP_SHARED) ||
		    (flags & MAP_SHARED_VALIDATE) == MAP_SHARED_VALIDATE)
			vflags |= UK_VMA_FILE_SHARED;
		else if (unlikely(!(flags & MAP_PRIVATE)))
			return -EINVAL;

		if (unlikely(flags & MAP_GROWSDOWN))
			return -EINVAL;

		if (unlikely(flags & MAP_HUGETLB))
			return -EINVAL;

		/* Not supported yet. Linux returns EOPNOTSUPP here */
		if (unlikely(flags & MAP_SYNC))
			return -EOPNOTSUPP;

		if (unlikely(!UK_PAGING_PAGE_ALIGNED(offset)))
			return -EINVAL;

		switch (uk_fdtab_shim_get(fd, &sf)) {
		case UK_SHIM_LEGACY:
#if CONFIG_LIBVFSCORE
			vfscore_vma_args.fd = fd;
			vfscore_vma_args.offset = offset;
			vargs = &vfscore_vma_args;
			vops = &uk_vma_file_ops;
			fdrop(sf.vfile);
			break;
#else /* !CONFIG_LIBVFSCORE */
			UK_CRASH("Impossible\n");
#endif /* !CONFIG_LIBVFSCORE */
		case UK_SHIM_OFILE:
#if CONFIG_LIBPOSIX_FDIO
			fdio_vma_args.of = sf.ofile;
			fdio_vma_args.offset = offset;
			vargs = &fdio_vma_args;
			vops = &uk_fdio_vma_ops;
			/* We release the ofile after VMA creation */
			break;
#else /* !CONFIG_LIBPOSIX_FDIO */
			return -ENOTSUP;
#endif /* CONFIG_LIBPOSIX_FDTAB */
		default:
			return -EBADF;
		}
#else
		(void)fd; /* silence warning */

		return -ENOTSUP;
#endif /* CONFIG_LIBPOSIX_FDTAB */
	}

	/* Linux will always align len to the selected page size */
	len = UK_PAGING_PAGE_Lx_ALIGN_UP(len, lvl);

	/* We won't put directly in RAM zones that can't be accessed, there is
	 * no point in doing that
	 */
	if (flags & MAP_POPULATE || (mlock_future && prot != PROT_NONE))
		vflags |= UK_VMA_MAP_POPULATE;

	/* MAP_LOCKED: Ignored for now */
	/* MAP_NONBLOCKED: Ignored for now */
	/* MAP_NORESERVE : Ignored for now */

	rc = uk_vma_map(vas, &vaddr, len, vattr, vflags, NULL, vops, vargs);
	if (unlikely(rc && !(flags & MAP_FIXED) &&
		     vaddr != UK_PAGING_VADDR_ANY)) {
		/* If addr was meant as a hint and we fail to map, we retry
		 * without specifying an address.
		 */
		vaddr = UK_PAGING_VADDR_ANY;
		rc = uk_vma_map(vas, &vaddr, len, vattr, vflags, NULL, vops,
				vargs);
	}

#if CONFIG_LIBPOSIX_FDTAB && CONFIG_LIBPOSIX_FDIO
	/* Return open file description after creation of VMAs */
	if (vargs == &fdio_vma_args)
		uk_ofile_release(fdio_vma_args.of);
#endif /* CONFIG_LIBPOSIX_FDTAB && CONFIG_LIBPOSIX_FDIO */

	*addr = (void *)vaddr;
	return rc;
}

UK_SYSCALL_DEFINE(void *, mmap, void *, addr, size_t, len, int, prot,
		  int, flags, int, fd, off_t, offset)
{
	int rc;

	rc = do_mmap(&addr, len, prot, flags, fd, offset);
	if (unlikely(rc)) {
		errno = -rc;
		return MAP_FAILED;
	}

	return addr;
}

UK_SYSCALL_R_DEFINE(int, munmap, void *, addr, size_t, len)
{
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t vaddr = (__vaddr_t)addr;
	int rc;

	if (unlikely(len == 0))
		return -EINVAL;

	rc = uk_vma_unmap(vas, vaddr, UK_PAGING_PAGE_ALIGN_UP(len), 0);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return 0;

		return rc;
	}

	return 0;
}

UK_SYSCALL_R_DEFINE(int, mprotect, void *, addr, size_t, len, int, prot)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vattr = prot_to_attr(prot);
	__vaddr_t vaddr = (__vaddr_t)addr;
	int rc;

	/* mprotect does not tolerate invalid prot values */
	if (unlikely(prot & ~VALID_PROT_MASK))
		return -EINVAL;

	rc = uk_vma_set_attr(vas, vaddr, UK_PAGING_PAGE_ALIGN_UP(len), vattr,
			     UK_VMA_FLAG_STRICT_VMA_CHECK);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return -ENOMEM;

		return rc;
	}

	return 0;
}

UK_SYSCALL_R_DEFINE(int, madvise, void *, addr, size_t, len, int, advice)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned long vadvice = 0;
	__vaddr_t vaddr = (__vaddr_t)addr;
	int rc;

	switch (advice) {
	case MADV_DONTNEED:
		vadvice |= UK_VMA_ADV_DONTNEED;
		break;
	default:
		/* Just ignore unsupported advices for now. The call to
		 * uk_vma_advise() does not have an effect but will validate
		 * parameters nevertheless and return errors if needed.
		 */
		break;
	}

	rc = uk_vma_advise(vas, vaddr, UK_PAGING_PAGE_ALIGN_UP(len), vadvice,
			   UK_VMA_FLAG_STRICT_VMA_CHECK);
	if (unlikely(rc)) {
		if (rc == -ENOENT)
			return -ENOMEM;

		return rc;
	}

	return 0;
}

UK_SYSCALL_R_DEFINE(int, msync, void*, addr, size_t, length, int, flags)
{
	/* Since writing mmap memory back to file is not supported,
	 * this doesn't make sense.
	 */
	return 0;
}

static __sz missing_bytes(struct uk_vas *vas, __vaddr_t vaddr_start,
			  __vaddr_t vaddr_end)
{
	/* Calculate how many pages are not faulted in the page table between
	 * two addresses. Return in bytes.
	 */
	__sz missing_bytes_sum = 0;
	__vaddr_t pg;
	int rc;
	unsigned int level;
	__pte_t pte;

	for (pg = vaddr_start; pg < vaddr_end; pg += UK_PAGING_PAGE_SIZE) {
		/* We initialize the level every time because after the function
		 * it will remain on the last level it stopped when checking if
		 * the page table entry is present, so we will need to
		 * reinitialize.
		 */
		level = UK_PAGING_PAGE_LEVEL;
		rc = uk_paging_pt_walk(vas->pt, pg, &level, __NULL, &pte);

		if (unlikely(rc) || !UK_PAGING_PT_Lx_PTE_PRESENT(pte, level))
			missing_bytes_sum += UK_PAGING_PAGE_SIZE;
	}

	return missing_bytes_sum;
}

static int do_mlock(const void *addr, size_t len, unsigned long advice)
{
	/* Based on the advice it gets, faults a certain zone into RAM or checks
	 * if the zone is mapped.
	 */
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t vaddr_start = (__vaddr_t)addr;
	__vaddr_t vaddr_end;
	int rc;

	if (unlikely(len == 0))
		return 0;

	vaddr_end = UK_PAGING_PAGE_ALIGN_UP(vaddr_start + len);
	vaddr_start = UK_PAGING_PAGE_ALIGN_DOWN(vaddr_start);

	if (unlikely(vaddr_end < vaddr_start))
		return -EINVAL;

	/* If the range doesn't fit in the free RAM, faulting it in would use up
	 * all of it, and the next page fault would crash the system. So refuse
	 * before bringing in any page. Without advice nothing is faulted in, so
	 * there is no need to check.
	 */
	if (advice && missing_bytes(vas, vaddr_start, vaddr_end) >
		vas->pt->fa->free_memory)
		return -EAGAIN;

	rc = uk_vma_advise(vas, vaddr_start, vaddr_end - vaddr_start, advice,
			   UK_VMA_FLAG_STRICT_VMA_CHECK);

	if (unlikely(rc)) {
		/* Transform the errors (if there are any) from internal
		 * function uk_vma_advise() into errors that mlock() returns in
		 * Linux.
		 * If -ENOENT is returned, it means the zone isn't mapped.
		 * If -ENOMEM is returned, it means we exceeded the boundaries
		 * of RAM.
		 */
		if (rc == -ENOENT)
			return -ENOMEM;

		if (rc == -ENOMEM)
			return -EAGAIN;

		return rc;
	}
	return 0;
}

UK_SYSCALL_R_DEFINE(int, mlock, const void*, addr, size_t, len)
{
	/* Although we don't have swap, pages are only allocated on first
	 * access. mlock() promises that they are in RAM, so
	 * we fault them all in now.
	 */
	return do_mlock(addr, len, UK_VMA_ADV_WILLNEED);
}

UK_SYSCALL_R_DEFINE(int, munlock, const void*, addr, size_t, len)
{
	/* Programs that use mlock() also call munlock(), so provide it even
	 * though there is nothing to unlock without swap. Only check that the
	 * range is mapped.
	 */
	return do_mlock(addr, len, 0);
}

UK_SYSCALL_R_DEFINE(int, mlock2, const void*, addr, size_t, len,
		    unsigned int, flags)
{
	if (unlikely(flags & ~MLOCK_ONFAULT))
		return -EINVAL;

	/* MLOCK_ONFAULT locks pages only when they are first touched. We
	 * don't have swap, so a touched page stays in RAM anyway. Only check
	 * that the range is mapped.
	 */
	if (flags & MLOCK_ONFAULT)
		return do_mlock(addr, len, 0);

	return do_mlock(addr, len, UK_VMA_ADV_WILLNEED);
}

static int do_mlockall(int flags)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_vma *vma;
	int rc;
	__sz len;

	if ((flags & MCL_CURRENT) && !(flags & MCL_ONFAULT)) {
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
			/* Skip the kernel's heap: it covers almost all the RAM,
			 * so faulting it in would leave nothing for the rest.
			 * Also skip zones that can't be accessed (PROT_NONE).
			 */
			if ((vma->name && strcmp("heap", vma->name) == 0) ||
			    vma->attr == UK_PAGING_PAGE_ATTR_PROT_NONE)
				continue;

			len = vma->end - vma->start;
			rc = do_mlock((const void *)vma->start, len,
				      UK_VMA_ADV_WILLNEED);

			if (unlikely(rc != 0))
				return rc;
		}
	}

	/* mlock_future changes at every call because it decides whether we will
	 * map the areas straight in RAM in mmap function, so in case these
	 * flags are not present, we won't add it straight into RAM
	 */
	mlock_future = ((flags & MCL_FUTURE) && !(flags & MCL_ONFAULT));

	return 0;
}

UK_SYSCALL_R_DEFINE(int, mlockall, int, flags)
{
	/* mlockall() in Unikraft works only as mapping the whole area of the
	 * process into RAM. Because we don't have swap area, MCL_ONFAULT only
	 * says when pages are brought into RAM, for MCL_CURRENT or MCL_FUTURE.
	 * Alone it means nothing.
	 */
	if (unlikely(flags == 0) ||
	    unlikely(flags == MCL_ONFAULT) ||
	    unlikely(flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)))
		return -EINVAL;

	return do_mlockall(flags);
}

UK_SYSCALL_R_DEFINE(int, munlockall)
{
	/* Function comes only to stop the faulting in RAM if MCL_FUTURE flag
	 * has been raised.
	 */
	mlock_future = 0;
	return 0;
}
