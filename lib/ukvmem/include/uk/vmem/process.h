/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UK_VMEM_PROCESS_H__
#define __UK_VMEM_PROCESS_H__

#include <uk/vmem.h>

#if CONFIG_LIBUKVMEM_THREAD_VAS
#define UK_VAS_PROCESS_BASE UK_VAS_KERNEL_END
#define UK_VAS_PROCESS_END \
	(UK_VAS_PROCESS_BASE * (UK_PAL_PT_Lx_PTES(UK_PAL_PT_LEVELS - 1) / 2))

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Create an unpublished process VAS with one caller reference. Its kernel
 * branch is shared and the remaining lower canonical half is initially empty.
 * The resident allocator must provide non-faulting allocation and free,
 * including for pages, and outlive the VAS. Call with interrupts enabled.
 * Drop the returned reference with uk_vas_put(). On failure, *out is NULL.
 */
int uk_vas_create_process(struct uk_alloc *resident, struct uk_vas **out);

#ifdef __cplusplus
}
#endif
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

#endif /* __UK_VMEM_PROCESS_H__ */
