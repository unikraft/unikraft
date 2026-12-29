/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <uk/arch/ctx.h>
#include <uk/arch/time.h>
#include <uk/atomic.h>
#include <uk/binfmt.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/plat/config.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/vmem/process.h>

#include "../process.h"
#include "vas_process.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "../signal/signal.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#define EXEC_PATH		"/exec-test"
#define EXEC_STACK_SIZE		(4 * UK_PAGING_PAGE_SIZE)
#define EXEC_BIG_LEN		STACK_SIZE
#define EXEC_MAX_LOADS		4
#define EXEC_EXIT_STATUS	42
#define EXEC_CHILD_STATUS	43

/* Not every configuration can copy the state of the file systems */
#define EXEC_FORK_FLAGS		(CLONE_FS | CLONE_FILES)

/* The private memory of the caller */
struct exec_mem {
	__u8 stack[EXEC_STACK_SIZE];
	__u8 tls[256] __align(16);
	__u32 word;
	pid_t tid;
	char path[16];
	char arg[16];
	char env[16];
	char *argv[3];
	char *envp[2];
	char big[EXEC_BIG_LEN];
};

#define EXEC_MEM_LEN	ALIGN_UP(sizeof(struct exec_mem), UK_PAGING_PAGE_SIZE)

static struct exec_mem *const exec_mem = (struct exec_mem *)UK_VAS_PROCESS_BASE;

/* Kernel memory, which the test processes share with the test */
static struct {
	/* What to do */
	void (*program_fn)(void);
	int load_rc;
	int event_rc;
	/* Caller */
	struct uk_vas *caller_vas;
	int rc[5];
	__u32 word;
	bool vas_is_kept;
#if CONFIG_LIBSYSCALL_SHIM
	bool depth_is_kept;
#endif /* CONFIG_LIBSYSCALL_SHIM */
	/* Loader */
	unsigned int loads;
	unsigned int unloads;
	struct uk_vas *load_vas[EXEC_MAX_LOADS];
	bool args_match;
	/* Program */
	unsigned int programs;
	struct uk_vas *vas;
	bool vas_is_active;
	bool vas_is_loaded;
	__uptr sp;
	__uptr tlsp;
	unsigned int threads;
	unsigned int thread_runs;
	bool thread_is_gone;
	/* Child of the caller or of the program */
	pid_t pid;
	pid_t waited;
	int status;
	__u32 child_word;
	pid_t child_tid;
	pid_t tid;
	bool parent_runs;
	bool parent_is_seen;
	/* Break of the caller and of the program */
	__u8 *brk;
	bool brk_is_new;
	/* Signal state before and after the image switch */
	bool child_inherits_altstack;
	bool fork_inherits_altstack;
	bool shared_child_starts_without;
	bool parent_keeps_altstack;
	bool new_image_disables_altstack;
	bool caught_is_default;
	bool ignored_is_ignored;
#if CONFIG_LIBPOSIX_PROCESS_ITIMER
	bool exec_timer_running;
	bool fork_timer_idle;
	bool parent_timer_running;
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */
} exec_test;

/* Written by the loader */
static __u32 *const exec_stack_word =
	(__u32 *)(UK_VAS_PROCESS_END - UKARCH_SP_ALIGN);

static void __noreturn exec_exit(int status)
{
	uk_syscall_r_exit_group(status);
	UK_BUG(); /* noreturn */
}

static void __noreturn exec_program_finish(long arg __unused)
{
	struct posix_process *process = uk_pprocess_current();
	struct posix_thread *thread, *next;

	exec_test.programs++;
	exec_test.vas = process->vas;
	exec_test.vas_is_active = uk_thread_current()->vas == process->vas &&
				  uk_vas_get_active() == process->vas;
	exec_test.vas_is_loaded =
		process->vas == exec_test.load_vas[exec_test.loads - 1];
	uk_pprocess_foreach_pthread(process, thread, next)
		exec_test.threads++;
	if (exec_test.program_fn)
		exec_test.program_fn();
	exec_exit(EXEC_EXIT_STATUS);
}

static void __noreturn exec_program(void)
{
	__u32 local;

	exec_test.sp = (__uptr)&local;
	exec_test.tlsp = uk_lcpu_tlsp_get();
	vas_process_enter_kernel(exec_program_finish);
}

/* The test programs are in the kernel image and need a way to it */
static void exec_write_code(__vaddr_t code)
{
	const __u64 target = (__uptr)exec_program;

#if CONFIG_ARCH_X86_64
	/* push $0; movabs $target, %rax; jmp *%rax */
	memcpy((void *)code, "\x6a\x00\x48\xb8", 4);
	memcpy((void *)(code + 4), &target, sizeof(target));
	memcpy((void *)(code + 12), "\xff\xe0", 2);
#elif CONFIG_ARCH_ARM_64
	/* ldr x16, .+8; br x16 */
	*(__u32 *)code = 0x58000050;
	*(__u32 *)(code + 4) = 0xd61f0200;
	*(__u64 *)(code + 8) = target;
	__asm__ __volatile__("dc cvau, %0\n"
			     "dsb ish\n"
			     "ic ivau, %0\n"
			     "dsb ish\n"
			     "isb" : : "r"(code) : "memory");
#endif /* CONFIG_ARCH_ARM_64 */
}

static bool exec_args_match(struct uk_binfmt_loader_args *args)
{
	return !strcmp(args->pathname, EXEC_PATH) && args->argc == 2 &&
	       args->envc == 1 && !strcmp(args->argv[0], "exec-test") &&
	       !strcmp(args->argv[1], "argument") && !args->argv[2] &&
	       !strcmp(args->envp[0], "NAME=value") && !args->envp[1] &&
	       !strcmp(args->progname, "exec-test");
}

static int exec_loader_load(struct uk_binfmt_loader_args *args)
{
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t code = UK_PAGING_VADDR_ANY;
	int rc;

	if (strcmp(args->pathname, EXEC_PATH))
		return UK_BINFMT_NOT_HANDLED;
	if (exec_test.loads == EXEC_MAX_LOADS)
		return -ENOSPC;

	/* The test checks later that nobody else keeps the address space */
	exec_test.load_vas[exec_test.loads++] = uk_vas_get(vas);
	exec_test.args_match = exec_args_match(args);
	if (exec_test.load_rc)
		return exec_test.load_rc;

	rc = uk_vma_map(vas, &code, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	if (rc)
		return rc;
	exec_write_code(code);
	rc = uk_vma_set_attr(vas, code, UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_READ |
			     UK_PAGING_PAGE_ATTR_PROT_EXEC, 0);
	if (rc)
		return rc;

	/* Leave a trace at the start of the stack */
	uk_store_n(exec_stack_word, 1);
	ukarch_ctx_init(&args->ctx, args->ctx.sp - UKARCH_SP_ALIGN, 0, code);
	return UK_BINFMT_HANDLED;
}

static int exec_loader_unload(struct uk_binfmt_loader_args *args __unused)
{
	if (uk_vas_get_active() == exec_test.load_vas[exec_test.loads - 1])
		exec_test.unloads++;
	return UK_BINFMT_HANDLED;
}

static struct uk_binfmt_loader exec_loader = {
	.name = "exec-test",
	.type = UK_BINFMT_LOADER_TYPE_EXEC,
	.ops = {
		.load = exec_loader_load,
		.unload = exec_loader_unload,
	},
};

static int exec_event(void *data __unused)
{
	return exec_test.event_rc ? exec_test.event_rc : UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_EXECVE_HANDLER(exec_event);

/* Like a system call, keep the context of the caller on the kernel stack */
struct exec_env_buf {
	__u8 buf[ALIGN_UP(UKARCH_EXECENV_SIZE, UKARCH_EXECENV_END_ALIGN)]
		__align(UKARCH_EXECENV_END_ALIGN);
};

static struct ukarch_execenv *exec_env(struct exec_env_buf *buf)
{
	return (struct ukarch_execenv *)(buf->buf + sizeof(buf->buf) -
					 UKARCH_EXECENV_SIZE);
}

/* Returns only if the program was not started */
static int exec_call(const char *path, char *const *argv, char *const *envp)
{
	struct exec_env_buf buf;
	struct ukarch_execenv *env = exec_env(&buf);

	vas_process_env_init(env, NULL, 0,
			     (__uptr)&exec_mem->tls[sizeof(exec_mem->tls) / 2]);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg0, (__uptr)path);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg1, (__uptr)argv);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg2, (__uptr)envp);
	return uk_syscall_r_e_execve((long)env);
}

/* Start a process or a thread that continues with the given stack pointer */
static int exec_clone(__u64 flags, void (*pc)(void), __uptr sp)
{
	struct clone_args args = {
		.flags = flags,
		.child_tid = (__uptr)&exec_mem->tid,
		.exit_signal = flags & CLONE_THREAD ? 0 : SIGCHLD,
	};
	struct exec_env_buf buf;

	vas_process_env_init(exec_env(&buf), pc, sp, 0);
	return uk_clone(&args, sizeof(args), exec_env(&buf));
}

static int exec_call_program(void)
{
	return exec_call(exec_mem->path, exec_mem->argv, exec_mem->envp);
}

static int exec_vas_create(struct uk_vas **out)
{
	__vaddr_t vaddr = (__vaddr_t)exec_mem;
	int rc;

	rc = uk_vas_create_process(uk_vas_get_kernel()->a, out);
	if (rc)
		return rc;
	rc = uk_vma_map(*out, &vaddr, EXEC_MEM_LEN,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	if (rc)
		uk_vas_put(*out);
	return rc;
}

static void exec_mem_init(void)
{
	memcpy(exec_mem->path, EXEC_PATH, sizeof(EXEC_PATH));
	memcpy(exec_mem->arg, "argument", sizeof("argument"));
	memcpy(exec_mem->env, "NAME=value", sizeof("NAME=value"));
	exec_mem->argv[0] = &exec_mem->path[1];
	exec_mem->argv[1] = exec_mem->arg;
	exec_mem->argv[2] = NULL;
	exec_mem->envp[0] = exec_mem->env;
	exec_mem->envp[1] = NULL;
	uk_store_n(&exec_mem->word, 1);
}

static void (*exec_caller_fn)(void);

static void __noreturn exec_caller(void)
{
	exec_mem_init();
	exec_caller_fn();
	exec_exit(0);
}

/* Drop the reference of the test, return whether it was the last one */
static bool exec_vas_put(struct uk_vas *vas)
{
	bool last;

	/* An exited thread is released later than its parent is woken up */
	for (int i = 0; i < 100 && uk_refcount_read(&vas->refs) != 1; i++)
		uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	last = uk_refcount_read(&vas->refs) == 1;
	uk_vas_put(vas);
	return last;
}

/* Run the function in a new process and return its exit status. Fail if an
 * address space is still in use after that.
 */
static int exec_process_run(void (*fn)(void), void (*program_fn)(void))
{
	bool unused = true;
	int status = 0;
	pid_t pid, rc;

	memset(&exec_test, 0, sizeof(exec_test));
	exec_test.program_fn = program_fn;
	exec_caller_fn = fn;
	rc = exec_vas_create(&exec_test.caller_vas);
	if (rc)
		return rc;
	pid = vas_process_start(exec_test.caller_vas, exec_caller);
	rc = pid;
	if (pid > 0)
		rc = uk_syscall_r_wait4(pid, (long)&status, 0, 0);
	unused &= exec_vas_put(exec_test.caller_vas);
	for (unsigned int i = 0; i < exec_test.loads; i++)
		unused &= exec_vas_put(exec_test.load_vas[i]);
	if (pid < 0)
		return pid;
	if (rc != pid)
		return -ECHILD;
	if (!unused)
		return -EBUSY;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -EINTR;
}

static void exec_program_start(void)
{
	exec_test.rc[0] = exec_call_program();
}

UK_TESTCASE(posix_execve, program_gets_its_own_memory)
{
	int rc;

	rc = exec_process_run(exec_program_start, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.programs, 1);

	/* The program was loaded into a new address space */
	UK_TEST_EXPECT_NOT_NULL(exec_test.vas);
	UK_TEST_EXPECT(exec_test.vas != exec_test.caller_vas);
	UK_TEST_EXPECT(exec_test.vas_is_loaded);
	UK_TEST_EXPECT(exec_test.vas_is_active);
	UK_TEST_EXPECT(exec_test.args_match);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.loads, 1);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.unloads, 0);

	/* It starts at the top of a private stack and without TLS */
	UK_TEST_EXPECT(exec_test.sp < UK_VAS_PROCESS_END &&
		       exec_test.sp > UK_VAS_PROCESS_END - STACK_SIZE);
	UK_TEST_EXPECT_ZERO(exec_test.tlsp);
}

/* Every one of these calls has to leave the caller as it was */
static void exec_program_fail(void)
{
#if CONFIG_LIBSYSCALL_SHIM
	unsigned long depth = uk_syscall_nested_depth;
#endif /* CONFIG_LIBSYSCALL_SHIM */
	char *const *argv = exec_mem->argv;
	char *const *envp = exec_mem->envp;
	int *rc = exec_test.rc;

	exec_test.load_rc = -EIO;
	*rc++ = exec_call_program();
	exec_test.load_rc = 0;
	exec_test.event_rc = -EPERM;
	*rc++ = exec_call_program();
#if CONFIG_LIBSYSCALL_SHIM
	exec_test.depth_is_kept = uk_syscall_nested_depth == depth;
#endif /* CONFIG_LIBSYSCALL_SHIM */
	exec_test.event_rc = 0;
	*rc++ = exec_call("/exec-unknown", argv, envp);

	/* More arguments than there is space for */
	memset(exec_mem->big, 'a', EXEC_BIG_LEN - 1);
	exec_mem->argv[1] = exec_mem->big;
	*rc++ = exec_call_program();
	exec_mem->argv[1] = exec_mem->arg;

	exec_test.word = uk_load_n(&exec_mem->word);
	exec_test.vas_is_kept =
		uk_pprocess_current()->vas == exec_test.caller_vas &&
		uk_thread_current()->vas == exec_test.caller_vas &&
		uk_vas_get_active() == exec_test.caller_vas;
	exec_test.rc[4] = exec_call_program();
}

UK_TESTCASE(posix_execve, failure_returns_to_the_caller)
{
	int rc;

	rc = exec_process_run(exec_program_fail, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.rc[0], -EIO);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.rc[1], -EPERM);
#if CONFIG_LIBSYSCALL_SHIM
	UK_TEST_EXPECT(exec_test.depth_is_kept);
#endif /* CONFIG_LIBSYSCALL_SHIM */
	UK_TEST_EXPECT_SNUM_EQ(exec_test.rc[2], -ENOEXEC);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.rc[3], -E2BIG);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.word, 1);
	UK_TEST_EXPECT(exec_test.vas_is_kept);

	/* What was loaded in vain is unloaded, the last call succeeds */
	UK_TEST_EXPECT_SNUM_EQ(exec_test.loads, 3);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.unloads, 1);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.programs, 1);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.rc[4], 0);
}

static void exec_wait(void)
{
	if (exec_test.pid > 0)
		exec_test.waited = uk_syscall_r_wait4(exec_test.pid,
						      (long)&exec_test.status,
						      0, 0);
}

static void __noreturn exec_vfork_child_finish(long arg __unused)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	stack_t *altstack = &uk_pthread_current()->signal->altstack;

	exec_test.child_inherits_altstack =
		altstack->ss_sp == exec_mem->big &&
		altstack->ss_size == sizeof(exec_mem->big) &&
		!altstack->ss_flags;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	exec_test.rc[0] = exec_call_program();
	exec_exit(EXEC_CHILD_STATUS);
}

static void __noreturn exec_vfork_child(void)
{
	uk_store_n(&exec_mem->word, 2);
	exec_test.child_tid = uk_load_n(&exec_mem->tid);
	vas_process_enter_kernel(exec_vfork_child_finish);
}

static void exec_program_vfork(void)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	stack_t *altstack = &uk_pthread_current()->signal->altstack;

	*altstack = (stack_t){
		.ss_sp = exec_mem->big,
		.ss_size = sizeof(exec_mem->big),
	};
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	exec_test.pid = exec_clone(EXEC_FORK_FLAGS | CLONE_VM | CLONE_VFORK |
				   CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID,
				   exec_vfork_child,
				   (__uptr)&exec_mem->stack[EXEC_STACK_SIZE]);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	exec_test.parent_keeps_altstack = altstack->ss_sp == exec_mem->big &&
					 !altstack->ss_flags;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	uk_store_n(&exec_test.parent_runs, true);
	exec_test.word = uk_load_n(&exec_mem->word);
	exec_test.tid = uk_load_n(&exec_mem->tid);
	exec_test.vas_is_kept =
		uk_pprocess_current()->vas == exec_test.caller_vas &&
		uk_vas_get_active() == exec_test.caller_vas;
	exec_wait();
}

/* The parent goes on when the program starts, not when it exits */
static void exec_check_parent(void)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	const stack_t *altstack = &uk_pthread_current()->signal->altstack;

	exec_test.new_image_disables_altstack =
		altstack->ss_flags == SS_DISABLE && !altstack->ss_sp &&
		!altstack->ss_size;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	for (int i = 0; i < 100 && !uk_load_n(&exec_test.parent_runs); i++)
		uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	exec_test.parent_is_seen = uk_load_n(&exec_test.parent_runs);
}

UK_TESTCASE(posix_execve, vfork_child_leaves_memory_of_parent)
{
	int rc;

	rc = exec_process_run(exec_program_vfork, exec_check_parent);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(exec_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.waited, exec_test.pid);
	UK_TEST_EXPECT(WIFEXITED(exec_test.status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(exec_test.status),
			       EXEC_EXIT_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.programs, 1);
	UK_TEST_EXPECT(exec_test.vas != exec_test.caller_vas);
	UK_TEST_EXPECT(exec_test.parent_is_seen);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	UK_TEST_EXPECT(exec_test.child_inherits_altstack);
	UK_TEST_EXPECT(exec_test.parent_keeps_altstack);
	UK_TEST_EXPECT(exec_test.new_image_disables_altstack);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	/* The child shared the memory of its parent until then */
	UK_TEST_EXPECT_SNUM_EQ(exec_test.word, 2);
	UK_TEST_EXPECT(exec_test.vas_is_kept);
#if CONFIG_LIBPOSIX_FUTEX
	UK_TEST_EXPECT_SNUM_EQ(exec_test.child_tid, exec_test.pid);
	UK_TEST_EXPECT_ZERO(exec_test.tid);
#endif /* CONFIG_LIBPOSIX_FUTEX */
}

static void __noreturn exec_fork_child_finish(long arg __unused)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	const stack_t *altstack = &uk_pthread_current()->signal->altstack;

	exec_test.fork_inherits_altstack =
		altstack->ss_sp == (void *)(UK_VAS_PROCESS_END - STACK_SIZE) &&
		altstack->ss_size == STACK_SIZE / 2 && !altstack->ss_flags;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	exec_exit(EXEC_CHILD_STATUS);
}

static void __noreturn exec_fork_child(void)
{
	exec_test.child_word = uk_load_n(exec_stack_word);
	uk_store_n(exec_stack_word, 2);
	vas_process_enter_kernel(exec_fork_child_finish);
}

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
static void __noreturn exec_shared_child_finish(long arg __unused)
{
	exec_test.shared_child_starts_without =
		uk_pthread_current()->signal->altstack.ss_flags == SS_DISABLE;
	exec_exit(EXEC_CHILD_STATUS);
}

static void __noreturn exec_shared_child(void)
{
	vas_process_enter_kernel(exec_shared_child_finish);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

static void exec_program_fork(void)
{
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	pid_t pid;

	uk_pthread_current()->signal->altstack = (stack_t){
		.ss_sp = (void *)(UK_VAS_PROCESS_END - STACK_SIZE),
		.ss_size = STACK_SIZE / 2,
	};
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
	exec_test.pid = exec_clone(EXEC_FORK_FLAGS, exec_fork_child,
				   (__uptr)exec_stack_word);
	exec_wait();
	exec_test.word = uk_load_n(exec_stack_word);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	/* A process that runs in parallel in the same memory */
	pid = exec_clone(EXEC_FORK_FLAGS | CLONE_VM, exec_shared_child,
			 (__uptr)exec_stack_word);
	if (pid > 0)
		uk_syscall_r_wait4(pid, 0, 0, 0);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
}

UK_TESTCASE(posix_execve, program_can_fork)
{
	int rc;

	rc = exec_process_run(exec_program_start, exec_program_fork);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT(exec_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.waited, exec_test.pid);
	UK_TEST_EXPECT(WIFEXITED(exec_test.status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(exec_test.status),
			       EXEC_CHILD_STATUS);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.child_word, 1);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.word, 1);
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	UK_TEST_EXPECT(exec_test.fork_inherits_altstack);
	UK_TEST_EXPECT(exec_test.shared_child_starts_without);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
}

static void __noreturn exec_thread_finish(long arg __unused)
{
	while (true) {
		uk_inc(&exec_test.thread_runs);
		/* On another CPU, the thread ends after a system call */
		uk_syscall_r_getpid();
		uk_sched_yield();
	}
}

static void __noreturn exec_thread(void)
{
	vas_process_enter_kernel(exec_thread_finish);
}

static void exec_program_threads(void)
{
	const __u64 flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
			    CLONE_THREAD | CLONE_SYSVSEM;

	exec_test.pid = exec_clone(flags, exec_thread,
				   (__uptr)&exec_mem->stack[EXEC_STACK_SIZE]);
	while (exec_test.pid > 0 && !uk_load_n(&exec_test.thread_runs))
		uk_sched_yield();
	exec_test.rc[0] = exec_call_program();
}

static void exec_check_threads(void)
{
	unsigned int runs = uk_load_n(&exec_test.thread_runs);

	for (int i = 0; i < 8; i++)
		uk_sched_yield();
	exec_test.thread_is_gone = uk_load_n(&exec_test.thread_runs) == runs;
}

UK_TESTCASE(posix_execve, other_threads_end)
{
	int rc;

	rc = exec_process_run(exec_program_threads, exec_check_threads);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT(exec_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.threads, 1);
	UK_TEST_EXPECT(exec_test.thread_is_gone);
}

#if CONFIG_LIBPOSIX_PROCESS_BRK
static __u8 *exec_brk(__u8 *addr)
{
	return (__u8 *)uk_syscall_r_brk((long)addr);
}

static void exec_program_grow_brk(void)
{
	exec_test.brk = exec_brk(exec_brk(NULL) + 16);
	uk_store_n(exec_test.brk - 1, 1);
	exec_test.rc[0] = exec_call_program();
}

static void exec_check_brk(void)
{
	__u8 *brk = exec_brk(NULL);

	/* Larger than before, without the data of the caller */
	if (exec_brk(brk + 32) == brk + 32) {
		exec_test.brk_is_new = !uk_load_n(brk + 15);
		uk_store_n(brk + 31, 1);
	}
}

UK_TESTCASE(posix_execve, program_gets_new_break)
{
	int rc;

	rc = exec_process_run(exec_program_grow_brk, exec_check_brk);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT_NOT_NULL(exec_test.brk);
	UK_TEST_EXPECT(exec_test.brk_is_new);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
static void *exec_sigaction(int signum, void *handler)
{
	struct kern_sigaction act = { .ks_handler = handler };
	struct kern_sigaction old = { .ks_handler = SIG_ERR };

	uk_syscall_r_rt_sigaction(signum, handler ? (long)&act : 0,
				  (long)&old, sizeof(uk_sigset_t));
	return old.ks_handler;
}

static void exec_signal_handler(int signum __unused)
{
}

static void exec_program_signals(void)
{
	exec_sigaction(SIGUSR1, exec_signal_handler);
	exec_sigaction(SIGUSR2, SIG_IGN);
	exec_test.rc[0] = exec_call_program();
}

static void exec_check_signals(void)
{
	exec_test.caught_is_default = exec_sigaction(SIGUSR1, NULL) == SIG_DFL;
	exec_test.ignored_is_ignored = exec_sigaction(SIGUSR2, NULL) == SIG_IGN;
}

UK_TESTCASE(posix_execve, program_keeps_ignored_signals_only)
{
	int rc;

	rc = exec_process_run(exec_program_signals, exec_check_signals);
	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT(exec_test.caught_is_default);
	UK_TEST_EXPECT(exec_test.ignored_is_ignored);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#if CONFIG_LIBPOSIX_PROCESS_ITIMER
static void exec_program_set_timer(void)
{
	const struct itimerval timer = {
		.it_value.tv_sec = 30,
		.it_interval.tv_sec = 9,
	};

	exec_test.rc[1] = uk_syscall_r_setitimer(ITIMER_REAL, (long)&timer, 0);
	exec_test.rc[0] = exec_call_program();
}

static bool exec_timer_running(void)
{
	struct itimerval timer = { 0 };

	return !uk_syscall_r_getitimer(ITIMER_REAL, (long)&timer) &&
	       timer.it_value.tv_sec > 0 && timer.it_interval.tv_sec == 9;
}

static void __noreturn exec_fork_timer_finish(long arg __unused)
{
	struct itimerval timer = { 0 };

	exec_test.rc[2] = uk_syscall_r_getitimer(ITIMER_REAL, (long)&timer);
	exec_test.fork_timer_idle = !timer.it_value.tv_sec &&
				    !timer.it_value.tv_usec &&
				    !timer.it_interval.tv_sec &&
				    !timer.it_interval.tv_usec;
	timer.it_value.tv_sec = 10;
	exec_test.rc[3] = uk_syscall_r_setitimer(ITIMER_REAL, (long)&timer, 0);
	exec_exit(EXEC_CHILD_STATUS);
}

static void __noreturn exec_fork_timer_child(void)
{
	vas_process_enter_kernel(exec_fork_timer_finish);
}

static void exec_check_process_timers(void)
{
	exec_test.exec_timer_running = exec_timer_running();
	exec_test.pid = exec_clone(EXEC_FORK_FLAGS, exec_fork_timer_child,
				   (__uptr)exec_stack_word);
	exec_wait();
	exec_test.parent_timer_running = exec_timer_running();
}

UK_TESTCASE(posix_execve, timer_survives_exec_and_is_not_inherited_by_fork)
{
	int rc;

	rc = exec_process_run(exec_program_set_timer,
			      exec_check_process_timers);

	UK_TEST_EXPECT_SNUM_EQ(rc, EXEC_EXIT_STATUS);
	UK_TEST_EXPECT_ZERO(exec_test.rc[1]);
	UK_TEST_EXPECT(exec_test.exec_timer_running);
	UK_TEST_EXPECT(exec_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(exec_test.waited, exec_test.pid);
	UK_TEST_EXPECT(WIFEXITED(exec_test.status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(exec_test.status),
			       EXEC_CHILD_STATUS);
	UK_TEST_EXPECT_ZERO(exec_test.rc[2]);
	UK_TEST_EXPECT(exec_test.fork_timer_idle);
	UK_TEST_EXPECT_ZERO(exec_test.rc[3]);
	UK_TEST_EXPECT(exec_test.parent_timer_running);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_ITIMER */

static int exec_testsuite_init(struct uk_testsuite *suite __unused)
{
	return uk_binfmt_register(&exec_loader);
}

uk_testsuite_register(posix_execve, exec_testsuite_init);
