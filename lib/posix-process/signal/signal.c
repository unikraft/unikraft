/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stdbool.h>
#include <string.h>
#include <uk/alloc.h>
#include <uk/plat/time.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/semaphore.h>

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

static void signal_queue_locked(struct posix_process *proc,
				struct posix_thread *thread,
				struct uk_signal *sig)
{
	struct uk_signal_queue *queue;
	int signum = sig->siginfo.si_signo;

	queue = thread ? &thread->signal->sigqueue : &proc->signal->sigqueue;
	uk_list_add_tail(&sig->list_head, &queue->list_head[signum]);
	__atomic_fetch_or(&queue->pending, 1UL << (signum - 1),
			  __ATOMIC_RELEASE);

	/* Any thread returning from a syscall must observe SIGKILL. */
	if (thread && signum == SIGKILL)
		__atomic_fetch_or(&proc->signal->sigqueue.pending,
				  1UL << (SIGKILL - 1), __ATOMIC_RELEASE);

	proc->signal->queued_count++;
}

static bool signal_is_pending_locked(struct posix_thread *thread)
{
	struct posix_process *proc = thread->process;
	int signum;

	pprocess_signal_foreach(signum)
		if ((IS_PENDING(thread->signal->sigqueue, signum) ||
		     IS_PENDING(proc->signal->sigqueue, signum)) &&
		    pprocess_signal_is_deliverable(thread, signum))
			return true;
	return false;
}

/* A thread must not stay interrupted if another one has taken the signal */
static void signal_update_interrupted_locked(struct posix_process *proc)
{
	struct posix_thread *thread, *next;

	uk_pprocess_foreach_pthread(proc, thread, next)
		if (uk_thread_is_interrupted(thread->thread) &&
		    !pprocess_thread_exits(thread) &&
		    !signal_is_pending_locked(thread))
			uk_thread_clear_interrupted(thread->thread);
}

static struct uk_signal *signal_dequeue_locked(struct posix_process *proc,
					       struct posix_thread *thread,
					       int signum)
{
	struct uk_signal_queue *queue;
	struct uk_signal *sig;

	queue = thread ? &thread->signal->sigqueue : &proc->signal->sigqueue;
	sig = uk_list_first_entry_or_null(&queue->list_head[signum],
					  struct uk_signal, list_head);
	if (!sig)
		return NULL;

	uk_list_del(&sig->list_head);
	proc->signal->queued_count--;
	if (uk_list_empty(&queue->list_head[signum])) {
		__atomic_fetch_and(&queue->pending, ~(1UL << (signum - 1)),
				   __ATOMIC_RELEASE);
		signal_update_interrupted_locked(proc);
	}
#if CONFIG_LIBPOSIX_PROCESS_ITIMER
	if (signum == SIGALRM)
		pprocess_itimer_dequeued_locked(proc);
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */
	return sig;
}

static bool signal_waits_for(struct posix_thread *thread, int signum)
{
	return thread->state == POSIX_THREAD_BLOCKED_SIGNAL &&
	       (uk_sigismember(&thread->signal->sigwait_set, signum) ||
		pprocess_signal_is_deliverable(thread, signum));
}

/* The thread that waits for a signal sent to the process or to a thread */
static struct posix_thread *signal_find_waiter(struct posix_process *proc,
					       struct posix_thread *thread,
					       int signum)
{
	struct posix_thread *next;

	if (thread)
		return signal_waits_for(thread, signum) ? thread : NULL;

	uk_pprocess_foreach_pthread(proc, thread, next)
		if (signal_waits_for(thread, signum))
			return thread;
	return NULL;
}

/* The thread that is blocked by a system call that the signal interrupts. The
 * list starts with the main thread, which is the first choice on Linux as well.
 */
static struct posix_thread *signal_find_blocked(struct posix_process *proc,
						int signum)
{
	struct posix_thread *thread, *next;

	uk_pprocess_foreach_pthread(proc, thread, next)
		if (uk_thread_is_interruptible(thread->thread) &&
		    !pprocess_thread_exits(thread) &&
		    pprocess_signal_is_deliverable(thread, signum))
			return thread;
	return NULL;
}

/* Interrupt a thread, or all threads of the process that can take the signal.
 * The first one that returns from a system call gets it.
 */
static void signal_interrupt_locked(struct posix_process *proc,
				    struct posix_thread *thread, int signum)
{
	struct posix_thread *next;

	if (thread) {
		if (pprocess_signal_is_deliverable(thread, signum))
			uk_thread_interrupt(thread->thread);
		return;
	}
	uk_pprocess_foreach_pthread(proc, thread, next)
		if (pprocess_signal_is_deliverable(thread, signum))
			uk_thread_interrupt(thread->thread);
}

void pprocess_signal_end_wait_locked(struct posix_thread *thread)
{
	if (thread->state != POSIX_THREAD_BLOCKED_SIGNAL)
		return;
	thread->state = POSIX_THREAD_RUNNING;
	uk_semaphore_up(&thread->signal->deliver_semaphore);
}

/* Caller holds pprocess_lock. A standard signal may already be queued. */
static int signal_enqueue_locked(struct posix_process *proc,
				 struct posix_thread *thread,
				 struct uk_signal *sig)
{
	struct uk_signal_queue *queue;
	struct posix_thread *waiter;
	int signum = sig->siginfo.si_signo;

	if (unlikely(proc->signal->queued_count >= proc->signal->queued_max))
		return -EAGAIN;

	/* The signal goes to the thread that waits for it. No other thread
	 * can take it until that thread runs. SIGKILL is for all threads, the
	 * first one that runs terminates the process.
	 */
	waiter = signal_find_waiter(proc, thread, signum);
	if (waiter)
		thread = waiter;
	else if (!thread && signum != SIGKILL)
		thread = signal_find_blocked(proc, signum);

	queue = thread ? &thread->signal->sigqueue : &proc->signal->sigqueue;
	if (signum < SIGRTMIN && IS_PENDING(*queue, signum))
		return 0;

	signal_queue_locked(proc, thread, sig);
	if (waiter)
		pprocess_signal_end_wait_locked(waiter);
	else
		signal_interrupt_locked(proc, thread, signum);
	return 1;
}

/* Check if the wait of a thread has to end because of a signal, or because the
 * thread exits. A signal that is pending for the process moves to the thread,
 * see signal_enqueue_locked().
 */
static bool signal_claim_locked(struct posix_thread *thread)
{
	struct posix_process *proc = thread->process;
	struct uk_signal *sig;
	int signum;

	if (pprocess_thread_exits(thread))
		return true;

	pprocess_signal_foreach(signum) {
		if (!pprocess_signal_is_deliverable(thread, signum))
			continue;
		if (IS_PENDING(thread->signal->sigqueue, signum))
			return true;
		if (!IS_PENDING(proc->signal->sigqueue, signum))
			continue;
		sig = signal_dequeue_locked(proc, NULL, signum);
		if (sig)
			signal_queue_locked(proc, thread, sig);
		return true;
	}
	return false;
}

void pprocess_signal_wait(struct posix_thread *thread)
{
	unsigned long flags;

	flags = pprocess_lock_acquire();
	while (!signal_claim_locked(thread)) {
		thread->state = POSIX_THREAD_BLOCKED_SIGNAL;
		pprocess_lock_release(flags);
		uk_semaphore_down(&thread->signal->deliver_semaphore);
		flags = pprocess_lock_acquire();
	}
	pprocess_lock_release(flags);
}

/* Take the pending signal of a set with the lowest number */
static struct uk_signal *signal_take_locked(struct posix_thread *thread,
					    const uk_sigset_t *set)
{
	struct uk_signal *sig;
	int signum;

	pprocess_signal_foreach(signum) {
		if (!uk_sigismember(set, signum))
			continue;
		sig = signal_dequeue_locked(thread->process, thread, signum);
		if (!sig)
			sig = signal_dequeue_locked(thread->process, NULL,
						    signum);
		if (sig)
			return sig;
	}
	return NULL;
}

int pprocess_signal_wait_set(struct posix_thread *thread,
			     const uk_sigset_t *set, __nsec deadline,
			     struct uk_signal **sig)
{
	struct uk_semaphore *sem = &thread->signal->deliver_semaphore;
	unsigned long flags;
	__nsec now;
	int rc = 0;

	flags = pprocess_lock_acquire();
	uk_sigcopyset(&thread->signal->sigwait_set, set);
	while (!(*sig = signal_take_locked(thread, set))) {
		now = ukplat_monotonic_clock();
		if (now >= deadline) {
			rc = -EAGAIN;
			break;
		}
		/* Other signals end the wait unless they are masked */
		if (signal_claim_locked(thread)) {
			rc = -EINTR;
			break;
		}

		thread->state = POSIX_THREAD_BLOCKED_SIGNAL;
		pprocess_lock_release(flags);
		if (deadline == __NSEC_MAX)
			uk_semaphore_down(sem);
		else
			uk_semaphore_down_to(sem, deadline - now);
		flags = pprocess_lock_acquire();
		thread->state = POSIX_THREAD_RUNNING;
	}
	uk_sigemptyset(&thread->signal->sigwait_set);
	pprocess_lock_release(flags);
	return rc;
}

bool pprocess_signal_is_pending(struct posix_thread *thread)
{
	uk_sigset_t pending;
	unsigned long flags;
	bool found;

	/* System calls return here, avoid the lock if there is no signal */
	pending = __atomic_load_n(&thread->signal->sigqueue.pending,
				  __ATOMIC_ACQUIRE) |
		  __atomic_load_n(&thread->process->signal->sigqueue.pending,
				  __ATOMIC_ACQUIRE);
	if (likely(!(pending & ~thread->signal->mask) &&
		   !uk_thread_is_interrupted(thread->thread)))
		return false;

	flags = pprocess_lock_acquire();
	found = signal_is_pending_locked(thread);
	if (!found && !pprocess_thread_exits(thread))
		uk_thread_clear_interrupted(thread->thread);
	pprocess_lock_release(flags);
	return found;
}

struct uk_signal *pprocess_signal_dequeue(struct posix_process *proc,
					  struct posix_thread *thread,
					  int signum)
{
	struct uk_signal *sig;
	unsigned long flags;

	flags = pprocess_lock_acquire();
	sig = signal_dequeue_locked(proc, thread, signum);
	pprocess_lock_release(flags);
	return sig;
}

static void signal_clear_pending_locked(struct posix_process *proc, int signum,
					struct uk_list_head *unlinked)
{
	struct posix_thread *thread, *threadn;
	struct uk_signal *sig;

	while ((sig = signal_dequeue_locked(proc, NULL, signum)))
		uk_list_add_tail(&sig->list_head, unlinked);

	uk_pprocess_foreach_pthread(proc, thread, threadn) {
		while ((sig = signal_dequeue_locked(proc, thread, signum)))
			uk_list_add_tail(&sig->list_head, unlinked);
	}
}

static void signal_free_list(struct uk_list_head *unlinked)
{
	struct uk_signal *sig, *next;

	uk_list_for_each_entry_safe(sig, next, unlinked, list_head) {
		uk_list_del(&sig->list_head);
		uk_signal_free(sig);
	}
}

void pprocess_signal_clear_pending(struct posix_process *proc, int signum)
{
	unsigned long flags;

	UK_LIST_HEAD(unlinked);

	flags = pprocess_lock_acquire();
	signal_clear_pending_locked(proc, signum, &unlinked);
	pprocess_lock_release(flags);
	signal_free_list(&unlinked);
}

void pprocess_signal_action_set(struct posix_process *proc, int signum,
				const struct kern_sigaction *act,
				struct kern_sigaction *oldact)
{
	struct kern_sigaction *ks;
	unsigned long flags;

	UK_LIST_HEAD(unlinked);

	flags = pprocess_lock_acquire();
	ks = KERN_SIGACTION(proc, signum);
	*oldact = *ks;
	if (act) {
		*ks = *act;
		/* An ignored signal does not stay pending */
		if (IS_IGNORED(proc, signum))
			signal_clear_pending_locked(proc, signum, &unlinked);
	}
	pprocess_lock_release(flags);
	signal_free_list(&unlinked);
}

void pprocess_signal_action_take(struct posix_process *proc, int signum,
				 struct kern_sigaction *act)
{
	struct kern_sigaction *ks;
	unsigned long flags;

	flags = pprocess_lock_acquire();
	ks = KERN_SIGACTION(proc, signum);
	*act = *ks;
	if (ks->ks_handler != SIG_IGN && (ks->ks_flags & SA_RESETHAND))
		pprocess_signal_sigaction_clear(ks);
	pprocess_lock_release(flags);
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

static struct uk_signal *signal_prepare(struct uk_alloc *a, int signum,
					siginfo_t *siginfo)
{
	struct uk_signal *sig = uk_signal_alloc(a);

	if (!sig)
		return NULL;

	if (siginfo)
		set_siginfo_sigqueue(signum, &sig->siginfo, siginfo);
	else
		set_siginfo_kill(signum, &sig->siginfo);
	return sig;
}

int pprocess_signal_send_locked(struct posix_process *proc,
				struct posix_thread *thread,
				struct uk_signal *sig)
{
	int rc;

	if (!sig)
		return -EAGAIN;

	rc = signal_enqueue_locked(proc, thread, sig);
#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	if (rc > 0)
		pprocess_get(proc);
#endif
	return rc;
}

int pprocess_signal_send_finish(struct posix_process *proc __maybe_unused,
				struct uk_signal *sig,
				int signum __maybe_unused, int rc)
{
	if (rc <= 0) {
		uk_signal_free(sig);
		return rc;
	}

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	pprocess_signal_files_notify(proc, signum);
	pprocess_put(proc);
#endif
	return 0;
}

int pprocess_signal_send(struct posix_process *proc, int signum,
			 siginfo_t *siginfo)
{
	struct uk_signal *sig = signal_prepare(proc->_a, signum, siginfo);
	unsigned long flags;
	int rc;

	flags = pprocess_lock_acquire();
	rc = pprocess_signal_send_locked(proc, NULL, sig);
	pprocess_lock_release(flags);
	return pprocess_signal_send_finish(proc, sig, signum, rc);
}

void pprocess_signal_restore_mask(struct posix_thread *thread)
{
	if (!thread->signal->restore_mask)
		return;
	thread->signal->mask = thread->signal->saved_mask;
	thread->signal->restore_mask = false;
}

static bool signal_is_unsupported(int signum)
{
	if (likely(signum != SIGSTOP && signum != SIGCONT))
		return false;
	uk_pr_warn("Process stop / resume not supported. Ignoring\n");
	return true;
}

int pprocess_signal_process_do(pid_t pid, int signum, siginfo_t *siginfo)
{
	struct posix_process *proc;
	struct uk_signal *sig;
	unsigned long flags;
	int rc = 0;

	if (unlikely(signum != 0 && !IS_VALID(signum)))
		return -EINVAL;

	if (unlikely(signal_is_unsupported(signum)))
		return 0;

	flags = pprocess_lock_acquire();
	proc = pid2pprocess(pid);
	if (!proc || !signal_check_perm(proc)) {
		pprocess_lock_release(flags);
		return proc ? -EPERM : -ESRCH;
	}
	if (!signum || pprocess_signal_should_drop(proc, signum)) {
		pprocess_lock_release(flags);
		return 0;
	}
	pprocess_get(proc);
	pprocess_lock_release(flags);

	/* Allocate outside the lock, then check the PID again. */
	sig = signal_prepare(proc->_a, signum, siginfo);
	flags = pprocess_lock_acquire();
	if (pid2pprocess(pid) != proc) {
		rc = -ESRCH;
	} else if (!pprocess_signal_should_drop(proc, signum)) {
		rc = pprocess_signal_send_locked(proc, NULL, sig);
	}
	pprocess_lock_release(flags);
	rc = pprocess_signal_send_finish(proc, sig, signum, rc);
	pprocess_put(proc);
	return rc;
}

/* One recipient of a signal that is sent to several processes */
struct signal_recipient {
	struct posix_process *proc;
	struct uk_signal *sig;
	int rc;
};

static void signal_recipients_free(struct signal_recipient *recipients,
				   unsigned int count)
{
	if (!recipients)
		return;
	for (unsigned int i = 0; i < count; i++)
		uk_signal_free(recipients[i].sig);
	uk_free(uk_alloc_get_default(), recipients);
}

static struct signal_recipient *signal_recipients_alloc(unsigned int count,
							int signum,
							siginfo_t *siginfo)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct signal_recipient *recipients;

	recipients = uk_calloc(a, count, sizeof(*recipients));
	if (unlikely(!recipients))
		return NULL;

	for (unsigned int i = 0; i < count; i++) {
		recipients[i].sig = signal_prepare(a, signum, siginfo);
		if (unlikely(!recipients[i].sig)) {
			signal_recipients_free(recipients, i);
			return NULL;
		}
	}
	return recipients;
}

/* The members of a group or, for -1, all processes but init and the caller */
static bool signal_selects(struct posix_process *proc, pid_t pgid,
			   struct posix_process *caller)
{
	if (pgid != -1)
		return proc->pgid == pgid;
	return proc->pid != UK_PID_INIT && proc != caller;
}

/* Nothing is queued for a zombie, or if the signal would be ignored */
static bool signal_is_queued_for(struct posix_process *proc, int signum)
{
	return signum && proc->state == POSIX_PROCESS_RUNNING &&
	       signal_check_perm(proc) &&
	       !pprocess_signal_should_drop(proc, signum);
}

int pprocess_signal_group_do(pid_t pgid, int signum, siginfo_t *siginfo)
{
	struct posix_process *caller = pthread_self ? pthread_self->process
						    : NULL;
	struct signal_recipient *recipients = NULL, *recipient;
	unsigned int count, max = 0, i;
	struct posix_process *proc;
	unsigned long flags;
	int rc = -ESRCH;

	UK_ASSERT(pgid >= -1);

	if (unlikely(signum != 0 && !IS_VALID(signum)))
		return -EINVAL;

	if (unlikely(signal_is_unsupported(signum)))
		return 0;

	if (unlikely(!pgid && !caller))
		return -ESRCH;

	for (;;) {
		flags = pprocess_lock_acquire();
		if (!pgid)
			pgid = caller->pgid;
		count = 0;
		uk_pprocess_foreach(proc)
			if (signal_selects(proc, pgid, caller) &&
			    signal_is_queued_for(proc, signum))
				count++;
		if (count <= max)
			break;
		pprocess_lock_release(flags);

		/* Allocate outside the lock, then count again */
		signal_recipients_free(recipients, max);
		max = count;
		recipients = signal_recipients_alloc(max, signum, siginfo);
		if (unlikely(!recipients))
			return -EAGAIN;
	}

	/* No process can join or leave the group in the middle of this. It is
	 * enough if one of the members can be signaled.
	 */
	recipient = recipients;
	uk_pprocess_foreach(proc) {
		int err = 0;

		if (!signal_selects(proc, pgid, caller))
			continue;
		if (unlikely(!signal_check_perm(proc))) {
			err = -EPERM;
		} else if (signal_is_queued_for(proc, signum)) {
			err = pprocess_signal_send_locked(proc, NULL,
							  recipient->sig);
			if (proc->clones)
				proc->group_signal_seq++;
			recipient->proc = proc;
			recipient->rc = err;
			recipient++;
		}
		if (rc)
			rc = MIN(err, 0);
	}
	pprocess_lock_release(flags);

	for (i = 0; i < count; i++) {
		pprocess_signal_send_finish(recipients[i].proc,
					    recipients[i].sig, signum,
					    recipients[i].rc);
		recipients[i].sig = NULL;
	}
	signal_recipients_free(recipients, max);
	return rc;
}

int pprocess_signal_thread_do(pid_t tgid, pid_t tid, int signum,
			      siginfo_t *siginfo)
{
	struct posix_process *proc = NULL;
	struct posix_thread *thread;
	struct uk_signal *sig;
	unsigned long flags;
	bool valid = !signum || IS_VALID(signum);
	int rc = 0;

	sig = valid && signum ?
	      signal_prepare(uk_alloc_get_default(), signum, siginfo) : NULL;
	flags = pprocess_lock_acquire();
	thread = tid2pthread(tid);
	if (unlikely(!thread || uk_list_empty(&thread->thread_list_entry))) {
		rc = tgid && !siginfo ? -ESRCH : -EINVAL;
	} else if ((tgid || siginfo) && tgid != thread->process->pid) {
		rc = -ESRCH;
	} else if (!valid) {
		rc = -EINVAL;
	} else if (siginfo && siginfo->si_code != SI_QUEUE) {
		rc = -EPERM;
	} else if (signum) {
		proc = thread->process;
		rc = pprocess_signal_send_locked(proc, thread, sig);
	}
	pprocess_lock_release(flags);
	return pprocess_signal_send_finish(proc, sig, signum, rc);
}

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
/* execve(2): a handler is code of the image being replaced. Caught signals
 * go back to their default, ignored ones stay ignored, and the alternate
 * stack, the old image's memory too, goes. Without this a program inherited
 * the handlers its parent set before vfork() and exec(): a signal it did not
 * catch ran its parent's code instead.
 */
static int pprocess_signal_execve(void *data)
{
	struct posix_process_execve_event_data *event_data = data;
	struct uk_sigaction *shared, *own = NULL;
	struct posix_process *pproc;
	unsigned long flags;
	int signum;

	pproc = pid2pprocess(event_data->pid);
	UK_ASSERT(pproc);

	/* A table shared with other processes (CLONE_SIGHAND) stays theirs */
	shared = pproc->signal->sigaction;
	if (uk_refcount_read(&shared->refcnt) > 1) {
		own = uk_malloc(pproc->_a, sizeof(*own));
		if (unlikely(!own))
			return -ENOMEM;
		own->alloc = pproc->_a;
		uk_refcount_init(&own->refcnt, 1);
	}

	/* Other processes look at the table when they send a signal */
	flags = pprocess_lock_acquire();
	if (own) {
		memcpy(own->ks, shared->ks, sizeof(own->ks));
		pproc->signal->sigaction = own;
	}
	pprocess_signal_foreach(signum) {
		if (KERN_SIGACTION(pproc, signum)->ks_handler != SIG_IGN)
			pprocess_signal_sigaction_clear(
				KERN_SIGACTION(pproc, signum));
	}
	pproc->signal->altstack = (stack_t){ .ss_flags = SS_DISABLE };
	/* The new program does not know what clone() was called with */
	pproc->exit_signal = SIGCHLD;
	pprocess_lock_release(flags);

	if (own)
		pprocess_signal_sigaction_release(shared);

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

	pd->altstack.ss_flags = SS_DISABLE;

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
	uk_sigemptyset(&td->saved_mask);
	td->restore_mask = false;
	uk_sigemptyset(&td->sigwait_set);
	uk_sigemptyset(&td->sigqueue.pending);

	pprocess_signal_foreach(signum)
		UK_INIT_LIST_HEAD(&td->sigqueue.list_head[signum]);

	uk_semaphore_init(&thread->signal->deliver_semaphore, 0);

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
			uk_signal_free(sig);

	pprocess_signal_sigaction_release(process->signal->sigaction);
#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	uk_signal_files_ctx_detach(&process->signal->sigfiles_ctx);
#endif
	uk_free(process->_a, process->signal);
}

void pprocess_signal_tdesc_free(struct posix_thread *thread)
{
	struct posix_process *pproc;
	struct uk_signal *sig;
	int signum;

	UK_ASSERT(thread);
	UK_ASSERT(thread->signal);

	pproc = thread->process;
	UK_ASSERT(pproc);

	pprocess_signal_foreach(signum)
		while ((sig = pprocess_signal_dequeue(pproc, thread, signum)))
			uk_signal_free(sig);

	uk_free(thread->_a, thread->signal);
}
