/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <signal.h>
#include <time.h>

#include <uk/atomic.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../signal/signal.h"

#if CONFIG_LIBPOSIX_PIPE && CONFIG_LIBPOSIX_FDTAB
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#endif

#if CONFIG_LIBPOSIX_FUTEX
#include <linux/futex.h>
#endif

#if (CONFIG_LIBPOSIX_PIPE && CONFIG_LIBPOSIX_FDTAB) || CONFIG_LIBPOSIX_FUTEX

static long restart_syscall(long nr, long a, long b, long c, long d)
{
#if CONFIG_ARCH_X86_64
	register long arg3 __asm__("r10") = d;
	long ret;

	__asm__ volatile ("syscall" : "=a"(ret)
			  : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(arg3)
			  : "rcx", "r11", "cc", "memory");
	return ret;
#elif CONFIG_ARCH_ARM_64
	register long arg0 __asm__("x0") = a;
	register long arg1 __asm__("x1") = b;
	register long arg2 __asm__("x2") = c;
	register long arg3 __asm__("x3") = d;
	register long call __asm__("x8") = nr;

	__asm__ volatile ("svc #0" : "+r"(arg0)
			  : "r"(arg1), "r"(arg2), "r"(arg3), "r"(call)
			  : "cc", "memory");
	return arg0;
#endif
}

static unsigned int handlers;
static long handler_pid;

static void restart_handler(int signo __unused)
{
	handlers++;
	/* Exercise a second binary invocation while the first is suspended. */
	handler_pid = restart_syscall(SYS_getpid, 0, 0, 0, 0);
}

struct restart_probe {
	struct posix_thread *target;
	void (*release)(struct restart_probe *probe);
	void *arg;
	bool no_signal;
	bool second_signal;
	bool waiting;
	bool done;
	long sent;
	long released;
};

static __noreturn void restart_trigger(void *arg)
{
	struct restart_probe *probe = arg;
	struct uk_thread *target = probe->target->thread;
	__nsec stop = ukplat_monotonic_clock() + ukarch_time_msec_to_nsec(200);

	while (!uk_thread_is_interruptible(target) &&
	       ukplat_monotonic_clock() < stop)
		uk_sched_yield();

	probe->waiting = uk_thread_is_interruptible(target);
	if (probe->no_signal)
		uk_thread_interrupt(target);
	else
		probe->sent = uk_syscall_r_tkill(probe->target->tid, SIGUSR1);
	if (!probe->sent && probe->second_signal)
		probe->sent = uk_syscall_r_tkill(probe->target->tid, SIGUSR2);
	uk_sched_yield();
	probe->release(probe);
	uk_store_n(&probe->done, true);
	uk_sched_thread_exit();
}

struct restart_actions {
	struct kern_sigaction old_first;
	struct kern_sigaction old_second;
	uk_sigset_t old_mask;
};

static void restart_setup(struct restart_actions *saved, int first, int second)
{
	struct posix_thread *thread = uk_pthread_current();
	struct kern_sigaction act = { .ks_handler = restart_handler };
	uk_sigset_t set = (1UL << (SIGUSR1 - 1)) | (1UL << (SIGUSR2 - 1));

	act.ks_flags = first;
	pprocess_signal_action_set(thread->process, SIGUSR1, &act,
				   &saved->old_first);
	act.ks_flags = second;
	pprocess_signal_action_set(thread->process, SIGUSR2, &act,
				   &saved->old_second);
	uk_syscall_r_rt_sigprocmask(SIG_UNBLOCK, (long)&set,
				    (long)&saved->old_mask, sizeof(set));
	handlers = 0;
	handler_pid = 0;
}

static void restart_restore(struct restart_actions *saved)
{
	struct posix_process *process = uk_pprocess_current();
	struct kern_sigaction unused;

	pprocess_signal_clear_pending(process, SIGUSR1);
	pprocess_signal_clear_pending(process, SIGUSR2);
	pprocess_signal_action_set(process, SIGUSR1, &saved->old_first,
				   &unused);
	pprocess_signal_action_set(process, SIGUSR2, &saved->old_second,
				   &unused);
	uk_syscall_r_rt_sigprocmask(SIG_SETMASK, (long)&saved->old_mask, 0,
				    sizeof(saved->old_mask));
}

#if CONFIG_LIBPOSIX_PIPE && CONFIG_LIBPOSIX_FDTAB
static void restart_write(struct restart_probe *probe)
{
	probe->released = uk_sys_write(probe->arg, "a", 1);
}

UK_TESTCASE(posix_restart, first_handler_decides)
{
	struct restart_actions saved;
	struct uk_thread *worker;
	char byte;
	long ret;
	int fds[2];

	for (unsigned int i = 0; i < 2; i++) {
		struct restart_probe probe = {
			.target = uk_pthread_current(),
			.release = restart_write,
			.second_signal = true,
		};

		ret = uk_syscall_r_pipe2((long)fds, 0);
		UK_TEST_EXPECT_ZERO(ret);
		if (ret)
			return;

		probe.arg = uk_fdtab_get(fds[1]);
		UK_TEST_EXPECT_NOT_NULL(probe.arg);
		if (!probe.arg) {
			uk_syscall_r_close(fds[0]);
			uk_syscall_r_close(fds[1]);
			return;
		}
		restart_setup(&saved, i ? SA_RESTART : 0, i ? 0 : SA_RESTART);
		worker = uk_sched_thread_create(uk_sched_current(),
						restart_trigger, &probe,
						"restart-write");
		UK_TEST_EXPECT_NOT_NULL(worker);
		if (worker) {
			byte = 0;
			ret = restart_syscall(SYS_read, fds[0], (long)&byte,
					      1, 0);
			while (!uk_load_n(&probe.done))
				uk_sched_yield();
			UK_TEST_EXPECT(probe.waiting);
			UK_TEST_EXPECT_ZERO(probe.sent);
			UK_TEST_EXPECT_SNUM_EQ(probe.released, 1);
			UK_TEST_EXPECT_SNUM_EQ(ret, i ? 1 : -EINTR);
			UK_TEST_EXPECT_SNUM_EQ(byte, i ? 'a' : 0);
			UK_TEST_EXPECT_SNUM_EQ(handlers, 2);
			UK_TEST_EXPECT_SNUM_EQ(handler_pid, uk_sys_getpid());
		}
		restart_restore(&saved);
		uk_ofile_release(probe.arg);
		uk_syscall_r_close(fds[0]);
		uk_syscall_r_close(fds[1]);
	}
}
#endif /* CONFIG_LIBPOSIX_PIPE && CONFIG_LIBPOSIX_FDTAB */

#if CONFIG_LIBPOSIX_FUTEX
static void restart_wake_futex(struct restart_probe *probe)
{
	probe->released = uk_syscall_r_futex((long)probe->arg, FUTEX_WAKE,
					     1, 0, 0, 0);
}

UK_TESTCASE(posix_restart, only_untimed_futex_restarts)
{
	const struct timespec timeout = { .tv_sec = 2 };
	struct restart_actions saved;
	struct uk_thread *worker;
	__u32 word = 0;
	long ret;

	restart_setup(&saved, SA_RESTART, 0);
	for (unsigned int i = 0; i < 2; i++) {
		struct restart_probe probe = {
			.target = uk_pthread_current(),
			.release = restart_wake_futex,
			.arg = &word,
		};

		worker = uk_sched_thread_create(uk_sched_current(),
						restart_trigger, &probe,
						"restart-wake");
		UK_TEST_EXPECT_NOT_NULL(worker);
		if (!worker)
			break;

		ret = restart_syscall(SYS_futex, (long)&word, FUTEX_WAIT, 0,
				      i ? (long)&timeout : 0);
		while (!uk_load_n(&probe.done))
			uk_sched_yield();
		UK_TEST_EXPECT(probe.waiting);
		UK_TEST_EXPECT_ZERO(probe.sent);
		UK_TEST_EXPECT_SNUM_EQ(probe.released, i ? 0 : 1);
		UK_TEST_EXPECT_SNUM_EQ(ret, i ? -EINTR : 0);
	}
	UK_TEST_EXPECT_SNUM_EQ(handlers, 2);
	restart_restore(&saved);
}

UK_TESTCASE(posix_restart, restarts_without_handler)
{
	__u32 word = 0;
	struct restart_probe probe = {
		.target = uk_pthread_current(),
		.release = restart_wake_futex,
		.arg = &word,
		.no_signal = true,
	};
	struct uk_thread *worker;
	long ret;

	/* Another thread may have taken the signal in the meantime */
	worker = uk_sched_thread_create(uk_sched_current(), restart_trigger,
					&probe, "restart-none");
	UK_TEST_EXPECT_NOT_NULL(worker);
	if (!worker)
		return;

	ret = restart_syscall(SYS_futex, (long)&word, FUTEX_WAIT, 0, 0);
	while (!uk_load_n(&probe.done))
		uk_sched_yield();
	UK_TEST_EXPECT(probe.waiting);
	UK_TEST_EXPECT_SNUM_EQ(probe.released, 1);
	UK_TEST_EXPECT_ZERO(ret);
}
#endif /* CONFIG_LIBPOSIX_FUTEX */

uk_testsuite_register(posix_restart, NULL);
#endif /* pipe or futex restart tests */
