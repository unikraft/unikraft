/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/arch/ctx.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/prio.h>
#include <uk/process.h>
#include <uk/syscall.h>

#include "process.h"
#include "sigset.h"
#include "signal.h"
#include "siginfo.h"

static void uk_sigact_term(int __unused sig)
{
	struct posix_process *pprocess;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	uk_pr_info("pid: %d terminated by signal\n", pprocess->pid);

	pprocess_exit(pprocess, POSIX_PROCESS_KILLED, sig);
	uk_sched_thread_exit(); /* noreturn */
}

static void uk_sigact_ign(int __unused sig)
{
	/* The signal had a handler when the delivery started */
}

static void uk_sigact_core(int __unused sig)
{
	uk_pr_warn("%d: SIG_CORE not supported, falling back to SIG_TERM\n",
		   sig);
	uk_sigact_term(sig);
}

static void uk_sigact_stop(int __unused sig)
{
	uk_pr_warn("SIG_STOP not supported\n");
}

static void uk_sigact_cont(int __unused sig)
{
	uk_pr_warn("SIG_CONT not supported\n");
}

bool pprocess_signal_is_deliverable(struct posix_thread *pthread, int signum)
{
	struct posix_process *proc;

	UK_ASSERT(pthread);
	UK_ASSERT(signum);

	proc = pthread->process;
	UK_ASSERT(proc);

	return (!IS_MASKED(pthread, signum) && !IS_IGNORED(proc, signum));
}

/* Deliver a signal to a thread. The caller must check that the signal
 * is not masked by the handling thread or ignored by the process or its
 * default disposition.
 */
static bool do_deliver(struct posix_thread *pthread, struct uk_signal *sig,
		       struct ukarch_execenv *execenv,
		       struct uk_syscall_exit_ctx *exit_ctx)
{
	struct posix_process *pproc;
	struct kern_sigaction ks;
	uk_sigset_t saved_mask;
	int signum, rc;

	UK_ASSERT(sig && sig->siginfo.si_signo);
	UK_ASSERT(pthread);

	pproc = tid2pprocess(pthread->tid);
	UK_ASSERT(pproc);

	signum = sig->siginfo.si_signo;

	/* Another thread can change the disposition at any time */
	pprocess_signal_action_take(pproc, signum, &ks);
	if (ks.ks_handler == SIG_IGN)
		return false;

	/* Execute the default action if a signal handler is not defined */
	if (ks.ks_handler == SIG_DFL) {
		/* Standard signals: Invoke signal-specific default action */
		if (signum < SIGRTMIN) {
			if (UK_BIT(signum) & SIGACT_CORE_MASK)
				uk_sigact_core(signum);
			else if (UK_BIT(signum) & SIGACT_TERM_MASK)
				uk_sigact_term(signum);
			else if (UK_BIT(signum) & SIGACT_STOP_MASK)
				uk_sigact_stop(signum);
			else if (UK_BIT(signum) & SIGACT_CONT_MASK)
				uk_sigact_cont(signum);
			else if (UK_BIT(signum) & SIGACT_IGN_MASK)
				uk_sigact_ign(signum);
			else
				UK_BUG();
		} else {
			/* Real-time signals: SIG_TERM by default */
			uk_sigact_term(signum);
		}
		return false;
	}

	/* Resolve restart before exposing the context to user code. */
	uk_syscall_exit_resolve_restart(exit_ctx, ks.ks_flags & SA_RESTART);
	saved_mask = pthread->signal->mask;
	if (pthread->signal->restore_mask)
		saved_mask = pthread->signal->saved_mask;
	rc = pprocess_signal_setup_frame(pthread->signal, execenv, &ks,
					 &sig->siginfo, saved_mask);
	if (unlikely(rc))
		uk_sigact_term(SIGSEGV);

	pthread->signal->restore_mask = false;
	uk_sigorset(&pthread->signal->mask, &ks.ks_mask);
	if (!(ks.ks_flags & SA_NODEFER))
		SET_MASKED(pthread, signum);

	/* The new handler mask can block the signal that woke this thread. */
	pprocess_signal_is_pending(pthread);
	return true;
}

static bool deliver_pending(struct posix_thread *self, bool thread_directed,
			    struct uk_syscall_exit_ctx *exit_ctx)
{
	struct posix_process *proc = self->process;
	struct posix_thread *target = thread_directed ? self : NULL;
	struct uk_signal_queue *queue = thread_directed ?
					&self->signal->sigqueue :
					&proc->signal->sigqueue;
	struct uk_signal *sig;
	bool caught;
	int signum;

	if (!__atomic_load_n(&queue->pending, __ATOMIC_ACQUIRE))
		return false;

	/* Deliver real-time signals in ascending signal-number order. */
	pprocess_signal_foreach(signum) {
		if (!IS_PENDING(*queue, signum) ||
		    !pprocess_signal_is_deliverable(self, signum))
			continue;

		while ((sig = pprocess_signal_dequeue(proc, target, signum))) {
			caught = do_deliver(self, sig, exit_ctx->execenv,
					    exit_ctx);
			uk_signal_free(sig);
			if (caught)
				return true;
		}
	}
	return false;
}

static void uk_signal_deliver(struct uk_syscall_exit_ctx *exit_ctx)
{
	struct posix_thread *pthread = uk_pthread_current();
	struct posix_process *pproc;

	/* FIXME: This can go away once we eliminate the last syscall made
	 *        by kernel context and pass execenv to syscalls in native
	 *        mode.
	 */
	if (!exit_ctx->execenv) {
		if (pthread)
			pprocess_signal_restore_mask(pthread);
		return;
	}

	UK_ASSERT(pthread);

	/* A nested system call returns to the kernel, and a thread that exits
	 * at the end of this system call runs no further handlers.
	 */
	if (exit_ctx->nested_depth != 1 || pprocess_thread_exits(pthread))
		return;

	pproc = pthread->process;

	/* If there's SIGKILL pending, kill the process right away */
	if (IS_PENDING(pproc->signal->sigqueue, SIGKILL)) {
		uk_pr_info("SIGKILL tid %d\n", uk_sys_gettid());
		uk_sigact_term(SIGKILL);
		/* We assume that we always call this function
		 * on the running process.
		 */
		UK_BUG();
	}

	/* SIGSTOP / SIGCONT should have been already ignored by rt_sigaction */
	UK_ASSERT(!IS_PENDING(pproc->signal->sigqueue, SIGSTOP));
	UK_ASSERT(!IS_PENDING(pproc->signal->sigqueue, SIGCONT));

	/* Sigreturn checks for the next signal with the restored mask. */
	if (deliver_pending(pthread, true, exit_ctx) ||
	    deliver_pending(pthread, false, exit_ctx)) {
		exit_ctx->flags |= UK_SYSCALL_EXIT_CTX_FULL_RETURN;
		return;
	}

	pprocess_signal_restore_mask(pthread);
	pprocess_signal_is_pending(pthread);
}

uk_syscall_exittab_prio(uk_signal_deliver, UK_PRIO_BEFORE(UK_PRIO_LATEST));

/* We land here from the trap handler that executes in exception context.
 * Once we return, the trampoline will pass control back to the application.
 */
void sys_error_handler(struct ukarch_execenv *ee, long arg)
{
	struct ukarch_auxspcb *auxspcb;
	struct sys_error_desc *error;
	struct posix_thread *pthread;
	struct posix_process *pproc;
	struct uk_signal sig = {0};

	/* Now we can enable IRQs */
	uk_lcpu_enable_irq();

	/* Get arg */
	error = (struct sys_error_desc *)arg;
	UK_ASSERT(error);

	/* Switch to uk sysregs */
	auxspcb = ukarch_auxsp_get_cb(error->auxsp);
	uk_lcpu_sysctx_load((struct uk_lcpu_sysctx *)auxspcb->uksysctx);

	/* Derive current process and thread */
	pproc = uk_pprocess_current();
	UK_ASSERT(pproc);

	pthread = uk_pthread_current();
	UK_ASSERT(pthread);

	/* If there's a SIGKILL pending, kill the process right away */
	if (IS_PENDING(pproc->signal->sigqueue, SIGKILL)) {
		uk_sigact_term(SIGKILL);
		UK_BUG(); /* noreturn */
	}

	/* If the application masks or ignores this signal, panic.
	 * A general-purpose OS would terminate the application.
	 * Being a unikernel, we treat this as a non-recoverable
	 * error instead.
	 */
	if (!pprocess_signal_is_deliverable(pthread, error->signum))
		goto err_panic;

	if (KERN_SIGACTION(pproc, error->signum)->ks_handler == SIG_DFL)
		goto err_panic;

	/* Prepare siginfo */
	set_siginfo_kill(error->signum, &sig.siginfo);

	/* Execute standard delivery path */
	do_deliver(pthread, &sig, ee, NULL);

	return;

err_panic:
	/* FIXME: Cascading faulting */
	UK_CRASH("Cannot deliver SIGSEGV for pf at 0x%lx\n", error->vaddr);
}
