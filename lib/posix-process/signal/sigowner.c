/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors. All rights reserved. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <uk/process/sigowner.h>

#include "signal.h"

static bool sigowner_exists_locked(struct uk_sigowner owner)
{
	switch (owner.type) {
	case F_OWNER_TID:
		return tid2pthread(owner.id);
	case F_OWNER_PID:
		return pid2pprocess(owner.id);
	default:
		return pprocess_group_member_locked(owner.id);
	}
}

int uk_sigowner_acquire(struct uk_sigowner owner)
{
	unsigned long flags;
	int rc = 0;

	if (unlikely(owner.type != F_OWNER_TID && owner.type != F_OWNER_PID &&
		     owner.type != F_OWNER_PGRP))
		return -EINVAL;
	if (!owner.id)
		return 0;

	flags = pprocess_lock_acquire();
	if (sigowner_exists_locked(owner))
		pprocess_id_get_locked(owner.id);
	else
		rc = -ESRCH;
	pprocess_lock_release(flags);
	return rc;
}

void uk_sigowner_release(struct uk_sigowner owner)
{
	unsigned long flags;

	if (!owner.id)
		return;

	flags = pprocess_lock_acquire();
	pprocess_id_put_locked(owner.id);
	pprocess_lock_release(flags);
}

pid_t uk_sigowner_getid(struct uk_sigowner owner)
{
	unsigned long flags;

	if (!owner.id)
		return 0;

	flags = pprocess_lock_acquire();
	if (!sigowner_exists_locked(owner))
		owner.id = 0;
	pprocess_lock_release(flags);
	return owner.id;
}

static void sigowner_signal_thread(pid_t tid, int signum)
{
	struct uk_signal *sig = uk_signal_alloc(uk_alloc_get_default());
	struct posix_process *process = NULL;
	struct posix_thread *thread;
	unsigned long flags;
	int rc = 0;

	if (sig) {
		sig->siginfo.si_signo = signum;
		sig->siginfo.si_code = SI_KERNEL;
	}
	flags = pprocess_lock_acquire();
	thread = tid2pthread(tid);
	if (thread && !uk_list_empty(&thread->thread_list_entry)) {
		process = thread->process;
		rc = pprocess_signal_send_locked(process, thread, sig);
	}
	pprocess_lock_release(flags);
	pprocess_signal_send_finish(process, sig, signum, rc);
}

void uk_sigowner_signal(struct uk_sigowner owner, int signum)
{
	siginfo_t info = { .si_code = SI_KERNEL };

	if (!owner.id)
		return;

	switch (owner.type) {
	case F_OWNER_TID:
		sigowner_signal_thread(owner.id, signum);
		break;
	case F_OWNER_PID:
		pprocess_signal_process_do(owner.id, signum, &info);
		break;
	default:
		pprocess_signal_group_do(owner.id, signum, &info);
		break;
	}
}
