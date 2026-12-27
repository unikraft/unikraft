/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UKVMEM_COW_H__
#define __UKVMEM_COW_H__

#include <stdbool.h>
#include <uk/vmem.h>

int vmem_cow_init(struct uk_vas *vas);
void vmem_cow_fini(struct uk_vas *vas);
bool vmem_cow_pending(struct uk_vas *vas);

#endif /* __UKVMEM_COW_H__ */
