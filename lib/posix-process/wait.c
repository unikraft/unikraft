/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <uk/syscall.h>

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS
#include <uk/process.h>
#include <uk/sched.h>

#include "process.h"
#include "signal/siginfo.h"

#define PPROCESS_STATE_CHANGED(_pp, _state)				  \
	(((_state) & WEXITED) && ((_pp)->state == POSIX_PROCESS_EXITED || \
				(_pp)->state == POSIX_PROCESS_KILLED))

static inline
struct posix_process *pprocess_state_changed(struct posix_process *pproc,
					     int state)
{
	UK_ASSERT(pproc);
	return (PPROCESS_STATE_CHANGED(pproc, state)) ? pproc : NULL;
}

/* Look for a child with a changed state. If pgid is not zero, only the children
 * in this group count. Without such a child, exists is set to false.
 */
static inline
struct posix_process *pprocess_child_state_changed(struct posix_process *parent,
						   pid_t pgid, int state,
						   bool *exists)
{
	struct posix_process *pchild, *pchildn;
	struct posix_process *pproc;

	*exists = false;
	uk_pprocess_foreach_child(parent, pchild, pchildn) {
		if (pgid && pchild->pgid != pgid)
			continue;
		*exists = true;
		if ((pproc = pprocess_state_changed(pchild, state)))
			return pproc;
	}
	return NULL;
}

static void pprocess_reap(struct posix_process *pprocess)
{
	UK_ASSERT(pprocess);
	UK_ASSERT(uk_list_empty(&pprocess->threads));

	pprocess_release(pprocess);
}

/* Wait helper
 *
 * @param pid: child pid to wait for, -1 for any, or zero for any in the group
 * @param pgid: process group if pid is zero, or zero for the one of the caller
 * @param opt: same as waitid()
 * @return child pid, zero if no waitable, negative value on error
 */
static int pprocess_wait(pid_t pid, pid_t pgid, siginfo_t *si, int opt)
{
	struct posix_process *waitable, *child, *reap = NULL;
	struct posix_process *this_process;
	struct posix_thread *this_thread;
	unsigned long flags;
	bool exists;
	int ret;

	UK_ASSERT(pid >= -1);
	UK_ASSERT(pgid >= 0 && (!pid || !pgid));
	UK_ASSERT(si);

	this_thread = uk_pthread_current();
	UK_ASSERT(this_thread);

	this_process = this_thread->process;
	UK_ASSERT(this_process);

	for (;;) {
		/* An exiting child changes its state under the same lock. It
		 * either is found here or finds this thread waiting.
		 */
		flags = pprocess_lock_acquire();
		if (!pid && !pgid)
			pgid = this_process->pgid;
		this_thread->wait_pid = pid;
		this_thread->wait_pgid = pgid;
		this_thread->state = POSIX_THREAD_BLOCKED_WAIT;

		/* Find process with changed state. No change means that
		 * the state change happened to a different child, or that
		 * another thread was faster, so we check the children again.
		 */
		if (pid > 0) {
			child = pid2pprocess(pid);
			/* Child does not exist or not our child. This also
			 * covers the case where the process chose to ignore
			 * SIGCHLD or set SA_NOCLDWAIT and therefore _exit()
			 * terminated it without further ado.
			 */
			if (unlikely(!child || child->parent != this_process)) {
				ret = -ECHILD;
				break;
			}
			waitable = pprocess_state_changed(child, opt);
		} else { /* any, or any in the group */
			waitable = pprocess_child_state_changed(this_process,
								pgid, opt,
								&exists);
			if (!exists) {
				ret = -ECHILD;
				break;
			}
		}

		if (waitable) {
			ret = waitable->pid;
			set_siginfo_wait(waitable, si);
			if (!(opt & WNOWAIT)) {
				/* No other thread may find it from here on */
				uk_list_del_init(&waitable->child_list_entry);
				waitable->parent = NULL;
				reap = waitable;
			}
			break;
		}

		if (opt & WNOHANG) {
			ret = 0;
			break;
		}
		if (uk_thread_is_interrupted(this_thread->thread)) {
			uk_thread_clear_interrupted(this_thread->thread);
			ret = uk_syscall_request_restart(false);
			break;
		}

		/* Publish the sleep under the child-state notification lock. */
		uk_thread_block_interruptible_until(this_thread->thread, 0);
		pprocess_lock_release(flags);
		uk_sched_yield();
	}

	this_thread->state = POSIX_THREAD_RUNNING;
	pprocess_lock_release(flags);
	if (reap)
		pprocess_reap(reap);
	return ret;
}

UK_SYSCALL_R_DEFINE(pid_t, wait4, pid_t, pid,
		    int *, wstatus, int, options,
		    struct rusage *, rusage)
{
	siginfo_t si;
	int ret;

	if (options)
		if (unlikely(!(options & (WNOHANG | WUNTRACED | WCONTINUED))))
			return -EINVAL;

	if (pid == INT_MIN) /* there is no such group */
		return -ESRCH;

	if (pid < -1)
		ret = pprocess_wait(0, -pid, &si, options | WEXITED);
	else
		ret = pprocess_wait(pid, 0, &si, options | WEXITED);

	if (ret > 0 && wstatus) {
		if (si.si_code == CLD_KILLED)
			*wstatus = si.si_status;
		else /* CLD_EXITED */
			*wstatus = si.si_status << 8;
	}

	return ret;
}

UK_LLSYSCALL_R_DEFINE(int, waitid, idtype_t, idtype, id_t, id,
		      siginfo_t *, infop, int, options,
		      struct rusage * __unused, rusage)
{
	siginfo_t si = { 0 };
	int ret;

	if (unlikely(options & ~(WEXITED | WSTOPPED | WCONTINUED |
				 WNOHANG | WNOWAIT)))
		return -EINVAL;
	if (unlikely(!(options & (WEXITED | WSTOPPED | WCONTINUED))))
		return -EINVAL;

	switch (idtype) {
	case P_PID:
		if ((pid_t)id <= 0)
			return -EINVAL;
		ret = pprocess_wait(id, 0, &si, options);
		break;
	case P_PGID:
		if ((pid_t)id < 0)
			return -EINVAL;
		ret = pprocess_wait(0, id, &si, options);
		break;
	case P_PIDFD:
		return -ENOTSUP;
	case P_ALL:
		ret = pprocess_wait(-1, 0, &si, options);
		break;
	default:
		return -EINVAL;
	}

	if (ret < 0)
		return ret;
	/* Linux also permits a NULL result pointer and returns zero. */
	if (infop)
		*infop = si;
	return 0;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */
UK_SYSCALL_R_DEFINE(pid_t, wait4, pid_t, pid,
		    int *, wstatus, int, options,
		    struct rusage *, rusage)
{
	return -ECHILD;
}

UK_LLSYSCALL_R_DEFINE(int, waitid, idtype_t, idtype, id_t, id,
		      siginfo_t *, infop, int, options,
		      struct rusage *, rusage)
{
	return -ECHILD;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */

#if UK_LIBC_SYSCALLS
pid_t wait3(int *wstatus, int options, struct rusage *rusage)
{
	return uk_syscall_e_wait4((long)-1, (long)wstatus,
				  (long)options, (long)rusage);
}

int waitpid(pid_t pid, int *wstatus, int options)
{
	return uk_syscall_e_wait4((long)pid, (long)wstatus,
				  (long)options, (long)NULL);
}

int wait(int *wstatus)
{
	return uk_syscall_e_wait4((long)-1, (long)wstatus,
				  (long)0x0, (long)NULL);
}

int waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options)
{
	return uk_syscall_e_waitid((long)idtype, (long)id, (long)infop,
				   (long)options, (long)NULL);
}
#endif /* !UK_LIBC_SYSCALLS */
