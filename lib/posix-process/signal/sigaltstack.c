/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <signal.h>

#include <uk/lcpu.h>
#include <uk/process.h>
#include <uk/syscall.h>

#include "signal.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
UK_SYSCALL_R_E_DEFINE(int, sigaltstack, const stack_t *, ss,
		      stack_t *, old_ss)
{
	struct posix_thread *thread = uk_pthread_current();
	unsigned int flags;
	__uptr sp;
	stack_t old, next;

	if (unlikely(!thread))
		return -ESRCH;
	old = thread->signal->altstack;
	sp = uk_lcpu_regs_get(execenv->regs, SP);
	old.ss_flags = pprocess_signal_altstack_flags(&old, sp);

	if (ss) {
		if (old.ss_flags & SS_ONSTACK)
			return -EPERM;

		next = *ss;
		flags = (unsigned int)next.ss_flags & ~SS_AUTODISARM;
		switch (flags) {
		case SS_DISABLE:
			next.ss_sp = NULL;
			next.ss_size = 0;
			break;
		case SS_ONSTACK:
		case 0:
			if (next.ss_size < MINSIGSTKSZ)
				return -ENOMEM;
			next.ss_flags &= ~SS_ONSTACK;
			break;
		default:
			return -EINVAL;
		}
		thread->signal->altstack = next;
	}

	if (old_ss)
		*old_ss = old;
	return 0;
}

#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */

UK_SYSCALL_R_DEFINE(int, sigaltstack, const stack_t *, ss,
		    stack_t *, old_ss)
{
	UK_WARN_STUBBED();
	return 0;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
