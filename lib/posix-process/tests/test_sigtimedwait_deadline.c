/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <signal.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/timeutil.h>

#include "../signal/signal.h"
#include "../../uktimeconv/tests/deadline_probe.h"

static void release_sigtimedwait(struct deadline_probe *probe)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	uk_semaphore_up(probe->arg);
#else
	uk_thread_wake(probe->target);
#endif
}

UK_TESTCASE(posix_sigtimedwait, caps_large_timeout)
{
	const struct timespec requests[] = {
		{ .tv_sec = __SNSEC_MAX },
		{ .tv_sec = 1ULL << 55 },
		uk_time_spec_from_nsec(__SNSEC_MAX),
	};
	const uk_sigset_t mask = (uk_sigset_t)1 << (SIGUSR1 - 1);
	void *release_arg = NULL;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	struct posix_thread *self = uk_pthread_current();
	uk_sigset_t saved;

	UK_TEST_EXPECT(self && self->signal);
	if (!self || !self->signal)
		return;
	saved = self->signal->sigwait_set;
	release_arg = &self->signal->pending_semaphore;
#endif

	for (unsigned int i = 0; i < ARRAY_SIZE(requests); i++) {
		struct deadline_probe probe;
		const long timeout = (long)&requests[i];
		siginfo_t info;
		long ret;

		if (!deadline_probe_start(&probe, release_sigtimedwait,
					  release_arg)) {
			UK_TEST_EXPECT(false);
			return;
		}
		ret = uk_syscall_r_rt_sigtimedwait((long)&mask, (long)&info,
						   timeout, sizeof(sigset_t));
		deadline_probe_end(&probe);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
		self->signal->sigwait_set = saved;
#endif
		UK_TEST_EXPECT_SNUM_EQ(probe.observed, __SNSEC_MAX);
		UK_TEST_EXPECT_SNUM_EQ(ret, -EAGAIN);
	}
}

uk_testsuite_register(posix_sigtimedwait, NULL);
