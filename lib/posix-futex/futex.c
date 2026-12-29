/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Daniel Dinca <dincadaniel97@gmail.com>
 *          Marc Rittinghaus <marc.rittinghaus@kit.edu>
 *          Razvan Deaconescu <razvan.deaconescu@cs.pub.ro>
 *          Simon Kuenzer <simon.kuenzer@neclab.eu>
 *          Adina Smeu <adina.smeu@gmail.com>
 *
 * Copyright (c) 2021, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2021, Karlsruhe Institute of Technology (KIT).
 *                     All rights reserved.
 * Copyright (c) 2021, University Politehnica of Bucharest.
 *                     All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <uk/config.h>
#include <stdio.h>
#include <errno.h>
#include <time.h>
#include <inttypes.h>

#include <linux/futex.h>
#include <uk/syscall.h>
#include <uk/atomic.h>
#include <uk/thread.h>
#include <uk/thread.h>
#include <uk/list.h>
#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <uk/process.h>
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
#include <uk/sched.h>
#include <uk/list.h>
#include <uk/assert.h>
#include <uk/print.h>
#include <uk/spinlock.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#if CONFIG_LIBPOSIX_FUTEX_TEST
#include <uk/alloc.h>
#include <uk/test.h>
#endif

/** @struct uk_futex
 *  @brief Futex structure.
 */
struct uk_futex {
	uint32_t *uaddr; /** The futex address. */
	__u32 bitset; /** Accepted wake bits. */
	struct uk_thread *thread; /** The thread waiting on the futex. */
	struct uk_list_head list_node; /** The list containing all the futexes
					 * on which the threads are waiting.
					 */
};

static UK_LIST_HEAD(futex_list);
static uk_spinlock futex_list_lock = UK_SPINLOCK_INITIALIZER();

/**
 * Prepare to wait on a futex.
 *
 * Get the futex value atomically and compare it with the expected value. Add
 * the thread to the wait list and then block it if the value is equal to the
 * expected one. If the futex was not removed from the list when the thread was
 * unblocked, then it means that it timed out.
 *
 * @param uaddr		The futex userspace address
 * @param val		The expected value
 * @param timeout	The deadline until the function will block at most.
 * 			If it is NULL, the thread will wait indefinitely.
 *
 * @param bitset	The accepted wake bits
 *
 * @return
 *	0: uaddr contains val and the thread finished waiting;
 *	<1: -EAGAIN (uaddr does not contain val) or -ETIMEDOUT (the futex timed
 *       out)
 */
static int futex_wait(__u32 *uaddr, __u32 val, const __nsec *timeout,
		      __u32 bitset)
{
	unsigned long irqf;
	struct uk_list_head *itr, *tmp;
	struct uk_futex *f_tmp;
	struct uk_thread *current = uk_thread_current();
	struct uk_futex f = {
		.uaddr = uaddr,
		.bitset = bitset,
		.thread = current,
	};

	if (uk_load_n(uaddr) != val) {
		uk_pr_debug("FUTEX_WAIT: Condition not met (*uaddr != %"PRIu32", uaddr: %p)\n",
			    val, uaddr);
		return -EAGAIN;
	}

	/* Futex word _does_ contain expected val */
	uk_pr_debug("FUTEX_WAIT: Condition met (*uaddr == %"PRIu32", uaddr: %p)\n",
			val, uaddr);

	/* A zero scheduler deadline would otherwise mean an indefinite wait. */
	if (timeout && *timeout <= ukplat_monotonic_clock())
		return -ETIMEDOUT;

	/* Enqueue thread to wait list */
	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&futex_list_lock);
	uk_list_add_tail(&f.list_node, &futex_list);
	uk_spin_unlock(&futex_list_lock);
	uk_lcpu_restore_irqf(irqf);

	if (timeout) {
		/* Block at most until `timeout` nanosecs */
		uk_pr_debug("FUTEX_WAIT: Wait %"__PRIsnsec" nsec for wake-up\n",
				(__snsec) (*timeout));
		uk_thread_block_until(current, (__snsec) (*timeout));
	} else {
		/* Block indefinitely */
		uk_pr_debug("FUTEX_WAIT: Wait indefinitely for wake-up\n");
		uk_thread_block(current);
	}
	uk_sched_yield();

	uk_pr_debug("FUTEX_WAIT: Woke up (uaddr: %p)\n", uaddr);
	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&futex_list_lock);

	/* If the futex is still in the wait list, then it timed out */
	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f_tmp = uk_list_entry(itr, struct uk_futex, list_node);

		if (f_tmp == &f) {
			/* Remove the thread from the futex list */
			uk_list_del(&f_tmp->list_node);
			uk_spin_unlock(&futex_list_lock);
			uk_lcpu_restore_irqf(irqf);

			uk_pr_debug("FUTEX_WAIT: Woke up because of timeout\n");
			return -ETIMEDOUT;
		}
	}
	uk_spin_unlock(&futex_list_lock);
	uk_lcpu_restore_irqf(irqf);

	return 0;
}

/**
 * Wake up threads waiting on a futex.
 *
 * Find val threads in the wait list for the futex, remove the futexes from the
 * list and wake up the threads.
 *
 * @param uaddr	The futex userspace address
 * @param val	The number of threads waiting on the futex to be woken up
 * @param bitset	The bits to match against the waiters' masks
 *
 * @return
 *	0: no threads were woken up;
 *	>0: the number of threads woken up
 */
static int futex_wake_bitset(__u32 *uaddr, __u32 val, __u32 bitset)
{
	unsigned long irqf;
	struct uk_list_head *itr, *tmp;
	struct uk_futex *f;
	uint32_t count = 0;

	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&futex_list_lock);

	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f = uk_list_entry(itr, struct uk_futex, list_node);

		if (f->uaddr == uaddr && (f->bitset & bitset)) {
			/* Remove the thread from the futex list */
			uk_list_del(&f->list_node);

			/* TODO: Replace with uk_thread_wakeup when the new
			 * scheduler API is ready
			 */
			uk_thread_wake(f->thread);

			/* Wake at most val threads */
			if (++count >= val)
				break;
		}
	}

	uk_spin_unlock(&futex_list_lock);
	uk_lcpu_restore_irqf(irqf);

	return (int) count;
}

static int futex_wake(__u32 *uaddr, __u32 val)
{
	return futex_wake_bitset(uaddr, val, FUTEX_BITSET_MATCH_ANY);
}

/**
 * Requeue waiters from uaddr to uaddr2.
 *
 * Requeue waiters on uaddr to uaddr2. Wakes up a maximum of val waiters that
 * are waiting on the futex at uaddr.  If there are more than val waiters, then
 * the remaining waiters are removed from the wait queue of the source futex at
 * uaddr and added to the wait queue of the target futex at uaddr2. The val2
 * argument specifies an upper limit on the number of waiters that are requeued
 * to the futex at uaddr2.
 *
 * @param uaddr		Source futex user address
 * @param val		Number of waiters to wake
 * @param val2		Number of waiters to requeue (0-INT_MAX)
 * @param uaddr2	Target futex user address
 * @param val3		uaddr expected value
 *
 * @return
 *	>=0: on success, the number of tasks requeued or woken;
 *	<0: on error
 */
static int futex_cmp_requeue(uint32_t *uaddr, uint32_t val, uint32_t val2,
			     uint32_t *uaddr2, uint32_t val3)
{
	unsigned long irqf;
	struct uk_list_head *itr, *tmp;
	struct uk_futex *f;
	int woken_uaddr1;
	uint32_t waiters_uaddr2 = 0;

	if (!((uint32_t)val3 == uk_load_n(uaddr)))
		return -EAGAIN;

	/* Wake up val waiters on uaddr */
	woken_uaddr1 = futex_wake(uaddr, val);

	if (!val2)
		return woken_uaddr1;

	irqf = uk_lcpu_save_irqf();
	uk_spin_lock(&futex_list_lock);

	/* Requeue val2 waiters on uaddr2 */
	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f = uk_list_entry(itr, struct uk_futex, list_node);

		if (f->uaddr == uaddr) {
			/* Requeue thread to uaddr2 */
			uk_list_del(&f->list_node);
			f->uaddr = uaddr2;
			uk_list_add_tail(&f->list_node, &futex_list);

			/* Requeue at most val2 threads */
			if (++waiters_uaddr2 >= val2)
				break;
		}
	}

	uk_spin_unlock(&futex_list_lock);
	uk_lcpu_restore_irqf(irqf);

	return woken_uaddr1 + waiters_uaddr2;
}

/* Convert the timeout to a deadline on the scheduler's monotonic clock. */
static int futex_deadline(const struct timespec *timeout, int op,
			  __nsec *deadline)
{
	const __nsec max = (__nsec)__SNSEC_MAX;
	const __nsec sec_ns = UKARCH_NSEC_PER_SEC;
	int cmd = op & FUTEX_CMD_MASK;
	__nsec ns, now;

	if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
	    timeout->tv_nsec >= UKARCH_NSEC_PER_SEC)
		return -EINVAL;

	if ((__nsec)timeout->tv_sec > (max - timeout->tv_nsec) / sec_ns)
		ns = max;
	else
		ns = (__nsec)timeout->tv_sec * sec_ns + timeout->tv_nsec;

	if (cmd == FUTEX_WAIT_BITSET) {
		if (!(op & FUTEX_CLOCK_REALTIME)) {
			*deadline = ns;
			return 0;
		}

		now = ukplat_wall_clock();
		ns = ns > now ? ns - now : 0;
	}

	now = ukplat_monotonic_clock();
	*deadline = ns > max - now ? max : now + ns;
	return 0;
}

/**
 * According to man pages, there exists no libc wrapper for futex
 *
 * @param uaddr		Source futex user address
 * @param futex_op	Futex operation
 * @param val		Depends on the futex operation
 * @param timeout	Usually a timeout for the futex operation, but can be
 *			used as an integer value for other operations
 * @param uaddr2	Optional target futex user address
 * @param val3		Depends on the futex operation
 *
 * @return
 *	>=0: on success
 *	<0: on error
 */
UK_LLSYSCALL_R_DEFINE(int, futex, uint32_t *, uaddr, int, futex_op,
		      uint32_t, val, const struct timespec *, timeout,
		      uint32_t *, uaddr2, uint32_t, val3)
{
	__nsec timeout_ns;
 	int cmd = futex_op & FUTEX_CMD_MASK;

	/* Reject invalid combinations of the realtime clock flag */
	if (futex_op & FUTEX_CLOCK_REALTIME && !(
		cmd == FUTEX_WAIT ||
		cmd == FUTEX_WAIT_BITSET ||
		cmd == FUTEX_LOCK_PI2 ||
		cmd == FUTEX_WAIT_REQUEUE_PI))
		return -ENOSYS;

	switch (cmd) {
	case FUTEX_WAIT:
	case FUTEX_WAIT_BITSET:
		if (cmd == FUTEX_WAIT)
			val3 = FUTEX_BITSET_MATCH_ANY;
		else if (!val3)
			return -EINVAL;

		if (timeout) {
			int rc = futex_deadline(timeout, futex_op, &timeout_ns);

			if (rc)
				return rc;
		}
		return futex_wait(uaddr, val, timeout ? &timeout_ns : NULL,
				  val3);

	case FUTEX_WAKE:
		return futex_wake(uaddr, val);

	case FUTEX_WAKE_BITSET:
		if (!val3)
			return -EINVAL;
		return futex_wake_bitset(uaddr, val, val3);

	case FUTEX_FD:
	case FUTEX_REQUEUE:
		return -ENOSYS;

	case FUTEX_CMP_REQUEUE:
		return futex_cmp_requeue(uaddr, val, (unsigned long)timeout,
					 uaddr2, val3);

	default:
		return -ENOSYS;
		/* TODO: other operations? */
	}
}

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
/*
 * Reference to child TID that should be cleared on thread exit
 * (if not NULL):
 *  https://man7.org/linux/man-pages/man2/set_tid_address.2.html
 */
static __uk_tls pid_t *child_tid_clear_ref = NULL;

/* Store reference for clearing child TID on exit */
static int pfutex_child_cleartid(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	const struct clone_args *cl_args;
	struct uk_thread *child;
	pid_t *child_tid;

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);

	cl_args = event_data->cl_args;
	UK_ASSERT(cl_args);

	if (!(cl_args->flags & CLONE_CHILD_CLEARTID))
		return UK_EVENT_NOT_HANDLED;

	child_tid = (pid_t *)cl_args->child_tid;
	child = event_data->child;

	uk_thread_uktls_var(child, child_tid_clear_ref) = child_tid;

	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_CLONE_HANDLER(CLONE_CHILD_CLEARTID, pfutex_child_cleartid);

/* Update the stored reference for clearing child TID on exit
 * NOTE: There is no libc wrapper
 * NOTE: The system call also returns the caller's thread ID.
 *       We call SYS_gettid effectively and in case of an error
 *       we forward the error code to the caller. In such a case,
 *       we also do not update the reference.
 */
UK_LLSYSCALL_R_DEFINE(pid_t, set_tid_address, pid_t *, tid_ref)
{
	pid_t self_tid = uk_sys_gettid();

	if (self_tid >= 0) {
		/* Store new reference */
		child_tid_clear_ref = tid_ref;
	}
	return self_tid;
}

static int pthread_exit_handler(void *arg)
{
	struct posix_process_ptexit_event_data *event_data;
	struct uk_list_head *itr, *tmp;
	struct uk_thread *child;
	struct uk_futex *f;
	pid_t *clear_ref;

	UK_ASSERT(arg);

	event_data = (struct posix_process_ptexit_event_data *)arg;
	child = event_data->thread;
	clear_ref = uk_thread_uktls_var(child, child_tid_clear_ref);

	/* Clear child TID at the stored reference */
	if (clear_ref) {
		uk_store_n(clear_ref, 0);
		futex_wake((uint32_t *)clear_ref, 1);
	}

	/* Clear this thread's entries from the list */
	uk_spin_lock(&futex_list_lock);
	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f = uk_list_entry(itr, struct uk_futex, list_node);
		if (f->thread == child) {
			uk_list_del(&f->list_node);
			break; /* a thread can wait on one futex */
		}
	}
	uk_spin_unlock(&futex_list_lock);

	return 0;
}

POSIX_PROCESS_PTEXIT_HANDLER_PRIO(pthread_exit_handler, UK_PRIO_EARLIEST);

#if CONFIG_LIBPOSIX_FUTEX_TEST
UK_TESTCASE(posix_futex_exit, clear_tid_of_exiting_thread)
{
	pid_t caller_tid = 1, child_tid = 2;
	pid_t *saved = child_tid_clear_ref;
	struct uk_alloc *a = uk_alloc_get_default();
	const struct clone_args args = {
		.flags = CLONE_CHILD_CLEARTID,
		.child_tid = (__uptr)(&child_tid),
	};
	struct posix_process_clone_event_data clone = { .cl_args = &args };
	struct posix_process_ptexit_event_data event;

	clone.child = uk_thread_create_container(a, NULL, 0, a, 0, a, true,
						 "clear-tid-test", NULL, NULL);
	UK_TEST_EXPECT_NOT_NULL(clone.child);
	if (!clone.child)
		return;
	event = (struct posix_process_ptexit_event_data) {
		.thread = clone.child,
		.tid = child_tid,
	};
	pfutex_child_cleartid(&clone);
	child_tid_clear_ref = &caller_tid;
	pthread_exit_handler(&event);
	child_tid_clear_ref = saved;
	uk_thread_release(clone.child);
	UK_TEST_EXPECT_SNUM_EQ(child_tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(caller_tid, 1);
}

uk_testsuite_register(posix_futex_exit, NULL);
#endif /* CONFIG_LIBPOSIX_FUTEX_TEST */

#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
