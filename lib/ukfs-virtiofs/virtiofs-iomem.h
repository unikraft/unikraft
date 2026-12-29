/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Virtiofs I/O memory */

#ifndef __UK_VIRTIOFS_IOMEM_H__
#define __UK_VIRTIOFS_IOMEM_H__

#if !CONFIG_LIBUKFS_VIRTIOFS_IOMEM
#error "Do not include this file directly; enable the feature via Kconfig"
#endif

#include <uk/pod.h>
#include <uk/pod/anon.h>
#include <uk/sparsebuf.h>
#include <uk/sparsebuf/util.h>

#include "virtiofs-base.h"
#include "virtiofs-iomem-transfer.h"

#define VIRTIOFS_EMBED_BLKS 1

UK_SPARSEBUF_EMBED_HEADBLK(virtiofs_sb_head, VIRTIOFS_EMBED_BLKS);

struct virtiofs_iomem {
	/* Local iomem sparsebuf */
	struct virtiofs_sb_head io;
};

static inline
void virtiofs_iomem_init(struct virtiofs_iomem *iom)
{
	/* Local iomem */
	iom->io = UK_SPARSEBUF_EMBED_HEADBLK_INIT_VALUE(virtiofs_sb_head,
							VIRTIOFS_EMBED_BLKS);
}

static inline ssize_t virtiofs_iomem_read(void *arg, size_t offset,
					  const struct iovec *iov)
{
#if VIRTIOFS_IOMEM_PINNED
	struct viofs_node *n = arg;
	const struct iovec read = {
		.iov_base = iov->iov_base,
		.iov_len = MIN(iov->iov_len, n->dev->fdev.iomem_max_write),
	};

	return virtiofs_file_read(n, offset, read.iov_len, &read, 1, 0);
#else
	return virtiofs_file_read(arg, offset, iov->iov_len, iov, 1, 0);
#endif
}

static inline ssize_t virtiofs_iomem_write(void *arg, size_t offset,
					   const struct iovec *iov)
{
#if VIRTIOFS_IOMEM_PINNED
	struct viofs_node *n = arg;
	const struct iovec write = {
		.iov_base = iov->iov_base,
		.iov_len = MIN(iov->iov_len, n->dev->fdev.iomem_max_write),
	};

	return virtiofs_file_write(n, offset, write.iov_len, &write, 1, 0);
#else
	return virtiofs_file_write(arg, offset, iov->iov_len, iov, 1, 0);
#endif
}

static
ssize_t virtiofs_pod_pgin(void *addr, size_t npages, __paddr_t pa,
			  void *arg, size_t pgoff)
{
	const struct viofs_node *n = arg;

	return virtiofs_iomem_pagein(addr, npages, pa, pgoff, n->attr.size,
				     virtiofs_iomem_read, arg);
}

static
ssize_t virtiofs_pod_pgwb(const void *addr, size_t npages, void *arg,
			  size_t pgoff)
{
	const struct viofs_node *n = arg;

	return virtiofs_iomem_writeback(addr, npages, pgoff, n->attr.size,
					virtiofs_iomem_write, arg);
}

static const struct uk_pod_pgio virtiofs_pod_ops = {
	.pagein = virtiofs_pod_pgin,
	.writeback = virtiofs_pod_pgwb,
	.pageout = uk_pod_anon_pageout
};

static
void *virtiofs_sb_alloc_new(__u64 pgoff, __u32 npages, void *arg)
{
	return uk_pod_default_alloc(npages, 0, &virtiofs_pod_ops, arg, pgoff);
}

static
void virtiofs_sb_alloc_free(void *addr, __u64 pgoff, __u32 npages, void *arg)
{
	int r __maybe_unused;

#if VIRTIOFS_IOMEM_PINNED
	struct viofs_node *n = arg;

	if (uk_file_state_mmap_writable(&n->fstate)) {
		r = uk_pod_default_writeback(addr, npages, &virtiofs_pod_ops,
					     n, pgoff);
		if (unlikely(r))
			uk_file_state_mmap_record_error(&n->fstate, r);
	}
	r = uk_pod_default_free(addr, npages, &uk_pod_anon_ops, NULL, pgoff);
#else
	r = uk_pod_default_free(addr, npages, &virtiofs_pod_ops, arg, pgoff);
#endif
	UK_ASSERT(!r);
}

static
void virtiofs_sb_alloc_drop(void *addr, __u64 pgoff, __u32 npages,
			    void *arg __maybe_unused)
{
	int r __maybe_unused;

#if VIRTIOFS_IOMEM_PINNED
	/* A retained slice in a hole or beyond EOF must become zero. */
	r = uk_pod_default_drop(addr, npages, &uk_pod_anon_ops, NULL, pgoff);
#else
	r = uk_pod_default_drop(addr, npages, &virtiofs_pod_ops, arg, pgoff);
#endif
	UK_ASSERT(!r);
}

static const struct uk_sparsebuf_alloc_funcs virtiofs_sbfuncs = {
	.alloc_new = virtiofs_sb_alloc_new,
	.alloc_free = virtiofs_sb_alloc_free,
	.alloc_drop = virtiofs_sb_alloc_drop
};

#if VIRTIOFS_IOMEM_PINNED
static void virtiofs_sb_alloc_discard(void *addr, __u64 pgoff, __u32 npages,
				      void *arg __unused)
{
	int rc __maybe_unused;

	rc = uk_pod_default_free(addr, npages, &uk_pod_anon_ops, NULL, pgoff);
	UK_ASSERT(!rc);
}

static const struct uk_sparsebuf_alloc_funcs virtiofs_sb_discard_funcs = {
	.alloc_free = virtiofs_sb_alloc_discard,
	.alloc_drop = virtiofs_sb_alloc_drop
};
#else
#define virtiofs_sb_discard_funcs virtiofs_sbfuncs
#endif

static inline
void virtiofs_iomem_cleanup(struct virtiofs_iomem *iom, struct viofs_node *arg)
{
	const struct uk_sparsebuf_ctx ctx = {
		.funcs = &virtiofs_sbfuncs,
		.alloc = virtiofs_alloc,
		.arg = arg
	};

	/* Cleanup iomem buffers */
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);
	uk_sparsebuf_clear(&ctx, UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io));
}

static inline
int virtiofs_iomem_sync(struct virtiofs_iomem *iom, struct viofs_node *arg)
{
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);
	struct uk_sparsebuf_cur cur;
	struct uk_sparsebuf_slice *sl;
	int r;

#if VIRTIOFS_IOMEM_PINNED
	if (!uk_file_state_mmap_writable(&arg->fstate))
		return 0;
#endif
	UK_SPARSEBUF_FOREACH(UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io), &cur) {
		sl = uk_sparsebuf_slice_at(&cur);
		r = uk_pod_default_writeback(sl->buf, sl->npages,
					     &virtiofs_pod_ops, arg, sl->pgoff);
		if (unlikely(r))
			return r;
	}
	return 0;
}

static inline
int virtiofs_iomem_scoop(struct virtiofs_iomem *iom, size_t off, size_t len,
			 struct viofs_node *arg)
{
	const struct uk_sparsebuf_ctx ctx = {
		.funcs = &virtiofs_sb_discard_funcs,
		.alloc = virtiofs_alloc,
		.arg = arg
	};
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	return uk_sparsebuf_punch_hole(&ctx,
		UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io), off, len);
}

static inline
int virtiofs_iomem_trunc(struct virtiofs_iomem *iom, size_t newsz,
			 struct viofs_node *arg)
{
	const struct uk_sparsebuf_ctx ctx = {
		.funcs = &virtiofs_sb_discard_funcs,
		.alloc = virtiofs_alloc,
		.arg = arg
	};
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	return uk_sparsebuf_truncate(&ctx,
				     UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io),
				     newsz);
}

#if VIRTIOFS_IOMEM_PINNED
static void virtiofs_iomem_clear(struct virtiofs_iomem *iom,
				 size_t start, size_t end)
{
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	uk_sparsebuf_clear_resident(UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io),
				    start, end);
}

static int virtiofs_iomem_has_refs_after(struct virtiofs_iomem *iom,
					 size_t off)
{
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	return uk_sparsebuf_has_refs_after(UK_SPARSEBUF_EMBED_HEADP(iohead,
								     &iom->io),
					    uk_sparsebuf_pgoff(off));
}
#endif

#define VIRTIOFS_IODEST_IOMEM  1

struct virtiofs_iodest_ctx {
	struct uk_sparsebuf_cur iocur;
	int flags;
};

static
void virtiofs_iodest_prep(struct virtiofs_iomem *iom, size_t off,
			  struct virtiofs_iodest_ctx *c)
{
	const size_t pgoff = off / UK_PAGING_PAGE_SIZE;
	int flags = 0;
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	if (uk_sparsebuf_lookup(UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io),
				pgoff, &c->iocur))
		flags |= VIRTIOFS_IODEST_IOMEM;
	c->flags = flags;
}

static
size_t virtiofs_iodest(struct virtiofs_iodest_ctx *c, size_t off, char **bufp)
{
	if (c->flags & VIRTIOFS_IODEST_IOMEM)
		return uk_sparsebuf_memat(off, &c->iocur, bufp);
	return 0;
}

static
int virtiofs_iomem_after(struct virtiofs_iomem *iom, size_t off)
{
	const size_t pgoff = off / UK_PAGING_PAGE_SIZE;
	struct uk_sparsebuf_cur cur;
	char *buf __maybe_unused;
	UK_SPARSEBUF_EMBED_HEAD(iohead, &iom->io);

	if (uk_sparsebuf_lookup(UK_SPARSEBUF_EMBED_HEADP(iohead, &iom->io),
				pgoff, &cur) &&
	    uk_sparsebuf_memat(off, &cur, &buf))
		return 1;
	return 0;
}

#endif /* __UK_VIRTIOFS_IOMEM_H__ */
