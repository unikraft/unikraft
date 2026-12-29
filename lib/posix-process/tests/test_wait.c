/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>

#include <uk/errptr.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "../signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#define WAIT_EXIT_STATUS	3

static void __noreturn wait_child(void *argc __unused, void *argv __unused)
{
	uk_syscall_r_exit_group(WAIT_EXIT_STATUS);
	UK_BUG(); /* noreturn */
}

UK_TESTCASE(posix_process_wait, waitid_options)
{
	siginfo_t si;
	pid_t pid;

	pid = uk_posix_process_run(wait_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);

	/* The caller has to say what it waits for */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_waitid(P_PID, pid, (long)&si,
						   0, 0), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_waitid(P_PID, pid, (long)&si,
						   WNOHANG, 0), -EINVAL);

	/* WNOWAIT leaves the child for the next call */
	for (int i = 0; i < 2; i++) {
		si = (siginfo_t){ 0 };
		UK_TEST_EXPECT_ZERO(uk_syscall_r_waitid(P_PID, pid, (long)&si,
							WEXITED | WNOWAIT, 0));
		UK_TEST_EXPECT_SNUM_EQ(si.si_signo, SIGCHLD);
		UK_TEST_EXPECT_SNUM_EQ(si.si_pid, pid);
		UK_TEST_EXPECT_SNUM_EQ(si.si_code, CLD_EXITED);
		UK_TEST_EXPECT_SNUM_EQ(si.si_status, WAIT_EXIT_STATUS);
	}

	/* The result is optional */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_waitid(P_PID, pid, 0, WEXITED, 0));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_waitid(P_PID, pid, 0,
						   WEXITED, 0), -ECHILD);
}

static struct wait_test_waiter {
	pid_t pid;
	int rc;
	int done;
} wait_waiter;

static void __noreturn wait_waiter_main(void *arg __unused)
{
	wait_waiter.rc = uk_syscall_r_wait4(wait_waiter.pid, 0, 0, 0);
	uk_store_n(&wait_waiter.done, 1);
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_process_wait, two_threads_wait_for_one_child)
{
	struct clone_args args = {
		.flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
			 CLONE_THREAD,
	};
	struct uk_sched *s = uk_sched_current();
	struct posix_process_clone_event_data event;
	struct posix_thread *pthread;
	struct uk_thread *thread;
	int rc;

	thread = uk_thread_create_fn1(s->a, wait_waiter_main, NULL, s->a_stack,
				      0, s->a_auxstack, 0, s->a_uktls, false,
				      "wait-test", NULL, NULL);
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	pthread = pprocess_create_pthread(uk_pprocess_current(), thread);
	UK_TEST_EXPECT(!PTRISERR(pthread));
	if (PTRISERR(pthread)) {
		uk_thread_uktls_var(thread, pthread_self) = NULL;
		uk_thread_release(thread);
		return;
	}
	event = (struct posix_process_clone_event_data){
		.cl_args = &args,
		.cl_args_len = sizeof(args),
		.child = thread,
		.parent = uk_thread_current(),
		.ppid = pthread->process->pid,
		.pid = pthread->process->pid,
		.tid = pthread->tid,
	};
	UK_TEST_EXPECT(pprocess_raise_clone_event(&event) >= 0);

	wait_waiter.done = 0;
	wait_waiter.pid = uk_posix_process_run(wait_child, 0, NULL);
	UK_TEST_EXPECT(wait_waiter.pid > 0);
	uk_sched_thread_add(s, thread);

	/* One of both gets the status, the other one must not sleep forever */
	rc = uk_syscall_r_wait4(wait_waiter.pid, 0, 0, 0);
	while (!uk_load_n(&wait_waiter.done))
		uk_sched_yield();
	UK_TEST_EXPECT(rc == wait_waiter.pid || rc == -ECHILD);
	UK_TEST_EXPECT_SNUM_EQ(rc + wait_waiter.rc, wait_waiter.pid - ECHILD);
}

UK_TESTCASE(posix_process_wait, invalid_exit_signal)
{
	struct clone_args args = {
		.flags = CLONE_VM,
		.exit_signal = SIGRTMAX + 1,
	};
	struct ukarch_execenv execenv = { 0 };

	UK_TEST_EXPECT_SNUM_EQ(uk_clone(&args, sizeof(args), &execenv),
			       -EINVAL);
}

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
static void wait_sigchld_handler(int signum __unused)
{
	UK_BUG(); /* the signal is taken from the queue by the test */
}

static long wait_sigchld_set(void *handler, unsigned long flags,
			     struct kern_sigaction *old)
{
	struct kern_sigaction ks = {
		.ks_handler = handler,
		.ks_flags = flags,
	};

	return uk_syscall_r_rt_sigaction(SIGCHLD, (long)&ks, (long)old,
					 sizeof(ks.ks_mask));
}

UK_TESTCASE(posix_process_wait, status_precedes_signal)
{
	struct posix_process *process = uk_pprocess_current();
	struct kern_sigaction old;
	struct uk_signal *sig;
	int status = 0;
	pid_t pid;

	UK_TEST_EXPECT_ZERO(wait_sigchld_set(wait_sigchld_handler, 0, &old));
	pprocess_signal_clear_pending(process, SIGCHLD);

	pid = uk_posix_process_run(wait_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	while (pid > 0 && !IS_PENDING(process->signal->sigqueue, SIGCHLD))
		uk_sched_yield();

	/* A handler may rely on the status to be there */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, (long)&status,
						  WNOHANG, 0), pid);
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), WAIT_EXIT_STATUS);

	sig = pprocess_signal_dequeue(process, NULL, SIGCHLD);
	UK_TEST_EXPECT_NOT_NULL(sig);
	if (sig) {
		UK_TEST_EXPECT_SNUM_EQ(sig->siginfo.si_pid, pid);
		UK_TEST_EXPECT_SNUM_EQ(sig->siginfo.si_code, CLD_EXITED);
		UK_TEST_EXPECT_SNUM_EQ(sig->siginfo.si_status,
				       WAIT_EXIT_STATUS);
		uk_signal_free(sig);
	}

	UK_TEST_EXPECT_ZERO(wait_sigchld_set(old.ks_handler, old.ks_flags,
					     NULL));
}

UK_TESTCASE(posix_process_wait, parent_discards_status)
{
	const struct kern_sigaction discard[] = {
		{ .ks_handler = SIG_IGN },
		{ .ks_handler = SIG_DFL, .ks_flags = SA_NOCLDWAIT },
	};
	struct kern_sigaction old;
	pid_t pid;

	for (size_t i = 0; i < ARRAY_SIZE(discard); i++) {
		UK_TEST_EXPECT_ZERO(wait_sigchld_set(discard[i].ks_handler,
						     discard[i].ks_flags,
						     &old));
		pid = uk_posix_process_run(wait_child, 0, NULL);
		UK_TEST_EXPECT(pid > 0);
		UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, 0, 0, 0),
				       -ECHILD);
		UK_TEST_EXPECT_NULL(pid2pprocess(pid));
		UK_TEST_EXPECT_ZERO(wait_sigchld_set(old.ks_handler,
						     old.ks_flags, NULL));
	}
}

static pid_t wait_grandchild;

/* Exits without collecting the status of its own child */
static void __noreturn wait_adoption(void *argc __unused, void *argv __unused)
{
	wait_sigchld_set(SIG_DFL, 0, NULL);
	wait_grandchild = uk_posix_process_run(wait_child, 0, NULL);
	uk_syscall_r_waitid(P_PID, wait_grandchild, 0, WEXITED | WNOWAIT, 0);
	uk_syscall_r_exit_group(0);
	UK_BUG(); /* noreturn */
}

UK_TESTCASE(posix_process_wait, init_adopts_exited_child)
{
	struct posix_process *process = uk_pprocess_current();
	struct kern_sigaction old;
	struct uk_signal *sig;
	int status = 0;
	pid_t pid;

	UK_TEST_EXPECT_SNUM_EQ(process->pid, UK_PID_INIT);

	/* Init learns about the child from the signal */
	UK_TEST_EXPECT_ZERO(wait_sigchld_set(wait_sigchld_handler, 0, &old));
	pprocess_signal_clear_pending(process, SIGCHLD);
	wait_grandchild = 0;
	pid = uk_posix_process_run(wait_adoption, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	while (pid > 0 && !IS_PENDING(process->signal->sigqueue, SIGCHLD))
		uk_sched_yield();
	sig = pprocess_signal_dequeue(process, NULL, SIGCHLD);
	UK_TEST_EXPECT_NOT_NULL(sig);
	if (sig)
		UK_TEST_EXPECT_SNUM_EQ(sig->siginfo.si_pid, wait_grandchild);
	uk_signal_free(sig);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(wait_grandchild,
						  (long)&status, 0, 0),
			       wait_grandchild);
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), WAIT_EXIT_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, 0, 0, 0), pid);

	/* If init ignores the signal, nothing may remain */
	UK_TEST_EXPECT_ZERO(wait_sigchld_set(SIG_IGN, 0, NULL));
	wait_grandchild = 0;
	pid = uk_posix_process_run(wait_adoption, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, 0, 0, 0), -ECHILD);
	UK_TEST_EXPECT(wait_grandchild > 0);
	UK_TEST_EXPECT_NULL(pid2pprocess(pid));
	UK_TEST_EXPECT_NULL(pid2pprocess(wait_grandchild));

	UK_TEST_EXPECT_ZERO(wait_sigchld_set(old.ks_handler, old.ks_flags,
					     NULL));
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

uk_testsuite_register(posix_process_wait, NULL);
