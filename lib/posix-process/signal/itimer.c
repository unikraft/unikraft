/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors. All rights reserved. */

#include <errno.h>
#include <uk/init.h>
#include <uk/plat/time.h>
#include <uk/process/itimer.h>
#include <uk/sched.h>

#include "signal.h"

#define ITIMER_USEC_PER_SEC 1000000UL
#define ITIMER_NSEC_PER_USEC 1000ULL
#define ITIMER_RETRY_NSEC 1000000ULL

static struct uk_thread *itimer_service;

static __nsec bounded_add(__nsec base, __nsec amount)
{
	if (base >= (__nsec)__SNSEC_MAX)
		return __SNSEC_MAX;
	return amount > (__nsec)__SNSEC_MAX - base ?
		(__nsec)__SNSEC_MAX : base + amount;
}

static int timeval_nsec(const struct timeval *value, __nsec *out)
{
	__nsec seconds, fraction;

	if (value->tv_sec < 0 ||
	    (unsigned long)value->tv_usec >= ITIMER_USEC_PER_SEC)
		return -EINVAL;
	seconds = value->tv_sec;
	fraction = value->tv_usec * ITIMER_NSEC_PER_USEC;
	if (seconds > (__nsec)__SNSEC_MAX / UKARCH_NSEC_PER_SEC)
		*out = __SNSEC_MAX;
	else
		*out = bounded_add(seconds * UKARCH_NSEC_PER_SEC, fraction);
	return 0;
}

static void nsec_timeval(__nsec value, struct timeval *out)
{
	out->tv_sec = value / UKARCH_NSEC_PER_SEC;
	out->tv_usec = (value % UKARCH_NSEC_PER_SEC) / ITIMER_NSEC_PER_USEC;
}

static __nsec timer_remaining_locked(const struct posix_itimer *timer,
				     __nsec now)
{
	if (!timer->active)
		return 0;
	if (timer->deadline > now)
		return timer->deadline - now;
	/* An expiry that the service has yet to process is still armed. */
	return ITIMER_NSEC_PER_USEC;
}

static void timer_snapshot_locked(const struct posix_itimer *timer,
				  struct itimerval *out, __nsec remaining)
{
	nsec_timeval(remaining ? MAX(remaining, ITIMER_NSEC_PER_USEC) : 0,
		     &out->it_value);
	nsec_timeval(timer->interval, &out->it_interval);
}

static void timer_reset_locked(struct posix_itimer *timer, __nsec deadline,
			       __nsec interval)
{
	bool wake_service = timer->active || timer->pending || deadline;

	*timer = (struct posix_itimer){
		.deadline = deadline,
		.interval = deadline ? interval : 0,
		.active = deadline != 0,
	};
	if (wake_service)
		uk_thread_wake(itimer_service);
}

static int timer_change(struct posix_process *process,
			const struct itimerval *value, struct itimerval *old,
			__nsec *remaining)
{
	struct posix_itimer *timer = &process->real_timer;
	__nsec delay, interval, now, previous;
	unsigned long flags;
	int result;

	result = timeval_nsec(&value->it_value, &delay);
	if (result)
		return result;
	result = timeval_nsec(&value->it_interval, &interval);
	if (result)
		return result;

	flags = pprocess_lock_acquire();
	if (process->exiting || !itimer_service) {
		pprocess_lock_release(flags);
		return -ESRCH;
	}
	now = ukplat_monotonic_clock();
	previous = timer_remaining_locked(timer, now);
	if (old)
		timer_snapshot_locked(timer, old, previous);
	timer_reset_locked(timer, delay ? bounded_add(now, delay) : 0,
			   interval);
	pprocess_lock_release(flags);

	if (remaining)
		*remaining = previous;
	return 0;
}

static int timer_kind(int which)
{
	if (which == ITIMER_REAL)
		return 0;
	if (which == ITIMER_VIRTUAL || which == ITIMER_PROF)
		return -ENOTSUP;
	return -EINVAL;
}

int uk_process_setitimer(int which, const struct itimerval *value,
			 struct itimerval *old)
{
	struct posix_thread *thread = uk_pthread_current();
	struct itimerval input = { 0 }, previous;
	int result = timer_kind(which);

	if (result)
		return result;
	if (!thread)
		return -ESRCH;
	if (value)
		input = *value;

	result = timer_change(thread->process, &input, old ? &previous : NULL,
			      NULL);
	if (!result && old)
		*old = previous;
	return result;
}

int uk_process_getitimer(int which, struct itimerval *value)
{
	struct posix_thread *thread = uk_pthread_current();
	struct itimerval current;
	struct posix_itimer *timer;
	unsigned long flags;
	int result = timer_kind(which);

	if (result)
		return result;
	if (!value)
		return -EFAULT;
	if (!thread)
		return -ESRCH;

	timer = &thread->process->real_timer;
	flags = pprocess_lock_acquire();
	timer_snapshot_locked(timer, &current,
			      timer_remaining_locked(timer,
						     ukplat_monotonic_clock()));
	pprocess_lock_release(flags);
	*value = current;
	return 0;
}

unsigned int uk_process_alarm(unsigned int seconds)
{
	struct itimerval value = { .it_value.tv_sec = seconds };
	struct posix_thread *thread = uk_pthread_current();
	__nsec remaining, whole;

	if (!thread || timer_change(thread->process, &value, NULL, &remaining))
		return 0;

	whole = remaining / UKARCH_NSEC_PER_SEC;
	if ((!whole && remaining) ||
	    remaining % UKARCH_NSEC_PER_SEC >= UKARCH_NSEC_PER_SEC / 2)
		whole++;
	return whole;
}

void pprocess_itimer_dequeued_locked(struct posix_process *process)
{
	struct posix_itimer *timer = &process->real_timer;
	__nsec now, steps;

	if (!timer->interval || timer->active || timer->pending)
		return;

	/* Find the first future expiry at the original timer phase. */
	now = ukplat_monotonic_clock();
	steps = timer->deadline > now ? 0 :
		(now - timer->deadline) / timer->interval + 1;
	if (steps > ((__nsec)__SNSEC_MAX - timer->deadline) / timer->interval)
		return;
	timer->deadline += steps * timer->interval;
	timer->active = true;
	uk_thread_wake(itimer_service);
}

/* The caller holds a reference to the process. The lock is not held during
 * the allocation. A timer that changes in the meantime is no longer pending.
 */
static void timer_dispatch(struct posix_process *process)
{
	struct uk_signal *sig = uk_signal_alloc(process->_a);
	struct posix_itimer *timer = &process->real_timer;
	unsigned long flags;
	int result = 0;

	if (sig) {
		sig->siginfo.si_signo = SIGALRM;
		sig->siginfo.si_code = SI_KERNEL;
	}
	flags = pprocess_lock_acquire();
	if (!process->exiting && process->state == POSIX_PROCESS_RUNNING &&
	    pid2pprocess(process->pid) == process && timer->pending) {
		if (!pprocess_signal_should_drop(process, SIGALRM))
			result = pprocess_signal_send_locked(process, NULL,
							     sig);
		if (result < 0) {
			timer->retry = bounded_add(ukplat_monotonic_clock(),
						   ITIMER_RETRY_NSEC);
		} else {
			timer->pending = false;
		}
	}
	pprocess_lock_release(flags);
	pprocess_signal_send_finish(process, sig, SIGALRM, result);
}

static __noreturn void timer_service_loop(void *unused __unused)
{
	struct uk_thread *self = uk_thread_current();
	struct posix_process *process, *selected;
	unsigned long flags;
	__nsec now, next, deadline;

	for (;;) {
		flags = pprocess_lock_acquire();
		now = ukplat_monotonic_clock();
		next = __NSEC_MAX;
		selected = NULL;
		uk_pprocess_foreach(process) {
			struct posix_itimer *timer = &process->real_timer;

			if (process->exiting ||
			    process->state != POSIX_PROCESS_RUNNING)
				continue;
			if (timer->active && timer->deadline <= now) {
				timer->active = false;
				timer->pending = true;
				timer->retry = now;
			}
			if (timer->pending)
				deadline = timer->retry;
			else if (timer->active)
				deadline = timer->deadline;
			else
				continue;
			if (deadline < next) {
				selected = process;
				next = deadline;
			}
		}
		if (!selected || next > now) {
			uk_thread_block_until(self, selected ? next : 0);
			pprocess_lock_release(flags);
			uk_sched_yield();
			continue;
		}
		pprocess_get(selected);
		pprocess_lock_release(flags);
		timer_dispatch(selected);
		pprocess_put(selected);
	}
}

static int timer_service_init(struct uk_init_ctx *context __unused)
{
	struct uk_thread *thread;
	unsigned long flags;

	thread = uk_sched_thread_create_fn1(uk_sched_current(),
					    timer_service_loop, NULL, 0, 0,
					    false, false, "process-itimer",
					    NULL, NULL);
	if (!thread)
		return -ENOMEM;
	flags = pprocess_lock_acquire();
	itimer_service = thread;
	pprocess_lock_release(flags);
	return 0;
}

uk_late_initcall_prio(timer_service_init, 0x0, UK_PRIO_EARLIEST);
