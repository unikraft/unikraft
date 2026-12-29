/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>

#include <uk/arch/ctx.h>
#include <uk/atomic.h>
#include <uk/binfmt.h>
#include <uk/essentials.h>
#include <uk/errptr.h>
#include <uk/plat/config.h>
#include <uk/posix-fdtab.h>
#include <uk/process.h>
#include <uk/refcount.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/thread.h>

#include "../process.h"

#define EXIT_FIRST_STATUS	47
#define EXIT_SECOND_STATUS	23
#define EXIT_ERROR_STATUS	99
#define EXIT_EXEC_PATH		"/exit-test"

/* Memory that the test processes share with the test */
static struct {
	/* What the two threads of the process do */
	void (*first_fn)(void);
	void (*second_fn)(void);
	struct uk_thread *second;
	int fds[2];
	bool ready;
	bool asked;
	long rc[3];
	unsigned int loads;
	unsigned int unloads;
} exit_test;

static void __noreturn exit_group_with(int status)
{
	uk_syscall_r_exit_group(status);
	UK_BUG(); /* noreturn */
}

static void __noreturn exit_second_thread(void *arg __unused)
{
	exit_test.second_fn();
	uk_sched_thread_exit();
}

/* Add a thread to the calling process, on another CPU if there is one */
static int exit_add_thread(void)
{
	struct uk_sched *sched = uk_sched_current();
	struct posix_thread *pthread;
	struct uk_thread *thread;
	int rc;

	thread = uk_thread_create_fn1(sched->a, exit_second_thread, NULL,
				      sched->a_stack, 0, sched->a_auxstack, 0,
				      sched->a_uktls, false, "exit-test", NULL,
				      NULL);
	if (!thread)
		return -ENOMEM;

	pthread = pprocess_create_pthread(uk_pprocess_current(), thread);
	if (PTRISERR(pthread)) {
		uk_thread_release(thread);
		return PTR2ERR(pthread);
	}

	exit_test.second = thread;
#if CONFIG_HAVE_SMP
	sched = uk_sched_select_round_robin(sched);
#endif /* CONFIG_HAVE_SMP */
	rc = uk_sched_thread_add(sched, thread);
	if (rc)
		uk_thread_release(thread);
	return rc;
}

static void __noreturn exit_process(void *argc __unused, void *argv __unused)
{
	if (exit_add_thread())
		exit_group_with(EXIT_ERROR_STATUS);
	exit_test.first_fn();
	exit_group_with(EXIT_FIRST_STATUS);
}

static pid_t exit_start(void (*first_fn)(void), void (*second_fn)(void))
{
	exit_test.first_fn = first_fn;
	exit_test.second_fn = second_fn;
	uk_store_n(&exit_test.ready, false);
	uk_store_n(&exit_test.asked, false);
	return uk_posix_process_run(exit_process, 0, NULL);
}

/* Return the wait status, or a negative value on failure */
static int exit_wait(pid_t pid)
{
	int status = 0;
	pid_t rc;

	if (pid < 0)
		return pid;
	rc = uk_syscall_r_wait4(pid, (long)&status, 0, 0);
	return rc == pid ? status : -ECHILD;
}

/* Wait until the second thread sleeps in its system call */
static void exit_await_sleep(void)
{
	while (!uk_thread_is_interruptible(exit_test.second))
		uk_sched_yield();
}

/* Behave like a thread that does not return from its system call until the
 * process wants it to exit.
 */
static void exit_await_request(void)
{
	uk_syscall_nested_depth++;
	uk_store_n(&exit_test.ready, true);
	while (!pprocess_thread_exits(uk_pthread_current()))
		uk_sched_yield();
	uk_store_n(&exit_test.asked, true);
}

static void exit_await_ready(void)
{
	while (!uk_load_n(&exit_test.ready))
		uk_sched_yield();
}

static void exit_read(void)
{
	char byte;

	uk_syscall_r_read(exit_test.fds[0], (long)&byte, 1);
}

/* Run a process whose second thread reads from an empty pipe. Return its wait
 * status, and whether the read has released the file.
 */
static int exit_run_reader(void (*first_fn)(void), bool *released)
{
	struct uk_ofile *of;
	unsigned int refs;
	int status;
	int rc;

	*released = false;
	rc = uk_syscall_r_pipe2((long)exit_test.fds, 0);
	if (rc)
		return rc;

	of = uk_fdtab_get(exit_test.fds[0]);
	refs = uk_refcount_read(&of->refcnt);
	status = exit_wait(exit_start(first_fn, exit_read));
	*released = uk_refcount_read(&of->refcnt) == refs;

	uk_ofile_release(of);
	uk_syscall_r_close(exit_test.fds[0]);
	uk_syscall_r_close(exit_test.fds[1]);
	return status;
}

UK_TESTCASE(posix_process_exit, blocked_call_ends)
{
	bool released;
	int status;

	status = exit_run_reader(exit_await_sleep, &released);
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), EXIT_FIRST_STATUS);
	UK_TEST_EXPECT(released);
}

/* Exit like the action of a fatal signal */
static void exit_by_signal(void)
{
	exit_await_sleep();
	pprocess_exit(uk_pprocess_current(), POSIX_PROCESS_KILLED, SIGKILL);
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_process_exit, fatal_signal_ends_blocked_call)
{
	bool released;
	int status;

	status = exit_run_reader(exit_by_signal, &released);
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(WIFSIGNALED(status));
	UK_TEST_EXPECT_SNUM_EQ(WTERMSIG(status), SIGKILL);
	UK_TEST_EXPECT(released);
}

static void exit_wait_for_signal(void)
{
	__u64 set = 1UL << (SIGUSR1 - 1);

	uk_store_n(&exit_test.ready, true);
	uk_syscall_r_rt_sigtimedwait((long)&set, 0, 0, sizeof(set));
}

UK_TESTCASE(posix_process_exit, blocked_signal_wait_ends)
{
	int status;

	status = exit_wait(exit_start(exit_await_ready, exit_wait_for_signal));
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), EXIT_FIRST_STATUS);
}

static void exit_when_asked(void)
{
	exit_await_request();
	exit_group_with(EXIT_SECOND_STATUS);
}

UK_TESTCASE(posix_process_exit, first_status_wins)
{
	int status;

	status = exit_wait(exit_start(exit_await_ready, exit_when_asked));
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(uk_load_n(&exit_test.asked));
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), EXIT_FIRST_STATUS);
}

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
static void __noreturn exit_program(void)
{
	exit_group_with(EXIT_ERROR_STATUS);
}

static int exit_loader_load(struct uk_binfmt_loader_args *args)
{
	if (strcmp(args->pathname, EXIT_EXEC_PATH))
		return UK_BINFMT_NOT_HANDLED;

	exit_test.loads++;
	ukarch_ctx_init(&args->ctx, args->ctx.sp, 0, (__uptr)exit_program);
	return UK_BINFMT_HANDLED;
}

static int exit_loader_unload(struct uk_binfmt_loader_args *args __unused)
{
	exit_test.unloads++;
	return UK_BINFMT_HANDLED;
}

static struct uk_binfmt_loader exit_loader = {
	.name = "exit-test",
	.type = UK_BINFMT_LOADER_TYPE_EXEC,
	.ops = {
		.load = exit_loader_load,
		.unload = exit_loader_unload,
	},
};

static void exit_execve(void)
{
	__u8 buf[ALIGN_UP(UKARCH_EXECENV_SIZE, UKARCH_EXECENV_END_ALIGN)]
		__align(UKARCH_EXECENV_END_ALIGN) = {0};
	struct ukarch_execenv *env;

	exit_await_ready();
	env = (struct ukarch_execenv *)(buf + sizeof(buf) -
					UKARCH_EXECENV_SIZE);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg0, (__uptr)EXIT_EXEC_PATH);

	/* The entry of binary system calls also counts the call */
	uk_syscall_nested_depth++;
	uk_syscall_r_e_execve((long)env);
	uk_syscall_nested_depth--;
}

UK_TESTCASE(posix_process_exit, exit_stops_execve)
{
	int status;

	exit_test.loads = 0;
	exit_test.unloads = 0;
	status = exit_wait(exit_start(exit_execve, exit_when_asked));
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(uk_load_n(&exit_test.asked));
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), EXIT_SECOND_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(exit_test.loads, 1);
	UK_TEST_EXPECT_SNUM_EQ(exit_test.unloads, 1);
}

/* The part of execve() that ends the other threads */
static int exit_end_others(void)
{
	return pprocess_terminate_threads(uk_pprocess_current(),
					  uk_thread_current(),
					  POSIX_THREAD_EXITED, false);
}

static void exit_first_execve(void)
{
	exit_await_ready();
	exit_test.rc[0] = exit_end_others();
}

static void exit_late_calls(void)
{
	__u64 group_seq;

	exit_await_request();
	exit_test.rc[1] = exit_end_others();
	exit_test.rc[2] = pprocess_clone_begin(uk_pprocess_current(),
					       &group_seq);
}

UK_TESTCASE(posix_process_exit, first_execve_wins)
{
	int status;

	memset(exit_test.rc, 0xff, sizeof(exit_test.rc));
	status = exit_wait(exit_start(exit_first_execve, exit_late_calls));
	UK_TEST_ASSERT(status >= 0);
	UK_TEST_EXPECT(uk_load_n(&exit_test.asked));
	UK_TEST_EXPECT(WIFEXITED(status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), EXIT_FIRST_STATUS);
	UK_TEST_EXPECT_ZERO(exit_test.rc[0]);
	UK_TEST_EXPECT_SNUM_EQ(exit_test.rc[1], -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(exit_test.rc[2], -ESRCH);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */

static int exit_testsuite_init(struct uk_testsuite *suite __unused)
{
#if CONFIG_LIBPOSIX_PROCESS_EXECVE
	return uk_binfmt_register(&exit_loader);
#else /* !CONFIG_LIBPOSIX_PROCESS_EXECVE */
	return 0;
#endif /* !CONFIG_LIBPOSIX_PROCESS_EXECVE */
}

uk_testsuite_register(posix_process_exit, exit_testsuite_init);
