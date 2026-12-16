/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_PLAT_XEN_ARM_SHM_H__
#define __UK_PLAT_XEN_ARM_SHM_H__

#include <uk/config.h>
#include <uk/essentials.h>
#include <uk/arch/types.h>

/**
 * Maximum length of the "xen,shm-id" string property from the device tree,
 * including trailing '\0'.
 * (From Xen's docs/misc/arm/device-tree/booting.txt)
 */
#define UK_PLAT_XEN_SHM_ID_MAXLEN 16

/** Mapped memory attributes */
enum uk_plat_xen_shm_attr {
	/** Memory region is read-only */
	UK_PLAT_XEN_SHM_RO,
	/** Memory region is read+write */
	UK_PLAT_XEN_SHM_RW,
};

/**
 * Map a shared memory region into the virtual address space
 *
 * @param [in] id
 *   The identifier of the shared memory region, as defined in prop "xen,id"
 *   of the shared memory node, in the domain's device tree passed by Xen
 *   (or "xen,shm-id" in Xen's own device tree)
 * @param [in] attr
 *   Initial memory protection attributes to set on shared memory region
 * @param [out] vaddr
 *   If non-null, points to the shared memory virtual address when
 *   the call succeeds
 * @param [out] len
 *   If non-null, set to the shared memory region size (in bytes)
 *   when the call succeeds
 * @return
 *   0 on success
 *   -EEXIST if the region has already been mapped earlier
 *   -EFAULT if mapping in the page tables fails
 *   -EINVAL if id is NULL or attr is not valid
 *   -ENOENT if no region with that id is found
 *   -ENOMEM if there isn't enough space left in the reserved virtual memory
 *           to map the new region
 *   -EPERM  if shared memory has already been sealed
 */
int uk_plat_xen_shm_map(const char *id, enum uk_plat_xen_shm_attr attr,
			void **vaddr, __sz *len);

/**
 * Change virtual memory attributes of an already mapped
 * shared static shared memory region
 *
 * @param [in] id
 *   The identifier of the shared memory region, as defined in prop "xen,id"
 *   of the shared memory node, in the domain's device tree passed by Xen
 *   (or "xen,shm-id" in Xen's own device tree)
 * @param [in] attr
 *   New memory protection attributes to set on shared memory region
 * @return
 *   0 on success
 *   -EBADSLT if the region has not been mapped yet
 *   -EINVAL if id is NULL or attr is not valid
 *   -ENOENT  if no region with that id is found
 *   -EPERM   if shared memory has already been sealed
 */
int uk_plat_xen_shm_set_attr(const char *id, enum uk_plat_xen_shm_attr attr);

/**
 * Get a pointer to a static shared memory region
 *
 * @param [in] id
 *   The identifier of the shared memory region, as defined in prop "xen,id"
 *   of the shared memory node, in the domain's device tree passed by Xen
 *   (or "xen,shm-id" in Xen's own device tree)
 * @param [out] vaddr
 *   If non-null, points to the shared memory virtual address when
 *   the call succeeds
 * @param [out] len
 *   If non-null, set to the shared memory region size (in bytes)
 *   when the call succeeds
 * @return
 *   0 on success
 *   -EINVAL if id is NULL
 *   -ENOENT if no region with that id is found
 *   -EBADSLT if the region has not been mapped yet
 */
int uk_plat_xen_shm_get(const char *id, void **vaddr, __sz *len);

/**
 * Seal shared memory mapping. After memory has been sealed, no change
 * can be made to mapped regions: no new mapping can be established,
 * and memory attributes cannot be updated
 */
void uk_plat_xen_shm_seal(void);

#endif /* __UK_PLAT_XEN_ARM_SHM_H__ */
