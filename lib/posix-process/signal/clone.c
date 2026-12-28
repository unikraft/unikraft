/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/config.h>
#include <uk/lcpu.h>
#include <uk/process.h>
#include <uk/print.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL

#include "signal.h"

static
int uk_posix_clone_sighand(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	const struct clone_args *cl_args;
	struct posix_process *pp; /* parent process */
	struct posix_process *cp; /* child process */
	struct posix_thread *pt; /* parent thread */
	struct posix_thread *ct; /* child thread */
	struct uk_sigaction *old;
	unsigned long flags;
	pid_t ppid; /* parent pid */
	pid_t cpid; /* child pid */
	int signum;

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);
	UK_ASSERT(event_data->cl_args);
	UK_ASSERT(event_data->child);

	cl_args = event_data->cl_args;

	cpid = ukthread2pid(event_data->child);
	cp = pid2pprocess(cpid);

	if (event_data->parent) {
		ppid = ukthread2pid(event_data->parent);
		pp = pid2pprocess(ppid);
		pt = tid2pthread(ukthread2tid(event_data->parent));
	} else {
		pp = __NULL;
		pt = __NULL;
	}

	ct = tid2pthread(ukthread2tid(event_data->child));

	/* CLONE_SIGHAND and CLONE_CLEAR_SIGHAND should not be together */
	if (unlikely((cl_args->flags & (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND))
		     == (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)))
		return -EINVAL;

	/* CLONE_SIGHAND requires CLONE_VM */
	if (unlikely((cl_args->flags & CLONE_SIGHAND) &&
		     !(cl_args->flags & CLONE_VM)))
		return -EINVAL;

	/* CLONE_THREAD requires CLONE_SIGHAND */
	if (unlikely((cl_args->flags & CLONE_THREAD) &&
		     !(cl_args->flags & CLONE_SIGHAND)))
		return -EINVAL;

	/* The thread and its process already have initialized signal
	 * descriptors, see pprocess_create_pthread() and pprocess_create()
	 */
	UK_ASSERT(ct->signal);
	UK_ASSERT(cp->signal);

	/* fork(2), pthread_create(3): The child inherits a copy of the signal
	 * mask of the calling thread.
	 */
	if (pt)
		uk_sigcopyset(&ct->signal->mask, &pt->signal->mask);

	/* If CLONE_THREAD was passed, the child is assigned to the
	 * calling process, so no further action is required.
	 */
	if (cl_args->flags & CLONE_THREAD)
		return 0;

	/* CLONE_CLEAR_SIGHAND: Reset child's signal dispositions to default. */
	if (!pp || (cl_args->flags & CLONE_CLEAR_SIGHAND)) {
		uk_pr_debug("CLONE_SIGHAND: pid %d gets default signal dispositions\n",
			    cpid);

		pprocess_signal_foreach(signum)
			pprocess_signal_sigaction_clear(KERN_SIGACTION(cp, signum));

	/* CLONE_SIGHAND: Inherit a reference of the parent's signal handler
	 *                table.
	 */
	} else if (cl_args->flags & CLONE_SIGHAND) {
		uk_pr_debug("CLONE_SIGHAND: pid %d gets a reference of the parent's handlers\n",
			    cpid);
		old = cp->signal->sigaction;
		flags = pprocess_lock_acquire();
		pprocess_signal_sigaction_acquire(pp->signal->sigaction);
		cp->signal->sigaction = pp->signal->sigaction;
		pprocess_lock_release(flags);
		pprocess_signal_sigaction_release(old);
	/* Default: Iherit a copy of the parent's signal dispositions. */
	} else {
		uk_pr_debug("pid %d gets a copy of the parent's handlers\n",
			    cpid);

		/* The table of the child keeps its allocator and references */
		flags = pprocess_lock_acquire();
		memcpy(cp->signal->sigaction->ks, pp->signal->sigaction->ks,
		       sizeof(cp->signal->sigaction->ks));
		pprocess_lock_release(flags);
	}

	if (pp) {
		/* sigaltstack(2): Children created with clone() inherit the
		 * parent's altstack settings, unless clone() was passed the
		 * CLONE_VM and not CLONE_VFORK. In that case the altstack
		 * inherited by the parent is disabled.
		 */
		memcpy(&cp->signal->altstack, &pp->signal->altstack, sizeof(stack_t));
		if ((cl_args->flags & CLONE_VM) && !(cl_args->flags & CLONE_VFORK))
			cp->signal->altstack.ss_flags = SS_DISABLE;
	}

	/*
	 * TODO: At this time we do not support proper open file inheritance
	 * across vfork/execve for those that do not have the O_CLOEXEC flag.
	 * Therefore, for now, the signal file context of the child process
	 * stays empty.
	 */
	return 0;
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */
static int uk_posix_clone_sighand(void *arg)
{
	struct posix_process_clone_event_data *event_data;
	const struct clone_args *cl_args;

	event_data = (struct posix_process_clone_event_data *)arg;
	UK_ASSERT(event_data);
	UK_ASSERT(event_data->cl_args);

	cl_args = event_data->cl_args;

	/* CLONE_SIGHAND and CLONE_CLEAR_SIGHAND should not be together */
	if (unlikely((cl_args->flags & (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)) ==
		     (CLONE_SIGHAND | CLONE_CLEAR_SIGHAND)))
		return -EINVAL;
	/* CLONE_SIGHAND requires CLONE_VM */
	if (unlikely((cl_args->flags & CLONE_SIGHAND) &&
		     !(cl_args->flags & CLONE_VM)))
		return -EINVAL;
	/* CLONE_THREAD requires CLONE_SIGHAND */
	if (unlikely((cl_args->flags & CLONE_THREAD) &&
		     !(cl_args->flags & CLONE_SIGHAND)))
		return -EINVAL;

	UK_WARN_STUBBED();
	return 0;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNAL */

POSIX_PROCESS_CLONE_HANDLER(CLONE_SIGHAND | CLONE_CLEAR_SIGHAND,
			    uk_posix_clone_sighand);
