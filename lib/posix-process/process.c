/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2017, NEC Europe Ltd., NEC Corporation. All rights reserved.
 * Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/config.h>
#include <sys/types.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>
#include <uk/config.h>
#include <uk/syscall.h>

struct uk_thread *pprocess_thread_main;

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <signal.h> /* SIGCHLD */

#include <uk/bitops/bitmap.h>
#include <uk/list.h>
#include <uk/alloc.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/init.h>
#include <uk/errptr.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/process.h>

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#include "process.h"

/**
 * System global lists
 * NOTE: We pre-allocate PID/TID 0 which is reserved by the kernel.
 *       An application should never get PID/TID 0 assigned.
 */
static struct posix_thread *tid_thread[TIDMAP_SIZE];
static unsigned long tid_map[UK_BITS_TO_LONGS(TIDMAP_SIZE)] = { [0] = 0x01UL };

/* How often groups, sessions and owners of files use a number as their ID */
static unsigned int tid_users[TIDMAP_SIZE];

/* Process Table */
struct posix_process *pid_process[TIDMAP_SIZE];
__spinlock pprocess_lock = UKARCH_SPINLOCK_INITIALIZER();

/**
 * Thread-local posix_thread reference
 */
__uk_tls struct posix_thread *pthread_self = NULL;

/**
 * Helpers to find and reserve a `pid_t` (caller holds pprocess_lock)
 */
static inline pid_t find_free_tid_locked(void)
{
	static pid_t prev = 0;
	unsigned long found;

	/* search starting from last position */
	found = uk_find_next_zero_bit(tid_map, TIDMAP_SIZE, prev + 1);
	if (found == TIDMAP_SIZE) {
		/* search again starting from the beginning */
		found = uk_find_first_zero_bit(tid_map, TIDMAP_SIZE);
	}
	if (found == TIDMAP_SIZE) {
		/* no free PID */
		uk_pr_err("Could not allocate TID: Out of TIDs (configured max: %d)\n",
			  CONFIG_LIBPOSIX_PROCESS_MAX_PID);
		return -1;
	}

	prev = found;
	return found;
}

static pid_t find_and_reserve_tid(void)
{
	unsigned long flags;
	pid_t tid;

	flags = pprocess_lock_acquire();
	tid = find_free_tid_locked();
	if (tid > 0)
		uk_set_bit(tid, tid_map);
	pprocess_lock_release(flags);
	return tid;
}

/* A number stays reserved while it names a thread, a process, a group or
 * session that still has a member, or the owner of a file.
 */
static void release_tid_locked(pid_t tid)
{
	UK_ASSERT(tid > 0 && tid <= CONFIG_LIBPOSIX_PROCESS_MAX_PID);

	if (!tid_thread[tid] && !pid_process[tid] && !tid_users[tid])
		uk_clear_bit(tid, tid_map);
}

static void release_tid(pid_t tid)
{
	unsigned long flags;

	flags = pprocess_lock_acquire();
	release_tid_locked(tid);
	pprocess_lock_release(flags);
}

void pprocess_id_get_locked(pid_t id)
{
	UK_ASSERT(id > 0 && id <= CONFIG_LIBPOSIX_PROCESS_MAX_PID);
	UK_ASSERT(uk_test_bit(id, tid_map));

	tid_users[id]++;
}

void pprocess_id_put_locked(pid_t id)
{
	UK_ASSERT(tid_users[id]);

	tid_users[id]--;
	release_tid_locked(id);
}

void pprocess_notify_threads_drained(struct posix_process *process)
{
	uk_store_n(&process->drain_events, process->drain_events + 1);
	uk_waitq_wake_up(&process->threads_drained);
}

int pprocess_clone_begin(struct posix_process *process,
			 __u64 *group_seq __maybe_unused)
{
	unsigned long flags;
	int rc = 0;

	flags = pprocess_lock_acquire();
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	*group_seq = process->group_signal_seq;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	if (process->exiting || pprocess_thread_exits(uk_pthread_current()))
		rc = -ESRCH;
	else
		process->clones++;
	pprocess_lock_release(flags);
	return rc;
}

void pprocess_clone_end(struct posix_process *process)
{
	unsigned long flags;

	flags = pprocess_lock_acquire();
	UK_ASSERT(process->clones);
	if (--process->clones == 0)
		pprocess_notify_threads_drained(process);
	pprocess_lock_release(flags);
}

void pprocess_claim_pthread_locked(struct posix_thread *pthread)
{
	uk_list_del_init(&pthread->thread_list_entry);
	pthread->process->thread_exits++;
}

struct posix_thread *pprocess_claim_pthread_exit(struct uk_thread *thread,
						 bool *became_empty)
{
	struct posix_thread *pthread;
	struct posix_process *pprocess;
	unsigned long flags;

	*became_empty = false;
	flags = pprocess_lock_acquire();
	pthread = uk_thread_uktls_var(thread, pthread_self);
	if (pthread && !uk_list_empty(&pthread->thread_list_entry)) {
		pprocess = pthread->process;
		pprocess_claim_pthread_locked(pthread);
		*became_empty = !pprocess->exiting &&
				uk_list_empty(&pprocess->threads);
		if (*became_empty)
			pprocess->exiting = true;
	} else {
		pthread = NULL;
	}
	pprocess_lock_release(flags);
	return pthread;
}

bool pprocess_claim_process_exit(struct posix_process *pprocess)
{
	unsigned long flags;
	bool claimed;

	UK_ASSERT(pprocess);

	flags = pprocess_lock_acquire();
	claimed = !pprocess->exiting &&
		  pprocess->state == POSIX_PROCESS_RUNNING;
	if (claimed)
		pprocess->exiting = true;
	pprocess_lock_release(flags);
	return claimed;
}

/* Allocate a thread for a process */
struct posix_thread *pprocess_create_pthread(struct posix_process *pprocess,
					     struct uk_thread *th)
{
	struct posix_thread *pthread;
	struct uk_alloc *a;
	unsigned long flags;
	pid_t tid;
	int err;

	UK_ASSERT(pprocess);
	UK_ASSERT(pprocess->_a);

	/* Take allocator from process */
	a = pprocess->_a;

	tid = find_and_reserve_tid();
	if (unlikely(tid < 0)) {
		err = -EAGAIN;
		goto err_out;
	}

	pthread = uk_zalloc(a, sizeof(*pthread));
	if (unlikely(!pthread)) {
		err = -ENOMEM;
		goto err_free_tid;
	}

	pthread->_a = a;
	pthread->process = pprocess;
	pthread->parent = uk_pthread_current();
	pthread->tid = tid;
	pthread->thread = th;

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	err = pprocess_signal_tdesc_alloc(pthread);
	if (unlikely(err)) {
		uk_pr_err("Could not allocate signal descriptor\n");
		/* Handle rollback manually to avoid adding more
		 * signal conditionals.
		 */
		uk_free(a, pthread);
		goto err_free_tid;
	}
	err = pprocess_signal_tdesc_init(pthread);
	if (unlikely(err)) {
		uk_pr_err("Could not initialize signal descriptor\n");
		/* Handle rollback manually to avoid adding more
		 * signal conditionals.
		 */
		pprocess_signal_tdesc_free(pthread);
		uk_free(a, pthread);
		goto err_free_tid;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	flags = pprocess_lock_acquire();
	if (unlikely(pprocess->exiting)) {
		pprocess_lock_release(flags);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
		pprocess_signal_tdesc_free(pthread);
#endif
		uk_free(a, pthread);
		err = -ESRCH;
		goto err_free_tid;
	}
	uk_thread_uktls_var(th, pthread_self) = pthread;
	__atomic_store_n(&tid_thread[tid], pthread, __ATOMIC_RELEASE);
	uk_list_add_tail(&pthread->thread_list_entry, &pprocess->threads);
	pprocess_lock_release(flags);

	uk_pr_debug("Process PID %d: New thread TID %d\n",
		    (int)pprocess->pid, (int)tid);
	return pthread;

err_free_tid:
	release_tid(tid);
err_out:
	return ERR2PTR(err);
}

/* Free thread that is part of a process
 * NOTE: The process is not released here when its thread list
 *       becomes empty.
 */
void pprocess_release_pthread(struct posix_thread *pthread)
{
	struct posix_process *process;
	unsigned long flags;

	UK_ASSERT(pthread);
	UK_ASSERT(pthread->_a);
	UK_ASSERT(pthread->process);
	process = pthread->process;

	uk_pr_debug("pid %d: Release tid %d\n",
		    pthread->process->pid, pthread->tid);

	flags = pprocess_lock_acquire();
	uk_thread_uktls_var(pthread->thread, pthread_self) = NULL;
	UK_ASSERT(uk_list_empty(&pthread->thread_list_entry));
	__atomic_store_n(&tid_thread[pthread->tid], NULL, __ATOMIC_RELEASE);
	release_tid_locked(pthread->tid);
	pprocess_lock_release(flags);

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_tdesc_free(pthread);
#endif
	uk_free(pthread->_a, pthread);

	flags = pprocess_lock_acquire();
	UK_ASSERT(process->thread_exits);
	if (--process->thread_exits == 0)
		pprocess_notify_threads_drained(process);
	pprocess_lock_release(flags);
}

int uk_posix_process_create_pthread(struct uk_thread *thread)
{
	struct posix_process *pprocess;
	struct posix_thread *pthread;

	pprocess = uk_pprocess_current();
	UK_ASSERT(pprocess);

	pthread = pprocess_create_pthread(pprocess, thread);
	if (unlikely(PTRISERR(pthread)))
		return PTR2ERR(pthread);

	return 0;
}

#if CONFIG_LIBUKVMEM_THREAD_VAS
void pprocess_set_vas(struct posix_process *process, struct uk_vas *vas)
{
	struct uk_vas *old = process->vas;

	UK_ASSERT(!vas || uk_vas_is_owned(vas));

	uk_vas_get(vas);
	process->vas = vas;
	uk_vas_put(old);
}

int pprocess_bind_thread_vas(struct uk_thread *thread)
{
	struct posix_thread *pthread;

	pthread = uk_thread_uktls_var(thread, pthread_self);
	UK_ASSERT(pthread);
	/* Threads run in the kernel VAS by default */
	if (!pthread->process->vas)
		return 0;
	return uk_thread_set_vas(thread, pthread->process->vas);
}
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

/* Create a new posix process for a given thread */
struct posix_process *pprocess_create(struct uk_alloc *a,
				      struct uk_thread *thread,
				      struct uk_thread *parent)
{
	struct posix_thread  *parent_pthread  = NULL;
	struct posix_process *parent_pprocess = NULL;
	struct posix_thread  **pthread;
	struct posix_thread  *_pthread;
	struct posix_process *pprocess;
	struct posix_process *orig_pprocess;
	int ret;

	/* Retrieve a reference to the `pthread_self` pointer on the remote TLS:
	 * Allows us changing the pointer value.
	 */
	pthread = &uk_thread_uktls_var(thread, pthread_self);

	if (parent)
		parent_pthread = uk_thread_uktls_var(parent, pthread_self);
	if (parent_pthread) {
		 /* if we have a parent pthread,
		  *  it must have a surrounding pprocess
		  */
		UK_ASSERT(parent_pthread->process);

		parent_pprocess = parent_pthread->process;
	}

	/* Allocate pprocess structure */
	pprocess = uk_zalloc(a, sizeof(*pprocess));
	if (!pprocess) {
		ret = -ENOMEM;
		goto err_out;
	}
	uk_refcount_init(&pprocess->refs, 1);
	pprocess->_a = a;
	UK_INIT_LIST_HEAD(&pprocess->threads);
	UK_INIT_LIST_HEAD(&pprocess->children);

	pprocess->state = POSIX_PROCESS_RUNNING;

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	ret = pprocess_signal_pdesc_alloc(pprocess);
	if (unlikely(ret)) {
		uk_pr_err("Could not allocate signal descriptor\n");
		/* Free manually as we can jump to err_free_pprocess
		 * after this allocation is successful.
		 */
		uk_free(a, pprocess);
		goto err_out;
	}
	ret = pprocess_signal_pdesc_init(pprocess);
	if (unlikely(ret)) {
		uk_pr_err("Could not initialize signal descriptor\n");
		goto err_free_pprocess;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	uk_semaphore_init(&pprocess->exit_semaphore, 0);
	uk_waitq_init(&pprocess->threads_drained);
	pprocess->drain_events = 0;

	/* Check if we have a pthread structure already for this thread
	 * or if we need to allocate one
	 */
	if (!(*pthread)) {
		_pthread = pprocess_create_pthread(pprocess, thread);
		if (PTRISERR(_pthread)) {
			ret = PTR2ERR(_pthread);
			goto err_free_pprocess;
		}
		/* take thread id for process id */
		pprocess->pid = _pthread->tid;
		*pthread = _pthread;
	} else {
		/* Re-use existing pthread, re-link it and re-use its TID */
		UK_ASSERT((*pthread)->thread == thread);

		/* Remove thread from original process and re-link */
		{
			unsigned long flags = pprocess_lock_acquire();
			bool empty;

			orig_pprocess = (*pthread)->process;
			uk_list_del_init(&(*pthread)->thread_list_entry);
			(*pthread)->process = pprocess;
			pprocess->pid = (*pthread)->tid;
			uk_list_add_tail(&(*pthread)->thread_list_entry,
					 &pprocess->threads);
			(*pthread)->parent = parent_pthread;
			empty = uk_list_empty(&orig_pprocess->threads);
			pprocess_lock_release(flags);

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
			/* Reset signal state of this thread */
			ret = pprocess_signal_tdesc_init(*pthread);
			if (unlikely(ret)) {
				uk_pr_err("Could not initialize signal descriptor\n");
				goto err_free_pprocess;
			}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

			/* Release original process if it became empty */
			if (empty)
				pprocess_release(orig_pprocess);
		}
	}

	/* Add to process table. No failure past this point. */
	if (unlikely((unsigned long)pprocess->pid >= ARRAY_SIZE(pid_process))) {
		uk_pr_err("Process limit reached, could not create new process\n");
		ret = -EAGAIN;
		goto err_free_pprocess;
	}

#if CONFIG_LIBUKVMEM_THREAD_VAS
	/* CLONE_VM, uk_clone() replaces it for a copy */
	if (parent_pprocess)
		pprocess_set_vas(pprocess, parent_pprocess->vas);
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

	{
		unsigned long flags = pprocess_lock_acquire();

		pprocess->parent = parent_pprocess;
		pprocess_groups_join_locked(pprocess);
		if (parent_pprocess) {
			uk_list_add_tail(&pprocess->child_list_entry,
					 &parent_pprocess->children);
		}
		__atomic_store_n(&pid_process[pprocess->pid], pprocess,
				 __ATOMIC_RELEASE);
		pprocess_lock_release(flags);
	}

	uk_pr_debug("Process PID %d created (parent PID: %d)\n",
		    (int) pprocess->pid,
		    (int) ((pprocess->parent) ? pprocess->parent->pid : 0));
	return pprocess;

err_free_pprocess:
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_pdesc_free(pprocess);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	uk_free(a, pprocess);
err_out:
	return ERR2PTR(ret);
}

static inline int raise_process_clone_event(struct uk_thread *child,
					    struct uk_thread *parent)
{
	struct posix_process_clone_event_data clone_data;
	struct clone_args cl_args;
	pid_t child_tid, child_pid;
	pid_t parent_tid, parent_pid;
	int ret;

	UK_ASSERT(child);

	child_tid = ukthread2tid(child);
	child_pid = ukthread2pid(child);

	if (parent) {
		parent_tid = ukthread2tid(parent);
		parent_pid = ukthread2pid(parent);
	} else {
		parent_tid = 0;
		parent_pid = 0;
	}

	/* We pass the flags used when creating a new process
	 * i.e. CLONE_VM | CLONE_VFORK | SIGCHLD.
	 */
	cl_args = (struct clone_args) {
		.flags       = CLONE_VM | CLONE_VFORK,
		.child_tid   = child_tid,
		.parent_tid  = parent_tid,
		.exit_signal = SIGCHLD,
	};

	clone_data = (struct posix_process_clone_event_data) {
		.cl_args = &cl_args,
		.cl_args_len = sizeof(cl_args),
		.child = child,
		.parent = parent,
		.ppid = parent_pid,
		.pid = child_pid,
		.tid = child_tid,
	};

	ret = pprocess_raise_clone_event(&clone_data);
	if (unlikely(ret < 0)) {
		uk_pr_err("clone event error (%d)\n", ret);
		return ret;
	}

	return 0;
}

#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS
pid_t uk_posix_process_run(uk_posix_process_mainlike_func fn,
			   int argc, const char *argv[])
{
	struct posix_process_execve_event_data execve_data;
	struct posix_process *child_process;
	struct uk_sched *s = uk_sched_current();
	struct posix_thread *pthread;
	struct uk_thread *parent;
	struct uk_thread *child;
	int ret;

	UK_ASSERT(s);

	parent = uk_thread_current();
	UK_ASSERT(ukthread2tid(parent) > 0);

	/* Create container thread */
	child = uk_thread_create_container(uk_alloc_get_default(),
					   s->a_stack,
					   STACK_SIZE,
					   s->a_auxstack, 0, s->a_uktls,
					   false, "application", NULL, NULL);
	if (unlikely(!child)) {
		uk_pr_err("Could not create thread\n");
		return -ENOMEM;
	}

	/* Create new process */
	child_process = pprocess_create(uk_alloc_get_default(), child, parent);
	if (unlikely(PTRISERR(child_process))) {
		ret = PTR2ERR(child_process);
		uk_pr_err("Could not create process (%d)\n", ret);
		goto err_free_thread;
	}

	ret = raise_process_clone_event(child, parent);
	if (unlikely(ret)) {
		uk_pr_err("clone event error (%d)\n", ret);
		goto err_free_thread;
	}

	/* Raise the execve event */
	execve_data = (struct posix_process_execve_event_data) {
		.thread = child,
		.tid = ukthread2tid(child),
		.pid = ukthread2pid(child),
	};
	ret = pprocess_raise_execve_event(&execve_data);
	if (unlikely(ret < 0)) {
		uk_pr_err("exeve event error (%d)\n", ret);
		goto err_free_thread;
	}

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pthread = uk_thread_uktls_var(child, pthread_self);
	pprocess_signal_altstack_reset(pthread->signal);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	/* Schedule the process */
	uk_thread_container_init_fn2(child,
				     (uk_thread_fn2_t)fn,
				     (void *)(unsigned long)argc,
				     (void *)argv);
	ret = pprocess_bind_thread_vas(child);
	if (unlikely(ret)) {
		uk_pr_err("Could not set the address space (%d)\n", ret);
		goto err_free_thread;
	}
	ret = uk_sched_thread_add(s, child);
	if (unlikely(ret < 0)) {
		uk_pr_err("Unable to add tid %d to scheduler (%d)\n",
			  ukthread2tid(child), ret);
		goto err_free_thread;
	}

	return ukthread2pid(child);

err_free_thread:
	/* also issues exit events */
	pthread = uk_thread_uktls_var(child, pthread_self);
	if (pthread)
		pthread->clone_aborted = true;
	uk_thread_release(child);

	return ret;
}
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS */

/* Releases pprocess memory and other resources.
 * NOTE: All pthreads must be removed already
 *       from this pprocess. All chilren must
 *       be already reparented.
 */
void pprocess_release(struct posix_process *pprocess)
{
	pid_t pid;

	UK_ASSERT(pprocess);
	UK_ASSERT(uk_list_empty(&pprocess->threads));
	UK_ASSERT(uk_list_empty(&pprocess->children));

	/* Unlink this process from its parent and clear process table */
	{
		unsigned long flags = pprocess_lock_acquire();

		if (pprocess->parent)
			uk_list_del_init(&pprocess->child_list_entry);
		pid = pprocess->pid;
		__atomic_store_n(&pid_process[pid], NULL, __ATOMIC_RELEASE);
		pprocess_groups_leave_locked(pprocess);
		release_tid_locked(pid);
		pprocess_lock_release(flags);
	}

	pprocess_put(pprocess);
}

void pprocess_put(struct posix_process *pprocess)
{
	pid_t pid;

	if (!uk_refcount_release(&pprocess->refs))
		return;

	pid = pprocess->pid;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pprocess_signal_pdesc_free(pprocess);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
#if CONFIG_LIBUKVMEM_THREAD_VAS
	pprocess_set_vas(pprocess, NULL);
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */

	uk_free(pprocess->_a, pprocess);

	uk_pr_debug("pid %d released\n", pid);
}

static int posix_process_init(struct uk_init_ctx *ictx)
{
	struct posix_process *p;
	struct uk_thread *t;
	int ret;

	UK_ASSERT(ictx);

	/* If ictx->tmain in set, main() executes on a
	 * separate uk_thread. Instantiate PID_INIT from
	 * that thread, and set pprocess_thread_main, as
	 * we will need that information later.
	 */
	if (ictx->tmain) {
		t = ictx->tmain;
		pprocess_thread_main = ictx->tmain;
	} else {
		t = uk_thread_current();
	}

	/* Create a POSIX process without parent ("init" process) */
	p = pprocess_create(uk_alloc_get_default(), t, NULL);
	if (unlikely(PTRISERR(p))) {
		uk_pr_err("Could not create process (%d)\n", PTR2ERR(p));
		return PTR2ERR(p);
	}

	ret = raise_process_clone_event(t, NULL);
	if (unlikely(ret))
		pprocess_release(p);

	return ret;
}

uk_late_initcall(posix_process_init, 0x0);

static void pprocess_detach_parent(struct posix_process *pprocess)
{
	unsigned long flags = pprocess_lock_acquire();

	if (pprocess->parent) {
		uk_list_del_init(&pprocess->child_list_entry);
		pprocess->parent = NULL;
	}
	pprocess_lock_release(flags);
}

/* Thread release: Release TID and posix_thread */
static void posix_thread_fini(struct uk_thread *thread)
{
	struct posix_process *pprocess;
	struct posix_thread *pthread;
	bool became_empty = false;
	bool clone_aborted, release;

	/* The syscall exit path may already own the thread's exit. */
	pthread = pprocess_claim_pthread_exit(thread, &became_empty);
	if (!pthread)
		return;

	pprocess = pthread->process;
	UK_ASSERT(pprocess);
	clone_aborted = pthread->clone_aborted;
	/* UK_PID_INIT cannot be waited, release here */
	release = clone_aborted || pprocess->pid == UK_PID_INIT;

	/* Terminate and release thread */
	pprocess_exit_pthread(pthread, POSIX_THREAD_EXITED, 0);

	/* If last thread, also release the process */
	if (became_empty) {
		/* The parent never learns the PID of a failed clone. It must
		 * not get a signal for it and cannot wait for it.
		 */
		if (clone_aborted)
			pprocess_detach_parent(pprocess);
		pprocess_finish_group_exit(pprocess, POSIX_PROCESS_EXITED, 0);
		if (release)
			pprocess_release(pprocess);
	}
}

UK_THREAD_INIT_PRIO(0, posix_thread_fini, UK_PRIO_EARLIEST);

struct posix_process *pid2pprocess(pid_t pid)
{
	if (unlikely(pid < 0 || (__sz)pid >= ARRAY_SIZE(pid_process)))
		return NULL;

	return __atomic_load_n(&pid_process[pid], __ATOMIC_ACQUIRE);
}

struct posix_thread *tid2pthread(pid_t tid)
{
	if ((__sz)tid >= ARRAY_SIZE(tid_thread) || tid < 0)
		return NULL;
	return __atomic_load_n(&tid_thread[tid], __ATOMIC_ACQUIRE);
}

struct posix_process *tid2pprocess(pid_t tid)
{
	struct posix_thread *pthread;

	pthread = tid2pthread(tid);
	if (!pthread)
		return NULL;

	return pthread->process;
}

struct uk_thread *tid2ukthread(pid_t tid)
{
	struct posix_thread *pthread;

	pthread = tid2pthread(tid);
	if (!pthread)
		return NULL;

	return pthread->thread;
}

pid_t ukthread2tid(struct uk_thread *thread)
{
	struct posix_thread *pthread;

	UK_ASSERT(thread);

	pthread = uk_thread_uktls_var(thread, pthread_self);
	if (!pthread)
		return -ENOTSUP;

	return pthread->tid;
}

pid_t ukthread2pid(struct uk_thread *thread)
{
	struct posix_thread *pthread;

	UK_ASSERT(thread);

	pthread = uk_thread_uktls_var(thread, pthread_self);
	if (!pthread)
		return -ENOTSUP;

	UK_ASSERT(pthread->process);

	return pthread->process->pid;
}

pid_t uk_sys_getpid(void)
{
	if (!pthread_self)
		return -ENOTSUP;

	UK_ASSERT(pthread_self->process);
	return pthread_self->process->pid;
}

pid_t uk_sys_gettid(void)
{
	if (!pthread_self)
		return -ENOTSUP;

	return pthread_self->tid;
}

/* PID of parent process  */
pid_t uk_sys_getppid(void)
{
	if (!pthread_self)
		return -ENOTSUP;

	UK_ASSERT(pthread_self->process);

	if (!pthread_self->process->parent) {
		 /* no parent, return 0 */
		return 0;
	}

	return pthread_self->process->parent->pid;
}
#else  /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

#define UNIKRAFT_PID      1
#define UNIKRAFT_TID      1
#define UNIKRAFT_PPID     0

pid_t uk_sys_getpid(void)
{
	return UNIKRAFT_PID;
}

pid_t uk_sys_gettid(void)
{
	return UNIKRAFT_TID;
}

pid_t uk_sys_getppid(void)
{
	return UNIKRAFT_PPID;
}

#endif /* !CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

UK_SYSCALL_R_DEFINE(pid_t, gettid)
{
	return uk_sys_gettid();
}

UK_SYSCALL_R_DEFINE(pid_t, getppid)
{
	return uk_sys_getppid();
}

UK_SYSCALL_R_DEFINE(pid_t, getpid)
{
	return uk_sys_getpid();
}
