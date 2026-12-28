/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UKVMEM_COW_H__
#define __UKVMEM_COW_H__

#include <stdbool.h>
#include <uk/vmem.h>

int vmem_cow_init(struct uk_vas *vas);
void vmem_cow_fini(struct uk_vas *vas);
bool vmem_cow_pending(struct uk_vas *vas);
int vmem_cow_copy_needed(struct uk_vas *vas, __vaddr_t addr);
void vmem_cow_set_pending(struct uk_vas *vas, bool pending);
int vmem_cow_clone_frames(struct uk_vas *src, struct uk_vas *dst);

/* Consumes the destination reference on error. */
int vmem_cow_clone(struct uk_vas *src, struct uk_vas *dst);

#endif /* __UKVMEM_COW_H__ */
