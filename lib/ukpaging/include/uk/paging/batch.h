/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UK_PAGING_BATCH_H__
#define __UK_PAGING_BATCH_H__

#include <stdbool.h>

#include <uk/paging.h>

#if CONFIG_HAVE_SMP
#define UK_PAGING_BATCH_INLINE 32U

struct uk_paging_batch_frame {
	__paddr_t paddr;
	unsigned int level;
};

struct pg_batch_chunk;

#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
struct uk_paging_deferred_call {
	struct uk_paging_deferred_call *next;
	void (*release)(void *arg);
	void *arg;
};
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */

struct uk_paging_batch {
	struct uk_pagetable *pt;
	__paddr_t root;
	__vaddr_t start;
	__vaddr_t end;
	bool full_flush;
	unsigned int count;
	struct uk_paging_batch_frame frames[UK_PAGING_BATCH_INLINE];
	struct pg_batch_chunk *chunks;
#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
	struct uk_paging_deferred_call *calls;
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */
};

/* Bind and unbind with local IRQs masked. The caller keeps pt alive. */
void uk_paging_batch_begin(struct uk_paging_batch *batch,
			   struct uk_pagetable *pt);
void uk_paging_batch_end(struct uk_paging_batch *batch);

#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
/* Return the current CPU's outer batch for pt. Local IRQs must be masked. */
struct uk_paging_batch *uk_paging_batch_current(struct uk_pagetable *pt);

/**
 * Run a release after TLB invalidation, outside paging locks. The caller
 * serializes access to the batch and keeps call and arg alive until finish.
 * A call may only be queued once and release may free it. Queueing does not
 * allocate. Finish the batch even if a subsequent paging operation fails.
 */
void uk_paging_batch_defer(struct uk_paging_batch *batch,
			   struct uk_paging_deferred_call *call,
			   void (*release)(void *arg), void *arg);
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */

/* Complete after unbinding the batch and releasing the caller's locks. */
void uk_paging_batch_finish(struct uk_paging_batch *batch);
#endif /* CONFIG_HAVE_SMP */

#endif /* __UK_PAGING_BATCH_H__ */
