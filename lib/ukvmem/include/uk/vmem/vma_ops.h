/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Default VMA operation handlers */

#ifndef __UK_VMEM_VMA_OPS_H__
#define __UK_VMEM_VMA_OPS_H__

#include <uk/vmem.h>

/* Argument list is empty to accept (and ignore) any number of args.
 *
 * This is deprecated in modern versions of C; consider refactoring ASAP.
 */
/**
 * Always fail, denying the operation.
 */
int uk_vma_op_deny();

/**
 * Unconditionally unmap pages and free their page frames.
 */
int uk_vma_op_unmap(struct uk_vma *vma, __vaddr_t vaddr, __sz len);

/**
 * Unconditionally set page attributes without checks.
 */
int uk_vma_op_set_attr(struct uk_vma *vma, unsigned long attr);

/**
 * Advise handler for anonymous memory.
 */
int uk_vma_op_advise(struct uk_vma *vma, __vaddr_t vaddr, __sz len,
		     unsigned long advice);

/**
 * Writes to the page frames that back a populated range of a VMA, irrespective
 * of the protections of the mapping. Handlers can use this to replace the
 * contents of existing pages.
 *
 * @param vma
 *   The VMA that contains the range
 * @param vaddr
 *   Start of the range. Must be aligned to the page size
 * @param buf
 *   The new contents. Must not be part of the range
 * @param len
 *   Length of the range in bytes. Must be aligned to the page size
 *
 * @return
 *   0 on success, a negative errno value otherwise. -EFAULT means that the
 *   range contains a page that is not present. Pages in front of the one that
 *   caused the error have been written.
 */
int uk_vma_write_pages(struct uk_vma *vma, __vaddr_t vaddr, const void *buf,
		       __sz len);

#endif /* __UK_VMEM_VMA_OPS_H__ */
