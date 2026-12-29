/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors. */
#ifndef __UKSCHED_THREAD_STATE_H__
#define __UKSCHED_THREAD_STATE_H__

#include <uk/thread.h>

#if CONFIG_HAVE_SMP
#include <uk/sched.h>

void _uk_sched_cancel_exit_wait(struct uk_thread *caller);

/* Local IRQs are disabled. The caller owns an unbound thread. */
static inline struct uk_sched *_uk_thread_lock_sched(struct uk_thread *t)
{
	struct uk_sched *s;

	for (;;) {
		s = __atomic_load_n(&t->sched, __ATOMIC_ACQUIRE);
		if (!s)
			return NULL;

		ukarch_spin_lock(&s->lock);
		if (s == __atomic_load_n(&t->sched, __ATOMIC_RELAXED))
			return s;
		ukarch_spin_unlock(&s->lock);
	}
}
#endif /* CONFIG_HAVE_SMP */

/* The caller holds its local IRQ guard and supplies its notification path. */
static inline void
_uk_thread_wake_transition(struct uk_thread *thread, bool interrupt,
			   void (*notify)(struct uk_thread *))
{
#if CONFIG_HAVE_SMP
	struct uk_sched *s = _uk_thread_lock_sched(thread);
	bool woken = false;

	if (thread->flags & (UK_THREADF_EXITED | UK_THREADF_KILL_PENDING))
		goto out;
#endif
	if (interrupt) {
		uk_store_n(&thread->interrupted, true);
		if (!uk_thread_is_blocked(thread) || !thread->interruptible)
			goto out;
	}
	if (!uk_thread_is_runnable(thread)) {
		uk_thread_set_runnable(thread);
#if CONFIG_HAVE_SMP
		if (s) {
			notify(thread);
			woken = true;
		}
#else
		if (thread->sched)
			notify(thread);
#endif
	}
	thread->wakeup_time = 0LL;
out:
#if CONFIG_HAVE_SMP
	if (s)
		ukarch_spin_unlock(&s->lock);
	if (woken)
		uk_sched_kick_cpu(s);
#else /* !CONFIG_HAVE_SMP */
	return;
#endif /* !CONFIG_HAVE_SMP */
}

#endif /* __UKSCHED_THREAD_STATE_H__ */
