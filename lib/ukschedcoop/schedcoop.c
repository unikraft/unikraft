/* SPDX-License-Identifier: MIT */
/*
 * Authors: Grzegorz Milos
 *          Robert Kaiser
 *          Costin Lupu <costin.lupu@cs.pub.ro>
 *
 * Copyright (c) 2005, Intel Research Cambridge
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
/*
 * The scheduler is non-preemptive (cooperative), and schedules according
 * to Round Robin algorithm.
 */
#include <uk/arch/time.h>
#include <uk/plat/config.h>
#include <uk/lcpu.h>
#include <uk/plat/memory.h>
#include <uk/plat/time.h>
#include <uk/sched_impl.h>
#include <uk/schedcoop.h>
#include <uk/essentials.h>
#include "schedcoop.h"

#if CONFIG_LIBUKSCHEDCOOP_TEST
#include <uk/test.h>
#endif

static void schedcoop_schedule(struct uk_sched *s)
{
	struct schedcoop *c = uksched2schedcoop(s);
	struct uk_thread *prev, *next, *thread, *tmp;
	__snsec now, min_wakeup_time;
	unsigned long flags;

	if (unlikely(uk_lcpu_irqs_disabled()))
		UK_CRASH("Must not call %s with IRQs disabled\n", __func__);

	now = ukplat_monotonic_clock();
	prev = uk_thread_current();
	uk_sched_lock_irqsave(s, flags);
#if CONFIG_HAVE_SMP
	UK_ASSERT(c->curr_thread == prev);
#endif

#if 0 //TODO
	if (in_callback)
		UK_CRASH("Must not call %s from a callback\n", __func__);
#endif

	/* Update execution time of current thread */
	/* WARNING: We assume here that scheduler `s` is only responsible for
	 *          the current logical CPU. Otherwise, we would have to store
	 *          the time of the last context switch per logical core.
	 */
	prev->exec_time += now - c->ts_prev_switch;
	c->ts_prev_switch = now;

	/* Examine all sleeping threads.
	 * Wake up expired ones and find the time when the next timeout expires.
	 */
	min_wakeup_time = 0;
	UK_TAILQ_FOREACH_SAFE(thread, &c->sleep_queue,
			      queue, tmp) {
		if (likely(thread->wakeup_time)) {
			if (thread->wakeup_time <= now) {
#if CONFIG_HAVE_SMP
				uk_thread_set_runnable(thread);
				schedcoop_wake(c, thread);
				thread->wakeup_time = 0LL;
#else
				uk_thread_wake(thread);
#endif
			} else if (!min_wakeup_time ||
				   thread->wakeup_time < min_wakeup_time) {
				min_wakeup_time = thread->wakeup_time;
			}
		}
	}

	next = UK_TAILQ_FIRST(&c->run_queue);
	if (next) {
		UK_ASSERT(next != prev);
		UK_ASSERT(uk_thread_is_runnable(next));
		UK_ASSERT(!uk_thread_is_exited(next));
		schedcoop_runq_remove(c, next);

		/* Put previous thread on the end of the list */
		if ((prev != &c->idle)
		    && uk_thread_is_runnable(prev)
		    && !uk_thread_is_exited(prev))
			schedcoop_runq_add(c, prev);
	} else if (uk_thread_is_runnable(prev) &&
#if CONFIG_HAVE_SMP
		   prev != &c->idle &&
#endif
		   !uk_thread_is_exited(prev)) {
		next = prev;
	} else {
		/*
		 * Schedule idle thread that will halt the CPU
		 * We select the idle thread only if we do not have anything
		 * else to execute
		 */
		c->idle_return_time = min_wakeup_time;
		next = &c->idle;
		uk_sched_stats_idle_count_incr(s);
	}

#if CONFIG_HAVE_SMP
	c->curr_thread = next;
#else /* !CONFIG_HAVE_SMP */
	if (next != prev) {
		/*
		 * Queueable is used to cover the case when during a
		 * context switch, the thread that is about to be
		 * evacuated is interrupted and woken up.
		 */
		uk_thread_set_queueable(prev);
		uk_thread_clear_queueable(next);
	}
#endif /* !CONFIG_HAVE_SMP */

	uk_sched_stats_sched_count_incr(s);

	uk_sched_unlock_irqrestore(s, flags);

	/* Interrupting the switch is equivalent to having the next thread
	 * interrupted at the return instruction. And therefore at safe point.
	 */
	if (prev != next) {
		if (next != &c->idle)
			uk_sched_stats_next_count_incr(s);
		uk_sched_thread_switch(next);
	}
}

static void schedcoop_yield(struct uk_sched *s)
{
	uk_sched_stats_yield_count_incr(s);
	schedcoop_schedule(s);
}

static int schedcoop_thread_add(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);

	UK_ASSERT(t);
	UK_ASSERT(!uk_thread_is_exited(t));

	/* Add to run queue if runnable */
	if (uk_thread_is_runnable(t))
		schedcoop_runq_add(c, t);

	return 0;
}

static void schedcoop_thread_remove(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);

#if CONFIG_HAVE_SMP
	schedcoop_runq_remove(c, t);
	schedcoop_sleepq_remove(c, t);
#else /* !CONFIG_HAVE_SMP */
	struct uk_thread *sleeper;

	if (uk_thread_is_runnable(t)) {
		if (t != uk_thread_current())
			schedcoop_runq_remove(c, t);
		return;
	}

	/* A deadline can change while the thread stays blocked. */
	UK_TAILQ_FOREACH(sleeper, &c->sleep_queue, queue) {
		if (sleeper == t) {
			UK_TAILQ_REMOVE(&c->sleep_queue, t, queue);
			return;
		}
	}
#endif /* !CONFIG_HAVE_SMP */
}

static void schedcoop_thread_blocked(struct uk_sched *s, struct uk_thread *t)
{
	struct schedcoop *c = uksched2schedcoop(s);

	UK_ASSERT(uk_lcpu_irqs_disabled());

#if CONFIG_HAVE_SMP
	schedcoop_runq_remove(c, t);
	if (t->wakeup_time > 0)
		schedcoop_sleepq_add(c, t);
	else
		schedcoop_sleepq_remove(c, t);
#else /* !CONFIG_HAVE_SMP */
	if (t != uk_thread_current())
		schedcoop_runq_remove(c, t);
	if (t->wakeup_time > 0)
		schedcoop_sleepq_add(c, t);
#endif /* !CONFIG_HAVE_SMP */
}

#if CONFIG_HAVE_SMP
static bool schedcoop_has_exited_threads(struct uk_sched *s)
{
	unsigned long flags;
	bool pending;

	uk_sched_lock_irqsave(s, flags);
	pending = !UK_TAILQ_EMPTY(&s->exited_threads);
	uk_sched_unlock_irqrestore(s, flags);
	return pending;
}

static __noreturn void schedcoop_reaper_fn(void *arg)
{
	struct uk_sched *s = arg;

	for (;;) {
		uk_waitq_wait_event(&s->exit_waitq,
				    schedcoop_has_exited_threads(s));
		uk_sched_thread_gc(s);
	}
}
#endif /* CONFIG_HAVE_SMP */

#if CONFIG_LIBUKSCHEDCOOP_HALT_POLL
#define HALT_POLL_START	ukarch_time_usec_to_nsec((__nsec)50)
#define HALT_POLL_MAX	ukarch_time_usec_to_nsec((__nsec)200)

static unsigned int schedcoop_idle_state(struct schedcoop *c)
{
	return c->poll_time ? UK_SCHED_IDLE_POLLING : UK_SCHED_IDLE_HALTED;
}

/* Wait for a new thread before the CPU halts. Return false if the CPU has to
 * halt. This must be called with interrupts disabled.
 */
static bool schedcoop_poll(struct schedcoop *c, __nsec now, __nsec wake_up_time)
{
	unsigned int *idle_state = &c->sched.idle_state;
	unsigned int state = UK_SCHED_IDLE_POLLING;
	__nsec until = now + c->poll_time;

	if (!c->poll_time)
		return false;
	if (wake_up_time)
		until = MIN(until, wake_up_time);

	/* Interrupt handlers can wake up threads, too */
	uk_lcpu_enable_irq();
	while (__atomic_load_n(idle_state, __ATOMIC_ACQUIRE) == state &&
	       ukplat_monotonic_clock() < until)
		uk_arch_spinwait();
	uk_lcpu_disable_irq();

	/* The next wakeup sends an interrupt, which ends the halt */
	return !__atomic_compare_exchange_n(idle_state, &state,
					    UK_SCHED_IDLE_HALTED, false,
					    __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE);
}

/* Adapt the time for polling to how long the CPU was idle. It grows while the
 * CPU gets a new thread within the maximum time and shrinks otherwise.
 */
static void schedcoop_poll_adapt(struct schedcoop *c, __nsec idle_since)
{
	__nsec idle = ukplat_monotonic_clock() - idle_since;

	if (idle > HALT_POLL_MAX)
		c->poll_time = c->poll_time > HALT_POLL_START ?
			       c->poll_time / 2 : 0;
	else if (idle > c->poll_time)
		c->poll_time = MIN(MAX(c->poll_time * 2, HALT_POLL_START),
				   HALT_POLL_MAX);
}
#else /* !CONFIG_LIBUKSCHEDCOOP_HALT_POLL */
#define schedcoop_idle_state(c)			UK_SCHED_IDLE_HALTED
#define schedcoop_poll(c, now, wake_up_time)	false
#define schedcoop_poll_adapt(c, idle_since)	do {} while (0)
#endif /* !CONFIG_LIBUKSCHEDCOOP_HALT_POLL */

static __noreturn void idle_thread_fn(void *argp)
{
	struct schedcoop *c = (struct schedcoop *) argp;
	__nsec now, wake_up_time;
	unsigned long flags;
#if CONFIG_HAVE_SMP
	bool runnable;
#endif

	UK_ASSERT(c);

	for (;;) {
		flags = uk_lcpu_save_irqf();

#if CONFIG_HAVE_SMP
		ukarch_spin_lock(&c->sched.lock);
		runnable = !UK_TAILQ_EMPTY(&c->run_queue);
		wake_up_time = c->idle_return_time;
		/* A thread that is added from now on has to wake up this CPU */
		if (!runnable)
			__atomic_store_n(&c->sched.idle_state,
					 schedcoop_idle_state(c),
					 __ATOMIC_RELAXED);
		ukarch_spin_unlock(&c->sched.lock);
		if (runnable) {
#else
		/* The UP idle thread must only run nonblocking GC callbacks. */
		if (uk_sched_thread_gc(&c->sched) > 0 ||
		    UK_TAILQ_FIRST(&c->run_queue)) {
#endif
			/* We collected successfully some garbage or there is
			 * a runnable thread in the queue.
			 * Check if something else can be scheduled now.
			 */
			uk_lcpu_restore_irqf(flags);

			/* Use yield() here instead of schedule(), as the
			 * latter would cause num_sched to exceed num_yield,
			 * which would errneously imply a preemption, as
			 * num_preempt = num_sched - num_yield
			 */
			schedcoop_yield(&c->sched);

			continue;
		}

#if !CONFIG_HAVE_SMP
		/* Read return time set by last schedule operation */
		wake_up_time = (volatile __nsec) c->idle_return_time;
#endif
		now = ukplat_monotonic_clock();

		if (!wake_up_time || wake_up_time > now) {
			if (!schedcoop_poll(c, now, wake_up_time)) {
				if (wake_up_time)
					uk_lcpu_halt_irq_until(wake_up_time);
				else
					uk_lcpu_halt_irq();
			}

			/* handle pending events if any */
			uk_lcpu_irqs_handle_pending();
			schedcoop_poll_adapt(c, now);
		}

#if CONFIG_HAVE_SMP
		__atomic_store_n(&c->sched.idle_state, UK_SCHED_IDLE_RUNNING,
				 __ATOMIC_RELAXED);
#endif /* CONFIG_HAVE_SMP */
		uk_lcpu_restore_irqf(flags);

		/* Try to schedule a thread that might now be available.
		 * Use yield() here instead of schedule(), as the
		 * latter would cause num_sched to exceed num_yield,
		 * which would errneously imply a preemption, as
		 * num_preempt = num_sched - num_yield
		 */
		schedcoop_yield(&c->sched);
	}
}

static int schedcoop_start(struct uk_sched *s,
			   struct uk_thread *main_thread __maybe_unused)
{
	struct schedcoop *c = uksched2schedcoop(s);

	UK_ASSERT(main_thread);
	UK_ASSERT(main_thread->sched == s);
	UK_ASSERT(uk_thread_is_runnable(main_thread));
	UK_ASSERT(!uk_thread_is_exited(main_thread));
	UK_ASSERT(uk_thread_current() == main_thread);

#if CONFIG_HAVE_SMP
	c->curr_thread = main_thread;
	__atomic_store_n(&s->idle_state, UK_SCHED_IDLE_RUNNING,
			 __ATOMIC_RELAXED);
#endif

	/* Since we are now starting to schedule, we save the current timestamp
	 * as the start time for the first time slice.
	 */
	c->ts_prev_switch = ukplat_monotonic_clock();

	/* NOTE: We do not put `main_thread` into the thread list.
	 *       Current running threads will be added as soon as
	 *       a different thread is scheduled.
	 */

	uk_lcpu_enable_irq();

	return 0;
}

static const struct uk_thread *schedcoop_idle_thread(struct uk_sched *s,
						     unsigned int proc_id)
{
	struct schedcoop *c = uksched2schedcoop(s);

	/* NOTE: We only support one processing LCPU (for now) */
	if (proc_id > 0)
		return NULL;

	return &(c->idle);
}

struct uk_sched *uk_schedcoop_create(struct uk_alloc *a,
				     struct uk_alloc *sa,
				     struct uk_alloc *auxsa,
				     struct uk_alloc *tls_a)
{
	struct schedcoop *c = NULL;
#if CONFIG_HAVE_SMP
	struct uk_thread *reaper;
#endif
	int rc;

	uk_pr_info("Initializing cooperative scheduler\n");
	c = uk_zalloc(a, sizeof(struct schedcoop));
	if (!c)
		goto err_out;

	UK_TAILQ_INIT(&c->run_queue);
	UK_TAILQ_INIT(&c->sleep_queue);

	/* Create idle thread */
	rc = uk_thread_init_fn1(&c->idle,
				idle_thread_fn, (void *) c,
				sa, STACK_SIZE,
				auxsa, AUXSTACK_SIZE,
				a, false,
				NULL,
				"idle",
				NULL,
				NULL);
	if (rc < 0)
		goto err_free_c;

#if CONFIG_HAVE_SMP
	reaper = uk_thread_create_fn1(a, schedcoop_reaper_fn, &c->sched,
				      sa, STACK_SIZE, auxsa, AUXSTACK_SIZE,
				      a, false, "reaper", NULL, NULL);
	if (!reaper)
		goto err_release_idle;
#endif

	c->idle.sched = &c->sched;

	uk_sched_init(&c->sched,
			schedcoop_start,
			schedcoop_yield,
			schedcoop_thread_add,
			schedcoop_thread_remove,
			schedcoop_thread_blocked,
			schedcoop_thread_woken_isr,
			schedcoop_thread_woken_isr,
			schedcoop_idle_thread,
			a, sa, auxsa, tls_a);

#if CONFIG_HAVE_SMP
	reaper->sched = &c->sched;
	schedcoop_runq_add(c, reaper);
	UK_TAILQ_INSERT_TAIL(&c->sched.thread_list, reaper, thread_list);
	c->sched.reaper = reaper;
#endif

	/* Add idle thread to the scheduler's thread list */
	UK_TAILQ_INSERT_TAIL(&c->sched.thread_list, &c->idle, thread_list);

	return &c->sched;

#if CONFIG_HAVE_SMP
err_release_idle:
	uk_thread_release(&c->idle);
#endif

err_free_c:
	uk_free(a, c);
err_out:
	return NULL;
}

#if CONFIG_LIBUKSCHEDCOOP_TEST
static void schedcoop_test_init(struct schedcoop *c)
{
	/* Drive the normal queue callbacks in a detached scheduler. */
	uk_sched_init_smp(&c->sched);
	c->sched.thread_add = schedcoop_thread_add;
	c->sched.thread_blocked = schedcoop_thread_blocked;
	c->sched.thread_remove = schedcoop_thread_remove;
	UK_TAILQ_INIT(&c->sched.thread_list);
	UK_TAILQ_INIT(&c->run_queue);
	UK_TAILQ_INIT(&c->sleep_queue);
}

static int schedcoop_test_add(struct schedcoop *c, struct uk_thread *t)
{
	uk_thread_set_runnable(t);
	return uk_sched_thread_add(&c->sched, t);
}

UK_TESTCASE(schedcoop_remove, sleeping_thread)
{
	struct schedcoop c = { 0 };
	struct uk_thread thread = { 0 };
	struct uk_thread survivor = { 0 };

	schedcoop_test_init(&c);
	UK_TEST_EXPECT_SNUM_EQ(schedcoop_test_add(&c, &thread), 0);
	UK_TEST_EXPECT_SNUM_EQ(schedcoop_test_add(&c, &survivor), 0);
	uk_thread_block_until(&thread, 1);
	uk_thread_block_until(&survivor, 1);
	UK_TEST_EXPECT(UK_TAILQ_FIRST(&c.sleep_queue) == &thread);

	uk_sched_thread_remove(&thread);
	UK_TEST_EXPECT(UK_TAILQ_FIRST(&c.sleep_queue) == &survivor);
	UK_TEST_EXPECT(!UK_TAILQ_NEXT(&survivor, queue));
}

UK_TESTCASE(schedcoop_remove, sleeping_thread_without_deadline)
{
	struct schedcoop c = { 0 };
	struct uk_thread thread = { 0 };

	schedcoop_test_init(&c);
	UK_TEST_EXPECT_SNUM_EQ(schedcoop_test_add(&c, &thread), 0);
	uk_thread_block_until(&thread, 1);
	UK_TEST_EXPECT(UK_TAILQ_FIRST(&c.sleep_queue) == &thread);
	uk_thread_block(&thread);

	uk_sched_thread_remove(&thread);
	UK_TEST_EXPECT(UK_TAILQ_EMPTY(&c.sleep_queue));
}

UK_TESTCASE(schedcoop_remove, runnable_and_untimed_blocked_threads)
{
	struct schedcoop c = { 0 };
	struct uk_thread runnable = { 0 };
	struct uk_thread untimed = { 0 };

	schedcoop_test_init(&c);
	UK_TEST_EXPECT_SNUM_EQ(schedcoop_test_add(&c, &runnable), 0);
	UK_TEST_EXPECT_SNUM_EQ(schedcoop_test_add(&c, &untimed), 0);
	uk_thread_block(&untimed);

	uk_sched_thread_remove(&runnable);
	uk_sched_thread_remove(&untimed);
	UK_TEST_EXPECT(UK_TAILQ_EMPTY(&c.run_queue));
	UK_TEST_EXPECT(UK_TAILQ_EMPTY(&c.sleep_queue));
}

uk_testsuite_register(schedcoop_remove, NULL);
#endif /* CONFIG_LIBUKSCHEDCOOP_TEST */
