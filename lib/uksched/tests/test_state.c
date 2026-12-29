/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>

#include <uk/arch/time.h>
#include <uk/plat/time.h>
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

#define INTR_TIMEOUT	ukarch_time_msec_to_nsec(10)

struct intr_probe {
	struct uk_waitq queue;
	__nsec timeout;		/* Timeout of the first wait */
	bool pending;		/* Interrupt before the first wait */
	bool plain;		/* First wait is not interruptible */
	unsigned int waits;	/* Number of completed waits */
	int timedout;
	bool interrupted;
};

static void intr_probe_nolock(int lock __unused)
{
}

static __noreturn void intr_probe_thread(void *arg)
{
	struct uk_thread *self = uk_thread_current();
	struct intr_probe *probe = arg;
	__nsec deadline = 0;

	if (probe->pending)
		uk_thread_interrupt(self);
	if (probe->timeout)
		deadline = ukplat_monotonic_clock() + probe->timeout;

	if (probe->plain)
		probe->timedout = uk_waitq_wait_deadline_locked(
			&probe->queue, deadline, intr_probe_nolock,
			intr_probe_nolock, 0);
	else
		probe->timedout = uk_waitq_wait_deadline_interruptible_locked(
			&probe->queue, deadline, intr_probe_nolock,
			intr_probe_nolock, 0);
	probe->interrupted = uk_thread_is_interrupted(self);
	uk_thread_clear_interrupted(self);
	probe->waits++;

	/* The second wait is never interruptible */
	uk_waitq_wait_locked(&probe->queue, intr_probe_nolock,
			     intr_probe_nolock, 0);
	probe->waits++;
	uk_sched_thread_exit();
}

static struct uk_thread *intr_probe_start(struct intr_probe *probe)
{
	struct uk_thread *thread;

	uk_waitq_init(&probe->queue);
	thread = uk_sched_thread_create(uk_sched_current(), intr_probe_thread,
					probe, "intr-probe");
	if (thread)
		uk_sched_yield();
	return thread;
}

/* Interrupt the plain second wait, then end it with a wakeup */
static void intr_probe_finish(struct intr_probe *probe,
			      struct uk_thread *thread,
			      unsigned int *interrupted, unsigned int *woken)
{
	uk_thread_interrupt(thread);
	uk_sched_yield();
	*interrupted = probe->waits;
	uk_waitq_wake_up(&probe->queue);
	uk_sched_yield();
	*woken = probe->waits;
}

UK_TESTCASE(uksched_state, interrupt_ends_wait)
{
	static struct intr_probe probe;
	struct uk_thread *thread = intr_probe_start(&probe);
	unsigned int interrupted, woken;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 0);

	uk_thread_interrupt(thread);
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 1);
	UK_TEST_EXPECT_ZERO(probe.timedout);
	UK_TEST_EXPECT(probe.interrupted);

	intr_probe_finish(&probe, thread, &interrupted, &woken);
	UK_TEST_EXPECT_SNUM_EQ(interrupted, 1);
	UK_TEST_EXPECT_SNUM_EQ(woken, 2);
}

UK_TESTCASE(uksched_state, interrupt_before_wait)
{
	static struct intr_probe probe = { .pending = true };
	struct uk_thread *thread = intr_probe_start(&probe);
	unsigned int interrupted, woken;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 1);
	UK_TEST_EXPECT(probe.interrupted);

	intr_probe_finish(&probe, thread, &interrupted, &woken);
	UK_TEST_EXPECT_SNUM_EQ(interrupted, 1);
	UK_TEST_EXPECT_SNUM_EQ(woken, 2);
}

UK_TESTCASE(uksched_state, interrupt_keeps_plain_wait)
{
	static struct intr_probe probe = { .plain = true };
	struct uk_thread *thread = intr_probe_start(&probe);
	unsigned int interrupted, woken;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	uk_thread_interrupt(thread);
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 0);

	uk_waitq_wake_up(&probe.queue);
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 1);
	UK_TEST_EXPECT(probe.interrupted);

	intr_probe_finish(&probe, thread, &interrupted, &woken);
	UK_TEST_EXPECT_SNUM_EQ(interrupted, 1);
	UK_TEST_EXPECT_SNUM_EQ(woken, 2);
}

UK_TESTCASE(uksched_state, interruptible_wait_wakeup)
{
	static struct intr_probe probe;
	struct uk_thread *thread = intr_probe_start(&probe);
	unsigned int interrupted, woken;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	uk_waitq_wake_up(&probe.queue);
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 1);
	UK_TEST_EXPECT(!probe.interrupted);

	intr_probe_finish(&probe, thread, &interrupted, &woken);
	UK_TEST_EXPECT_SNUM_EQ(interrupted, 1);
	UK_TEST_EXPECT_SNUM_EQ(woken, 2);
}

UK_TESTCASE(uksched_state, interruptible_wait_timeout)
{
	static struct intr_probe probe = { .timeout = INTR_TIMEOUT };
	struct uk_thread *thread = intr_probe_start(&probe);
	unsigned int interrupted, woken;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	uk_sched_thread_sleep(3 * INTR_TIMEOUT);
	UK_TEST_EXPECT_SNUM_EQ(probe.waits, 1);
	UK_TEST_EXPECT_NOT_ZERO(probe.timedout);
	UK_TEST_EXPECT(!probe.interrupted);

	/* The timeout must also have ended the interruptible state */
	intr_probe_finish(&probe, thread, &interrupted, &woken);
	UK_TEST_EXPECT_SNUM_EQ(interrupted, 1);
	UK_TEST_EXPECT_SNUM_EQ(woken, 2);
}

uk_testsuite_register(uksched_state, NULL);
