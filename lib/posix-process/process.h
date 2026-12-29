/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2022, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */
#ifndef __PROCESS_H_INTERNAL__
#define __PROCESS_H_INTERNAL__

#include <sys/types.h>
#include <uk/config.h>

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING
#include <stdbool.h>
#include <linux/sched.h>
#include <uk/arch/ctx.h>
#include <uk/plat/spinlock.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/semaphore.h>
#include <uk/thread.h>
#include <uk/wait.h>
#if CONFIG_LIBPOSIX_PROCESS_BRK
#include <uk/mutex.h>
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#endif /* CONFIG_LIBUKVMEM */
#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */

extern struct uk_thread *pprocess_thread_main;

extern int pprocess_exit_status;

/* Defined as a value larger than the max error code
 * to distinguish between set to zero and unset.
 */
#define PPROCESS_EXIT_STATUS_UNSET  (1 << 8)

#if CONFIG_LIBPOSIX_PROCESS_MULTITHREADING

#define UK_PID_INIT		1
#define TIDMAP_SIZE		(CONFIG_LIBPOSIX_PROCESS_MAX_PID + 1)

/* Notice: The RUNNING state is not necessarily in sync with the state
 * of the underlying uk_thread (may be blocked by the scheduler).
 * On the other hand, the BLOCKED state implies that the underlying
 * uk_thread is also blocked. Use RUNNING only as a means to check
 * whether a posix-thread is neither terminated or blocked.
 */
enum posix_thread_state {
	POSIX_THREAD_RUNNING,
	POSIX_THREAD_BLOCKED_VFORK,  /* waiting for child to call execve */
	POSIX_THREAD_BLOCKED_WAIT,   /* waiting for process state change */
	POSIX_THREAD_BLOCKED_SIGNAL, /* waiting for signal */
	POSIX_THREAD_EXITED,         /* terminated normally */
	POSIX_THREAD_KILLED,         /* terminated by signal */
};

enum posix_process_state {
	POSIX_PROCESS_RUNNING,        /* not terminated */
	POSIX_PROCESS_EXITED,         /* terminated normally */
	POSIX_PROCESS_KILLED,         /* terminated by signal */
};

#if CONFIG_LIBPOSIX_PROCESS_ITIMER
/* Protected by pprocess_lock. */
struct posix_itimer {
	__nsec deadline;
	__nsec interval;
	__nsec retry;
	bool active;
	bool pending;
};
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */

struct posix_process {
	pid_t pid;
	pid_t pgid; /* process group */
	pid_t sid;  /* session */
	struct posix_process *parent;
	struct uk_list_head children; /* child processes */
	struct uk_list_head child_list_entry;
	struct uk_list_head threads;
	struct uk_alloc *_a;
	__atomic refs;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	struct uk_signal_pdesc *signal;
	__u64 group_signal_seq; /* Protected by pprocess_lock. */
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
#if CONFIG_LIBPOSIX_PROCESS_ITIMER
	struct posix_itimer real_timer;
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */
	struct uk_semaphore exit_semaphore;
	struct uk_waitq threads_drained;
	unsigned int drain_events; /* Written under pprocess_lock. */
	unsigned int thread_exits;
	unsigned int clones;
	enum posix_process_state state;
	bool exiting;
	bool execed; /* runs another program than the one it was cloned with */
	__u64 exit_signal;
	int exit_status;
#if CONFIG_LIBUKVMEM_THREAD_VAS
	struct uk_vas *vas; /* own reference, NULL for the kernel VAS */
#endif /* CONFIG_LIBUKVMEM_THREAD_VAS */
#if CONFIG_LIBPOSIX_PROCESS_BRK
	struct {
		struct uk_mutex mtx;
		void *base;
		__sz pos;
	} brk_ctx;
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

	/* TODO: Mutex */
};

struct posix_thread {
	pid_t tid;
	struct posix_process *process;
	struct posix_thread *parent;
	struct uk_list_head thread_list_entry;
	struct uk_thread *thread;
	struct uk_alloc *_a;
	enum posix_thread_state state;
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	struct uk_signal_tdesc *signal;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	/* Child to wait for or -1 for any. If zero, a child in the group */
	pid_t wait_pid;
	pid_t wait_pgid;
	enum posix_thread_state exit_request; /* 0 if not asked to exit */
	bool vfork;
	bool clone_aborted;

	/* TODO: Mutex */
};

extern struct posix_process *pid_process[TIDMAP_SIZE];
extern __spinlock pprocess_lock;

static inline unsigned long pprocess_lock_acquire(void)
{
	unsigned long flags;

	ukplat_spin_lock_irqsave(&pprocess_lock, flags);
	return flags;
}

static inline void pprocess_lock_release(unsigned long flags)
{
	ukplat_spin_unlock_irqrestore(&pprocess_lock, flags);
}

extern __uk_tls struct posix_thread *pthread_self;

#define uk_pprocess_foreach(_p)						\
	for (int _j = 1, _i = 0; _i != ARRAY_SIZE(pid_process);		\
	     _j = !_j, _i++)						\
		for ((_p) = pid2pprocess(_i); _j; _j = !_j)		\
			if ((_p))

#define uk_pprocess_foreach_pthread(_proc, _pthread, _pthreadn)		\
	uk_list_for_each_entry_safe((_pthread), (_pthreadn),		\
				    &(_proc)->threads, thread_list_entry)

#define uk_pprocess_foreach_child(_proc, _pchild, _pchildn)		\
	uk_list_for_each_entry_safe((_pchild), (_pchildn),		\
				    &(_proc)->children, child_list_entry)

#define uk_pthread_current()						\
	uk_thread_uktls_var(uk_thread_current(), pthread_self)

#define uk_pprocess_current()						\
	uk_pthread_current()->process

static inline void pprocess_get(struct posix_process *process)
{
	uk_refcount_acquire(&process->refs);
}

/* Keep the number of a process group, a session or the owner of a file from
 * being used for a new thread or process. The caller holds pprocess_lock.
 */
void pprocess_id_get_locked(pid_t id);
void pprocess_id_put_locked(pid_t id);

/* Find a member of the process group. The caller holds pprocess_lock. */
struct posix_process *pprocess_group_member_locked(pid_t pgid);

/* Let a new process join the group and session of its parent, or start both if
 * it has no parent, and leave them again. The caller holds pprocess_lock.
 */
void pprocess_groups_join_locked(struct posix_process *process);
void pprocess_groups_leave_locked(struct posix_process *process);

/* Wake up the threads of the parent that wait for this child. The caller holds
 * pprocess_lock.
 */
void pprocess_wake_waiters_locked(struct posix_process *child);

#if CONFIG_LIBPOSIX_PROCESS_ITIMER
/* Arms a periodic timer again after its signal left the queue. */
void pprocess_itimer_dequeued_locked(struct posix_process *process);
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */

void pprocess_put(struct posix_process *process);
struct posix_process *pid2pprocess(pid_t pid);
struct uk_thread *tid2ukthread(pid_t tid);
struct posix_thread *tid2pthread(pid_t tid);
struct posix_process *tid2pprocess(pid_t tid);
pid_t ukthread2tid(struct uk_thread *thread);
pid_t ukthread2pid(struct uk_thread *thread);

struct posix_thread *pprocess_claim_pthread_exit(struct uk_thread *thread,
						 bool *became_empty);
int pprocess_clone_begin(struct posix_process *process, __u64 *group_seq);
void pprocess_clone_end(struct posix_process *process);

/* Let the threads that wait for the end of others look again. The caller holds
 * pprocess_lock.
 */
void pprocess_notify_threads_drained(struct posix_process *process);
void pprocess_claim_pthread_locked(struct posix_thread *pthread);

/**
 * INTERNAL. End the threads of a process
 *
 * A thread that executes a system call is asked to exit. Its waits are
 * interrupted, and it exits instead of returning to the program. This way,
 * it releases everything that the system call holds. Other threads are
 * terminated.
 *
 * Returns once the threads have released their resources.
 *
 * @param process The process
 * @param keep    The current thread if it starts a program, NULL if the process
 *                exits. Then, the current thread also loses its pthread.
 * @param state   The state of the threads at the end
 * @param force   Terminate threads in system calls as well. Whatever they
 *                hold stays held.
 * @return 0 on success, -ESRCH if the current thread cannot start a program
 *         because another thread ends the process or starts a program itself.
 *         An exit does not fail.
 */
int pprocess_terminate_threads(struct posix_process *process,
			       struct uk_thread *keep,
			       enum posix_thread_state state, bool force);

/* Check if the thread was asked to exit */
static inline bool pprocess_thread_exits(struct posix_thread *pthread)
{
	return uk_load_n(&pthread->exit_request);
}

void pprocess_finish_group_exit(struct posix_process *process,
				enum posix_process_state state,
				int exit_status);
bool pprocess_claim_process_exit(struct posix_process *pprocess);
bool pprocess_try_exit(struct posix_process *process,
		       enum posix_process_state state,
		       int exit_status);

/* Kill a process without waiting for the system calls of its threads */
void pprocess_force_kill(struct posix_process *pprocess);

/**
 * INTERNAL. Exit and release a pthread
 *
 * Performs termination tasks and raises the POSIX_PROCESS_EXIT_EVENT.
 * Unlike processes, pthreads are released upon exit. Besides the pthread,
 * this function terminates the underlying uk_thread, unless called on
 * uk_thread_current()'s pthread. In this last case, the caller should
 * take care of terminating the underlying uk_thread, as needed.
 *
 * @param pthread      The terminating thread.
 * @param state	       The terminating thread's state. Must be either
 *                     POSIX_THREAD_STATE_EXITED if terminated volunatrily, or
 *                     POSIX_THREAD_STATE_KILLED if terminated by signal.
 * @param exit_status  The exit status of the terminating thread.
 */
void pprocess_exit_pthread(struct posix_thread *pthread,
			   enum posix_thread_state state,
			   int exit_status);
/**
 * INTERNAL. Exit process
 *
 * Performs process termination tasks and raises POSIX_PROCESS_EXIT_EVENT.
 * Does not release the process. Upon completion, if the process has not been
 * reaped by an existing wait, the process becomes a zombie and its resources
 * remain allocated until reaped by a subsequent call to wait().
 *
 * Notice: It's the caller's responsibility to terminate the current uk_thread
 *         upon return, if the calling thread is a member of the terminating
 *         process.
 *
 * @param pprocess     The terminating process.
 * @param state        The new process state. Must be either
 *                     POSIX_PROCESS_STATE_EXITED if terminated volunatrily, or
 *                     POSIX_PROCESS_STATE_KILLED if terminated by signal.
 * @param exit_status  The exit status of the terminating process.
 */
void pprocess_exit(struct posix_process *process,
		   enum posix_process_state state,
		   int exit_status);

/**
 * INTERNAL. Release pthread
 *
 * Releases thread resources.
 *
 * @param pthread The thread to release.
 */
void pprocess_release_pthread(struct posix_thread *pthread);

/**
 * INTERNAL. Release process
 *
 * Releases process resources and removes from process table.
 * Requires that all pthreads are already terminated.
 *
 * @param pprocess  The process to release.
 */
void pprocess_release(struct posix_process *pprocess);

/**
 * INTERNAL. Create pthread
 *
 * @param pprocess process to assign thread to
 * @param thread   backing uk_thread to create pthread from
 * @return pthread on success or negative value on failure
 */
struct posix_thread *pprocess_create_pthread(struct posix_process *pprocess,
					     struct uk_thread *thread);
/**
 * INTERNAL. Create process
 *
 * @param alloc  allocator to assign process
 * @param thread backing uk_thread to create process from
 * @param parent parent processs
 * @return process on success or negative value on failure
 */
struct posix_process *pprocess_create(struct uk_alloc *a,
				      struct uk_thread *thread,
				      struct uk_thread *parent);

#if CONFIG_LIBUKVMEM
/**
 * INTERNAL. Get the address space of a process
 *
 * @param process process to look at
 * @return address space, valid as long as the process keeps it
 */
static inline struct uk_vas *pprocess_get_vas(struct posix_process *process
					      __maybe_unused)
{
#if CONFIG_LIBUKVMEM_THREAD_VAS
	return process->vas ? process->vas : uk_vas_get_kernel();
#else /* !CONFIG_LIBUKVMEM_THREAD_VAS */
	return uk_vas_get_active();
#endif /* !CONFIG_LIBUKVMEM_THREAD_VAS */
}
#endif /* CONFIG_LIBUKVMEM */

#if CONFIG_LIBUKVMEM_THREAD_VAS
/**
 * INTERNAL. Set the address space of a process
 *
 * Takes a reference to the new address space and drops the one to the old
 * address space. This does not change the address space of existing threads.
 * The caller excludes concurrent clones. Requires a schedulable context.
 *
 * @param process process to change
 * @param vas     owned address space or NULL for the kernel address space
 */
void pprocess_set_vas(struct posix_process *process, struct uk_vas *vas);

/**
 * INTERNAL. Let a new thread run in the address space of its process
 *
 * @param thread thread with an initialized context that did not start yet
 * @return zero on success or negative value on failure
 */
int pprocess_bind_thread_vas(struct uk_thread *thread);
#else /* !CONFIG_LIBUKVMEM_THREAD_VAS */
static inline int pprocess_bind_thread_vas(struct uk_thread *thread
					   __unused)
{
	return 0;
}
#endif /* !CONFIG_LIBUKVMEM_THREAD_VAS */

#if CONFIG_LIBPOSIX_PROCESS_FORK
/**
 * INTERNAL. Check if the current process can be cloned without CLONE_VM
 *
 * @param flags clone flags
 * @param stack stack pointer of the child
 * @param tls   TLS pointer of the child
 * @return zero if it can, negative value otherwise
 */
int pprocess_fork_check(__u64 flags, __uptr stack, __uptr tls);

/**
 * INTERNAL. Give a new process a copy of its parent's address space
 *
 * @param child  process that has no running thread yet
 * @param parent process to copy the address space and the break from
 * @return zero on success or negative value on failure
 */
int pprocess_fork_vas(struct posix_process *child,
		      struct posix_process *parent);

/**
 * INTERNAL. Store the TID of a new thread in the memory of its own process
 *
 * @param child thread that did not start yet
 * @param tid   address in the address space of the child
 * @return zero on success or negative value on failure
 */
int pprocess_fork_set_tid(struct uk_thread *child, pid_t *tid);
#else /* !CONFIG_LIBPOSIX_PROCESS_FORK */
static inline int pprocess_fork_check(__u64 flags __unused,
				      __uptr stack __unused,
				      __uptr tls __unused)
{
	uk_pr_err("CLONE_VM not set: Multiple address spaces are not supported\n");
	return -ENOTSUP;
}

static inline int pprocess_fork_vas(struct posix_process *child __unused,
				    struct posix_process *parent __unused)
{
	return -ENOTSUP;
}

static inline int pprocess_fork_set_tid(struct uk_thread *child __unused,
					pid_t *tid __unused)
{
	return -ENOTSUP;
}
#endif /* !CONFIG_LIBPOSIX_PROCESS_FORK */

int uk_clone(struct clone_args *cl_args, size_t cl_args_len,
	     struct ukarch_execenv *execenv);

/**
 * INTERNAL. POSIX process events kernel API
 *
 * Handler parameters are defined in the public API
 * (libposix-process/include/uk/process/event.h)
 */

/**
 * INTERNAL. Raises clone event
 *
 * @param data Pointer to event data.
 * @return UK_EVENT_HANDLED_CONT, UK_EVENT_NOT_HANDLED,
 *         or negative value on error.
 */
int pprocess_raise_clone_event(struct posix_process_clone_event_data *data);

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
/**
 * INTERNAL. Raises exceve event
 *
 * @param data Pointer to event data.
 * @return UK_EVENT_HANDLED_CONT, UK_EVENT_NOT_HANDLED,
 *         or negative value on error.
 */
int pprocess_raise_execve_event(struct posix_process_execve_event_data *data);

/**
 * INTERNAL. Set up the context that a new program starts with
 *
 * @param execenv_new receives the context
 * @param execenv     saved context of the caller of execve()
 * @param ip          entry point of the program
 * @param sp          stack pointer of the program
 */
void execve_arch_execenv_init(struct ukarch_execenv *execenv_new,
			      struct ukarch_execenv *execenv,
			      __uptr ip, __uptr sp);

/**
 * INTERNAL. Remember that a process runs a new program
 *
 * Call it as soon as execve() can no longer fail.
 *
 * @param process caller of execve()
 */
void pprocess_exec_commit(struct posix_process *process);

/**
 * INTERNAL. Continue the parent of a vfork() child that runs a new program
 *
 * @param pthread the calling thread
 */
void pprocess_exec_wake_parent(struct posix_thread *pthread);

struct uk_binfmt_loader_args;

/**
 * INTERNAL. Release a loaded program that does not start.
 *
 * @param args arguments that the program was loaded with
 */
void pprocess_exec_unload(struct uk_binfmt_loader_args *args);

/**
 * INTERNAL. Enter the new program at the end of a successful execve().
 *
 * @param execenv context of the program
 */
void __noreturn pprocess_exec_enter(struct ukarch_execenv *execenv);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */

#if CONFIG_LIBPOSIX_PROCESS_EXECVE_VAS
/**
 * INTERNAL. Run a new program in an address space of its own
 *
 * On success the calling thread continues with the new program. On failure the
 * caller keeps its memory.
 *
 * @param execenv  saved context of the caller, outside of its private memory
 * @param pathname program to run
 * @param argv     arguments, NULL is an empty list
 * @param envp     environment, NULL is an empty list
 * @return negative value on failure
 */
int pprocess_exec_vas(struct ukarch_execenv *execenv, const char *pathname,
		      char *const *argv, char *const *envp);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE_VAS */

#if CONFIG_LIBPOSIX_PROCESS_BRK
/**
 * Set up the brk zone of a process
 *
 * With CONFIG_LIBUKVMEM the zone is mapped in the address space of the process.
 *
 * @param pprocess process to set up the zone for
 * @return zero on success, negative value on error
 */
int pprocess_brk_init_zone(struct posix_process *pprocess);

#if CONFIG_LIBUKVMEM
/**
 * Map a brk zone that no process uses yet
 *
 * @param vas  address space to map the zone in
 * @param base receives the start of the zone
 * @return zero on success, negative value on error
 */
int pprocess_brk_map_zone(struct uk_vas *vas, void **base);
#endif /* CONFIG_LIBUKVMEM */

#if CONFIG_LIBPOSIX_PROCESS_EXECVE_VAS
/**
 * Free the brk zone of a process and continue with an empty one
 *
 * Call it while the process still has the address space of its current zone
 * and no other thread.
 *
 * @param pprocess process to replace the zone of
 * @param base     start of the new zone
 */
void pprocess_brk_replace_zone(struct posix_process *pprocess, void *base);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE_VAS */
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

/**
 * INTERNAL. Raises pthread exit event
 *
 * @param data Pointer to event data.
 */
void pprocess_raise_ptexit_event(struct posix_process_ptexit_event_data *data);

/**
 * INTERNAL. Raises process exit event
 *
 * @param data Pointer to event data.
 */
void pprocess_raise_ppexit_event(struct posix_process_ppexit_event_data *data);

#endif /* CONFIG_LIBPOSIX_PROCESS_MULTITHREADING */
#endif /* __PROCESS_H_INTERNAL__ */
