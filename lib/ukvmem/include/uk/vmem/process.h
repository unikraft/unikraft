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

#if CONFIG_LIBUKVMEM_ANON_COW
/**
 * Clone the supported anonymous VMAs of a process VAS. Hold a reference to
 * src and call with interrupts enabled. The result is unpublished and owns
 * one reference. On error, *out is NULL and src remains usable as before.
 *
 * A device that still writes to a private source page would reach only one of
 * the two copies. The function therefore waits until all transfers announced
 * with uk_vas_transfer_begin() have ended and delays new ones until it
 * returns. Do not call it from within such a transfer.
 */
int uk_vas_clone_process(struct uk_vas *src, struct uk_vas **out);
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

#ifdef __cplusplus
}
#endif
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

#endif /* __UK_VMEM_PROCESS_H__ */
