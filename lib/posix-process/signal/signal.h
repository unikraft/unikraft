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

#if !__ASSEMBLY__
/* Check if signal number is valid */
#define IS_VALID(_signum)						\
	((_signum) > 0 && (_signum) <= SIGRTMAX)

/* Check whether signal number is pending in sigqueue */
#define IS_PENDING(_sigqueue, _signum)					\
	uk_sigismember(&(_sigqueue).pending, (_signum))

/* Set signal number in sigqueue */
#define SET_PENDING(_sigqueue, _signum)					\
	uk_sigaddset(&(_sigqueue).pending, (_signum))

/* Clear a signal from a sigqueue */
#define RESET_PENDING(_sigqueue, _signum)				\
	uk_sigdelset(&(_sigqueue).pending, (_signum))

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

/* Allocate and return `struct uk_signal` or NULL */
#define uk_signal_alloc(_alloc)						\
	uk_zalloc(_alloc, sizeof(struct uk_signal))

/* Free a previously allocated `struct uk_signal` */
#define uk_signal_free(_alloc, _sig)					\
	uk_free(_alloc, _sig)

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
};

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

/* What a handler on the program's stack leaves to the code it interrupted
 * below that code's stack pointer: x86_64's red zone, nothing on arm64 (as
 * on Linux)
 */
#if CONFIG_ARCH_X86_64
#define PPROCESS_SIGNAL_REDZONE		128
#else /* !CONFIG_ARCH_X86_64 */
#define PPROCESS_SIGNAL_REDZONE		0
#endif /* !CONFIG_ARCH_X86_64 */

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
 */
struct uk_signal_tdesc {
	uk_sigset_t mask;
	/* The mask sigsuspend() replaced, put back once the signals it
	 * waited for are delivered (see uk_signal_deliver())
	 */
	uk_sigset_t sigsuspend_saved;
	__bool sigsuspend_restore;
	uk_sigset_t sigwait_set;
	struct uk_signal_queue sigqueue;
	struct uk_semaphore deliver_semaphore;
	struct uk_semaphore pending_semaphore;
	/* The alternate signal stack (sigaltstack()): each thread's own, as
	 * on Linux, where runtimes give one to each thread
	 */
	stack_t altstack;
};

/* System error descriptor passed to handler */
struct sys_error_desc {
	int signum;
	__uptr auxsp;
	__vaddr_t vaddr;	/* The fault address of a memory access */
	__vaddr_t pc;		/* The faulting instruction */
	__vaddr_t sp;		/* The stack pointer at the fault */
#if CONFIG_ARCH_ARM_64
	__u64 esr;		/* What faulted, for the siginfo code */
#endif /* CONFIG_ARCH_ARM_64 */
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

/* Clear pending signal(s) from process. If the signum corresponds to
 * an std-signal, it clears that an signal from pending. Otherwise,
 * if signum corresponding an rt-signal it clears all instances from
 * the queue.
 */
void pprocess_signal_clear_pending(struct posix_process *proc, int signum);

/* Get next pending signal of a given thread */
struct uk_signal *pprocess_signal_next_pending_t(struct posix_thread *pthread);

/* Signal a process (abstraction for kill / sigqueueinfo) */
int pprocess_signal_process_do(pid_t pid, int signum, siginfo_t *siginfo);

/* Make the other threads of @pproc, which a signal ends, leave the system
 * calls they are blocked in (UK_THREADF_INTERRUPT)
 */
void pprocess_signal_interrupt(struct posix_process *pproc);

/* Signal a thread (abstraction for kill / sigqueueinfo) */
int pprocess_signal_thread_do(int tid, int signum, siginfo_t *siginfo);

/* pause() and sigsuspend(): sleep until a signal @pthread takes is
 * queued, unless one already is
 */
void pthread_signal_pause(struct posix_thread *pthread);

/* Signal @parent that a child exits, with @signum, the child's exit
 * signal: as kill() would (dropped if ignored and blocked by no thread,
 * init spared, a signal that ends @parent ends it)
 */
int pprocess_signal_notify_parent(struct posix_process *parent, int signum);

/* Signal a process */
int pprocess_signal_send(struct posix_process *proc, int signum,
			 siginfo_t *siginfo);

/* Build at @sp, the top of the stack a handler runs on, the frame it finds
 * there, as Linux lays it out: the context @execenv holds (with its
 * extended state), @mask as the mask to return to, @ss as the alternate
 * stack, the signal's information @si and the return address @restorer.
 * @execenv then enters @handler on it, with the signal number, @si and
 * the context as arguments. Returns -1, having changed nothing, if the
 * frame would reach below @lo (the bottom of the alternate stack it is
 * placed on, else 0).
 */
int pprocess_signal_arch_frame_push(struct ukarch_execenv *execenv,
				    __uptr sp, __uptr lo, const siginfo_t *si,
				    void *handler, void *restorer,
				    const uk_sigset_t *mask,
				    const stack_t *ss);

/* rt_sigreturn(): load @execenv, a system call's, with the context the
 * frame the program's stack pointer is on records, as the handler left it,
 * and give the mask it records in @mask and, in @ret, the value of the
 * register the call's result goes to. Returns 0, or -1 for a context the
 * CPU cannot go back to (the process is then to end of a SIGSEGV, as on
 * Linux).
 */
int pprocess_signal_arch_frame_pop(struct ukarch_execenv *execenv,
				   uk_sigset_t *mask, long *ret);

/* Send @execenv, a system call's, back to its system call instruction,
 * with @rret0 in the register the result went to: the call is made again
 */
void pprocess_signal_arch_restart(struct ukarch_execenv *execenv,
				  long rret0);

/* Whether @sp is on the alternate stack of @pthread */
__bool pprocess_signal_on_altstack(struct posix_thread *pthread, __uptr sp);

/* Where a handler installed without SA_RESTORER returns: rt_sigreturn() */
void pprocess_signal_restorer(void);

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

/* Remove a signal file from a process */
static inline
void pprocess_signal_file_del(struct posix_process *pproc,
			      struct uk_signal_file *sigf)
{
	uk_signal_files_ctx_del(&pproc->signal->sigfiles_ctx, sigf);
}

/* Notify the signal files of a process */
static inline
void pprocess_signal_files_notify(struct posix_process *pproc, int signum)
{
	uk_signal_files_ctx_notify(&pproc->signal->sigfiles_ctx, signum);
}

/* Notify the signal files of a thread */
static inline
void pthread_signal_files_notify(struct posix_process *pproc,
				 struct posix_thread *pthread __unused,
				 int signum)
{
	/*
	 * TODO: Set file event for one specific thread only.
	 * We do it like this for now because we don't have individual
	 * thread notification yet
	 */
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
