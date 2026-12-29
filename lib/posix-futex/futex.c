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
#include <uk/arch.h>
#include <uk/atomic.h>
#include <uk/thread.h>
#include <uk/list.h>
#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <uk/process.h>
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
#include <uk/sched.h>
#include <uk/assert.h>
#include <uk/print.h>
#include <uk/plat/config.h>
#include <uk/plat/spinlock.h>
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
	struct uk_thread *thread; /** The thread waiting on the futex. */
	struct uk_list_head list_node; /** The list containing all the futexes
					 * on which the threads are waiting.
					 */
};

static UK_LIST_HEAD(futex_list);
static __spinlock futex_list_lock = UKARCH_SPINLOCK_INITIALIZER();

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
 * @return
 *	0: uaddr contains val and the thread finished waiting;
 *	<1: -EAGAIN (uaddr does not contain val) or -ETIMEDOUT (the futex timed
 *       out)
 */
static int futex_wait(uint32_t *uaddr, uint32_t val, const __nsec *timeout)
{
	unsigned long irqf;
	struct uk_thread *current = uk_thread_current();
	struct uk_futex f = { .uaddr = uaddr, .thread = current };
	int ret = 0;

	/* Fault in the futex word before masking interrupts. */
	if (uk_load_n(uaddr) != val)
		return -EAGAIN;

	/* A wake must see either the new value or a blocked waiter. */
	ukplat_spin_lock_irqsave(&futex_list_lock, irqf);
	if (uk_load_n(uaddr) != val) {
		ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);
		return -EAGAIN;
	}

	uk_list_add_tail(&f.list_node, &futex_list);
	if (timeout)
		uk_thread_block_until(current, (__snsec) (*timeout));
	else
		uk_thread_block(current);
	ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);

	uk_sched_yield();

	ukplat_spin_lock_irqsave(&futex_list_lock, irqf);
	/* Requeue can change the address, but the waiter owns the node. */
	if (!uk_list_empty(&f.list_node)) {
		uk_list_del_init(&f.list_node);
		ret = -ETIMEDOUT;
	}
	ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);
	return ret;
}

/**
 * Wake up threads waiting on a futex.
 *
 * Find val threads in the wait list for the futex, remove the futexes from the
 * list and wake up the threads.
 *
 * @param uaddr	The futex userspace address
 * @param val	The number of threads waiting on the futex to be woken up
 *
 * @return
 *	0: no threads were woken up;
 *	>0: the number of threads woken up
 */
static int futex_wake_locked(__u32 *uaddr, __u32 val)
{
	struct uk_list_head *itr, *tmp;
	struct uk_futex *f;
	uint32_t count = 0;

	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f = uk_list_entry(itr, struct uk_futex, list_node);
		if (f->uaddr != uaddr)
			continue;

		uk_list_del_init(&f->list_node);
		uk_thread_wake(f->thread);

		if (++count >= val)
			break;
	}

	return (int)count;
}

static int futex_wake(__u32 *uaddr, __u32 val)
{
	unsigned long irqf;
	int count;

	ukplat_spin_lock_irqsave(&futex_list_lock, irqf);
	count = futex_wake_locked(uaddr, val);
	ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);
	return count;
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
	UK_LIST_HEAD(requeued);
	int woken;
	__u32 moved = 0;

	/* Fault in the futex word before masking interrupts. */
	if (uk_load_n(uaddr) != val3)
		return -EAGAIN;

	ukplat_spin_lock_irqsave(&futex_list_lock, irqf);
	if (uk_load_n(uaddr) != val3) {
		ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);
		return -EAGAIN;
	}

	woken = futex_wake_locked(uaddr, val);
	if (val2) {
		uk_list_for_each_safe(itr, tmp, &futex_list) {
			f = uk_list_entry(itr, struct uk_futex, list_node);
			if (f->uaddr != uaddr)
				continue;

			uk_list_move_tail(&f->list_node, &requeued);
			f->uaddr = uaddr2;
			if (++moved >= val2)
				break;
		}
		uk_list_splice_tail_init(&requeued, &futex_list);
	}

	ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);
	return woken + (int)moved;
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

	/*
	 * N.B. CLOCK_(MONOTONIC|REALTIME|...) are at the moment all the same in
	 * Unikraft. Therefore, we can just use CLOCK_MONOTONIC for timeouts in
	 * the following code.
	 */
	switch (cmd) {
	case FUTEX_WAIT:
		/*
		 * `timeout` is relative to "now" (whenever that is). To
		 * simplify the implementation regarding overflows, we will only
		 * honor the nanosecond part of the timespec.
		 */
		if (timeout)
			timeout_ns = ukplat_monotonic_clock() +
				     ukarch_time_sec_to_nsec(timeout->tv_sec) +
				     timeout->tv_nsec;
		return futex_wait(uaddr, val, timeout ? &timeout_ns : NULL);

	case FUTEX_WAIT_BITSET:
		/*
		 * Special case implementation for cases where the val3/mask has
		 * all bits set. Some applications do this to use the absolute
		 * timeout mode. We return ENOSYS for all non-supported calls.
		 */
		if (val3 != UINT32_MAX)
			return -ENOSYS;

		if (timeout)
			timeout_ns = ukarch_time_sec_to_nsec(timeout->tv_sec)
				     + timeout->tv_nsec;

		return futex_wait(uaddr, val, timeout ? &timeout_ns : NULL);

	case FUTEX_WAKE:
		return futex_wake(uaddr, val);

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

static void futex_clear_child_tid(void *arg)
{
	pid_t *tid = arg;

	uk_store_n(tid, 0);
	futex_wake((__u32 *)tid, 1);
}

#if CONFIG_HAVE_SMP
/* Check if the exit of the thread can still use its own stack and TLS. In a
 * binary system call, the thread has left both already.
 */
static bool futex_thread_stack_in_use(struct uk_thread *thread)
{
	if (thread != uk_thread_current())
		return true;

	return thread->auxsp &&
	       (!SP_IN_AUXSP(uk_arch_read_sp(), thread->auxsp) ||
		uk_lcpu_tlsp_get() != thread->uktlsp);
}
#endif /* CONFIG_HAVE_SMP */

static int pthread_exit_handler(void *arg)
{
	unsigned long irqf;
	struct posix_process_ptexit_event_data *event_data;
	struct uk_list_head *itr, *tmp;
	struct uk_thread *child;
	struct uk_futex *f;
	pid_t *clear_ref;

	UK_ASSERT(arg);

	event_data = (struct posix_process_ptexit_event_data *)arg;
	child = event_data->thread;
	clear_ref = uk_thread_uktls_var(child, child_tid_clear_ref);

	/* Retire this thread's waiter before publishing its exit. */
	ukplat_spin_lock_irqsave(&futex_list_lock, irqf);
	uk_list_for_each_safe(itr, tmp, &futex_list) {
		f = uk_list_entry(itr, struct uk_futex, list_node);
		if (f->thread == child) {
			uk_list_del_init(&f->list_node);
			break; /* a thread can wait on one futex */
		}
	}
	ukplat_spin_unlock_irqrestore(&futex_list_lock, irqf);

	if (!clear_ref || event_data->clone_aborted)
		return 0;

	/* The address can be in the heap, which is released when the process
	 * exits. Only wait until the thread is gone if this is necessary.
	 */
#if CONFIG_HAVE_SMP
	if (futex_thread_stack_in_use(child)) {
		uk_thread_set_leave_fn(child, futex_clear_child_tid, clear_ref);
		return 0;
	}
#endif /* CONFIG_HAVE_SMP */

	futex_clear_child_tid(clear_ref);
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
