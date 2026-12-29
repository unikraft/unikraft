/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/errptr.h>
#include <uk/plat/time.h>
#include <uk/posix-fd.h>
#include <uk/posix-timerfd.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/timeutil.h>

UK_TESTCASE(posix_timerfd_deadline, large_relative_and_absolute_timers)
{
	const struct itimerspec request = { .it_value.tv_sec = __SNSEC_MAX };
	struct itimerspec current;
	struct uk_file *f = uk_timerfile_create(CLOCK_MONOTONIC);
	const int flags[] = { 0, TFD_TIMER_ABSTIME };
	const time_t far = ukarch_time_nsec_to_sec(__SNSEC_MAX) / 2;

	UK_TEST_EXPECT(!PTRISERR(f));
	if (PTRISERR(f))
		return;
	for (unsigned int i = 0; i < ARRAY_SIZE(flags); i++) {
		int ret = uk_sys_timerfd_settime(f, flags[i], &request, NULL);

		current = (struct itimerspec){ 0 };
		UK_TEST_EXPECT_ZERO(ret);
		UK_TEST_EXPECT_ZERO(uk_sys_timerfd_gettime(f, &current));
		UK_TEST_EXPECT_SNUM_GT(current.it_value.tv_sec, far);
		UK_TEST_EXPECT_ZERO(uk_file_poll_immediate(f, UKFD_POLLIN));
	}
	uk_file_release(f);
}

UK_TESTCASE(posix_timerfd_deadline, large_interval_stays_periodic)
{
	const struct itimerspec request = {
		.it_value.tv_nsec = 1,
		.it_interval.tv_sec = 1ULL << 55,
	};
	struct itimerspec current = { 0 };
	struct uk_file *f = uk_timerfile_create(CLOCK_MONOTONIC);

	UK_TEST_EXPECT(!PTRISERR(f));
	if (PTRISERR(f))
		return;
	UK_TEST_EXPECT_ZERO(uk_sys_timerfd_settime(f, TFD_TIMER_ABSTIME,
						   &request, NULL));
	UK_TEST_EXPECT_ZERO(uk_sys_timerfd_gettime(f, &current));
	UK_TEST_EXPECT_SNUM_GT(current.it_value.tv_sec,
			       ukarch_time_nsec_to_sec(__SNSEC_MAX) / 2);
	UK_TEST_EXPECT_SNUM_LE(current.it_value.tv_sec,
			       ukarch_time_nsec_to_sec(__SNSEC_MAX));
	uk_file_release(f);
}

static struct uk_thread *timerfd_worker(const struct uk_file *f)
{
	struct uk_thread *t;

	uk_sched_foreach_thread(uk_sched_current(), t)
		if (t->priv == f->node)
			return t;
	return NULL;
}

UK_TESTCASE(posix_timerfd_deadline, large_absolute_timer_caps_wakeup)
{
	const struct itimerspec request = { .it_value.tv_sec = __SNSEC_MAX };
	struct uk_file *f = uk_timerfile_create(CLOCK_MONOTONIC);
	struct uk_thread *worker;
	__nsec stop;
	int ret;

	UK_TEST_EXPECT(!PTRISERR(f));
	if (PTRISERR(f))
		return;
	worker = timerfd_worker(f);
	UK_TEST_EXPECT_NOT_NULL(worker);
	if (worker) {
		ret = uk_sys_timerfd_settime(f, TFD_TIMER_ABSTIME, &request,
					     NULL);
		stop = ukplat_monotonic_clock() + ukarch_time_msec_to_nsec(100);
		while (uk_thread_is_runnable(worker) &&
		       ukplat_monotonic_clock() < stop)
			uk_sched_yield();
		UK_TEST_EXPECT_ZERO(ret);
		UK_TEST_EXPECT(!uk_thread_is_runnable(worker));
		UK_TEST_EXPECT_SNUM_EQ(worker->wakeup_time, __SNSEC_MAX);
	}
	uk_file_release(f);
}

uk_testsuite_register(posix_timerfd_deadline, NULL);
