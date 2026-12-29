/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef TEST_DEADLINE_PROBE_H
#define TEST_DEADLINE_PROBE_H

#include <stdbool.h>
#include <uk/sched.h>

struct deadline_probe {
	struct uk_thread *thread;
	struct uk_thread *target;
	void (*release)(struct deadline_probe *probe);
	void *arg;
	__snsec observed;
	bool returned;
	bool done;
};

static inline __noreturn void deadline_probe_run(void *arg)
{
	struct deadline_probe *probe = arg;

	while (uk_thread_is_runnable(probe->target) &&
	       !__atomic_load_n(&probe->returned, __ATOMIC_ACQUIRE))
		uk_sched_yield();
	if (!__atomic_load_n(&probe->returned, __ATOMIC_ACQUIRE)) {
		probe->observed = probe->target->wakeup_time;
		probe->release(probe);
	}
	__atomic_store_n(&probe->done, true, __ATOMIC_RELEASE);
	/* deadline_probe_end() terminates this thread. */
	for (;;) {
		uk_thread_block(uk_thread_current());
		uk_sched_yield();
	}
}

static inline bool
deadline_probe_start(struct deadline_probe *probe,
		     void (*release)(struct deadline_probe *), void *arg)
{
	*probe = (struct deadline_probe){
		.target = uk_thread_current(),
		.release = release,
		.arg = arg,
	};
	probe->thread = uk_sched_thread_create(uk_sched_current(),
					       deadline_probe_run, probe,
					       "deadline-probe");
	return !!probe->thread;
}

static inline void deadline_probe_end(struct deadline_probe *probe)
{
	__atomic_store_n(&probe->returned, true, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&probe->done, __ATOMIC_ACQUIRE))
		uk_sched_yield();
	/*
	 * An exited thread keeps its stack until the CPU is idle, which would
	 * change the address space that later tests expect.
	 */
	uk_sched_thread_terminate(probe->thread);
}

#endif /* TEST_DEADLINE_PROBE_H */
