/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <signal.h>
#include <stdlib.h>
#include <sys/time.h>

#include <uk/essentials.h>
#include <uk/plat/time.h>
#include <uk/syscall.h>
#include <uk/timeutil.h>

#if !CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include <uk/sched.h>
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include "process.h"
#include "signal.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
UK_LLSYSCALL_R_DEFINE(int, rt_sigtimedwait,
		      const uk_sigset_t *, set,
		      siginfo_t *, info,
		      const struct timespec *, timeout,
		      size_t, sigsetsize)
{
	__nsec deadline = __NSEC_MAX;
	struct posix_thread *pthread;
	struct uk_signal *sig;
	uk_sigset_t wait_set;
	__nsec now;
	int rc;

	if (unlikely(!set))
		return -EINVAL;

	if (unlikely(sigsetsize != sizeof(sigset_t)))
		return -EINVAL;

	if (timeout) {
		if (unlikely(!(uk_time_spec_canonical(timeout) &&
			       uk_time_spec_positive(timeout))))
			return -EINVAL;
		/* Too long for the clock means without a limit */
		now = ukplat_monotonic_clock();
		if ((__nsec)timeout->tv_sec <
		    ukarch_time_nsec_to_sec(__SNSEC_MAX - now))
			deadline = now + uk_time_spec_to_nsec(timeout);
	}

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	/* It is not possible to wait for SIGKILL & SIGSTOP */
	uk_sigcopyset(&wait_set, set);
	uk_sigdelset(&wait_set, SIGKILL);
	uk_sigdelset(&wait_set, SIGSTOP);

	rc = pprocess_signal_wait_set(pthread, &wait_set, deadline, &sig);
	if (rc)
		return rc;

	rc = sig->siginfo.si_signo;
	if (info)
		*info = sig->siginfo;
	uk_signal_free(sig);
	return rc;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
UK_LLSYSCALL_R_DEFINE(int, rt_sigtimedwait,
		      const uk_sigset_t *, set,
		      siginfo_t *, info,
		      const struct timespec *, timeout,
		      size_t, sigsetsize)
{
	struct uk_thread *current = uk_thread_current();
	__nsec deadline = 0;

	if (timeout) {
		if (unlikely(!(uk_time_spec_canonical(timeout) &&
			       uk_time_spec_positive(timeout))))
			return -EINVAL;
		deadline = ukplat_monotonic_clock() +
			ukarch_time_sec_to_nsec(timeout->tv_sec) +
			timeout->tv_nsec;
	}

	/* We currently never return a signal */
	uk_thread_block_interruptible_until(current, (__snsec)deadline);
	uk_sched_yield();
	if (uk_thread_is_interrupted(current)) {
		uk_thread_clear_interrupted(current);
		return -EINTR;
	}

	/* If this ever returns without a timeout then just return an EINTR to
	 * not confuse the application
	 */
	return timeout ? -EAGAIN : -EINTR;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
