/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>

#include <uk/alloc.h>
#include <uk/errptr.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include <uk/alloc.h>

#include "../signal/signal.h"
#endif

UK_TESTCASE(posix_process, pid_lookup_bounds)
{
	UK_TEST_EXPECT_NULL(pid2pprocess(-1));
	UK_TEST_EXPECT_NULL(pid2pprocess(TIDMAP_SIZE));
}

UK_TESTCASE(posix_process, release_unstarted_thread)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct posix_process *process = pid2pprocess(UK_PID_INIT);
	struct posix_thread *pthread;
	struct uk_thread *thread;
	pid_t tid;

	if (CONFIG_LIBPOSIX_PROCESS_MAX_PID == UK_PID_INIT)
		return;
	UK_TEST_EXPECT_NOT_NULL(process);
	if (!process)
		return;
	thread = uk_thread_create_container(a, NULL, 0, a, 0, a, true,
					    "posix-exit-test", NULL, NULL);
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	pthread = pprocess_create_pthread(process, thread);
	UK_TEST_EXPECT(!PTRISERR(pthread));
	if (PTRISERR(pthread)) {
		uk_thread_uktls_var(thread, pthread_self) = NULL;
		uk_thread_release(thread);
		return;
	}
	tid = pthread->tid;
	uk_thread_release(thread);
	UK_TEST_EXPECT_NULL(tid2pthread(tid));
	UK_TEST_EXPECT_PTR_EQ(pid2pprocess(UK_PID_INIT), process);
}

static struct uk_thread *test_thread_create(void)
{
	struct uk_alloc *a = uk_alloc_get_default();

	return uk_thread_create_container(a, NULL, 0, a, 0, a, true,
					  "posix-process-test", NULL, NULL);
}

/* Drops the POSIX thread and leaves its process behind without a signal */
static void test_thread_leave(struct posix_thread *pthread)
{
	unsigned long flags = pprocess_lock_acquire();

	pprocess_claim_pthread_locked(pthread);
	pprocess_lock_release(flags);
	pprocess_release_pthread(pthread);
}

/* Allocates every TID once and counts how often it gets the given one */
static unsigned int test_tid_rounds(struct posix_process *process,
				    struct uk_thread *thread, pid_t tid)
{
	struct posix_thread *pthread;
	unsigned int found = 0;

	for (unsigned int i = 0; i < TIDMAP_SIZE; i++) {
		pthread = pprocess_create_pthread(process, thread);
		if (PTRISERR(pthread))
			break;
		found += pthread->tid == tid;
		test_thread_leave(pthread);
	}
	return found;
}

UK_TESTCASE(posix_process, reserve_pid_until_release)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_thread *leader, *thread;
	struct posix_process *init, *process;
	unsigned int found;
	pid_t pid;

	init = pid2pprocess(UK_PID_INIT);
	if (!init || CONFIG_LIBPOSIX_PROCESS_MAX_PID < 4)
		return;
	leader = test_thread_create();
	thread = test_thread_create();
	UK_TEST_EXPECT(leader && thread);
	if (!leader || !thread)
		goto release;
	process = pprocess_create(a, leader, NULL);
	UK_TEST_EXPECT(!PTRISERR(process));
	if (PTRISERR(process))
		goto release;
	pid = process->pid;
	test_thread_leave(uk_thread_uktls_var(leader, pthread_self));

	found = test_tid_rounds(init, thread, pid);
	UK_TEST_EXPECT_SNUM_EQ(found, 0);
	UK_TEST_EXPECT_PTR_EQ(pid2pprocess(pid), process);

	pprocess_release(process);
	found = test_tid_rounds(init, thread, pid);
	UK_TEST_EXPECT(found > 0);
release:
	if (leader)
		uk_thread_release(leader);
	if (thread)
		uk_thread_release(thread);
}

/* With LIBUKBOOT_MAINTHREAD, the thread of the unit tests has no process */
#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && !CONFIG_LIBUKBOOT_MAINTHREAD
UK_TESTCASE(posix_process, failed_clone_leaves_no_process)
{
	struct clone_args args = {
		.flags = CLONE_VM | CLONE_NEWNS, /* no support for namespaces */
		.exit_signal = SIGCHLD,
	};
	struct posix_process *process, *child, *next;
	struct ukarch_execenv execenv = { 0 };
	unsigned int before = 0, after = 0;
	int rc;

	process = uk_pprocess_current();
	uk_pprocess_foreach_child(process, child, next)
		before++;
	rc = uk_clone(&args, sizeof(args), &execenv);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOTSUP);
	uk_pprocess_foreach_child(process, child, next)
		after++;
	UK_TEST_EXPECT_SNUM_EQ(after, before);
	UK_TEST_EXPECT_ZERO(process->clones);
}

static void __noreturn wait_child_main(void *argc __unused, void *argv __unused)
{
	uk_syscall_r_exit_group(3);
	UK_BUG(); /* noreturn */
}

UK_TESTCASE(posix_process, wait_for_running_child)
{
	int status = 0;
	pid_t pid, rc;

	/* The child runs after its parent started to wait */
	pid = uk_posix_process_run(wait_child_main, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	rc = uk_syscall_r_wait4(pid, (long)&status, 0, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, pid);
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), 3);
}
#endif /* MULTIPROCESS && !MAINTHREAD */

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
struct signal_alloc_probe {
	struct uk_alloc *backing;
	unsigned int allocs;
	unsigned int frees;
	struct uk_alloc allocator;
};

static void *signal_alloc(struct uk_alloc *a, __sz size)
{
	struct signal_alloc_probe *probe;

	probe = __containerof(a, struct signal_alloc_probe, allocator);
	probe->allocs++;
	return uk_malloc(probe->backing, size);
}

static void *signal_calloc(struct uk_alloc *a, __sz count, __sz size)
{
	struct signal_alloc_probe *probe;

	probe = __containerof(a, struct signal_alloc_probe, allocator);
	probe->allocs++;
	return uk_calloc(probe->backing, count, size);
}

static void signal_free(struct uk_alloc *a, void *ptr)
{
	struct signal_alloc_probe *probe;

	probe = __containerof(a, struct signal_alloc_probe, allocator);
	probe->frees++;
	uk_free(probe->backing, ptr);
}

UK_TESTCASE(posix_process, thread_signal_allocator)
{
	struct signal_alloc_probe probe = {
		.allocator = { .malloc = signal_alloc, .free = signal_free },
	};
	struct posix_thread thread = {
		.tid = UK_PID_INIT,
		._a = &probe.allocator,
	};
	int rc;

	thread.process = pid2pprocess(thread.tid);
	UK_TEST_EXPECT_NOT_NULL(thread.process);
	if (!thread.process)
		return;
	probe.backing = thread.process->_a;
	rc = pprocess_signal_tdesc_alloc(&thread);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc)
		return;
	pprocess_signal_tdesc_init(&thread);
	pprocess_signal_tdesc_free(&thread);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, 1);
}

/* With LIBUKBOOT_MAINTHREAD, the thread of the unit tests has no process */
#if CONFIG_LIBPOSIX_PROCESS_MULTIPROCESS && !CONFIG_LIBUKBOOT_MAINTHREAD
/* Sets up a new thread like clone() called by this thread */
static int signal_clone(struct uk_thread *child, __u64 flags)
{
	struct uk_thread *parent = uk_thread_current();
	struct clone_args args = { .flags = flags };
	struct posix_process_clone_event_data event = {
		.cl_args = &args,
		.cl_args_len = sizeof(args),
		.child = child,
		.parent = parent,
		.ppid = ukthread2pid(parent),
		.pid = ukthread2pid(child),
		.tid = ukthread2tid(child),
	};

	return pprocess_raise_clone_event(&event);
}

/* Creates a process with two threads and releases both without a run.
 * Returns the handler table that its first thread got or NULL on failure.
 */
static struct uk_sigaction *signal_clone_release(struct uk_alloc *a,
						 __u64 flags, int *refs)
{
	const __u64 thread_flags = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD;
	struct uk_sigaction *actions = NULL;
	struct uk_thread *leader, *thread;
	struct posix_process *process;

	leader = test_thread_create();
	thread = test_thread_create();
	if (!leader || !thread)
		goto out;
	process = pprocess_create(a, leader, uk_thread_current());
	if (PTRISERR(process))
		goto out;
	if (PTRISERR(pprocess_create_pthread(process, thread))) {
		uk_thread_uktls_var(thread, pthread_self) = NULL;
		goto out;
	}
	if (signal_clone(leader, flags) < 0 ||
	    signal_clone(thread, thread_flags) < 0)
		goto out;
	actions = process->signal->sigaction;
	*refs = uk_load_n(&actions->refcnt.counter);
out:
	/* Nobody waits for a process whose clone has failed */
	if (leader && uk_thread_uktls_var(leader, pthread_self))
		uk_thread_uktls_var(leader, pthread_self)->clone_aborted = true;
	if (thread && uk_thread_uktls_var(thread, pthread_self))
		uk_thread_uktls_var(thread, pthread_self)->clone_aborted = true;
	if (thread)
		uk_thread_release(thread);
	if (leader)
		uk_thread_release(leader);
	return actions;
}

UK_TESTCASE(posix_process, clone_frees_signal_descriptors)
{
	struct signal_alloc_probe probe = {
		.allocator = {
			.malloc = signal_alloc,
			.calloc = signal_calloc,
			.free = signal_free,
		},
	};
	struct posix_process *process = uk_pprocess_current();
	struct uk_sigaction *shared, *actions;
	int before, refs = 0;

	probe.backing = process->_a;
	shared = process->signal->sigaction;
	/* A second user of the table, as with CLONE_SIGHAND */
	pprocess_signal_sigaction_acquire(shared);
	before = uk_load_n(&shared->refcnt.counter);

	/* A copy of the handlers has only one user */
	actions = signal_clone_release(&probe.allocator, CLONE_VM, &refs);
	UK_TEST_EXPECT_NOT_NULL(actions);
	UK_TEST_EXPECT(actions != shared);
	UK_TEST_EXPECT_SNUM_EQ(refs, 1);
	UK_TEST_EXPECT(probe.allocs > 0);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, probe.allocs);

	actions = signal_clone_release(&probe.allocator,
				       CLONE_VM | CLONE_CLEAR_SIGHAND, &refs);
	UK_TEST_EXPECT_NOT_NULL(actions);
	UK_TEST_EXPECT(actions != shared);
	UK_TEST_EXPECT_SNUM_EQ(refs, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, probe.allocs);

	actions = signal_clone_release(&probe.allocator,
				       CLONE_VM | CLONE_SIGHAND, &refs);
	UK_TEST_EXPECT_PTR_EQ(actions, shared);
	UK_TEST_EXPECT_SNUM_EQ(refs, before + 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, probe.allocs);

	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&shared->refcnt.counter), before);
	pprocess_signal_sigaction_release(shared);
}
#endif /* MULTIPROCESS && !MAINTHREAD */

UK_TESTCASE(posix_process, coalesce_standard_signal)
{
	struct signal_alloc_probe probe = {
		.backing = uk_alloc_get_default(),
		.allocator = {
			.malloc = signal_alloc,
			.calloc = signal_calloc,
			.free = signal_free,
		},
	};
	struct posix_process process = { ._a = &probe.allocator };
	int rc;

	UK_INIT_LIST_HEAD(&process.threads);
	uk_refcount_init(&process.refs, 1);
	rc = pprocess_signal_pdesc_alloc(&process);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc)
		return;
	rc = pprocess_signal_pdesc_init(&process);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc) {
		uk_free(process._a, process.signal);
		return;
	}
	rc = pprocess_signal_send(&process, SIGUSR1, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	rc = pprocess_signal_send(&process, SIGUSR1, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(process.signal->queued_count, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.frees, 1);
	pprocess_signal_pdesc_free(&process);
}

#if CONFIG_LIBSYSCALL_SHIM
UK_TESTCASE(posix_process, thread_signal_pending)
{
	struct posix_thread *thread = tid2pthread(UK_PID_INIT);
	struct posix_process *process;
	struct uk_signal *sig;
	unsigned int queued;
	long rc;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	process = thread->process;
	queued = process->signal->queued_count;

	rc = uk_syscall_do_tkill(thread->tid, SIGUSR1);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(IS_PENDING(thread->signal->sigqueue, SIGUSR1));
	UK_TEST_EXPECT(!IS_PENDING(process->signal->sigqueue, SIGUSR1));
	sig = pprocess_signal_dequeue(process, thread, SIGUSR1);
	UK_TEST_EXPECT_NOT_NULL(sig);
	uk_signal_free(sig);

	/* The process must still accept the same signal */
	rc = pprocess_signal_send(process, SIGUSR1, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(process->signal->queued_count, queued + 1);
	sig = pprocess_signal_dequeue(process, NULL, SIGUSR1);
	uk_signal_free(sig);

	/* SIGKILL must be visible to every thread of the process */
	rc = uk_syscall_do_tkill(thread->tid, SIGKILL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT(IS_PENDING(process->signal->sigqueue, SIGKILL));
	sig = pprocess_signal_dequeue(process, thread, SIGKILL);
	uk_signal_free(sig);
	__atomic_fetch_and(&process->signal->sigqueue.pending,
			   ~(1UL << (SIGKILL - 1)), __ATOMIC_RELEASE);
	/* The next wait must not end for the signal that was removed by hand */
	uk_thread_clear_interrupted(thread->thread);
	UK_TEST_EXPECT_SNUM_EQ(process->signal->queued_count, queued);
}

UK_TESTCASE(posix_process, signal_zero_preserves_queue)
{
	struct posix_thread *thread = tid2pthread(UK_PID_INIT);
	struct uk_signal_pdesc *state;
	unsigned int queued;
	long rc;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	state = thread->process->signal;
	queued = state->queued_count;
	rc = uk_syscall_do_tkill(thread->tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	rc = uk_syscall_do_tkill(thread->tid, SIGRTMAX + 1);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EINVAL);
	rc = uk_syscall_do_kill(0, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, pthread_self ? 0 : -ESRCH);
	rc = uk_syscall_do_kill(-1, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ESRCH); /* only init is running */
	UK_TEST_EXPECT_SNUM_EQ(state->queued_count, queued);
}

#if CONFIG_LIBUKALLOC_IFSTATS && !CONFIG_HAVE_SMP
UK_TESTCASE(posix_process, ignored_signal_broadcast_allocations)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_alloc_stats before, after;
	long all, group;

	uk_alloc_stats_get(a, &before);
	all = uk_syscall_do_kill(-1, SIGWINCH);
	group = uk_syscall_do_kill(0, SIGWINCH);
	uk_alloc_stats_get(a, &after);
	UK_TEST_EXPECT_SNUM_EQ(all, -ESRCH); /* only init is running */
	UK_TEST_EXPECT_SNUM_EQ(group, pthread_self ? 0 : -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(after.tot_nb_allocs - before.tot_nb_allocs, 0);
}
#endif /* CONFIG_LIBUKALLOC_IFSTATS && !CONFIG_HAVE_SMP */
#endif /* CONFIG_LIBSYSCALL_SHIM */

#if CONFIG_LIBPOSIX_PROCESS_SIGNALFD
UK_TESTCASE(posix_process, detach_signal_file_from_released_process)
{
	struct posix_process process = { ._a = uk_alloc_get_default() };
	struct uk_signal_file file = { 0 };
	int rc;

	rc = pprocess_signal_pdesc_alloc(&process);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc)
		return;
	rc = pprocess_signal_pdesc_init(&process);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	if (rc) {
		uk_free(process._a, process.signal);
		return;
	}
	pprocess_signal_file_add(&process, &file);
	pprocess_signal_pdesc_free(&process);
	UK_TEST_EXPECT(uk_list_empty(&file.sigf_head));
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNALFD */
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

uk_testsuite_register(posix_process, NULL);
