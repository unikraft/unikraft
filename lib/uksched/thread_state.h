/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors. */
#ifndef __UKSCHED_THREAD_STATE_H__
#define __UKSCHED_THREAD_STATE_H__

#include <uk/thread.h>

/* The caller holds its local IRQ guard and supplies its notification path. */
static inline void
_uk_thread_wake_transition(struct uk_thread *thread,
			   void (*notify)(struct uk_thread *))
{
	if (!uk_thread_is_runnable(thread)) {
		uk_thread_set_runnable(thread);
		if (thread->sched)
			notify(thread);
	}
	thread->wakeup_time = 0LL;
}

#endif /* __UKSCHED_THREAD_STATE_H__ */
