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

/* Wait for the device transfers of the VAS and hold off new ones. */
void vmem_cow_exclude_transfers(struct uk_vas *vas);
void vmem_cow_admit_transfers(struct uk_vas *vas);

#if CONFIG_LIBUKVMEM_FILE_COW
struct cow_slot;

struct cow_slot *vmem_cow_prepare_page(struct uk_vas *vas, __paddr_t *paddr);
void vmem_cow_discard_page(struct cow_slot *slot);
void vmem_cow_install_page(struct cow_slot *slot, __vaddr_t addr);
#endif

/* Consumes the destination reference on error. */
int vmem_cow_clone(struct uk_vas *src, struct uk_vas *dst);

#endif /* __UKVMEM_COW_H__ */
