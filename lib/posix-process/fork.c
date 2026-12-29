/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>

#include <uk/essentials.h>
#include <uk/print.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/vmem/process.h>

#include "process.h"

static inline bool vas_is_private(struct uk_vas *vas, __uptr addr)
{
	return addr >= vas->range_start && addr < vas->range_end;
}

int pprocess_fork_check(__u64 flags, __uptr stack, __uptr tls)
{
	struct posix_process *pprocess = uk_pprocess_current();
	struct uk_vas *vas;

	UK_ASSERT(pprocess);

	/* Threads and shared signal handlers need shared memory */
	if (unlikely(flags & (CLONE_THREAD | CLONE_SIGHAND)))
		return -EINVAL;

	if (unlikely(flags & CLONE_VFORK)) {
		uk_pr_err("CLONE_VFORK without CLONE_VM is not supported\n");
		return -ENOTSUP;
	}

	vas = pprocess->vas;
	if (unlikely(!vas || vas != uk_vas_get_active())) {
		uk_pr_err("Cannot fork pid %d in the kernel address space\n",
			  pprocess->pid);
		return -ENOTSUP;
	}

	/* The kernel address space is not copied. Parent and child would
	 * overwrite each other's data there.
	 */
	if (unlikely(!vas_is_private(vas, stack) ||
		     (tls && !vas_is_private(vas, tls)))) {
		uk_pr_err("Cannot fork pid %d with a stack or TLS in the kernel address space\n",
			  pprocess->pid);
		return -ENOTSUP;
	}
#if CONFIG_LIBPOSIX_PROCESS_BRK
	if (unlikely(pprocess->brk_ctx.base &&
		     !vas_is_private(vas, (__uptr)pprocess->brk_ctx.base))) {
		uk_pr_err("Cannot fork pid %d with a heap in the kernel address space\n",
			  pprocess->pid);
		return -ENOTSUP;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

	return 0;
}

int pprocess_fork_vas(struct posix_process *child,
		      struct posix_process *parent)
{
	struct uk_vas *vas;
	int rc;

#if CONFIG_LIBPOSIX_PROCESS_BRK
	/* The break of the child must match its copy of the heap */
	if (parent->brk_ctx.base)
		uk_mutex_lock(&parent->brk_ctx.mtx);
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

	rc = uk_vas_clone_process(parent->vas, &vas);
	if (likely(!rc)) {
		pprocess_set_vas(child, vas);
		uk_vas_put(vas);
	}

#if CONFIG_LIBPOSIX_PROCESS_BRK
	if (parent->brk_ctx.base) {
		if (likely(!rc)) {
			uk_mutex_init_config(&child->brk_ctx.mtx,
					     UK_MUTEX_CONFIG_RECURSE);
			child->brk_ctx.base = parent->brk_ctx.base;
			child->brk_ctx.pos = parent->brk_ctx.pos;
		}
		uk_mutex_unlock(&parent->brk_ctx.mtx);
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

	return rc;
}

int pprocess_fork_set_tid(struct uk_thread *child, pid_t *tid)
{
	struct uk_thread *current = uk_thread_current();
	struct uk_vas *vas = current->vas;
	int rc;

	/* The scheduler must return to the VAS of the child if the store has
	 * to wait. The caller keeps the own VAS alive.
	 */
	rc = uk_thread_set_vas(current, child->vas);
	if (unlikely(rc))
		return rc;

	__atomic_store_n(tid, ukthread2tid(child), __ATOMIC_RELAXED);

	rc = uk_thread_set_vas(current, vas);
	if (unlikely(rc))
		UK_CRASH("Failed to return to address space %p (%d)\n",
			 vas, rc);
	return 0;
}

UK_LLSYSCALL_R_E_DEFINE(pid_t, fork)
{
	struct clone_args cl_args = {0};

	cl_args.exit_signal = SIGCHLD;

	return uk_clone(&cl_args, sizeof(cl_args), execenv);
}
