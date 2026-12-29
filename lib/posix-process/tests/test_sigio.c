/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct f_owner_ex */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <time.h>

#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../signal/signal.h"

/* No process has this PID */
#define SIGIO_NO_PID		(CONFIG_LIBPOSIX_PROCESS_MAX_PID + 1)

#define SIGIO_WAIT_NSEC		1000000000L
#define SIGIO_NONE_NSEC		50000000L

static unsigned int sigio_release;

static void __noreturn sigio_child(void *argc __unused, void *argv __unused)
{
	while (!uk_load_n(&sigio_release))
		uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	uk_syscall_r_exit_group(0);
	UK_BUG(); /* noreturn */
}

static bool sigio_start(pid_t *pid, int count)
{
	bool started = true;

	uk_store_n(&sigio_release, 0);
	for (int i = 0; i < count; i++) {
		pid[i] = uk_posix_process_run(sigio_child, 0, NULL);
		started &= pid[i] > 0;
	}
	return started;
}

static bool sigio_stop(pid_t *pid, int count)
{
	bool stopped = true;

	uk_store_n(&sigio_release, 1);
	for (int i = 0; i < count; i++)
		stopped &= uk_syscall_r_wait4(pid[i], 0, 0, 0) == pid[i];
	return stopped;
}

static long sigio_fcntl(int fd, int cmd, long arg)
{
	return uk_syscall_r_fcntl(fd, cmd, arg);
}

static long sigio_set_owner(int fd, int type, pid_t id)
{
	struct f_owner_ex owner = { .type = type, .pid = id };

	return sigio_fcntl(fd, F_SETOWN_EX, (long)&owner);
}

static bool sigio_owner_is(int fd, int type, pid_t id)
{
	struct f_owner_ex owner = { .type = -1, .pid = -1 };

	return !sigio_fcntl(fd, F_GETOWN_EX, (long)&owner) &&
	       owner.type == type && owner.pid == id;
}

static long sigio_async(int fd, int on)
{
	return uk_syscall_r_ioctl(fd, FIOASYNC, (long)&on);
}

static bool sigio_write(int fd)
{
	return uk_syscall_r_write(fd, (long)"", 1) == 1;
}

static bool sigio_read(int fd)
{
	char byte;

	return uk_syscall_r_read(fd, (long)&byte, 1) == 1;
}

static long sigio_wait(siginfo_t *info, long nsec)
{
	const struct timespec timeout = { .tv_nsec = nsec % 1000000000L,
					  .tv_sec = nsec / 1000000000L };
	const uk_sigset_t set = (uk_sigset_t)1 << (SIGIO - 1);

	return uk_syscall_r_rt_sigtimedwait((long)&set, (long)info,
					    (long)&timeout, sizeof(set));
}

/* Wait until SIGIO is pending for the process and take it back */
static bool sigio_take(pid_t pid)
{
	struct posix_process *process = pid2pprocess(pid);
	bool pending = false;

	if (!process)
		return false;
	for (int i = 0; i < 1000 && !pending; i++) {
		pending = IS_PENDING(process->signal->sigqueue, SIGIO);
		if (!pending)
			uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	}
	pprocess_signal_clear_pending(process, SIGIO);
	return pending;
}

UK_TESTCASE(posix_sigio, set_owner)
{
	pid_t self = uk_syscall_r_getpid();
	pid_t pid;
	int fd[2], alias;

	UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
	alias = uk_syscall_r_dup(fd[0]);
	UK_TEST_EXPECT(alias >= 0);

	/* Duplicates of a descriptor share the owner, the other end does not */
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_GETOWN, 0));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_SETOWN, self));
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(alias, F_GETOWN, 0), self);
	UK_TEST_EXPECT(sigio_owner_is(alias, F_OWNER_PID, self));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[1], F_GETOWN, 0));

	/* A group. Init leads the first one */
	UK_TEST_EXPECT_ZERO(sigio_fcntl(alias, F_SETOWN, -self));
	UK_TEST_EXPECT(sigio_owner_is(fd[0], F_OWNER_PGRP, self));

	/* A thread */
	UK_TEST_EXPECT_ZERO(sigio_set_owner(fd[0], F_OWNER_TID,
					    uk_syscall_r_gettid()));
	UK_TEST_EXPECT(sigio_owner_is(alias, F_OWNER_TID,
				      uk_syscall_r_gettid()));

	/* A failure keeps the owner */
	UK_TEST_EXPECT(sigio_start(&pid, 1));
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(fd[0], F_SETOWN, SIGIO_NO_PID),
			       -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(fd[0], F_SETOWN, -pid), -ESRCH);
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(fd[0], F_SETOWN, INT_MIN), -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(sigio_set_owner(fd[0], 3, self), -EINVAL);
	UK_TEST_EXPECT(sigio_owner_is(fd[0], F_OWNER_TID,
				      uk_syscall_r_gettid()));
	UK_TEST_EXPECT(sigio_stop(&pid, 1));

	UK_TEST_EXPECT_ZERO(sigio_fcntl(alias, F_SETOWN, 0));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_GETOWN, 0));

	uk_syscall_r_close(alias);
	uk_syscall_r_close(fd[0]);
	uk_syscall_r_close(fd[1]);
}

/* Go through all PIDs once and look for a process with this one */
static bool sigio_pid_returns(pid_t wanted)
{
	bool found = false;
	pid_t pid;

	for (int i = 0; i < CONFIG_LIBPOSIX_PROCESS_MAX_PID && !found; i++) {
		if (!sigio_start(&pid, 1) || !sigio_stop(&pid, 1))
			return false;
		found = pid == wanted;
	}
	return found;
}

UK_TESTCASE(posix_sigio, owner_exits)
{
	pid_t pid;
	int fd[2];

	UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
	UK_TEST_EXPECT(sigio_start(&pid, 1));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_SETOWN, pid));
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(fd[0], F_GETOWN, 0), pid);
	UK_TEST_EXPECT(sigio_stop(&pid, 1));

	/* A new process must not become the owner by chance */
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_GETOWN, 0));
	UK_TEST_EXPECT(!sigio_pid_returns(pid));

	/* The number is free again without the file */
	uk_syscall_r_close(fd[0]);
	uk_syscall_r_close(fd[1]);
	UK_TEST_EXPECT(sigio_pid_returns(pid));
}

#if CONFIG_LIBPOSIX_FDIO_SIGIO
UK_TESTCASE(posix_sigio, signal_new_events)
{
	siginfo_t info = { 0 };
	int fd[2], alias;
	uk_sigset_t set = (uk_sigset_t)1 << (SIGIO - 1), old = 0;

	UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
	alias = uk_syscall_r_dup(fd[0]);
	UK_TEST_EXPECT(alias >= 0);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_rt_sigprocmask(SIG_BLOCK, (long)&set,
							(long)&old,
							sizeof(set)));

	/* Nobody is told without an owner */
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_SETFL, O_ASYNC | O_NONBLOCK));
	UK_TEST_EXPECT(sigio_write(fd[1]));
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, SIGIO_NONE_NSEC), -EAGAIN);
	UK_TEST_EXPECT(sigio_read(fd[0]));

	/* One signal when the pipe becomes readable */
	UK_TEST_EXPECT_ZERO(sigio_fcntl(alias, F_SETOWN,
					uk_syscall_r_getpid()));
	UK_TEST_EXPECT_SNUM_EQ(sigio_fcntl(alias, F_GETFL, 0) &
			       (O_ASYNC | O_NONBLOCK), O_ASYNC | O_NONBLOCK);
	UK_TEST_EXPECT(sigio_write(fd[1]));
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(&info, SIGIO_WAIT_NSEC), SIGIO);
	UK_TEST_EXPECT_SNUM_EQ(info.si_signo, SIGIO);
	UK_TEST_EXPECT_SNUM_EQ(info.si_code, SI_KERNEL);
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, SIGIO_NONE_NSEC), -EAGAIN);
	UK_TEST_EXPECT(sigio_read(fd[0]));

	/* None when it becomes empty again */
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, SIGIO_NONE_NSEC), -EAGAIN);

	/* None after the flag is cleared */
	UK_TEST_EXPECT_ZERO(sigio_async(alias, 0));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_GETFL, 0) & O_ASYNC);
	UK_TEST_EXPECT(sigio_write(fd[1]));
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, SIGIO_NONE_NSEC), -EAGAIN);
	UK_TEST_EXPECT(sigio_read(fd[0]));

	UK_TEST_EXPECT_ZERO(sigio_async(fd[0], 1));
	UK_TEST_EXPECT(sigio_write(fd[1]));
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, SIGIO_WAIT_NSEC), SIGIO);
	UK_TEST_EXPECT_ZERO(sigio_fcntl(alias, F_SETFL, O_NONBLOCK));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_GETFL, 0) & O_ASYNC);

	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_ioctl(fd[0], FIOASYNC, 0),
			       -EFAULT);

	uk_syscall_r_rt_sigprocmask(SIG_SETMASK, (long)&old, 0, sizeof(old));
	uk_syscall_r_close(alias);
	uk_syscall_r_close(fd[0]);
	uk_syscall_r_close(fd[1]);
}

UK_TESTCASE(posix_sigio, signal_writable)
{
	pid_t pid;
	int fd[2];

	UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
	UK_TEST_EXPECT(sigio_start(&pid, 1));

	/* The pipe is full, so the next read makes it writable */
	while (sigio_write(fd[1]))
		;
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[1], F_SETOWN, pid));
	UK_TEST_EXPECT_ZERO(sigio_async(fd[1], 1));
	while (sigio_read(fd[0]))
		;
	UK_TEST_EXPECT(sigio_take(pid));

	UK_TEST_EXPECT(sigio_stop(&pid, 1));
	uk_syscall_r_close(fd[0]);
	uk_syscall_r_close(fd[1]);
}

UK_TESTCASE(posix_sigio, signal_group_or_thread)
{
	uk_sigset_t set = (uk_sigset_t)1 << (SIGIO - 1), old = 0;
	struct posix_thread *self = uk_pthread_current();
	siginfo_t info = { 0 };
	bool queued = false;
	pid_t pid[3];
	int fd[2];

	UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
	UK_TEST_EXPECT(sigio_start(pid, 3));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[0], 0));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_setpgid(pid[1], pid[0]));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_rt_sigprocmask(SIG_BLOCK, (long)&set,
							(long)&old,
							sizeof(set)));

	/* All members of the group, but no other process */
	UK_TEST_EXPECT_ZERO(sigio_async(fd[0], 1));
	UK_TEST_EXPECT_ZERO(sigio_fcntl(fd[0], F_SETOWN, -pid[0]));
	UK_TEST_EXPECT(sigio_write(fd[1]));
	UK_TEST_EXPECT(sigio_take(pid[0]));
	UK_TEST_EXPECT(sigio_take(pid[1]));
	UK_TEST_EXPECT(!IS_PENDING(pid2pprocess(pid[2])->signal->sigqueue,
				   SIGIO));
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(NULL, 0), -EAGAIN);
	UK_TEST_EXPECT(sigio_read(fd[0]));

	/* The queue of the thread, not the one of its process */
	UK_TEST_EXPECT_ZERO(sigio_set_owner(fd[0], F_OWNER_TID,
					    uk_syscall_r_gettid()));
	UK_TEST_EXPECT(sigio_write(fd[1]));
	for (int i = 0; i < 1000 && !queued; i++) {
		queued = IS_PENDING(self->signal->sigqueue, SIGIO);
		if (!queued)
			uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	}
	UK_TEST_EXPECT(queued);
	UK_TEST_EXPECT_SNUM_EQ(sigio_wait(&info, 0), SIGIO);
	UK_TEST_EXPECT_SNUM_EQ(info.si_code, SI_KERNEL);

	uk_syscall_r_rt_sigprocmask(SIG_SETMASK, (long)&old, 0, sizeof(old));
	UK_TEST_EXPECT(sigio_stop(pid, 3));
	uk_syscall_r_close(fd[0]);
	uk_syscall_r_close(fd[1]);
}

UK_TESTCASE(posix_sigio, close_with_event)
{
	pid_t pid;
	int fd[2];

	UK_TEST_EXPECT(sigio_start(&pid, 1));
	for (int i = 0; i < 100; i++) {
		UK_TEST_ASSERT(!uk_syscall_r_pipe2((long)fd, O_NONBLOCK));
		sigio_fcntl(fd[0], F_SETOWN, pid);
		sigio_async(fd[0], 1);
		sigio_write(fd[1]);
		/* The event may not have been handled yet */
		uk_syscall_r_close(fd[0]);
		uk_syscall_r_close(fd[1]);
	}
	UK_TEST_EXPECT(sigio_stop(&pid, 1));

	/* Neither the files nor the service hold the owner anymore */
	UK_TEST_EXPECT(sigio_pid_returns(pid));
}
#endif /* CONFIG_LIBPOSIX_FDIO_SIGIO */

uk_testsuite_register(posix_sigio, NULL);
