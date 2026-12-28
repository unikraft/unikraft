/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Process groups and sessions
 *
 * Groups select processes for kill() and wait(). Sessions only limit which
 * groups a process can join: There is no controlling terminal.
 */

#include <errno.h>
#include <sys/types.h>

#include <uk/process.h>
#include <uk/syscall.h>

#include "process.h"

void pprocess_groups_join_locked(struct posix_process *process)
{
	struct posix_process *parent = process->parent;

	process->pgid = parent ? parent->pgid : process->pid;
	process->sid = parent ? parent->sid : process->pid;
	pprocess_group_id_get_locked(process->pgid);
	pprocess_group_id_get_locked(process->sid);
}

void pprocess_groups_leave_locked(struct posix_process *process)
{
	pprocess_group_id_put_locked(process->pgid);
	pprocess_group_id_put_locked(process->sid);
}

static void groups_set_pgid_locked(struct posix_process *process, pid_t pgid)
{
	pprocess_group_id_get_locked(pgid);
	pprocess_group_id_put_locked(process->pgid);

	/* A parent can wait for a child in either of the two groups */
	pprocess_wake_waiters_locked(process);
	process->pgid = pgid;
	pprocess_wake_waiters_locked(process);
}

/* All members of a group are in the same session */
static struct posix_process *groups_find_member_locked(pid_t pgid)
{
	struct posix_process *process;

	uk_pprocess_foreach(process)
		if (process->pgid == pgid)
			return process;
	return NULL;
}

/* The caller, or the process with the given PID or with a thread of this TID */
static struct posix_process *groups_find_process_locked(pid_t pid)
{
	struct posix_process *process;

	if (!pid)
		return pthread_self ? pthread_self->process : NULL;

	process = pid2pprocess(pid);
	return process ? process : tid2pprocess(pid);
}

static pid_t groups_getpgid(pid_t pid)
{
	struct posix_process *process;
	unsigned long flags;
	pid_t pgid;

	flags = pprocess_lock_acquire();
	process = groups_find_process_locked(pid);
	pgid = process ? process->pgid : -ESRCH;
	pprocess_lock_release(flags);

	return pgid;
}

UK_SYSCALL_R_DEFINE(pid_t, getpgid, pid_t, pid)
{
	return groups_getpgid(pid);
}

UK_SYSCALL_R_DEFINE(pid_t, getpgrp)
{
	return groups_getpgid(0);
}

UK_SYSCALL_R_DEFINE(pid_t, getsid, pid_t, pid)
{
	struct posix_process *process;
	unsigned long flags;
	pid_t sid;

	flags = pprocess_lock_acquire();
	process = groups_find_process_locked(pid);
	sid = process ? process->sid : -ESRCH;
	pprocess_lock_release(flags);

	return sid;
}

static int groups_setpgid_locked(struct posix_process *this_process,
				 pid_t pid, pid_t pgid)
{
	struct posix_process *process, *member;

	process = pid2pprocess(pid);
	if (!process)
		return tid2pprocess(pid) ? -EINVAL : -ESRCH;

	if (process->parent == this_process) {
		if (process->sid != this_process->sid)
			return -EPERM;
		if (process->execed)
			return -EACCES;
	} else if (process != this_process) {
		return -ESRCH;
	}

	/* A session leader stays in its group */
	if (process->sid == process->pid)
		return -EPERM;

	/* Start a new group or join one of the session */
	if (pgid != pid) {
		member = groups_find_member_locked(pgid);
		if (!member || member->sid != this_process->sid)
			return -EPERM;
	}

	groups_set_pgid_locked(process, pgid);
	return 0;
}

UK_SYSCALL_R_DEFINE(int, setpgid, pid_t, pid, pid_t, pgid)
{
	struct posix_process *this_process = uk_pprocess_current();
	unsigned long flags;
	int rc;

	if (unlikely(pgid < 0))
		return -EINVAL;

	if (!pid)
		pid = this_process->pid;
	if (!pgid)
		pgid = pid;

	flags = pprocess_lock_acquire();
	rc = groups_setpgid_locked(this_process, pid, pgid);
	pprocess_lock_release(flags);

	return rc;
}

UK_SYSCALL_R_DEFINE(pid_t, setsid)
{
	struct posix_process *this_process = uk_pprocess_current();
	pid_t pid = this_process->pid;
	unsigned long flags;

	flags = pprocess_lock_acquire();
	/* The group of a leader must not be in two sessions */
	if (groups_find_member_locked(pid)) {
		pprocess_lock_release(flags);
		return -EPERM;
	}

	groups_set_pgid_locked(this_process, pid);
	pprocess_group_id_get_locked(pid);
	pprocess_group_id_put_locked(this_process->sid);
	this_process->sid = pid;
	pprocess_lock_release(flags);

	return pid;
}
