/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <signal.h> /* SIGCHLD */
#include <sys/types.h>
#include <stddef.h>
#include <stdbool.h>

#include <uk/config.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "signal/siginfo.h"
#include "signal/signal.h"
#include "signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include "process.h"

int pprocess_exit_status = PPROCESS_EXIT_STATUS_UNSET;

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING

/* pprocess exit state to pthread exit state */
#define PP2PT_EXIT_STATE(_pp_state)					\
	((_pp_state) == POSIX_PROCESS_EXITED ? POSIX_THREAD_EXITED :	\
					      POSIX_THREAD_KILLED)

/* Check if the thread waits for this child, for its group, or for any child */
static bool pthread_waits_for(struct posix_thread *pthread,
			      struct posix_process *child)
{
	return pthread->state == POSIX_THREAD_BLOCKED_WAIT &&
	       (pthread->wait_pid == -1 || pthread->wait_pid == child->pid ||
		pthread->wait_pgid == child->pgid);
}

void pprocess_wake_waiters_locked(struct posix_process *child)
{
	struct posix_thread *pt, *ptn;

	if (!child->parent)
		return;

	uk_pprocess_foreach_pthread(child->parent, pt, ptn) {
		if (pthread_waits_for(pt, child))
			uk_thread_wake(pt->thread);
	}
}

/* Notification of a parent about the exit of one of its children */
struct pprocess_exit_notice {
	struct posix_process *parent;
	struct uk_signal *sig;
	pid_t pid;
	int signum;
	int rc;
};

/* Queue the exit signal and wake up the threads that wait for the child. The
 * caller holds the process lock, provides the memory for the signal, and calls
 * pprocess_notify_parent_finish() once the lock is released.
 *
 * Returns true if nobody collects the status. The child then no longer has a
 * parent, and the caller has to release it.
 */
static bool pprocess_notify_parent_locked(struct posix_process *pprocess,
					  struct pprocess_exit_notice *notice
					  __maybe_unused)
{
	struct posix_process *parent = pprocess->parent;
	bool autoreap = false;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	struct kern_sigaction *ks;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	/* May be NULL if init terminated early */
	if (!parent)
		return false;

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	notice->parent = parent;
	notice->pid = pprocess->pid;
	notice->signum = pprocess->exit_signal ? pprocess->exit_signal
					       : SIGCHLD;
	ks = KERN_SIGACTION(parent, notice->signum);

	/* From exit(2): "If the parent has set SA_NOCLDWAIT, or has set the
	 * SIGCHLD handler to SIG_IGN, the status is discarded and the child
	 * dies immediately."
	 */
	autoreap = notice->signum == SIGCHLD &&
		   (ks->ks_handler == SIG_IGN || ks->ks_flags & SA_NOCLDWAIT);

	if (ks->ks_handler != SIG_IGN) {
		if (likely(notice->sig)) {
			set_siginfo_wait(pprocess, &notice->sig->siginfo);
			notice->sig->siginfo.si_signo = notice->signum;
		}
		notice->rc = pprocess_signal_send_locked(parent, NULL,
							 notice->sig);
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	/* A waiter also has to see that the last child is gone */
	pprocess_wake_waiters_locked(pprocess);

	if (autoreap) {
		uk_list_del_init(&pprocess->child_list_entry);
		pprocess->parent = NULL;
	}
	return autoreap;
}

static void pprocess_notify_parent_prepare(struct pprocess_exit_notice *notice)
{
	*notice = (struct pprocess_exit_notice){ 0 };
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	/* The parent can change until the lock is taken, so the memory must
	 * not come from there.
	 */
	notice->sig = uk_signal_alloc(uk_alloc_get_default());
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
}

static void pprocess_notify_parent_finish(struct pprocess_exit_notice *notice
					  __maybe_unused)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	int rc = pprocess_signal_send_finish(notice->parent, notice->sig,
					     notice->signum, notice->rc);

	if (unlikely(rc < 0)) /* the parent can still wait for the status */
		uk_pr_err("pid %d: Could not signal parent (%d)\n",
			  notice->pid, rc);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
}

/* Hand the children over to init. Children that have already exited are now
 * collected there, so init has to learn about them.
 */
static void pprocess_reparent_children(struct posix_process *pprocess)
{
	struct posix_process *pchild, *pchildn;
	struct posix_process *pprocess_init;
	struct posix_process *exited;
	struct pprocess_exit_notice notice;
	unsigned long pflags;
	bool autoreap;

	do {
		exited = NULL;
		autoreap = false;
		pprocess_notify_parent_prepare(&notice);

		pflags = pprocess_lock_acquire();
		pprocess_init = pid2pprocess(UK_PID_INIT);
		uk_list_for_each_entry_safe(pchild, pchildn,
					    &pprocess->children,
					    child_list_entry) {
			uk_list_del_init(&pchild->child_list_entry);
			if (!pprocess_init || pprocess == pprocess_init) {
				/* There is no parent, disconnect */
				pchild->parent = NULL;
				uk_pr_debug("Process PID %d loses its parent\n",
					    pchild->pid);
				continue;
			}

			pchild->parent = pprocess_init;
			pchild->exit_signal = SIGCHLD;
			uk_list_add(&pchild->child_list_entry,
				    &pprocess_init->children);
			uk_pr_debug("Process PID %d re-assigned to PID %d\n",
				    pchild->pid, pchild->parent->pid);

			if (pchild->state == POSIX_PROCESS_EXITED ||
			    pchild->state == POSIX_PROCESS_KILLED) {
				exited = pchild;
				break;
			}
		}
		if (exited)
			autoreap = pprocess_notify_parent_locked(exited,
								 &notice);
		pprocess_lock_release(pflags);

		pprocess_notify_parent_finish(&notice);
		if (autoreap)
			pprocess_release(exited);
	} while (exited);
}

/* Make the exit status visible to the parent. This is the last step of an
 * exit: As soon as the lock is released, the parent can release the process.
 * The caller holds a reference and has released everything else.
 */
static void pprocess_publish_exit(struct posix_process *pprocess,
				  enum posix_process_state state,
				  int exit_status)
{
	struct pprocess_exit_notice notice;
	unsigned long flags;
	bool autoreap;

	pprocess_notify_parent_prepare(&notice);

	flags = pprocess_lock_acquire();
	if (state == POSIX_PROCESS_EXITED)
		pprocess->exit_status = exit_status & 0xff;
	else /* POSIX_PROCESS_KILLED */
		pprocess->exit_status = exit_status;
	pprocess->state = state;
	autoreap = pprocess_notify_parent_locked(pprocess, &notice);
	pprocess_lock_release(flags);

	pprocess_notify_parent_finish(&notice);
	if (autoreap)
		pprocess_release(pprocess);
}

/* Exit AND release pthread.
 * Notice: Unlike pprocesses, pthreads are released upon exit.
 */
void pprocess_exit_pthread(struct posix_thread *pthread,
			   enum posix_thread_state state,
			   int exit_status __unused)
{
	struct posix_process_ptexit_event_data event_data;
	struct posix_process *pprocess;
	struct posix_thread *parent_pthread;
	struct uk_thread *thread;

	UK_ASSERT(state == POSIX_THREAD_EXITED ||
		  state == POSIX_THREAD_KILLED);

	UK_ASSERT(pthread);
	UK_ASSERT(pthread->state != POSIX_THREAD_EXITED &&
		  pthread->state != POSIX_THREAD_KILLED);

	pprocess = pthread->process;
	UK_ASSERT(pprocess);
	UK_ASSERT(pprocess->state == POSIX_PROCESS_RUNNING);

	uk_pr_debug("pid %d: exit tid %d\n", pprocess->pid, pthread->tid);

	/* May be NULL if init terminated early */
	parent_pthread = pthread->vfork ? pthread->parent : NULL;

	/* The owning scheduler may finish a requested exit in its own hook. */
	if (pthread->exit_request)
		state = pthread->exit_request;
	pthread->state = state;

	/* Raise event */
	event_data.thread = pthread->thread;
	event_data.tid = pthread->tid;
	event_data.clone_aborted = pthread->clone_aborted;
	pprocess_raise_ptexit_event(&event_data);

	/* Wake up parent if it was blocking on vfork */
	if (parent_pthread &&
	    parent_pthread->state == POSIX_THREAD_BLOCKED_VFORK) {
		parent_pthread->state = POSIX_THREAD_RUNNING;
		uk_thread_wake(parent_pthread->thread);
	}

	/* Release pthread and terminate the underlying uk_thread
	 * unless it's the current one or if it hasn't been associated
	 * with a scheduler yet (may happen if a thread is released
	 * before being added to the scheduler, e.g. on some error path
	 * that cleans up created threads that didn't get the chance to
	 * be added).
	 */
	thread = pthread->thread;
	pprocess_release_pthread(pthread);
	if (thread != uk_thread_current() && thread->sched)
		uk_sched_thread_terminate(thread);
}

/* Interval at which to look again at a thread that runs on another CPU */
#define EXIT_POLL_NSEC		ukarch_time_msec_to_nsec(1)

/* Check if the thread executes a system call. The thread must not run. */
static bool thread_in_syscall(struct uk_thread *thread __maybe_unused)
{
#if CONFIG_LIBSYSCALL_SHIM
	return uk_thread_uktls_var(thread, uk_syscall_nested_depth) > 0;
#else /* !CONFIG_LIBSYSCALL_SHIM */
	return false;
#endif /* !CONFIG_LIBSYSCALL_SHIM */
}

/* Ask a thread to exit at the end of its system call. The caller holds the
 * process lock.
 */
static void pthread_request_exit_locked(struct posix_thread *pthread,
					enum posix_thread_state state,
					bool interrupt)
{
	uk_store_n(&pthread->exit_request, state);
	if (!interrupt)
		return;

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_end_wait_locked(pthread);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	uk_thread_interrupt(pthread->thread);
}

#if CONFIG_HAVE_SMP
static bool thread_may_terminate(struct uk_thread *thread)
{
	return !thread_in_syscall(thread);
}

static bool thread_is_remote(struct uk_thread *thread)
{
	struct uk_sched *owner;

	owner = __atomic_load_n(&thread->sched, __ATOMIC_ACQUIRE);
	return owner && owner != uk_sched_current();
}

/* Terminate a thread of another CPU, which completes this at a scheduling
 * point. Returns false if the caller has to try again later because the thread
 * runs. The caller holds the process lock.
 */
static bool pthread_terminate_remote_locked(struct posix_thread *pthread,
					    bool force)
{
	if (force) {
		uk_sched_thread_terminate(pthread->thread);
		return true;
	}

	/* In a system call, the thread has seen the request or will see it */
	return uk_sched_thread_terminate_if(pthread->thread,
					    thread_may_terminate) != -EBUSY;
}
#endif /* CONFIG_HAVE_SMP */

int pprocess_terminate_threads(struct posix_process *process,
			       struct uk_thread *keep,
			       enum posix_thread_state state, bool force)
{
	struct uk_thread *self = uk_thread_current();
	struct posix_thread *pt, *next, *victim;
	unsigned long flags;
	bool pending, retry;
	unsigned int events;

	UK_ASSERT(!keep || keep == self);

	do {
		victim = NULL;
		retry = false;

		flags = pprocess_lock_acquire();
		/* An exit goes first until all other threads are gone */
		if (keep && (process->exiting ||
			     pprocess_thread_exits(uk_pthread_current()))) {
			pprocess_lock_release(flags);
			return -ESRCH;
		}

		pending = process->clones || process->thread_exits;
		uk_pprocess_foreach_pthread(process, pt, next) {
			if (pt->thread == keep)
				continue;
			pending = true;

			if (pt->thread != self && !pprocess_thread_exits(pt))
				pthread_request_exit_locked(pt, state, !force);

			/* A clone() still uses the thread that it creates */
			if (process->clones)
				continue;

#if CONFIG_HAVE_SMP
			if (thread_is_remote(pt->thread)) {
				if (!pthread_terminate_remote_locked(pt, force))
					retry = true;
				continue;
			}
#endif /* CONFIG_HAVE_SMP */
			if (pt->thread == self || force || !pt->thread->sched ||
			    !thread_in_syscall(pt->thread))
				victim = pt;
		}

		if (victim)
			pprocess_claim_pthread_locked(victim);
		events = process->drain_events;
		pprocess_lock_release(flags);

		if (victim)
			pprocess_exit_pthread(victim, state, 0);
		else if (retry)
			uk_sched_thread_sleep(EXIT_POLL_NSEC);
		else if (pending)
			uk_waitq_wait_event(&process->threads_drained,
					    uk_load_n(&process->drain_events) !=
					    events);
	} while (pending);

	return 0;
}

#if CONFIG_LIBSYSCALL_SHIM
/* A thread that was asked to exit does so here, where its system call has
 * released everything. The system calls of a signal handler are nested in the
 * one that delivered the signal, but that one is also done.
 */
static void pprocess_exit_requested(struct uk_syscall_exit_ctx *exit_ctx)
{
	struct posix_thread *self = uk_pthread_current();

	if (likely(!self || !pprocess_thread_exits(self)))
		return;

	if (exit_ctx->flags & UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL ||
	    exit_ctx->nested_depth == 1)
		uk_sched_thread_exit();
}

uk_syscall_exittab_prio(pprocess_exit_requested, UK_PRIO_LATEST);
#endif /* CONFIG_LIBSYSCALL_SHIM */

static void pprocess_group_exit(struct posix_process *pprocess,
				enum posix_process_state state,
				int exit_status, bool force)
{
	struct posix_process_ppexit_event_data event_data;

	UK_ASSERT(state == POSIX_PROCESS_EXITED ||
		  state == POSIX_PROCESS_KILLED);

	UK_ASSERT(pprocess);
	uk_pr_debug("pid %d: exit process\n", pprocess->pid);

	/* The parent can release the process once it sees the status */
	pprocess_get(pprocess);

	pprocess_terminate_threads(pprocess, NULL, PP2PT_EXIT_STATE(state),
				   force);

	/* ---> No ops at the posix level on behalf of the current <---
	 * ---> thread from this point                             <---
	 */
	UK_ASSERT(uk_list_empty(&pprocess->threads));

	/* Reparent child processes to init */
	pprocess_reparent_children(pprocess);

	/* Notify handlers */
	event_data.pid = pprocess->pid;
	pprocess_raise_ppexit_event(&event_data);

#if CONFIG_LIBUKVMEM_THREAD_VAS
	/* Do not keep the memory until the parent collects the exit status */
	pprocess_set_vas(pprocess, NULL);
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

	pprocess_publish_exit(pprocess, state, exit_status);

	uk_semaphore_up(&pprocess->exit_semaphore);
	pprocess_put(pprocess);
}

void pprocess_finish_group_exit(struct posix_process *pprocess,
				enum posix_process_state state,
				int exit_status)
{
	pprocess_group_exit(pprocess, state, exit_status, false);
}

void pprocess_force_kill(struct posix_process *pprocess)
{
	if (pprocess_claim_process_exit(pprocess))
		pprocess_group_exit(pprocess, POSIX_PROCESS_KILLED, SIGKILL,
				    true);
}

bool pprocess_try_exit(struct posix_process *pprocess,
		       enum posix_process_state state,
		       int exit_status)
{
#if !CONFIG_HAVE_SMP
	UK_ASSERT(pprocess->state == POSIX_PROCESS_RUNNING);
#endif
	if (!pprocess_claim_process_exit(pprocess))
		return false;

	pprocess_finish_group_exit(pprocess, state, exit_status);
	return true;
}

void pprocess_exit(struct posix_process *pprocess,
		   enum posix_process_state state,
		   int exit_status)
{
	(void)pprocess_try_exit(pprocess, state, exit_status);
}

/* NOTE: The man pages of _exit(2) say:
 *       "In glibc up to version 2.3, the _exit() wrapper function invoked
 *        the kernel system call of the same name.  Since glibc 2.3, the
 *        wrapper function invokes exit_group(2), in order to terminate all
 *        of the threads in a process.
 *        The raw _exit() system call terminates only the calling thread,
 *        and actions such as reparenting child processes or sending
 *        SIGCHLD to the parent process are performed only if this is the
 *        last thread in the thread group."
 */
UK_LLSYSCALL_R_DEFINE(int, exit, int, status)
{
	struct posix_process *pprocess;
	struct posix_thread *this_pthread;
	struct uk_thread *this_thread;
	bool became_empty = false;

	this_thread = uk_thread_current();
#if !CONFIG_HAVE_SMP
	this_pthread = uk_thread_uktls_var(this_thread, pthread_self);
	UK_ASSERT(this_pthread);
	if (uk_list_is_singular(&this_pthread->process->threads)) {
		pprocess_exit(this_pthread->process, POSIX_PROCESS_EXITED,
			      status);
		uk_sched_thread_exit();
	}
#endif

	this_pthread = pprocess_claim_pthread_exit(this_thread, &became_empty);
	if (this_pthread) {
		pprocess = this_pthread->process;
		pprocess_exit_pthread(this_pthread, POSIX_THREAD_EXITED,
				      status);
		if (became_empty)
			pprocess_finish_group_exit(pprocess,
						   POSIX_PROCESS_EXITED,
						   status);
	}
	uk_sched_thread_exit();
}

UK_LLSYSCALL_R_DEFINE(int, exit_group, int, status)
{
	struct posix_process *pprocess;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	pprocess_exit(pprocess, POSIX_PROCESS_EXITED, status);
	uk_sched_thread_exit();
}
#else /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
__noreturn void pprocess_exit_stub(int status)
{
	if (pprocess_thread_main) {
		pprocess_exit_status = status;
		uk_sched_thread_exit(); /* noreturn */
	}

	UK_CRASH("Invalid system configuration:\n"
		 "Process support without multithreading does not support _exit() / exit_group()\n"
		 "Select LIBPOSIX_PROCESS_MULTITHREADING, or at minimum LIBUKBOOT_MAINTHREAD\n");
}

UK_LLSYSCALL_R_DEFINE(int, exit, int, status)
{
	pprocess_exit_stub(status);
	UK_BUG(); /* noreturn */
}

UK_LLSYSCALL_R_DEFINE(int, exit_group, int, status)
{
	pprocess_exit_stub(status);
	UK_BUG(); /* noreturn */
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#if UK_LIBC_SYSCALLS
__noreturn void exit(int status)
{
	/* According to _exit(2): "Since glibc 2.3, the wrapper function invokes
	 * exit_group(2), in order to terminate all of the threads in a
	 * process."
	 */
	uk_syscall_e_exit_group(status);
	UK_BUG(); /* noreturn */
}

__noreturn void exit_group(int status)
{
	uk_syscall_e_exit_group(status);
	UK_BUG(); /* noreturn */
}
#endif /* UK_LIBC_SYSCALLS */
