/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UK_VIRTIOFS_IOMEM_TRANSFER_H__
#define __UK_VIRTIOFS_IOMEM_TRANSFER_H__

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <sys/uio.h>
#include <uk/arch/limits.h>
#include <uk/paging.h>

typedef ssize_t (*virtiofs_iomem_transfer_fn)(void *arg, size_t offset,
					     const struct iovec *iov);

static inline int
virtiofs_iomem_transfer(void *buf, size_t len, size_t offset, bool write,
			virtiofs_iomem_transfer_fn transfer, void *arg)
{
	size_t done = 0;
	ssize_t count;

	if (len > __SZ_MAX - offset)
		return -EOVERFLOW;
	while (done < len) {
		const struct iovec iov = {
			.iov_base = (char *)buf + done,
			.iov_len = len - done,
		};

		count = transfer(arg, offset + done, &iov);
		if (count < 0)
			return count;
		if ((size_t)count > iov.iov_len)
			return -EIO;
		if (!count) {
			if (write)
				return -EIO;
			memset(iov.iov_base, 0, iov.iov_len);
			return 0;
		}
		done += count;
	}
	return 0;
}

static inline ssize_t
virtiofs_iomem_pagein(void *addr, size_t npages, __paddr_t pa __unused,
		      size_t pgoff, size_t size __unused,
		      virtiofs_iomem_transfer_fn transfer, void *arg)
{
	const size_t bytes = npages * UK_PAGING_PAGE_SIZE;
	const size_t offset = pgoff * UK_PAGING_PAGE_SIZE;
	int rc;

	rc = virtiofs_iomem_transfer(addr, bytes, offset, false, transfer, arg);
	return rc ? (__ssz)rc : (__ssz)npages;
}

static inline ssize_t
virtiofs_iomem_writeback(const void *addr, size_t npages, size_t pgoff,
			 size_t size,
			 virtiofs_iomem_transfer_fn transfer, void *arg)
{
	const size_t bytes = npages * UK_PAGING_PAGE_SIZE;
	const size_t offset = pgoff * UK_PAGING_PAGE_SIZE;
	const size_t len = offset < size ? MIN(bytes, size - offset) : 0;
	int rc;

	rc = virtiofs_iomem_transfer((void *)addr, len, offset, true,
				     transfer, arg);
	return rc ? (__ssz)rc : (__ssz)npages;
}

#endif /* __UK_VIRTIOFS_IOMEM_TRANSFER_H__ */
