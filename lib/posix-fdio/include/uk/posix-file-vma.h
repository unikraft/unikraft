/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* File mapping VMA. */

#ifndef __UK_POSIX_FILE_VMA_H__
#define __UK_POSIX_FILE_VMA_H__

#include <uk/posix-fd.h>
#include <uk/vmem/vma_types.h>

extern const struct uk_vma_ops uk_fdio_vma_ops;
#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED
extern const struct uk_vma_ops uk_fdio_vma_shared_ops;
#endif
#if CONFIG_LIBPOSIX_FDIO_VMA_FILE_COW
extern const struct uk_vma_ops uk_fdio_vma_cow_ops;
#endif

struct uk_fdio_vma_args {
	struct uk_ofile *of;
	__off offset;
};

/**
 * Creates a new file mapping. See uk_vma_map() for a description of the
 * parameters not listed here.
 *
 * @param of
 *   Open file description of the file to map into memory. The file must have
 *   been opened with sufficient permissions to allow for all operations
 *   permitted by the VMA's attributes.
 * @param offset
 *   Offset within the file to map in the VMA. Must be aligned to the page size.
 */
static inline
int uk_fdio_map_file(struct uk_vas *vas, __vaddr_t *vaddr,
		     __sz len, unsigned long attr, unsigned long flags,
		     struct uk_ofile *of, __off offset)
{
	struct uk_fdio_vma_args args = {
		.of = of,
		.offset = offset,
	};

#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED
	if (flags & UK_VMA_FILE_SHARED) {
		int rc;

		if (UK_VMA_MAP_SIZE_TO_ORDER(flags) &&
		    UK_VMA_MAP_SIZE_TO_ORDER(flags) != UK_PAGING_PAGE_SHIFT)
			return -ENOTSUP;
		rc = uk_vma_map(vas, vaddr, len, attr,
				flags | UK_VMA_MAP_SIZE(UK_PAGING_PAGE_SHIFT),
				__NULL, &uk_fdio_vma_shared_ops, &args);
		if (rc == -ENODEV && (attr & UK_PAGING_PAGE_ATTR_PROT_WRITE))
			return -ENOTSUP;
		if ((attr & UK_PAGING_PAGE_ATTR_PROT_WRITE) ||
		    (rc != -ENODEV && rc != -ENXIO))
			return rc;
	}
#endif
#if CONFIG_LIBPOSIX_FDIO_VMA_FILE_COW
	if (vas->cow) {
		if (UK_VMA_MAP_SIZE_TO_ORDER(flags) &&
		    UK_VMA_MAP_SIZE_TO_ORDER(flags) != UK_PAGING_PAGE_SHIFT)
			return -ENOTSUP;
		return uk_vma_map(vas, vaddr, len, attr,
				  flags | UK_VMA_MAP_SIZE(UK_PAGING_PAGE_SHIFT),
				  __NULL, &uk_fdio_vma_cow_ops, &args);
	}
#endif
	return uk_vma_map(vas, vaddr, len, attr, flags, __NULL,
			  &uk_fdio_vma_ops, &args);
}

#endif /* __UK_POSIX_FILE_VMA_H__ */
