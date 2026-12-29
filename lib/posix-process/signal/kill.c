/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <sys/types.h>
#include <uk/syscall.h>

#include "signal.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
UK_SYSCALL_R_DEFINE(int, kill, pid_t, pid, int, signum)
{
	if (pid > 0)
		return pprocess_signal_process_do(pid, signum, NULL);
	if (pid == INT_MIN) /* there is no such group */
		return -ESRCH;
	return pprocess_signal_group_do(pid == -1 ? pid : -pid, signum, NULL);
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
UK_SYSCALL_R_DEFINE(int, kill, pid_t, pid, int, signum)
{
	UK_WARN_STUBBED();
	return 0;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
