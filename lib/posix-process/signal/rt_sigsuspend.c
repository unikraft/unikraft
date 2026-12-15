/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <signal.h>
#include <sys/types.h>
#include <uk/syscall.h>

#include "signal.h"
#include "sigset.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
UK_LLSYSCALL_R_DEFINE(int, rt_sigsuspend,
		      const uk_sigset_t *, mask,
		      size_t, sigsetsize)
{
	struct posix_thread *pthread;
	uk_sigset_t suspend_mask;
	uk_sigset_t saved_mask;

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	if (unlikely(sigsetsize != sizeof(uk_sigset_t)))
		return -EINVAL;

	/* It is not possible to block SIGKILL & SIGSTOP */
	uk_sigcopyset(&suspend_mask, mask);
	uk_sigdelset(&suspend_mask, SIGKILL);
	uk_sigdelset(&suspend_mask, SIGSTOP);

	/* Temporarily replace mask */
	saved_mask = pthread->signal->mask;
	pthread->signal->mask = suspend_mask;

	/* Wait until a signal is pending that the temporary mask lets
	 * through. Such a signal may have been queued already, while it
	 * was blocked by the original mask. The semaphore may also carry
	 * stale counts from earlier wake-ups, so re-check after each.
	 */
	while (!pprocess_signal_has_deliverable(pthread)) {
		pthread->state = POSIX_THREAD_BLOCKED_SIGNAL;
		uk_semaphore_down(&pthread->signal->deliver_semaphore);
		pthread->state = POSIX_THREAD_RUNNING;
	}

	/* The signal is delivered at syscall exit with the temporary mask
	 * in effect; the original mask is restored afterwards.
	 */
	pthread->signal->sigsuspend_saved_mask = saved_mask;
	pthread->signal->sigsuspend_restore = true;

	return -EINTR;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
UK_LLSYSCALL_R_DEFINE(int, rt_sigsuspend,
		      const uk_sigset_t *, mask,
		      size_t, sigsetsize)
{
	UK_WARN_STUBBED();
	return -EINTR;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
