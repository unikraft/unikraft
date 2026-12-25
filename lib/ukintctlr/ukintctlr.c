/* SPDX-License-Identifier: ISC */
/*
 * Authors: Dan Williams
 *          Martin Lucina
 *          Ricardo Koller
 *          Costin Lupu <costin.lupu@cs.pub.ro>
 *
 * Copyright (c) 2015-2017 IBM
 * Copyright (c) 2016-2017 Docker, Inc.
 * Copyright (c) 2018, NEC Europe Ltd., NEC Corporation
 *
 * Permission to use, copy, modify, and/or distribute this software
 * for any purpose with or without fee is hereby granted, provided
 * that the above copyright notice and this permission notice appear
 * in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT,
 * NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */
/* Taken from solo5 intr.c */

#include <stdbool.h>
#include <stdlib.h>
#include <uk/alloc.h>
#include <uk/atomic.h>
#include <uk/bitops/bitmap.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/intctlr.h>
#include <uk/intctlr/limits.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/trace.h>
#include <uk/print.h>
#include <uk/plat/spinlock.h>
#include <errno.h>
#include <uk/bitops.h>

#if !defined(UK_INTCTLR_MAX_IRQ) ||					\
	!defined(UK_INTCTLR_ALLOCABLE_IRQ_COUNT) ||			\
	!defined(UK_INTCTLR_FIRST_ALLOCABLE_IRQ) ||			\
	!defined(UK_INTCTLR_LAST_ALLOCABLE_IRQ)
#error "Incomplete definition of uk_intctlr driver limits"
#endif

#define MAX_IRQ				UK_INTCTLR_MAX_IRQ
#define MAX_HANDLERS_PER_IRQ		CONFIG_LIBUKINTCTLR_MAX_HANDLERS_PER_IRQ

#define ALLOCABLE_IRQ_COUNT		UK_INTCTLR_ALLOCABLE_IRQ_COUNT
#define FIRST_ALLOCABLE_IRQ		UK_INTCTLR_FIRST_ALLOCABLE_IRQ
#define LAST_ALLOCABLE_IRQ		UK_INTCTLR_LAST_ALLOCABLE_IRQ

struct uk_intctlr_desc *uk_intctlr;

UK_TRACEPOINT(trace_uk_intctlr_unhandled_irq, "Unhandled irq=%lu\n",
	      unsigned long);

static unsigned long irqs_allocated[UK_BITS_TO_LONGS(ALLOCABLE_IRQ_COUNT)];
static __spinlock irqs_alloc_lock = UKARCH_SPINLOCK_INITIALIZER();

/* IRQ handlers declarations */
struct irq_handler {
	uk_intctlr_irq_handler_func_t func;
	void *arg;
};

static struct irq_handler irq_handlers[MAX_IRQ][MAX_HANDLERS_PER_IRQ];

static inline struct irq_handler *allocate_handler(unsigned long irq)
{
	UK_ASSERT(irq <= MAX_IRQ);

	for (int i = 0; i < MAX_HANDLERS_PER_IRQ; i++)
		if (irq_handlers[irq][i].func == NULL)
			return &irq_handlers[irq][i];
	return NULL;
}

int uk_intctlr_irq_register(unsigned int irq,
			    uk_intctlr_irq_handler_func_t func, void *arg)
{
	struct irq_handler *h;
	unsigned long flags;

	UK_ASSERT(func);
	UK_ASSERT(irq <= MAX_IRQ);

	flags = uk_lcpu_save_irqf();
	h = allocate_handler(irq);
	if (!h) {
		uk_lcpu_restore_irqf(flags);
		return -ENOMEM;
	}

	h->func = func;
	h->arg = arg;

	uk_lcpu_restore_irqf(flags);

	uk_intctlr->ops->unmask_irq(irq);

	return 0;
}

static int irq_unregister(unsigned int irq, uk_intctlr_irq_handler_func_t func,
			  bool match_arg, void *arg)
{
	struct irq_handler *handlers;
	unsigned long flags;
	unsigned int read, keep = 0;
	bool removed = false;

	if (!func || irq >= ARRAY_SIZE(irq_handlers))
		return -EINVAL;

	flags = uk_lcpu_save_irqf();
	handlers = irq_handlers[irq];
	for (read = 0; read < MAX_HANDLERS_PER_IRQ && handlers[read].func;
	     read++) {
		if (handlers[read].func == func &&
		    (!match_arg || handlers[read].arg == arg)) {
			removed = true;
			continue;
		}
		handlers[keep++] = handlers[read];
	}
	while (keep < read)
		handlers[keep++] = (struct irq_handler){ 0 };
	uk_lcpu_restore_irqf(flags);

	return removed ? 0 : -ENOENT;
}

int uk_intctlr_irq_unregister(unsigned int irq,
			      uk_intctlr_irq_handler_func_t func)
{
	int rc = irq_unregister(irq, func, false, NULL);

	if (unlikely(rc == -ENOENT))
		uk_pr_crit("Invalid irq handler %p for irq %u ", func, irq);
	return rc;
}

int uk_intctlr_irq_unregister_arg(unsigned int irq,
				  uk_intctlr_irq_handler_func_t func,
				  void *arg)
{
	return irq_unregister(irq, func, true, arg);
}

/*
 * TODO: This is a temporary solution used to identify non TSC clock
 * interrupts in order to stop waiting for interrupts with deadline.
 */
extern unsigned long sched_have_pending_events;

void uk_intctlr_irq_handle(struct uk_lcpu_except_irq_ctx *ctx)
{
	struct irq_handler *h;
	__u32 irq;
	int i;

	irq = uk_lcpu_except_irq_ctx_get_irq(ctx);
	UK_ASSERT(irq <= MAX_IRQ);

	for (i = 0; i < MAX_HANDLERS_PER_IRQ; i++) {
		if (irq_handlers[irq][i].func == NULL)
			break;
		h = &irq_handlers[irq][i];
		if (irq != ukplat_time_get_irq())
			/* ukplat_time_get_irq() gives the IRQ reserved for a timer,
			 * responsible to wake up cpu from halt, so it can check if
			 * it has something to do. Effectively it is OS ticks.
			 *
			 * If interrupt comes not from the timer, the
			 * chances are some work have just
			 * arrived. Let's kick the scheduler out of
			 * the halting loop, and let it take care of
			 * that work.
			 */
			uk_or_relax(&sched_have_pending_events, 1);

		if (h->func(h->arg) == 1)
			return;
	}
	/*
	 * Acknowledge interrupts even in the case when there was no handler for
	 * it. We do this to (1) compensate potential spurious interrupts of
	 * devices, and (2) to minimize impact on drivers that share one
	 * interrupt line that would then stay disabled.
	 */
	trace_uk_intctlr_unhandled_irq(irq);
}

void uk_intctlr_irq_mask(unsigned int irq)
{
	UK_ASSERT(uk_intctlr && uk_intctlr->ops);

	return uk_intctlr->ops->mask_irq(irq);
}

void uk_intctlr_irq_unmask(unsigned int irq)
{
	UK_ASSERT(uk_intctlr && uk_intctlr->ops);

	return uk_intctlr->ops->unmask_irq(irq);
}

int uk_intctlr_irq_configure(struct uk_intctlr_irq *irq)
{
	UK_ASSERT(uk_intctlr && uk_intctlr->ops);
	UK_ASSERT(irq);

	return uk_intctlr->ops->configure_irq(irq);
}

int uk_intctlr_irq_fdt_xlat(const void *fdt, int nodeoffset, __u32 index,
			    struct uk_intctlr_irq *irq)
{
	UK_ASSERT(uk_intctlr && uk_intctlr->ops);
	UK_ASSERT(fdt);
	UK_ASSERT(irq);

	/* We're using an assertion here instead of returning -ENOTSUP
	 * because the implementation returns libfdt error codes.
	 */
	UK_ASSERT(uk_intctlr->ops->fdt_xlat);

	return uk_intctlr->ops->fdt_xlat(fdt, nodeoffset, index, irq);
}

int uk_intctlr_irq_alloc(unsigned int *irqs, __sz count)
{
	unsigned long start, idx;
	unsigned long flags;

	UK_ASSERT(irqs);
	if (!count || count > ALLOCABLE_IRQ_COUNT)
		return -EINVAL;

	ukplat_spin_lock_irqsave(&irqs_alloc_lock, flags);
	start = uk_bitmap_find_next_zero_area(irqs_allocated,
					      ALLOCABLE_IRQ_COUNT, 0,
					      count, 0);
	if (start > ALLOCABLE_IRQ_COUNT - count) {
		ukplat_spin_unlock_irqrestore(&irqs_alloc_lock, flags);
		return -ENOSPC;
	}

	uk_bitmap_set(irqs_allocated, start, count);
	ukplat_spin_unlock_irqrestore(&irqs_alloc_lock, flags);
	for (idx = start; idx < (start + count); idx++) {
		*irqs = idx + FIRST_ALLOCABLE_IRQ;
		irqs++;
	}

	return 0;
}

int uk_intctlr_irq_free(unsigned int *irqs, __sz count)
{
	int rc = 0;
	unsigned long flags;

	UK_ASSERT(irqs);

	ukplat_spin_lock_irqsave(&irqs_alloc_lock, flags);
	for (__sz i = 0; i < count; i++) {
		UK_ASSERT(irqs[i] >= FIRST_ALLOCABLE_IRQ &&
			  irqs[i] <= LAST_ALLOCABLE_IRQ);

		rc = uk_test_and_clear_bit(irqs[i] - FIRST_ALLOCABLE_IRQ,
					   irqs_allocated);
		UK_ASSERT(rc);
	}
	ukplat_spin_unlock_irqrestore(&irqs_alloc_lock, flags);

	return !rc;
}

int uk_intctlr_init(struct uk_alloc *a __unused)
{
	UK_ASSERT(uk_intctlr);
	UK_ASSERT(uk_lcpu_irqs_disabled());

	/* Nothing for now */
	return 0;
}

int uk_intctlr_register(struct uk_intctlr_desc *intctlr)
{
	UK_ASSERT(intctlr);

	uk_intctlr = intctlr;

	return 0;
}

int __weak uk_intctlr_plat_probe(void *arg __unused)
{
	return 0;
}
