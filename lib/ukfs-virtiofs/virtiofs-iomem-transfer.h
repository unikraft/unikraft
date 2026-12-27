/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UK_VIRTIOFS_IOMEM_TRANSFER_H__
#define __UK_VIRTIOFS_IOMEM_TRANSFER_H__

#include <errno.h>
#include <string.h>
#include <sys/uio.h>

#include <uk/assert.h>
#include <uk/paging.h>
#include <uk/pod/anon.h>

typedef ssize_t (*virtiofs_iomem_transfer_fn)(void *arg, size_t offset,
					     const struct iovec *iov);

static inline ssize_t
virtiofs_iomem_pagein(void *addr, size_t npages, __paddr_t pa, size_t pgoff,
		      size_t size, virtiofs_iomem_transfer_fn transfer,
		      void *arg)
{
	struct iovec iov = {
		.iov_base = addr,
		.iov_len = npages * UK_PAGING_PAGE_SIZE
	};
	ssize_t r;

	if (!npages)
		return 0;
	r = transfer(arg, pgoff * UK_PAGING_PAGE_SIZE, &iov);
	if (unlikely(r < 0))
		return r;
	if (!r)
		/* Offset is past EOF; page in anon mem */
		return uk_pod_anon_pagein(addr, npages, pa, arg, pgoff);

	while (!IS_ALIGNED((size_t)r, UK_PAGING_PAGE_SIZE)) {
		/* We've likely hit EOF; check & zero out rest */
		const size_t end = pgoff * UK_PAGING_PAGE_SIZE + r;
		const size_t rem = npages * UK_PAGING_PAGE_SIZE - r;
		void *const base = (char *)addr + end;

		if (end != size) {
			/* Size may be out of date; do another read */
			ssize_t err;

			iov.iov_base = base;
			iov.iov_len = rem;
			err = transfer(arg, end, &iov);
			if (unlikely(err < 0)) {
				/* Return partial success if read min 1 page */
				if ((size_t)r > UK_PAGING_PAGE_SIZE)
					break;
				return err;
			}
			if (err > 0) {
				r += err;
				continue;
			}
		}
		/* Confirmed at EOF, clear remaining bytes in page */
		memset(base, 0, rem);
		r += rem;
	}
	return r / UK_PAGING_PAGE_SIZE;
}

static inline ssize_t
virtiofs_iomem_writeback(const void *addr, size_t npages, size_t pgoff,
			 size_t size __unused,
			 virtiofs_iomem_transfer_fn transfer, void *arg)
{
	size_t off = pgoff * UK_PAGING_PAGE_SIZE;
	size_t rem = npages * UK_PAGING_PAGE_SIZE;
	size_t wbytes = 0;
	size_t wpages;
	ssize_t r;

	if (!npages)
		return 0;
	do {
		const struct iovec iov = {
			.iov_base = (char *)addr + off,
			.iov_len = rem
		};

		r = transfer(arg, off, &iov);
		if (unlikely(!r))
			r = -EIO; /* Writes should always progress or error */
		if (unlikely(r < 0))
			break;

		wbytes += r;
		off += r;
		rem -= r;
	} while (rem && !IS_ALIGNED(wbytes, UK_PAGING_PAGE_SIZE));

	/* If we managed to writeback at least 1 page, report success */
	wpages = wbytes / UK_PAGING_PAGE_SIZE;
	if (wpages)
		return wpages;
	/* We should only get here on error */
	UK_ASSERT(r < 0);
	return r;
}

#endif /* __UK_VIRTIOFS_IOMEM_TRANSFER_H__ */
