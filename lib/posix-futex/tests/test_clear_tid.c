/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/arch/time.h>
#include <uk/atomic.h>
#include <uk/process.h>
#include <uk/process/events.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

static struct {
	pid_t pid;	/* process that exits */
	pid_t tid;	/* cleared when its thread exits */
	pid_t seen;	/* value when the process releases its memory */
	bool released;
} clear_tid;

static int clear_tid_process_exit(void *arg)
{
	struct posix_process_ppexit_event_data *event_data = arg;

	if (event_data->pid == clear_tid.pid) {
		clear_tid.seen = clear_tid.tid;
		uk_store_n(&clear_tid.released, true);
	}
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_PPEXIT_HANDLER_PRIO(clear_tid_process_exit, UK_PRIO_EARLIEST);

/* Leave the caller's stack and TLS as the system calls of a program do */
static __noreturn void clear_tid_exit_group(void)
{
#if CONFIG_ARCH_X86_64
	__asm__ volatile ("syscall" : : "a"(SYS_exit_group), "D"(0)
			  : "rcx", "r11", "cc", "memory");
#elif CONFIG_ARCH_ARM_64
	register long arg0 __asm__("x0") = 0;
	register long call __asm__("x8") = SYS_exit_group;

	__asm__ volatile ("svc #0" : : "r"(arg0), "r"(call)
			  : "cc", "memory");
#endif
	UK_BUG(); /* noreturn */
}

static __noreturn void clear_tid_main(void *argc __unused,
				      void *argv __unused)
{
	clear_tid.pid = uk_sys_getpid();
	clear_tid.tid = uk_syscall_r_set_tid_address((long)&clear_tid.tid);
	clear_tid_exit_group();
}

UK_TESTCASE(posix_futex_clear_tid, cleared_before_process_memory)
{
	int status = -1;
	pid_t pid;
	int i;

	pid = uk_posix_process_run(clear_tid_main, 0, NULL);
	UK_TEST_EXPECT_SNUM_GT(pid, 0);
	if (pid <= 0)
		return;

	/* Let the process exit first, so that wait4() does not block */
	for (i = 0; i < 100 && !uk_load_n(&clear_tid.released); i++)
		uk_sched_thread_sleep(ukarch_time_msec_to_nsec(10));

	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, (long)&status, 0, 0),
			       pid);
	UK_TEST_EXPECT_ZERO(status);
	UK_TEST_EXPECT(clear_tid.released);
	UK_TEST_EXPECT_ZERO(clear_tid.seen);
}

uk_testsuite_register(posix_futex_clear_tid, NULL);
