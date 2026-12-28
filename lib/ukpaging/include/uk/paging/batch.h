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

struct uk_paging_batch {
	struct uk_pagetable *pt;
	__paddr_t root;
	__vaddr_t start;
	__vaddr_t end;
	bool full_flush;
	unsigned int count;
	struct uk_paging_batch_frame frames[UK_PAGING_BATCH_INLINE];
	struct pg_batch_chunk *chunks;
};

/* Bind and unbind with local IRQs masked. The caller keeps pt alive. */
void uk_paging_batch_begin(struct uk_paging_batch *batch,
			   struct uk_pagetable *pt);
void uk_paging_batch_end(struct uk_paging_batch *batch);

/* Complete after unbinding the batch and releasing the caller's locks. */
void uk_paging_batch_finish(struct uk_paging_batch *batch);
#endif /* CONFIG_HAVE_SMP */

#endif /* __UK_PAGING_BATCH_H__ */
