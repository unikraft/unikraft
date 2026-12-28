/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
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

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	if (unlikely(sigsetsize != sizeof(uk_sigset_t)))
		return -EINVAL;

	if (unlikely(!mask))
		return -EFAULT;

	/* It is not possible to block SIGKILL & SIGSTOP */
	uk_sigcopyset(&suspend_mask, mask);
	uk_sigdelset(&suspend_mask, SIGKILL);
	uk_sigdelset(&suspend_mask, SIGSTOP);

	/* Temporarily replace mask. The handler runs when the system call
	 * returns, only then the original mask can be restored.
	 */
	pthread->signal->saved_mask = pthread->signal->mask;
	pthread->signal->mask = suspend_mask;
	pthread->signal->restore_mask = true;

	pprocess_signal_wait(pthread);

#if !CONFIG_LIBSYSCALL_SHIM
	pprocess_signal_restore_mask(pthread);
#endif /* !CONFIG_LIBSYSCALL_SHIM */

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
