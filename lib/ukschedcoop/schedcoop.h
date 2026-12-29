/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#ifndef __UK_SCHEDCOOP_SCHEDCOOP_H__
#define __UK_SCHEDCOOP_SCHEDCOOP_H__

#include <uk/schedcoop.h>

#if CONFIG_HAVE_SMP
#define SCHEDCOOP_THREADF_IN_RUNQ	(0x100U)
#define SCHEDCOOP_THREADF_IN_SLEEPQ	(0x200U)
#endif

struct schedcoop {
	struct uk_sched sched;
#if CONFIG_HAVE_SMP
	struct uk_thread *curr_thread;
#endif
	struct uk_thread_list run_queue;
	struct uk_thread_list sleep_queue;

	struct uk_thread idle;
	__nsec idle_return_time;
#if CONFIG_LIBUKSCHEDCOOP_HALT_POLL
	__nsec poll_time;	/* used only by the idle thread */
#endif /* CONFIG_LIBUKSCHEDCOOP_HALT_POLL */
	__nsec ts_prev_switch;
};

static inline struct schedcoop *uksched2schedcoop(struct uk_sched *s)
{
	UK_ASSERT(s);

	return __containerof(s, struct schedcoop, sched);
}

static inline
void schedcoop_runq_add(struct schedcoop *c, struct uk_thread *t)
{
#if CONFIG_HAVE_SMP
	if (t->flags & SCHEDCOOP_THREADF_IN_RUNQ)
		return;
	UK_ASSERT(!(t->flags & SCHEDCOOP_THREADF_IN_SLEEPQ));
	t->flags |= SCHEDCOOP_THREADF_IN_RUNQ;
#endif
	UK_TAILQ_INSERT_TAIL(&c->run_queue, t, queue);
}

static inline
void schedcoop_runq_remove(struct schedcoop *c, struct uk_thread *t)
{
#if CONFIG_HAVE_SMP
	if (!(t->flags & SCHEDCOOP_THREADF_IN_RUNQ))
		return;
	t->flags &= ~SCHEDCOOP_THREADF_IN_RUNQ;
#endif
	UK_TAILQ_REMOVE(&c->run_queue, t, queue);
}

static inline
void schedcoop_sleepq_add(struct schedcoop *c, struct uk_thread *t)
{
#if CONFIG_HAVE_SMP
	if (t->flags & SCHEDCOOP_THREADF_IN_SLEEPQ)
		return;
	UK_ASSERT(!(t->flags & SCHEDCOOP_THREADF_IN_RUNQ));
	t->flags |= SCHEDCOOP_THREADF_IN_SLEEPQ;
#endif
	UK_TAILQ_INSERT_TAIL(&c->sleep_queue, t, queue);
}

static inline
void schedcoop_sleepq_remove(struct schedcoop *c, struct uk_thread *t)
{
#if CONFIG_HAVE_SMP
	if (!(t->flags & SCHEDCOOP_THREADF_IN_SLEEPQ))
		return;
	t->flags &= ~SCHEDCOOP_THREADF_IN_SLEEPQ;
#endif
	UK_TAILQ_REMOVE(&c->sleep_queue, t, queue);
}

/* Caller holds the scheduler lock on SMP and has local IRQs disabled. */
static inline void schedcoop_wake(struct schedcoop *c, struct uk_thread *t)
{
#if CONFIG_HAVE_SMP
	schedcoop_sleepq_remove(c, t);
	if (t != c->curr_thread && t != &c->idle && uk_thread_is_runnable(t))
		schedcoop_runq_add(c, t);
#else /* !CONFIG_HAVE_SMP */
	if (t->wakeup_time > 0)
		schedcoop_sleepq_remove(c, t);
	if (uk_thread_is_queueable(t) && uk_thread_is_runnable(t)) {
		schedcoop_runq_add(c, t);
		uk_thread_clear_queueable(t);
	}
#endif /* !CONFIG_HAVE_SMP */
}

void schedcoop_thread_woken_isr(struct uk_sched *s, struct uk_thread *t);

#endif /* __UK_SCHEDCOOP_SCHEDCOOP_H__ */
