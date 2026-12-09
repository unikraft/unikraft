/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/semaphore.h>
#include <uk/syscall.h>

#include "process.h"
#include "sigset.h"
#include "siginfo.h"
#include "signal.h"

/* Check permissions to signal target process.
 *
 * For a process to be permitted to send a signal to another
 * process, its real / effective uid must match the target's
 * real / saved set-user-id. We don't support these, so we
 * deliver to every process.
 */
#define signal_check_perm(_target_process) true

/* Enqueue signal for a thread or a process
 *
 * Setting pthread to NULL signifies that the signal
 * targets the process.
 *
 * Returns 1, not taking @sig, for a standard signal already pending
 * there: the caller frees it.
 */
static int pprocess_signal_enqueue(struct posix_process *pproc,
				   struct posix_thread *pthread,
				   struct uk_signal *sig)
{
	struct uk_signal_queue *sigqueue;
	int signum;

	UK_ASSERT(sig);
	UK_ASSERT(pproc);

	if (pthread)
		UK_ASSERT(pthread->process == pproc);

	signum = sig->siginfo.si_signo;

	/* Standard signals can be queued once: a copy of one pending is
	 * folded into it, even with the queue full
	 */
	sigqueue = pthread ? &pthread->signal->sigqueue
			   : &pproc->signal->sigqueue;
	if (signum < SIGRTMIN && IS_PENDING(*sigqueue, signum))
		return 1;

	/* The limit is on realtime signals, as on Linux: a standard one
	 * takes one place at most, and is never refused for want of room.
	 * A process that filled its queue (with realtime signals it blocks,
	 * say) still takes SIGKILL, SIGTERM and SIGCHLD.
	 */
	if (unlikely(signum >= SIGRTMIN &&
		     pproc->signal->queued_count >= pproc->signal->queued_max))
		return -EAGAIN;

	if (pthread) {
		uk_pr_debug("Queueing signal %d for tid %d (pid %d)\n",
			    signum, pthread->tid, pproc->pid);

		uk_list_add_tail(&sig->list_head,
				 &pthread->signal->sigqueue.list_head[signum]);
		/* The thread's, as the dequeue clears it: marked on the
		 * process, it would stay set and make a later kill() of the
		 * process count as pending already, and be dropped
		 */
		SET_PENDING(pthread->signal->sigqueue, signum);
	} else {
		uk_pr_debug("Queueing signal %d for pid %d\n",
			    signum, pproc->pid);

		uk_list_add_tail(&sig->list_head,
				 &pproc->signal->sigqueue.list_head[signum]);
		SET_PENDING(pproc->signal->sigqueue, signum);
	}

	pproc->signal->queued_count++;

	return 0;
}

struct uk_signal *pprocess_signal_dequeue(struct posix_process *pproc,
					  struct posix_thread *pthread,
					  int signum)
{
	struct uk_signal_queue *sigqueue;
	struct uk_signal *sig;

	UK_ASSERT(pproc);

	if (pthread) {
		UK_ASSERT(pthread->process == pproc);
		sigqueue = &pthread->signal->sigqueue;
	} else {
		sigqueue = &pproc->signal->sigqueue;
	}

	sig = uk_list_first_entry_or_null(&sigqueue->list_head[signum],
					  struct uk_signal,
					  list_head);
	if (!sig)
		return sig;

	uk_list_del(&sig->list_head);

	/* Reset pending bit if the signal queue is empty */
	if (uk_list_empty(&sigqueue->list_head[signum])) {
		if (pthread)
			RESET_PENDING(pthread->signal->sigqueue, signum);
		else
			RESET_PENDING(pproc->signal->sigqueue, signum);
	}

	pproc->signal->queued_count--;

	return sig;
}

struct uk_signal *pprocess_signal_next_pending_t(struct posix_thread *pthread)
{
	struct posix_process *pproc;
	struct uk_signal *sig;
	int signum;

	pproc = tid2pprocess(pthread->tid);
	UK_ASSERT(pproc);

	pprocess_signal_foreach(signum) {
		if (!pprocess_signal_is_deliverable(pthread, signum))
			continue;

		sig = pprocess_signal_dequeue(pproc, pthread, signum);
		if (sig)
			return sig;
	}

	return NULL;
}

void pprocess_signal_clear_pending(struct posix_process *proc, int signum)
{
	struct posix_thread *thread, *threadn;
	struct uk_signal *sig;

	if (IS_PENDING(proc->signal->sigqueue, signum)) {
		while ((sig = pprocess_signal_dequeue(proc, NULL, signum)))
			uk_signal_free(proc->_a, sig);
	}

	uk_pprocess_foreach_pthread(proc, thread, threadn) {
		if (!IS_PENDING(thread->signal->sigqueue, signum))
			continue;
		while ((sig = pprocess_signal_dequeue(proc, thread, signum)))
			uk_signal_free(thread->_a, sig);
	}
}

void pprocess_signal_sigaction_clear(struct kern_sigaction *ks)
{
	ks->ks_handler = SIG_DFL;
	ks->ks_flags = 0;
	ks->ks_restorer = NULL;
	uk_sigemptyset(&ks->ks_mask);
}

int pprocess_signal_sigaction_new(struct uk_alloc *alloc, struct uk_signal_pdesc *pd)
{
	pd->sigaction = uk_malloc(alloc, sizeof(struct uk_sigaction));
	if (unlikely(!pd->sigaction)) {
		uk_pr_err("Could not allocate memory\n");
		return -ENOMEM;
	}

	pd->sigaction->alloc = alloc;
	uk_refcount_init(&pd->sigaction->refcnt, 1);

	return 0;
}

/* Whether @signum, sent to @pproc, ends a pause() or sigsuspend() that
 * @thread is in: only a signal the thread will take does.  One ignored,
 * such as a SIGCHLD at its default action, or one the thread blocks stays
 * queued and leaves it asleep, as on Linux.
 */
static bool pthread_signal_wakes(struct posix_process *pproc,
				 struct posix_thread *thread, int signum)
{
	return thread->state == POSIX_THREAD_BLOCKED_SIGNAL &&
	       !IS_IGNORED(pproc, signum) && !IS_MASKED(thread, signum);
}

/* Whether a signal @pthread will take is already queued for it */
static bool pthread_signal_takes_queued(struct posix_thread *pthread)
{
	struct posix_process *pproc = pthread->process;
	int signum;

	pprocess_signal_foreach(signum) {
		if (IS_MASKED(pthread, signum) || IS_IGNORED(pproc, signum))
			continue;
		if (!uk_list_empty(&pthread->signal->sigqueue.list_head[signum]) ||
		    !uk_list_empty(&pproc->signal->sigqueue.list_head[signum]))
			return true;
	}
	return false;
}

void pthread_signal_pause(struct posix_thread *pthread)
{
	/* A wake-up left from a signal taken before this call is spent: a
	 * stale one would end this pause at once.
	 */
	uk_semaphore_init(&pthread->signal->deliver_semaphore, 0);
	pthread->state = POSIX_THREAD_BLOCKED_SIGNAL;
	if (!pthread_signal_takes_queued(pthread) &&
	    !uk_thread_is_interrupted(uk_thread_current()))
		uk_semaphore_down(&pthread->signal->deliver_semaphore);
	pthread->state = POSIX_THREAD_RUNNING;
}

/* The system calls a signal handler interrupts: those that wait, with no
 * bound or up to a deadline, for something only another party brings (data
 * or room on a socket or a pipe, a connection, a child, a time), and that
 * wait where the request is checked after another try, so that what has
 * arrived is returned rather than EINTR.  Not the rest: Linux never fails
 * them with EINTR (getsockname(), close(), I/O on a regular file) and the
 * programs that call them do not expect it.  @restarts: whether the call
 * is made again once a handler installed with SA_RESTART returns, as
 * signal(7) lists them; the others fail with EINTR whatever the handler.
 *
 * Not among them, although Linux interrupts them: futex() (a wait cut
 * short here reads as a timeout), connect() (a second call does not take
 * the first up) and the calls that wait for a signal themselves, which
 * end on their own (see pthread_signal_wakes()).
 */
static bool pthread_signal_interrupts(long nr, __bool *restarts)
{
	switch (nr) {
	case SYS_read:
	case SYS_readv:
	case SYS_write:
	case SYS_writev:
	case SYS_recvfrom:
	case SYS_recvmsg:
	case SYS_sendto:
	case SYS_sendmsg:
	case SYS_accept:
	case SYS_accept4:
	case SYS_wait4:
	case SYS_waitid:
		*restarts = true;
		return true;
#ifdef SYS_poll
	case SYS_poll:
#endif /* SYS_poll */
	case SYS_ppoll:
#ifdef SYS_select
	case SYS_select:
#endif /* SYS_select */
	case SYS_pselect6:
#ifdef SYS_epoll_wait
	case SYS_epoll_wait:
#endif /* SYS_epoll_wait */
	case SYS_epoll_pwait:
#ifdef SYS_epoll_pwait2
	case SYS_epoll_pwait2:
#endif /* SYS_epoll_pwait2 */
	case SYS_nanosleep:
	case SYS_clock_nanosleep:
		*restarts = false;
		return true;
	default:
		return false;
	}
}

/* Make @thread, which does not block @signum and is to run its handler,
 * leave the system call it waits in, if it is one a handler interrupts:
 * signals are taken on the way out of a call, and a thread blocked with
 * no deadline would never run the handler.  A program that waits in one
 * thread for a handler another thread triggers (pthread_kill()) before it
 * does what the first waits for would hang.  The wait returns EINTR; on
 * the way out the handler runs and the call is restarted or fails with
 * EINTR (see uk_signal_deliver()).
 *
 * Returns whether the thread is now on its way to the handler.
 */
static bool pthread_signal_interrupt(struct posix_process *pproc,
				     struct posix_thread *thread, int signum)
{
	struct uk_thread *t = thread->thread;
	__bool restarts;

	if (!t || t == uk_thread_current() || uk_thread_is_exited(t))
		return false;
	if (!thread->sys_nr ||
	    !pthread_signal_interrupts(thread->sys_nr - 1, &restarts))
		return false;
	/* Already asked: the first request decides how the call ends */
	if (uk_thread_is_interrupted(t))
		return true;

	thread->sys_restart = restarts &&
		(KERN_SIGACTION(pproc, signum)->ks_flags & SA_RESTART);
	uk_thread_set_interrupted_signal(t);
	if (thread->state == POSIX_THREAD_BLOCKED_WAIT)
		uk_semaphore_up(&thread->wait_semaphore);
	else if (!uk_thread_is_runnable(t))
		uk_thread_wake(t);
	return true;
}

/* Whether @pproc runs a handler for @signum */
static bool pprocess_signal_is_caught(struct posix_process *pproc, int signum)
{
	return KERN_SIGACTION(pproc, signum)->ks_handler != SIG_DFL &&
	       KERN_SIGACTION(pproc, signum)->ks_handler != SIG_IGN;
}

/* Whether @thread is the one to run the handler of @signum, sent to its
 * process: it does not block the signal, and it is on its way out of a
 * system call, where signals are taken.  That is the sender itself, a
 * thread that was made to leave its call, or one that is running and
 * reaches the end of its call on its own.  Not a thread blocked in a call
 * that no handler interrupts.
 */
static bool pthread_signal_takes(struct posix_process *pproc,
				 struct posix_thread *thread, int signum)
{
	struct uk_thread *t = thread->thread;

	if (!t || uk_thread_is_exited(t) || IS_MASKED(thread, signum))
		return false;
	return t == uk_thread_current() ||
	       pthread_signal_interrupt(pproc, thread, signum) ||
	       uk_thread_is_runnable(t);
}

int pprocess_signal_send(struct posix_process *proc, int signum,
			 siginfo_t *siginfo)
{
	struct posix_thread *thread, *threadn;
	struct posix_thread *first = NULL;
	struct uk_signal *sig;
	bool taken = false;
	int rc;

	/* A standard signal pending already stands for this one (see
	 * pprocess_signal_enqueue()): no memory needed for it
	 */
	if (signum < SIGRTMIN && IS_PENDING(proc->signal->sigqueue, signum))
		return 0;

	sig = uk_signal_alloc(proc->_a);
	if (unlikely(!sig)) {
		uk_pr_err("Could not allocate signal\n");
		return -EAGAIN;
	}

	if (siginfo)
		set_siginfo_sigqueue(signum, &sig->siginfo, siginfo);
	else
		set_siginfo_kill(signum, &sig->siginfo);

	rc = pprocess_signal_enqueue(proc, NULL, sig);
	if (rc == 1) {
		/* Already pending: the one queued stands for both */
		uk_signal_free(proc->_a, sig);
		return 0;
	}
	if (unlikely(rc)) {
		/* issue a warning as this may be temporary */
		uk_pr_warn("Could not queue signal\n");
		uk_signal_free(proc->_a, sig);
		return -EAGAIN;
	}

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	pprocess_signal_files_notify(proc, signum);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */

	/* Wake up any threads that may be paused, in sigsuspend() or pause(),
	 * whoever sent the signal: a SIGCHLD from an exiting child included.
	 */
	uk_pprocess_foreach_pthread(proc, thread, threadn) {
		if (pthread_signal_wakes(proc, thread, signum)) {
			uk_semaphore_up(&thread->signal->deliver_semaphore);
			taken = true;
		}
	}

	/* A caught signal is for one thread to take, as on Linux: the first
	 * that does not block it, the main thread before the others.  If
	 * that thread waits in a blocking call it is made to leave it (see
	 * pthread_signal_interrupt()); the others are left alone.  Nothing
	 * to do if a paused thread was just woken for it.  A thread blocked
	 * where a handler does not reach is passed over: any thread may
	 * run the handler.
	 */
	if (taken || !pprocess_signal_is_caught(proc, signum))
		return 0;
	uk_pprocess_foreach_pthread(proc, thread, threadn) {
		if (thread->tid == proc->pid) {
			first = thread;
			break;
		}
	}
	if (first && pthread_signal_takes(proc, first, signum))
		return 0;
	uk_pprocess_foreach_pthread(proc, thread, threadn) {
		if (thread != first &&
		    pthread_signal_takes(proc, thread, signum))
			break;
	}

	return 0;
}

/* Whether @signum, once delivered, ends @pproc: SIGKILL, or a signal whose
 * default action is to terminate, left at its default and not blocked by
 * every thread.
 */
static bool pprocess_signal_is_fatal(struct posix_process *pproc, int signum)
{
	struct posix_thread *thread, *threadn;

	if (signum == SIGKILL)
		return true;
	if (KERN_SIGACTION(pproc, signum)->ks_handler != SIG_DFL)
		return false;
	if (signum < SIGRTMIN &&
	    !(UK_BIT(signum) & (SIGACT_TERM_MASK | SIGACT_CORE_MASK)))
		return false;
	uk_pprocess_foreach_pthread(pproc, thread, threadn) {
		if (!IS_MASKED(thread, signum))
			return true;
	}
	return false;
}

/* Make the threads of @pproc, which a signal ends, leave the system
 * calls they are blocked in.  The signal is taken on the way out of a
 * call, and a thread blocked with no deadline -- in a read from a pipe, an
 * accept(), a poll(), a wait() -- may never leave its own: the killed
 * process would live on.  Interrupted, each wait returns EINTR and its
 * call unwinds as it would on its own, releasing what it holds (the file
 * a read() holds open, say); ending the threads where they wait would
 * leak that.
 */
void pprocess_signal_interrupt(struct posix_process *pproc)
{
	struct posix_thread *thread, *threadn;
	struct uk_thread *t;

	uk_pprocess_foreach_pthread(pproc, thread, threadn) {
		t = thread->thread;
		if (!t || t == uk_thread_current() || uk_thread_is_exited(t))
			continue;
		/* A vfork parent's stack is the running child's until the
		 * child execs or exits, which wakes the parent.
		 */
		if (thread->state == POSIX_THREAD_BLOCKED_VFORK)
			continue;
		uk_thread_set_interrupted(t);
		if (thread->state == POSIX_THREAD_BLOCKED_WAIT)
			uk_semaphore_up(&thread->wait_semaphore);
		/* Paused, possibly with the fatal signal blocked */
		else if (thread->state == POSIX_THREAD_BLOCKED_SIGNAL)
			uk_semaphore_up(&thread->signal->deliver_semaphore);
		else if (!uk_thread_is_runnable(t))
			uk_thread_wake(t);
	}
}

/* @signum ends @pproc: decided now, as Linux does when it sends a fatal
 * signal, not when a thread takes it.  A handler installed in between
 * does not save the process, and no thread goes back to the program with
 * the EINTR it was interrupted with (see uk_signal_deliver()), a thread
 * that blocks the signal included.
 */
static void pprocess_signal_end(struct posix_process *pproc, int signum)
{
	if (pproc->term_signal)
		return;
	pproc->term_signal = signum;
	pprocess_signal_interrupt(pproc);
}

/* As Linux spares a namespace's init the signals it has no handler for
 * (SIGNAL_UNKILLABLE): its death would end the guest.  Spared when another
 * process sends them, or init signals a group it is in (kill(0)); not when
 * init aims one at itself, which is how abort() ends it.  Only one whose
 * default action ends a process is spared: init may wait for the others,
 * as ukboot's reads SIGCHLD from a signalfd.  One a thread of init blocks
 * is init's to take (ukboot's takes SIGTERM for a request to shut down):
 * sent to init it is delivered, as on Linux; sent to a group, unlike
 * Linux, it is spared, as a command's kill(0) must not end the guest.
 */
static bool pprocess_signal_spares_init(struct posix_process *pproc,
					int signum, bool group)
{
	struct posix_thread *thread, *threadn;

	if (pproc->pid != UK_PID_INIT ||
	    (!group && pproc == uk_pprocess_current()) ||
	    KERN_SIGACTION(pproc, signum)->ks_handler != SIG_DFL ||
	    !(signum == SIGKILL || signum >= SIGRTMIN ||
	      UK_BIT(signum) & (SIGACT_TERM_MASK | SIGACT_CORE_MASK)))
		return false;

	if (!group) {
		uk_pprocess_foreach_pthread(pproc, thread, threadn) {
			if (IS_MASKED(thread, signum))
				return false;
		}
	}
	return true;
}

/* Send @signum to @pproc, unless it ignores it; @pproc is permitted */
static int pprocess_signal_process_one(struct posix_process *pproc,
				       int signum, siginfo_t *siginfo,
				       bool group)
{
	int rc;

	if (pprocess_signal_should_drop(pproc, signum))
		return 0;

	if (pprocess_signal_spares_init(pproc, signum, group))
		return 0;

	rc = pprocess_signal_send(pproc, signum, siginfo);

	/* A fatal signal ends the process without being queued, so a
	 * standard one ends it even when there is no memory to queue it, as
	 * on Linux, which never fails to send one: a SIGKILL sent to win
	 * memory back has to.  A realtime signal that finds its queue full
	 * fails, the process untouched.
	 */
	if (rc && signum >= SIGRTMIN)
		return rc;
	if (pprocess_signal_is_fatal(pproc, signum)) {
		pprocess_signal_end(pproc, signum);
		return 0;
	}
	return rc;
}

int pprocess_signal_notify_parent(struct posix_process *parent, int signum)
{
	struct posix_thread *thread, *threadn;
	int rc;

	/* Ignored, it is dropped, as kill() drops it, unless a thread
	 * blocks it: then, as on Linux, it stays pending for that thread to
	 * take with sigtimedwait()
	 */
	if (pprocess_signal_should_drop(parent, signum)) {
		uk_pprocess_foreach_pthread(parent, thread, threadn) {
			if (IS_MASKED(thread, signum))
				goto send;
		}
		return 0;
	}

send:
	if (pprocess_signal_spares_init(parent, signum, false))
		return 0;

	rc = pprocess_signal_send(parent, signum, NULL);
	if (unlikely(rc))
		return rc;

	if (pprocess_signal_is_fatal(parent, signum))
		pprocess_signal_end(parent, signum);
	return 0;
}

int pprocess_signal_process_do(pid_t pid, int signum, siginfo_t *siginfo)
{
	struct posix_process *this_process = uk_pprocess_current();
	struct posix_process *pproc = NULL;
	bool found = false, sent = false;
	pid_t pgid = 0;
	int err = 0;
	int rc;

	if (unlikely(signum != 0 && !IS_VALID(signum)))
		return -EINVAL;

	if (unlikely(signum == SIGSTOP || signum == SIGCONT)) {
		uk_pr_warn("Process stop / resume not supported. Ignoring\n");
		return 0;
	}

	/* pid == 0 -> Send the signal to every process in the process group
	 *             of the calling process.
	 * pid < -1 -> Send the signal to every process in the process group
	 *             with ID equal to -pid.
	 * pid == -1 -> Send the signal to every process for which the
	 *              calling process has permissions to signal, except
	 *              init and the caller, as Linux does.
	 */
	if (!pid)
		pgid = this_process->pgid;
	else if (pid < -1)
		pgid = -pid;

	if (pgid || pid == -1) {
		uk_pprocess_foreach(pproc) {
			if (pgid ? pproc->pgid != pgid
				 : (pproc->pid == UK_PID_INIT ||
				    pproc == this_process))
				continue;
			if (!signal_check_perm(pproc))
				continue;
			found = true;
			/* As on Linux, a zombie counts but takes nothing */
			if (!signum || pproc->state != POSIX_PROCESS_RUNNING)
				continue;
			/* One that refuses (a full queue of realtime signals)
			 * spares none of the rest, as on Linux: the send
			 * succeeds if any member took it.
			 */
			rc = pprocess_signal_process_one(pproc, signum,
							 siginfo, true);
			if (unlikely(rc))
				err = rc;
			else
				sent = true;
		}
		if (!found)
			return -ESRCH;
		return (sent || !err) ? 0 : err;
	}

	/* Default: Send to process with pid */
	pproc = pid2pprocess(pid);
	if (unlikely(!pproc))
		return -ESRCH;

	if (unlikely(signal_check_perm(pproc) == false))
		return -EPERM;

	/* If signum == 0 do only pid exist & permissions check */
	if (!signum)
		return 0;

	return pprocess_signal_process_one(pproc, signum, siginfo, false);
}

int pprocess_signal_thread_do(int tid, int signum, siginfo_t *siginfo)
{
	struct posix_thread *pthread;
	struct posix_process *pproc;
	struct uk_signal *sig;
	int rc;

	/* A number from userland, used as an index below */
	if (unlikely(signum != 0 && !IS_VALID(signum)))
		return -EINVAL;

	pthread = tid2pthread(tid);
	if (unlikely(!pthread))
		return -EINVAL;

	pproc = tid2pprocess(tid);
	UK_ASSERT(pproc);

	/* Signal 0 asks whether the thread exists: nothing is queued (it
	 * has no queue)
	 */
	if (!signum)
		return 0;

	if (pprocess_signal_spares_init(pproc, signum, false))
		return 0;

	/* Ignored, as for a process: queued, it would stay pending (nothing
	 * delivers it) and swallow the copies sent once it is handled
	 */
	if (pprocess_signal_should_drop(pproc, signum))
		return 0;

	/* A standard signal pending already stands for this one */
	if (signum < SIGRTMIN && IS_PENDING(pthread->signal->sigqueue, signum))
		goto queued;

	sig = uk_signal_alloc(pthread->_a);
	if (unlikely(!sig)) {
		/* As for a process (see pprocess_signal_process_one()) */
		if (signum < SIGRTMIN &&
		    pprocess_signal_is_fatal(pproc, signum) &&
		    (signum == SIGKILL || !IS_MASKED(pthread, signum))) {
			pprocess_signal_end(pproc, signum);
			return 0;
		}
		uk_pr_err("Could not allocate signal\n");
		return -EAGAIN;
	}

	if (siginfo)
		set_siginfo_sigqueue(signum, &sig->siginfo, siginfo);
	else
		set_siginfo_kill(signum, &sig->siginfo);

	rc = pprocess_signal_enqueue(pproc, pthread, sig);
	if (rc == 1) {
		/* Already pending: the one queued stands for both.  What
		 * follows still holds for it: a handler reset to the default
		 * since the first may make this one end the process.
		 */
		uk_signal_free(pthread->_a, sig);
	} else if (unlikely(rc)) {
		/* issue a warning as this may be temporary */
		uk_pr_warn("Could not queue signal\n");
		uk_signal_free(pthread->_a, sig);
		return rc;
	}

queued:
	if (pthread_signal_wakes(pproc, pthread, signum))
		uk_semaphore_up(&pthread->signal->deliver_semaphore);
	else if (pprocess_signal_is_caught(pproc, signum) &&
		 !IS_MASKED(pthread, signum))
		pthread_signal_interrupt(pproc, pthread, signum);
	/* To a thread or not, a signal that ends the process ends it now;
	 * sent to a thread, only if that thread takes it.
	 */
	if (pprocess_signal_is_fatal(pproc, signum) &&
	    (signum == SIGKILL || !IS_MASKED(pthread, signum)))
		pprocess_signal_end(pproc, signum);

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	pthread_signal_files_notify(pproc, pthread, signum);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */

	return 0;
}

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
/* execve(2): a handler is code of the image being replaced.  Caught
 * signals go back to their default, ignored ones stay ignored, and the
 * alternate stack, the old image's memory too, goes.  Without this a
 * program inherited the handlers its parent set before vfork() and
 * exec(): a signal it did not catch ran its parent's code instead.
 */
static int pprocess_signal_execve(void *data)
{
	struct posix_process_execve_event_data *event_data = data;
	struct posix_thread *pthread, *pthreadn;
	struct posix_process *pproc;
	struct uk_sigaction *shared;
	int signum;
	int rc;

	pproc = pid2pprocess(event_data->pid);
	UK_ASSERT(pproc);

	/* A table shared with other processes (CLONE_SIGHAND) stays theirs */
	shared = pproc->signal->sigaction;
	if (uk_refcount_read(&shared->refcnt) > 1) {
		rc = pprocess_signal_sigaction_new(pproc->_a, pproc->signal);
		if (unlikely(rc)) {
			/* It cleared the pointer: the shared table is still ours */
			pproc->signal->sigaction = shared;
			return rc;
		}
		memcpy(pproc->signal->sigaction->ks, shared->ks,
		       sizeof(shared->ks));
		pprocess_signal_sigaction_release(shared);
	}

	pprocess_signal_foreach(signum) {
		if (KERN_SIGACTION(pproc, signum)->ks_handler != SIG_IGN)
			pprocess_signal_sigaction_clear(
				KERN_SIGACTION(pproc, signum));
	}
	uk_pprocess_foreach_pthread(pproc, pthread, pthreadn)
		pthread->signal->altstack = (stack_t){ .ss_flags = SS_DISABLE };

	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_EXECVE_HANDLER(pprocess_signal_execve);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */

int pprocess_signal_pdesc_alloc(struct posix_process *process)
{
	UK_ASSERT(process);

	process->signal = uk_malloc(process->_a,
				    sizeof(struct uk_signal_pdesc));
	if (unlikely(!process->signal)) {
		uk_pr_err("Could not allocate memory\n");
		return -ENOMEM;
	}

	return 0;
}

int pprocess_signal_tdesc_alloc(struct posix_thread *thread)
{
	UK_ASSERT(thread);

	thread->signal = uk_malloc(thread->_a, sizeof(struct uk_signal_tdesc));
	if (unlikely(!thread->signal)) {
		uk_pr_err("Could not allocate memory\n");
		return -ENOMEM;
	}

	return 0;
}

int pprocess_signal_pdesc_init(struct posix_process *process)
{
	struct uk_signal_pdesc *pd;
	int signum;
	int rc;

	UK_ASSERT(process);
	UK_ASSERT(process->signal);

	pd = process->signal;

	pd->queued_count = 0;
	pd->queued_max = _POSIX_SIGQUEUE_MAX;

	uk_sigemptyset(&pd->sigqueue.pending);

	pprocess_signal_foreach(signum)
		UK_INIT_LIST_HEAD(&pd->sigqueue.list_head[signum]);

	rc = pprocess_signal_sigaction_new(process->_a, pd);
	if (unlikely(rc))
		return rc;

	pprocess_signal_foreach(signum)
		pprocess_signal_sigaction_clear(KERN_SIGACTION(process, signum));

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	uk_signal_files_ctx_init(&pd->sigfiles_ctx);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */

	return 0;
}

int pprocess_signal_tdesc_init(struct posix_thread *thread)
{
	struct uk_signal_tdesc *td;
	int signum;

	UK_ASSERT(thread);
	UK_ASSERT(thread->signal);

	td = thread->signal;

	uk_sigemptyset(&td->mask);
	td->sigsuspend_restore = false;
	uk_sigemptyset(&td->sigqueue.pending);

	pprocess_signal_foreach(signum)
		UK_INIT_LIST_HEAD(&td->sigqueue.list_head[signum]);

	uk_semaphore_init(&thread->signal->pending_semaphore, 0);
	uk_semaphore_init(&thread->signal->deliver_semaphore, 0);

	/* No alternate signal stack until one is inherited or set with
	 * sigaltstack(2): the record must read SS_DISABLE, not whatever the
	 * allocation held.  A record with flags 0 and no stack reads as
	 * installed, and a runtime that asks before installing its own
	 * (.NET does) then leaves its SA_ONSTACK handlers with nowhere to run.
	 */
	td->altstack = (stack_t){ .ss_flags = SS_DISABLE };

	return 0;
}

void pprocess_signal_pdesc_free(struct posix_process *process)
{
	struct uk_signal *sig;
	int signum;

	UK_ASSERT(process);
	UK_ASSERT(process->signal);

	pprocess_signal_foreach(signum)
		while ((sig = pprocess_signal_dequeue(process, NULL, signum)))
			uk_signal_free(process->_a, sig);

	pprocess_signal_sigaction_release(process->signal->sigaction);

	uk_free(process->_a, process->signal);
}

void pprocess_signal_tdesc_free(struct posix_thread *thread)
{
	struct posix_process *pproc;
	struct uk_signal *sig;
	int signum;

	UK_ASSERT(thread);
	UK_ASSERT(thread->signal);

	pproc = tid2pprocess(thread->tid);
	UK_ASSERT(pproc);

	pprocess_signal_foreach(signum)
		while ((sig = pprocess_signal_dequeue(pproc, thread, signum)))
			uk_signal_free(thread->_a, sig);

	uk_signal_free(thread->process->_a, thread->signal);
}
