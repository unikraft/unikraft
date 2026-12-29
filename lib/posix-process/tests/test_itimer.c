/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <signal.h>
#include <sys/time.h>

#include <uk/plat/time.h>
#include <uk/process/itimer.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../signal/signal.h"

#define ALARM_MASK ((uk_sigset_t)1 << (SIGALRM - 1))

static long timer_set(const struct itimerval *value, struct itimerval *old)
{
	return uk_syscall_r_setitimer(ITIMER_REAL, (long)value, (long)old);
}

static long timer_get(struct itimerval *value)
{
	return uk_syscall_r_getitimer(ITIMER_REAL, (long)value);
}

static unsigned int timer_alarm(unsigned int seconds)
{
#ifdef __NR_alarm
	return uk_syscall_r_alarm(seconds);
#else /* !__NR_alarm */
	return uk_process_alarm(seconds);
#endif /* !__NR_alarm */
}

static long timer_wait(long nsec, siginfo_t *info)
{
	const struct timespec timeout = { .tv_nsec = nsec };
	const uk_sigset_t set = ALARM_MASK;

	return uk_syscall_r_rt_sigtimedwait((long)&set, (long)info,
					    (long)&timeout, sizeof(sigset_t));
}

static long timer_mask(int how, uk_sigset_t mask, uk_sigset_t *old)
{
	return uk_syscall_r_rt_sigprocmask(how, (long)&mask, (long)old,
					  sizeof(mask));
}

UK_TESTCASE(posix_itimer, alarm_shares_timer_and_rounds_remaining_time)
{
	struct itimerval below = { .it_value = { 2, 250000 } };
	struct itimerval above = { .it_value = { 2, 750000 } };
	struct itimerval short_timer = { .it_value.tv_usec = 300000 };
	struct itimerval previous = { 0 };
	unsigned int below_left, above_left, short_left, idle_left;
	long set_below, set_above, set_short, cancel;

	set_below = timer_set(&below, NULL);
	below_left = timer_alarm(0);
	set_above = timer_set(&above, NULL);
	above_left = timer_alarm(0);
	set_short = timer_set(&short_timer, NULL);
	short_left = timer_alarm(2);
	cancel = timer_set(NULL, &previous);
	idle_left = timer_alarm(0);

	UK_TEST_EXPECT_ZERO(set_below);
	UK_TEST_EXPECT_SNUM_EQ(below_left, 2);
	UK_TEST_EXPECT_ZERO(set_above);
	UK_TEST_EXPECT_SNUM_EQ(above_left, 3);
	UK_TEST_EXPECT_ZERO(set_short);
	UK_TEST_EXPECT_SNUM_EQ(short_left, 1);
	UK_TEST_EXPECT_ZERO(cancel);
	UK_TEST_EXPECT(previous.it_value.tv_sec > 0);
	UK_TEST_EXPECT(previous.it_value.tv_sec < 2 ||
		       (previous.it_value.tv_sec == 2 &&
			!previous.it_value.tv_usec));
	UK_TEST_EXPECT_ZERO(previous.it_interval.tv_sec);
	UK_TEST_EXPECT_ZERO(previous.it_interval.tv_usec);
	UK_TEST_EXPECT_ZERO(idle_left);
}

UK_TESTCASE(posix_itimer, get_and_replace_timer)
{
	struct itimerval value = {
		.it_value.tv_sec = 2,
		.it_interval.tv_usec = 200000,
	};
	const struct itimerval invalid = { .it_value.tv_usec = 1000000 };
	struct itimerval replacement = { .it_value.tv_sec = 2 };
	struct itimerval armed = { 0 }, idle = { 0 };
	long set, get, invalid_time, invalid_kind, replace, stop, get_idle;

	set = timer_set(&value, NULL);
	invalid_time = timer_set(&invalid, NULL);
	invalid_kind = uk_syscall_r_setitimer(-1, (long)&value, 0);
	get = timer_get(&armed);
	replace = timer_set(&replacement, &replacement);
	stop = timer_set(NULL, NULL);
	get_idle = timer_get(&idle);

	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT_SNUM_EQ(invalid_time, -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(invalid_kind, -EINVAL);
	UK_TEST_EXPECT_ZERO(get);
	UK_TEST_EXPECT(armed.it_value.tv_sec || armed.it_value.tv_usec);
	UK_TEST_EXPECT_SNUM_EQ(armed.it_interval.tv_usec, 200000);
	UK_TEST_EXPECT_ZERO(replace);
	UK_TEST_EXPECT_SNUM_EQ(replacement.it_interval.tv_usec, 200000);
	UK_TEST_EXPECT_ZERO(stop);
	UK_TEST_EXPECT_ZERO(get_idle);
	UK_TEST_EXPECT_ZERO(idle.it_value.tv_sec);
	UK_TEST_EXPECT_ZERO(idle.it_value.tv_usec);
	UK_TEST_EXPECT_ZERO(idle.it_interval.tv_sec);
	UK_TEST_EXPECT_ZERO(idle.it_interval.tv_usec);
}

UK_TESTCASE(posix_itimer, blocked_periodic_signal_is_queued_once)
{
	const struct itimerval value = {
		.it_value.tv_usec = 20000,
		.it_interval.tv_usec = 30000,
	};
	struct itimerval previous = { 0 };
	siginfo_t info = { 0 };
	uk_sigset_t old_mask = 0;
	long mask, set, cancel, first, second, restore;

	mask = timer_mask(SIG_BLOCK, ALARM_MASK, &old_mask);
	set = timer_set(&value, NULL);
	uk_sched_thread_sleep(ukarch_time_msec_to_nsec(160));
	cancel = timer_set(NULL, &previous);
	first = timer_wait(0, &info);
	second = timer_wait(0, NULL);
	pprocess_signal_clear_pending(uk_pprocess_current(), SIGALRM);
	restore = timer_mask(SIG_SETMASK, old_mask, NULL);

	UK_TEST_EXPECT_ZERO(mask);
	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT_ZERO(cancel);
	UK_TEST_EXPECT_ZERO(previous.it_value.tv_sec);
	UK_TEST_EXPECT_ZERO(previous.it_value.tv_usec);
	UK_TEST_EXPECT_SNUM_EQ(previous.it_interval.tv_usec, 30000);
	UK_TEST_EXPECT_SNUM_EQ(first, SIGALRM);
	UK_TEST_EXPECT_SNUM_EQ(info.si_code, SI_KERNEL);
	UK_TEST_EXPECT_SNUM_EQ(second, -EAGAIN);
	UK_TEST_EXPECT_ZERO(restore);
}

static __nsec timer_deadline(void)
{
	struct posix_process *process = uk_pprocess_current();
	unsigned long flags = pprocess_lock_acquire();
	__nsec deadline = process->real_timer.deadline;

	pprocess_lock_release(flags);
	return deadline;
}

UK_TESTCASE(posix_itimer, periodic_rearm_keeps_the_original_phase)
{
	const struct itimerval value = {
		.it_value.tv_usec = 100000,
		.it_interval.tv_usec = 700000,
	};
	uk_sigset_t old_mask = 0;
	__nsec original, next, interval;
	long mask, set, first, cancel, restore;

	mask = timer_mask(SIG_BLOCK, ALARM_MASK, &old_mask);
	set = timer_set(&value, NULL);
	original = timer_deadline();
	uk_sched_thread_sleep(ukarch_time_msec_to_nsec(300));
	first = timer_wait(500000000, NULL);
	next = timer_deadline();
	cancel = timer_set(NULL, NULL);
	pprocess_signal_clear_pending(uk_pprocess_current(), SIGALRM);
	restore = timer_mask(SIG_SETMASK, old_mask, NULL);

	UK_TEST_EXPECT_ZERO(mask);
	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT_SNUM_EQ(first, SIGALRM);
	UK_TEST_EXPECT(next > original);
	interval = ukarch_time_usec_to_nsec(value.it_interval.tv_usec);
	UK_TEST_EXPECT_ZERO((next - original) % interval);
	UK_TEST_EXPECT_ZERO(cancel);
	UK_TEST_EXPECT_ZERO(restore);
}

UK_TESTCASE(posix_itimer, periodic_timer_rearms_for_a_waiting_thread)
{
	const struct itimerval value = {
		.it_value.tv_usec = 100000,
		.it_interval.tv_usec = 100000,
	};
	uk_sigset_t old_mask = 0;
	long mask, set, first, second, cancel, restore;

	mask = timer_mask(SIG_BLOCK, ALARM_MASK, &old_mask);
	set = timer_set(&value, NULL);
	first = timer_wait(900000000, NULL);
	second = timer_wait(900000000, NULL);
	cancel = timer_set(NULL, NULL);
	pprocess_signal_clear_pending(uk_pprocess_current(), SIGALRM);
	restore = timer_mask(SIG_SETMASK, old_mask, NULL);

	UK_TEST_EXPECT_ZERO(mask);
	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT_SNUM_EQ(first, SIGALRM);
	UK_TEST_EXPECT_SNUM_EQ(second, SIGALRM);
	UK_TEST_EXPECT_ZERO(cancel);
	UK_TEST_EXPECT_ZERO(restore);
}

static __sz signal_limit(__sz limit)
{
	struct uk_signal_pdesc *signal = uk_pprocess_current()->signal;
	unsigned long flags = pprocess_lock_acquire();
	__sz previous = signal->queued_max;

	signal->queued_max = limit;
	pprocess_lock_release(flags);
	return previous;
}

UK_TESTCASE(posix_itimer, full_signal_queue_delays_the_signal)
{
	const struct itimerval value = { .it_value.tv_usec = 20000 };
	uk_sigset_t old_mask = 0;
	long mask, set, full, freed, again, restore;
	__sz limit;

	mask = timer_mask(SIG_BLOCK, ALARM_MASK, &old_mask);
	limit = signal_limit(0);
	set = timer_set(&value, NULL);
	full = timer_wait(100000000, NULL);
	signal_limit(limit);
	freed = timer_wait(500000000, NULL);
	again = timer_wait(50000000, NULL);
	restore = timer_mask(SIG_SETMASK, old_mask, NULL);

	UK_TEST_EXPECT_ZERO(mask);
	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT_SNUM_EQ(full, -EAGAIN);
	UK_TEST_EXPECT_SNUM_EQ(freed, SIGALRM);
	UK_TEST_EXPECT_SNUM_EQ(again, -EAGAIN);
	UK_TEST_EXPECT_ZERO(restore);
}

static void timer_handler(int signum __unused)
{
}

UK_TESTCASE(posix_itimer, timer_signal_interrupts_nanosleep)
{
	const struct kern_sigaction act = { .ks_handler = timer_handler };
	const struct itimerval timer = { .it_value.tv_usec = 150000 };
	const struct timespec req = { .tv_sec = 2 };
	struct timespec rem = { 0 };
	struct kern_sigaction old_action;
	uk_sigset_t old_mask = 0;
	__nsec deadline, before, after;
	long action, mask, set, sleep, cancel, pending, restore;

	action = uk_syscall_r_rt_sigaction(SIGALRM, (long)&act,
					   (long)&old_action, sizeof(old_mask));
	mask = timer_mask(SIG_UNBLOCK, ALARM_MASK, &old_mask);
	set = timer_set(&timer, NULL);
	deadline = timer_deadline();
	before = ukplat_monotonic_clock();
	sleep = uk_syscall_r_nanosleep((long)&req, (long)&rem);
	after = ukplat_monotonic_clock();
	cancel = timer_set(NULL, NULL);
	pending = timer_wait(0, NULL);
	pprocess_signal_clear_pending(uk_pprocess_current(), SIGALRM);
	restore = timer_mask(SIG_SETMASK, old_mask, NULL);
	if (!action)
		restore |= uk_syscall_r_rt_sigaction(SIGALRM, (long)&old_action,
						    0, sizeof(old_mask));

	UK_TEST_EXPECT_ZERO(action);
	UK_TEST_EXPECT_ZERO(mask);
	UK_TEST_EXPECT_ZERO(set);
	UK_TEST_EXPECT(before < deadline);
	UK_TEST_EXPECT(after >= deadline);
	UK_TEST_EXPECT_SNUM_EQ(sleep, -EINTR);
	UK_TEST_EXPECT(rem.tv_sec || rem.tv_nsec);
	UK_TEST_EXPECT_ZERO(cancel);
	UK_TEST_EXPECT_SNUM_EQ(pending, SIGALRM);
	UK_TEST_EXPECT_ZERO(restore);
}

uk_testsuite_register(posix_itimer, NULL);
