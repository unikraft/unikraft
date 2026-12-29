/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_PROCESS_SIGNAL_H__
#define __UK_PROCESS_SIGNAL_H__

#if !__ASSEMBLY__
#include <limits.h>
#include <signal.h>
#include <stdbool.h>

#include <arch/signal.h>
#include <uk/alloc.h>
#include <uk/list.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/semaphore.h>

#include "process.h"
#include "sigset.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
#include "signal_file.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */
#endif /* __ASSEMBLY__ */

#define SIG_ARRAY_COUNT		_NSIG /* SIGRTMAX + 1 */

/* struct pprocess_signal_handler_ctx */
#define	PPROCESS_SIGHNDL_CTX_FN_OFFS	 0/* handler_fn */
#define	PPROCESS_SIGHNDL_CTX_SP_OFFS	 8/* handler_sp */
#define	PPROCESS_SIGHNDL_CTX_SI_OFFS	16/* siginfo_t */
#define	PPROCESS_SIGHNDL_CTX_UC_OFFS	24/* ucontext_t */
#define	PPROCESS_SIGHNDL_CTX_SN_OFFS	32/* signum */

#if !__ASSEMBLY__
/* Check if signal number is valid */
#define IS_VALID(_signum)						\
	((_signum) > 0 && (_signum) <= SIGRTMAX)

/* Test a pending bit published by the signal queue lock holder. */
#define IS_PENDING(_sigqueue, _signum)					\
	(__atomic_load_n(&(_sigqueue).pending, __ATOMIC_ACQUIRE) &	\
	 (1UL << ((_signum) - 1)))

/* Check if posix thread masks signal number */
#define IS_MASKED(_t, _signum)						\
	uk_sigismember(&(_t)->signal->mask, (_signum))

/* Sets a posix thread's mask of the given signal number */
#define SET_MASKED(_t, _signum)						\
	uk_sigaddset(&(_t)->signal->mask, (_signum))

/* Check if signal is ignored by a process. A signal is ignored if it
 * is explicitly set to IGNORE by sigaction, or if it is set to its
 * default action and that action is IGNORE.
 */
#define IS_IGNORED(_pproc, _signum)					\
	((KERN_SIGACTION(_pproc, _signum)->ks_handler == SIG_IGN) ||	\
	 (KERN_SIGACTION(_pproc, _signum)->ks_handler == SIG_DFL &&	\
	  UK_BIT(_signum) & SIGACT_IGN_MASK))

/* Helper to get pointer to kern_sigaction from process,
 * for a given signal
 */
#define KERN_SIGACTION(_proc, _signum)					\
	({								\
		UK_ASSERT((_proc)->signal);				\
		UK_ASSERT((_proc)->signal->sigaction);			\
		&(_proc)->signal->sigaction->ks[_signum];		\
	})

/* Helper to iterate over all signals (std + rt) */
#define pprocess_signal_foreach(_sn)					\
	for ((_sn) = 1; (__sz)(_sn) < SIG_ARRAY_COUNT; (_sn)++)

/* Helper to iterate over standard signals */
#define pprocess_stdsig_foreach(_sn)					\
	for ((_sn) = 1; (__sz)(_sn) < SIGRTMIN; (_sn)++)

/* Kernel version of `struct sigaction` passed to rt_sigaction(). The order
 * of the elements of this struct is different of the `struct sigaction`
 * passed to the sigaction() glibc wrapper.
 */
struct kern_sigaction {
	void *ks_handler;
	unsigned long ks_flags;
	void (*ks_restorer)(void);
	uk_sigset_t ks_mask;
};

struct uk_sigaction {
	struct kern_sigaction ks[SIG_ARRAY_COUNT];
	struct uk_alloc *alloc;
	__atomic refcnt;
};

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING

/* Descriptor of a pending signal.
 *
 * Each pending signal is described as a set of
 * information `siginfo`. This includes the signal
 * number, sending pid, address of faulting
 * instruction, and more. The individual fields of
 * `siginfo_t` are described in `man siginfo_t`.
 */
struct uk_signal {
	siginfo_t siginfo;
	struct uk_list_head list_head;
	struct uk_alloc *alloc;
};

static inline struct uk_signal *uk_signal_alloc(struct uk_alloc *alloc)
{
	struct uk_signal *sig = uk_zalloc(alloc, sizeof(*sig));

	if (sig)
		sig->alloc = alloc;
	return sig;
}

static inline void uk_signal_free(struct uk_signal *sig)
{
	if (sig)
		uk_free(sig->alloc, sig);
}

/* Descriptor of a signal queue.
 *
 * Pending signals are expressed in a signal set, that
 * provides information on which signal numbers are pending.
 *
 * By POSIX, standard signals are queued once regardless of
 * the number of times the signal was issued by the sender.
 * Real-time signals allow in-order delivery of multiple
 * instances of a given signal.
 *
 * This structure maintains an list of `struct uk_signal` for
 * each signal number. Lists of standard signals can only
 * contain a single item.
 */
struct uk_signal_queue {
	uk_sigset_t pending;
	struct uk_list_head list_head[SIG_ARRAY_COUNT];
};

/* Signal descriptor of a posix_process.
 *
 * A process may queue up to `queued_max` signals,
 * the value of which is set at init time.
 * POSIX requires at least _POSIX_SIGQUEUE_MAX
 * signals, while Linux allows the user to configure
 * that value via rlimit.
 *
 * Signals can be targeting the process, or individual
 * threads. Signals pending for the process are queued
 * in `sigqueue`. Signals pending for individual
 * threads are queued in thread-specific queues (see
 * `struct uk_signal_tdesc`).
 *
 * Each signal defines a signal action, which may
 * be the default one or a custom one specified by
 * calling `rt_sigaction`. Signal actions are defined
 * at the process level, i.e. are common for all
 * threads of a given process.
 */
struct uk_signal_pdesc {
	__sz queued_count;
	__sz queued_max;
	struct uk_signal_queue sigqueue;
	/* We use dynamically allocated memory for sigaction as passing
	 * CLONE_SIGHAND to clone() requires that the parent and the child
	 * share the same set of handlers.
	 */
	struct uk_sigaction *sigaction;
#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
	struct uk_signal_files_ctx sigfiles_ctx;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */
};

/* Signal descriptor of a posix_thread.
 *
 * Each thread maintains its own signal mask.
 * That mask applies to signals targeting
 * that thread, and also impacts the delivery
 * of process-wide signals, as these are
 * delivered to the first thread that does
 * not mask that signal.
 *
 * Each thread also maintains its own signal
 * queue, as besides signals targeting the
 * process, signals can target individual
 * threads. For details on signal queues see
 * the description of `struct uk_signal_queue`.
 *
 * rt_sigsuspend() replaces the mask until the
 * signal is delivered. `saved_mask` is the mask
 * to restore if `restore_mask` is set.
 */
struct uk_signal_tdesc {
	stack_t altstack;
	uk_sigset_t mask;
	uk_sigset_t saved_mask;
	bool restore_mask;
	uk_sigset_t sigwait_set;
	struct uk_signal_queue sigqueue;
	struct uk_semaphore deliver_semaphore;
};

static inline void pprocess_signal_altstack_reset(struct uk_signal_tdesc *td)
{
	td->altstack = (stack_t){ .ss_flags = SS_DISABLE };
}

static inline unsigned int
pprocess_signal_altstack_flags(const stack_t *stack, __uptr sp)
{
	__uptr base = (__uptr)stack->ss_sp;

	if (stack->ss_flags)
		return stack->ss_flags;
	if (sp > base && sp - base <= stack->ss_size)
		return SS_ONSTACK;
	return 0;
}

static inline bool
pprocess_signal_switch_altstack(const stack_t *stack, __uptr sp,
				unsigned long flags)
{
	unsigned int state = pprocess_signal_altstack_flags(stack, sp);

	return (flags & SA_ONSTACK) && !(state & (SS_DISABLE | SS_ONSTACK));
}

/* System error descriptor passed to handler */
struct sys_error_desc {
	int signum;
	__uptr auxsp;
	__vaddr_t vaddr;
};

/* Allocate signal descriptor of a posix process */
int pprocess_signal_pdesc_alloc(struct posix_process *proc);

/* Allocate signal descriptor of a posix thread */
int pprocess_signal_tdesc_alloc(struct posix_thread *thread);

/* Initialize signal descriptors of a posix process */
int pprocess_signal_pdesc_init(struct posix_process *proc);

/* Initialize signal descriptors of a posix thread */
int pprocess_signal_tdesc_init(struct posix_thread *thread);

/* Free signal descritors of a posix process
 *
 * This function is safe to call at thread termination as
 * we reject signals once the process exits.
 */
void pprocess_signal_pdesc_free(struct posix_process *process);

/* Free signal descritors of a posix thread
 *
 * This function is safe to call at thread termination as
 * we reject signals once the process exits.
 */
void pprocess_signal_tdesc_free(struct posix_thread *thread);

/* Dequeue a signal from a thread or process
 *
 * Setting pthread to NULL signifies that the signal
 * is queued at the process
 */
struct uk_signal *pprocess_signal_dequeue(struct posix_process *pproc,
					  struct posix_thread *pthread,
					  int signum);

/* Allocates and, upon success, acquires a new instance of uk_sigaction.
 * Does not clear or otherwise initialize signal dispositions.
 */
int pprocess_signal_sigaction_new(struct uk_alloc *alloc,
				  struct uk_signal_pdesc *pd);

static inline void pprocess_signal_sigaction_acquire(struct uk_sigaction *sa)
{
	uk_refcount_acquire(&sa->refcnt);
}

static inline void pprocess_signal_sigaction_release(struct uk_sigaction *sa)
{
	if (uk_refcount_release(&sa->refcnt))
		uk_free(sa->alloc, sa);
}

/* Clears the fields of an instance of struct uk_sigaction */
void pprocess_signal_sigaction_clear(struct kern_sigaction *ks);

/* Read the disposition of a signal and, if act is set, replace it */
void pprocess_signal_action_set(struct posix_process *proc, int signum,
				const struct kern_sigaction *act,
				struct kern_sigaction *oldact);

/* Read the disposition of a signal that is about to be delivered. With
 * SA_RESETHAND, the default is restored at once, so that the handler can
 * install another one.
 */
void pprocess_signal_action_take(struct posix_process *proc, int signum,
				 struct kern_sigaction *act);

/* Wait for a signal that is delivered to the thread, the current one, when it
 * returns from its system call.
 */
void pprocess_signal_wait(struct posix_thread *thread);

/* Wait for a signal of the set until the monotonic clock has reached the
 * deadline, or without a limit with __NSEC_MAX. Returns zero and the signal,
 * which the caller frees, -EAGAIN at the deadline, or -EINTR if a signal
 * outside of the set is delivered to the thread, the current one, when it
 * returns from its system call.
 */
int pprocess_signal_wait_set(struct posix_thread *thread,
			     const uk_sigset_t *set, __nsec deadline,
			     struct uk_signal **sig);

/* End the wait of a thread that exits. The caller holds pprocess_lock. */
void pprocess_signal_end_wait_locked(struct posix_thread *thread);

/* Check if the thread, the current one, has to take a signal. If not, its next
 * system call is not interrupted, unless the thread exits.
 */
bool pprocess_signal_is_pending(struct posix_thread *thread);

/* Restore the mask that rt_sigsuspend() has replaced */
void pprocess_signal_restore_mask(struct posix_thread *thread);

/* Clear pending signal(s) from process. If the signum corresponds to
 * an std-signal, it clears that an signal from pending. Otherwise,
 * if signum corresponding an rt-signal it clears all instances from
 * the queue.
 */
void pprocess_signal_clear_pending(struct posix_process *proc, int signum);

/* Signal a process (abstraction for kill / sigqueueinfo) */
int pprocess_signal_process_do(pid_t pid, int signum, siginfo_t *siginfo);

/* Signal a process group, or the group of the caller if pgid is zero. With
 * pgid -1, signal all processes except for init and the caller.
 */
int pprocess_signal_group_do(pid_t pgid, int signum, siginfo_t *siginfo);

/* Signal a thread (abstraction for kill / sigqueueinfo) */
int pprocess_signal_thread_do(pid_t tgid, pid_t tid, int signum,
			      siginfo_t *siginfo);

/* Signal a process */
int pprocess_signal_send(struct posix_process *proc, int signum,
			 siginfo_t *siginfo);

/* Queue a prepared signal at a process or, if set, at one of its threads.
 * The caller holds pprocess_lock and passes the result, once the lock is
 * released, to pprocess_signal_send_finish(). Together both calls consume
 * the signal.
 */
int pprocess_signal_send_locked(struct posix_process *proc,
				struct posix_thread *thread,
				struct uk_signal *sig);
int pprocess_signal_send_finish(struct posix_process *proc,
				struct uk_signal *sig, int signum, int rc);

/* Jump to signal handler
 *
 * Trampoline to jump from unikraft to userspace context.
 *
 * @param signum signal number
 * @param si     data to pass as the 2nd parameter to the handler
 *               if SA_SIGINFO is set, or NULL
 * @param ctx    user context to pass as the 3rd parameter to
 *               the handler if SA_SIGINFO is set, or NULL
 * @param sp     the user stack pointer address to switch to
 *               before calling the handler
 */
void pprocess_signal_arch_jmp_handler(struct ukarch_execenv *execenv,
				      int signum, siginfo_t *si,
				      ucontext_t *ctx,
				      void *handler, void *sp);

/* Populate POSIX u_context from ukarch_execenv */
void pprocess_signal_arch_set_ucontext(struct ukarch_execenv *execenv,
				       ucontext_t *ucontext);

/* Populate ukarch_execenv from POSIX u_context */
void pprocess_signal_arch_get_ucontext(ucontext_t *ucontext,
				       struct ukarch_execenv *execenv);

/* Checks whether a signal can be delivered to a given thread, depending
 * on the thread's mask, whether the process chooses to ingores this signal,
 * or whether the process uses a default disposition of ignore.
 *
 * Does NOT check permissions.
 */
bool pprocess_signal_is_deliverable(struct posix_thread *pthread, int signum);

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
/* Add a signal file to a process in order to track it */
static inline
void pprocess_signal_file_add(struct posix_process *pproc,
			      struct uk_signal_file *sigf)
{
	uk_signal_files_ctx_add(&pproc->signal->sigfiles_ctx, sigf);
}

/* Notify the signal files of a process */
static inline
void pprocess_signal_files_notify(struct posix_process *pproc, int signum)
{
	uk_signal_files_ctx_notify(&pproc->signal->sigfiles_ctx, signum);
}

#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */

/*
 * Check if a signal should be dropped: it is ignored by the process and
 * there are no signal files that are monitoring for this signal.
 */
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
static inline
bool pprocess_signal_should_drop(struct posix_process *pproc, int signum)
{
	return IS_IGNORED(pproc, signum) &&
	       !uk_signal_files_ctx_is_set(&pproc->signal->sigfiles_ctx,
					   signum);
}
#else /* !CONFIG_LIBPOSIX_PROCESS_SIGNALFD */
static inline
bool pprocess_signal_should_drop(struct posix_process *pproc, int signum)
{
	return IS_IGNORED(pproc, signum);
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_SIGNALFD */
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#endif /* !__ASSEMBLY__ */
#endif /* __UK_PROCESS_SIGNAL_H__ */
