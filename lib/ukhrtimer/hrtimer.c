/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/hrtimer.h>
#include <uk/print.h>
#include <uk/assert.h>
#include <errno.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>

struct uk_hrtimer_queue {
	uk_spinlock lock;
	struct uk_list_head head;
	__nsec earliest_expires;
	unsigned int nr_timer_entries;
};

/* Global structure to manage high resolution timers.
 * lock is used to serialize access to the critical section.
 * head is the location to which a high resolution timer is added.
 * earliest_expires caches the earliest expire values among timers.
 * nr_timer_entries contains the number of linked timers.
 */
static struct uk_hrtimer_queue g_uk_hrtimer_queue;

#define PR_DEBUG_TIMER_QUEUE(fmt, ...)				\
	uk_pr_debug("[%s] %d %ld " fmt "\n", __func__,		\
		    g_uk_hrtimer_queue.nr_timer_entries,	\
		    g_uk_hrtimer_queue.earliest_expires,	\
		    ##__VA_ARGS__)

/* Internal Functions
 * Enqueue a high resolution timer to the global timer queue.
 * Find the appropriate insertion point based on
 *  1. the number of started hrtimers and
 *  2. the earliest expire in the timer queue
 * Note high resolution timers are linked in the ascending order of expires
 * to the next direction.
 * Check if CNTV_CVAL_EL0 needs to be updated.
 */
static int enqueue_hrtimer(struct uk_hrtimer *hrtimer, __bool *need_to_update)
{
	struct uk_hrtimer *p;
	struct uk_list_head *node = NULL;
	struct uk_hrtimer_queue *q = &g_uk_hrtimer_queue;
	int ret = -EINVAL;

	UK_ASSERT(uk_lcpu_irqs_disabled());

	PR_DEBUG_TIMER_QUEUE("before");

	if (!q->nr_timer_entries || hrtimer->expires < q->earliest_expires) {
		node = &q->head;
		q->earliest_expires = hrtimer->expires;
		*need_to_update = true;
		ret = 0;
		ukplat_generic_timer_unmask_irq();
	} else {
		/* uk_list O(n) has been chosen against RB tree (O(log(n))
		 * for determinism. In most cases, enqueue_hrtimer() will be
		 * called with the furthest expires. And the number of entries
		 * in the linked list allows us to measure WCET.
		 */
		uk_list_for_each_entry_reverse(p, &q->head, node) {
			if (hrtimer->expires >= p->expires) {
				node = &p->node;
				ret = 0;
				break;
			}
		}
	}

	UK_ASSERT(node);

	if (ret == 0) {
		uk_list_add(&hrtimer->node, node);
		hrtimer->state = UK_HRTIMER_QUEUED;
		q->nr_timer_entries++;
	}

	PR_DEBUG_TIMER_QUEUE("after -> %d", ret);

	return ret;
}

/*
 * Dequeue a high resolution timer from the global timer queue.
 * Check if CNTV_CVAL_EL0 needs to be updated.
 */
static void dequeue_hrtimer(struct uk_hrtimer *hrtimer, __bool *need_to_update)
{
	struct uk_hrtimer *p;
	struct uk_hrtimer_queue *q = &g_uk_hrtimer_queue;

	UK_ASSERT(uk_lcpu_irqs_disabled());

	PR_DEBUG_TIMER_QUEUE("before");

	uk_list_del(&hrtimer->node);
	hrtimer->state = UK_HRTIMER_DEQUEUED;
	q->nr_timer_entries--;

	if (q->nr_timer_entries == 0) { /* Fast path */
		q->earliest_expires = __NSEC_MAX;
		*need_to_update = true;
		ukplat_generic_timer_mask_irq();
	} else if (hrtimer->expires == q->earliest_expires) {
		p = uk_list_first_entry(&q->head, struct uk_hrtimer, node);
		if (q->earliest_expires != p->expires) {
			q->earliest_expires = p->expires;
			*need_to_update = true;
		}
	}

	PR_DEBUG_TIMER_QUEUE("after");
}

/* External functions */
void uk_hrtimer_queue_init(void)
{
	uk_spin_init(&g_uk_hrtimer_queue.lock);
	UK_INIT_LIST_HEAD(&g_uk_hrtimer_queue.head);
	g_uk_hrtimer_queue.earliest_expires = __NSEC_MAX;
}

void uk_hrtimer_init(struct uk_hrtimer *hrtimer, hrtimer_func_t cb, void *priv)
{
	UK_INIT_LIST_HEAD(&hrtimer->node);
	hrtimer->state = UK_HRTIMER_DEQUEUED;
	hrtimer->callback = cb;
	hrtimer->priv = priv;
	hrtimer->expires = __NSEC_MAX;
}

int uk_hrtimer_start(struct uk_hrtimer *hrtimer, __nsec expires)
{
	int ret = -EINVAL;
	unsigned long flags;
	struct uk_hrtimer_queue *q  = &g_uk_hrtimer_queue;
	__bool need_to_update = false;

	uk_spin_lock_irqsave(&q->lock, flags);

	if (hrtimer->state == UK_HRTIMER_QUEUED) {
		uk_pr_debug("Can't start timer: already queued\n");
		goto end;
	}

	if (hrtimer->state == UK_HRTIMER_IN_CALLBACK) {
		uk_pr_debug("Can't start timer: servicing callback\n");
		ret = -EBUSY;
		goto end;
	}

	if (expires <= ukplat_monotonic_clock()) {
		uk_pr_debug("Can't start timer: already expired\n");
		goto end;
	}

	if (expires == __NSEC_MAX) {
		uk_pr_debug("Can't start timer: expires not set\n");
		goto end;
	}

	hrtimer->expires = expires;
	ret = enqueue_hrtimer(hrtimer, &need_to_update);
	if (!ret && need_to_update)
		ukplat_program_generic_timer(q->earliest_expires);

end:
	uk_spin_unlock_irqrestore(&q->lock, flags);

	return ret;
}

int uk_hrtimer_stop(struct uk_hrtimer *hrtimer)
{
	int ret = 0;
	unsigned long flags;
	struct uk_hrtimer_queue *q = &g_uk_hrtimer_queue;
	__bool need_to_update = false;

	uk_spin_lock_irqsave(&q->lock, flags);

	if (hrtimer->state == UK_HRTIMER_DEQUEUED) {
		uk_pr_debug("Can't stop timer: not queued\n");
		ret = -EINVAL;
		goto end;
	}

	if (hrtimer->state == UK_HRTIMER_IN_CALLBACK) {
		uk_pr_debug("Can't stop timer: servicing callback\n");
		ret = -EBUSY;
		goto end;
	}

	dequeue_hrtimer(hrtimer, &need_to_update);
	if (need_to_update)
		ukplat_program_generic_timer(q->earliest_expires);

end:
	uk_spin_unlock_irqrestore(&q->lock, flags);

	return ret;
}

int uk_hrtimer_reprogram(struct uk_hrtimer *hrtimer, __nsec expires)
{
	int ret = -EINVAL;
	unsigned long flags;
	struct uk_hrtimer_queue *q = &g_uk_hrtimer_queue;
	__bool need_to_update = false;

	uk_spin_lock_irqsave(&q->lock, flags);

	if (hrtimer->state != UK_HRTIMER_QUEUED) {
		uk_pr_debug("Can't reprogram timer: not queued\n");
		goto end;
	}

	if (expires <= ukplat_monotonic_clock()) {
		uk_pr_debug("Can't reprogram timer: already expired\n");
		goto end;
	}

	if (expires == __NSEC_MAX) {
		uk_pr_debug("Can't reprogram timer: expires not set\n");
		goto end;
	}

	dequeue_hrtimer(hrtimer, &need_to_update);
	if (need_to_update)
		ukplat_program_generic_timer(q->earliest_expires);

	hrtimer->expires = expires;
	need_to_update = false;

	ret = enqueue_hrtimer(hrtimer, &need_to_update);
	if (!ret && need_to_update)
		ukplat_program_generic_timer(q->earliest_expires);

end:
	uk_spin_unlock_irqrestore(&q->lock, flags);

	return ret;
}

void uk_hrtimer_run_functions(void)
{
	unsigned long flags;
	struct uk_hrtimer_queue *q = &g_uk_hrtimer_queue;
	struct uk_hrtimer *p, *tmp;
	__bool need_to_unmask_timer_irq = false;
	__nsec now;

	UK_LIST_HEAD(expired_timer_q);
	uk_spin_lock_irqsave(&q->lock, flags);

	now = ukplat_monotonic_clock();
	uk_list_for_each_entry_safe(p, tmp, &q->head, node) {
		if (p->expires > now)
			break;

		uk_list_del(&p->node);
		p->state = UK_HRTIMER_IN_CALLBACK;

		q->nr_timer_entries--;
		uk_list_add_tail(&p->node, &expired_timer_q);
	}

	if (q->nr_timer_entries == 0) {
		q->earliest_expires = __NSEC_MAX;
	} else {
		p = uk_list_first_entry(&q->head, struct uk_hrtimer, node);
		q->earliest_expires = p->expires;
		need_to_unmask_timer_irq = true;
	}

	/* ARM generic timer interrupt is level triggered, so it remains
	 * active as long as the firing condition is true.
	 * Reprogram the timer to the next point in time to clear it
	 */
	ukplat_program_generic_timer(q->earliest_expires);

	uk_spin_unlock_irqrestore(&q->lock, flags);

	uk_list_for_each_entry_safe(p, tmp, &expired_timer_q, node) {
		uk_spin_lock_irqsave(&q->lock, flags);
		uk_list_del(&p->node);
		p->state = UK_HRTIMER_DEQUEUED;
		uk_spin_unlock_irqrestore(&q->lock, flags);

		if (p->callback)
			p->callback(p->priv);
	}

	if (need_to_unmask_timer_irq)
		ukplat_generic_timer_unmask_irq();
}

__nsec uk_hrtimer_next_expiry(void)
{
	unsigned long flags;
	__nsec expires;

	uk_spin_lock_irqsave(&g_uk_hrtimer_queue.lock, flags);
	expires = g_uk_hrtimer_queue.earliest_expires;
	uk_spin_unlock_irqrestore(&g_uk_hrtimer_queue.lock, flags);

	return expires;
}

__bool uk_hrtimer_is_pending(void)
{
	unsigned long flags;
	__bool pending = false;

	uk_spin_lock_irqsave(&g_uk_hrtimer_queue.lock, flags);
	pending = g_uk_hrtimer_queue.nr_timer_entries > 0;
	uk_spin_unlock_irqrestore(&g_uk_hrtimer_queue.lock, flags);

	return pending;
}
