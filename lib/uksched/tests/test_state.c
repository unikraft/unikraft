/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>

#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/wait.h>
#include <uk/test.h>

UK_TESTCASE(uksched_state, blocked_flags)
{
	struct uk_thread thread = { .flags = UK_THREADF_AUXSP };
	int blocked;

	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_NOT_ZERO(blocked);

	thread.flags |= UK_THREADF_RUNNABLE;
	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_ZERO(blocked);

	thread.flags = UK_THREADF_EXITED;
	blocked = uk_thread_is_blocked(&thread);
	UK_TEST_EXPECT_ZERO(blocked);
}

struct wait_probe {
	struct uk_waitq queue;
	bool conditional;
	bool sleeping;
	bool wake;
	bool done;
	bool linked_on_relock;
};

static void observe_relock(struct wait_probe *probe)
{
	probe->linked_on_relock = uk_thread_in_waitq(uk_thread_current());
}

static void observe_unlock(struct wait_probe *probe)
{
	probe->sleeping = true;
}

static __noreturn void wait_probe_thread(void *arg)
{
	struct wait_probe *probe = arg;

	if (probe->conditional)
		uk_waitq_wait_event_locked(&probe->queue, probe->wake,
					   observe_relock, observe_unlock,
					   probe);
	else
		uk_waitq_wait_locked(&probe->queue, observe_relock,
				     observe_unlock, probe);
	probe->done = true;
	uk_sched_thread_exit();
}

static int check_wait_relock(struct wait_probe *probe)
{
	struct uk_thread *thread;

	uk_waitq_init(&probe->queue);
	thread = uk_sched_thread_create(uk_sched_current(), wait_probe_thread,
					probe, "waitq-probe");
	if (!thread)
		return -ENOMEM;

	uk_sched_yield();
	if (!probe->sleeping)
		return -EIO;

	probe->wake = true;
	uk_waitq_wake_up(&probe->queue);
	uk_sched_yield();
	if (!probe->done)
		return -EIO;

	return probe->linked_on_relock ? -EBUSY : 0;
}

UK_TESTCASE(uksched_state, detach_before_relock_once)
{
	static struct wait_probe probe;
	int rc = check_wait_relock(&probe);

	UK_TEST_EXPECT_ZERO(rc);
}

UK_TESTCASE(uksched_state, detach_before_relock_condition)
{
	static struct wait_probe probe = { .conditional = true };
	int rc = check_wait_relock(&probe);

	UK_TEST_EXPECT_ZERO(rc);
}

uk_testsuite_register(uksched_state, NULL);
