/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <sys/wait.h>

#include <uk/arch/time.h>
#include <uk/prio.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "../signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

/* No process has this PID */
#define GROUPS_NO_PID		(CONFIG_LIBPOSIX_PROCESS_MAX_PID + 1)

/* The memory of threads that have exited may only be freed on an idle CPU */
#define groups_idle() uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1))

static unsigned int groups_release;

static void __noreturn groups_child_exit(void)
{
	uk_syscall_r_exit_group(0);
	UK_BUG(); /* noreturn */
}

static void __noreturn groups_child(void *argc __unused, void *argv __unused)
{
	while (!uk_load_n(&groups_release))
		groups_idle();
	groups_child_exit();
}

static void __noreturn groups_short_child(void *argc __unused,
					  void *argv __unused)
{
	groups_child_exit();
}

/* Start children that run until groups_stop() */
static bool groups_start(pid_t *pid, int count)
{
	bool started = true;

	uk_store_n(&groups_release, 0);
	for (int i = 0; i < count; i++) {
		pid[i] = uk_posix_process_run(groups_child, 0, NULL);
		started &= pid[i] > 0;
	}
	return started;
}

static bool groups_stop(pid_t *pid, int count)
{
	bool stopped = true;

	uk_store_n(&groups_release, 1);
	for (int i = 0; i < count; i++)
		stopped &= uk_syscall_r_wait4(pid[i], 0, 0, 0) == pid[i];
	return stopped;
}

UK_TESTCASE(posix_process_groups, change_group)
{
	pid_t self = uk_syscall_r_getpid();
	pid_t pid[2];

	/* Init leads the first group and the first session */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(0), self);
#ifdef __NR_getpgrp
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgrp(), self);
#endif /* __NR_getpgrp */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getsid(0), self);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(0, 0), -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setsid(), -EPERM);

	/* Children inherit both */
	UK_TEST_EXPECT(groups_start(pid, 2));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(pid[0]), self);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getsid(pid[0]), self);

	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[0], -1), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[0], GROUPS_NO_PID),
			       -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(GROUPS_NO_PID, 0), -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(GROUPS_NO_PID), -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getsid(GROUPS_NO_PID), -ESRCH);

	/* A PID is not a group until the process starts one */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[1], pid[0]), -EPERM);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[0], 0));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(pid[0]), pid[0]);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[1], pid[0]));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(pid[1]), pid[0]);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getsid(pid[1]), self);

	/* The leader can go back and leave the other one alone */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[0], self));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(pid[0]), self);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(pid[1]), pid[0]);

	/* The parent has no say anymore once the child runs a new program */
	pprocess_exec_commit(pid2pprocess(pid[0]));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[0], 0), -EACCES);

	UK_TEST_EXPECT(groups_stop(pid, 2));
}

static struct groups_session {
	pid_t sid;
	pid_t pgid;
	pid_t again;
	pid_t foreign;
	unsigned int done;
} groups_session;

static void __noreturn groups_session_child(void *argc __unused,
					    void *argv __unused)
{
	groups_session.sid = uk_syscall_r_setsid();
	groups_session.pgid = uk_syscall_r_getpgid(0);
	groups_session.again = uk_syscall_r_setsid();
	/* Init is not a child of this process */
	groups_session.foreign = uk_syscall_r_setpgid(UK_PID_INIT, 0);
	uk_store_n(&groups_session.done, 1);
	groups_child(NULL, NULL);
}

UK_TESTCASE(posix_process_groups, start_session)
{
	pid_t pid[2];

	UK_TEST_EXPECT(groups_start(pid, 1));
	uk_store_n(&groups_session.done, 0);
	pid[1] = uk_posix_process_run(groups_session_child, 0, NULL);
	UK_TEST_EXPECT(pid[1] > 0);
	while (pid[1] > 0 && !uk_load_n(&groups_session.done))
		uk_sched_yield();

	UK_TEST_EXPECT_SNUM_EQ(groups_session.sid, pid[1]);
	UK_TEST_EXPECT_SNUM_EQ(groups_session.pgid, pid[1]);
	UK_TEST_EXPECT_SNUM_EQ(groups_session.again, -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(groups_session.foreign, -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getsid(pid[1]), pid[1]);

	/* Groups cannot be changed across sessions */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[1], UK_PID_INIT),
			       -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_setpgid(pid[0], pid[1]), -EPERM);

	UK_TEST_EXPECT(groups_stop(pid, 2));
}

/* Go through all PIDs once. Returns wanted if it is used again, otherwise zero
 * or an error.
 */
static pid_t groups_find_pid(pid_t wanted)
{
	pid_t pid, rc;

	for (int i = 0; i < CONFIG_LIBPOSIX_PROCESS_MAX_PID; i++) {
		pid = uk_posix_process_run(groups_short_child, 0, NULL);
		if (pid < 0)
			return pid;
		rc = uk_syscall_r_wait4(pid, 0, 0, 0);
		if (rc < 0 || pid == wanted)
			return rc;
		if (i % 32 == 31)
			groups_idle();
	}
	return 0;
}

UK_TESTCASE(posix_process_groups, group_outlives_leader)
{
	pid_t leader, member;

	UK_TEST_EXPECT(groups_start(&member, 1));
	leader = uk_posix_process_run(groups_short_child, 0, NULL);
	UK_TEST_EXPECT(leader > 0);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(leader, 0));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(member, leader));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(leader, 0, 0, 0), leader);

	/* A new process must not become the leader of the old group */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_getpgid(member), leader);
	UK_TEST_EXPECT_ZERO(groups_find_pid(leader));

	/* The number is free again without a member */
	UK_TEST_EXPECT(groups_stop(&member, 1));
	UK_TEST_EXPECT_SNUM_EQ(groups_find_pid(leader), leader);
}

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
/* Check if a signal is pending and take it back */
static bool groups_take_signal(pid_t pid, int signum)
{
	struct posix_process *process = pid2pprocess(pid);
	bool pending;

	if (!process)
		return false;
	pending = IS_PENDING(process->signal->sigqueue, signum);
	pprocess_signal_clear_pending(process, signum);
	return pending;
}

UK_TESTCASE(posix_process_groups, signal_group)
{
	siginfo_t si = { .si_code = SI_QUEUE };
	struct posix_process *process;
	pid_t pid[3];

	/* The first two are in a group, the third one stays with init */
	UK_TEST_EXPECT(groups_start(pid, 3));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[0], 0));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[1], pid[0]));

	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(-pid[0], SIGUSR1));
	UK_TEST_EXPECT(groups_take_signal(pid[0], SIGUSR1));
	UK_TEST_EXPECT(groups_take_signal(pid[1], SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(pid[2], SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(UK_PID_INIT, SIGUSR1));

	/* The group of the caller */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(0, SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(pid[0], SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(pid[1], SIGUSR1));
	UK_TEST_EXPECT(groups_take_signal(pid[2], SIGUSR1));
	UK_TEST_EXPECT(groups_take_signal(UK_PID_INIT, SIGUSR1));

	/* All but init and the caller */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(-1, SIGUSR1));
	for (int i = 0; i < 3; i++)
		UK_TEST_EXPECT(groups_take_signal(pid[i], SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(UK_PID_INIT, SIGUSR1));

	/* A member that ignores the signal does not keep it from the others */
	process = pid2pprocess(pid[0]);
	KERN_SIGACTION(process, SIGUSR1)->ks_handler = SIG_IGN;
	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(-pid[0], SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(pid[0], SIGUSR1));
	UK_TEST_EXPECT(groups_take_signal(pid[1], SIGUSR1));
	KERN_SIGACTION(process, SIGUSR1)->ks_handler = SIG_DFL;

	/* Signal zero only looks for the group */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(-pid[0], 0));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_kill(-pid[1], 0), -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_kill(-pid[1], SIGUSR1), -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_kill(INT_MIN, SIGUSR1), -ESRCH);

	/* This one never takes a group */
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_rt_sigqueueinfo(-pid[0], SIGUSR1,
							    (long)&si),
			       -ESRCH);

	UK_TEST_EXPECT(groups_stop(pid, 3));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_kill(-pid[0], SIGUSR1), -ESRCH);
}

UK_TESTCASE(posix_process_groups, signal_exited_group)
{
	pid_t pid;

	pid = uk_posix_process_run(groups_short_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid, 0));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_waitid(P_PID, pid, 0,
						WEXITED | WNOWAIT, 0));

	/* The group exists until the status of the last member is collected */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_kill(-pid, SIGUSR1));
	UK_TEST_EXPECT(!groups_take_signal(pid, SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, 0, 0, 0), pid);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_kill(-pid, SIGUSR1), -ESRCH);
}

static bool groups_signal_clone;

/* Signal the group while the caller creates a child */
static int groups_clone_event(void *data __unused)
{
	int rc;

	if (!groups_signal_clone)
		return UK_EVENT_NOT_HANDLED;
	rc = uk_syscall_r_kill(0, SIGUSR1);
	return rc < 0 ? rc : UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_CLONE_HANDLER_PRIO(0, groups_clone_event, UK_PRIO_EARLIEST);

static unsigned int groups_count_children(void)
{
	struct posix_process *process = uk_pprocess_current(), *child, *next;
	unsigned int children = 0;

	uk_pprocess_foreach_child(process, child, next)
		children++;
	return children;
}

UK_TESTCASE(posix_process_groups, signal_during_clone)
{
	static __u8 stack[256] __align(16);
	struct clone_args args = {
		.flags = CLONE_VM,
		.stack = (__u64)stack,
		.stack_size = sizeof(stack),
		.exit_signal = SIGCHLD,
	};
	struct ukarch_execenv execenv = { 0 };
	unsigned int children;
	int rc;

	/* The caller has to take the signal before it creates the child */
	children = groups_count_children();
	groups_signal_clone = true;
	rc = uk_clone(&args, sizeof(args), &execenv);
	groups_signal_clone = false;
	UK_TEST_EXPECT_SNUM_EQ(rc, -EINTR);
	UK_TEST_EXPECT_SNUM_EQ(groups_count_children(), children);
	UK_TEST_EXPECT_ZERO(uk_pprocess_current()->clones);
	UK_TEST_EXPECT(groups_take_signal(UK_PID_INIT, SIGUSR1));
	uk_thread_clear_interrupted(uk_thread_current());
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

uk_testsuite_register(posix_process_groups, NULL);
