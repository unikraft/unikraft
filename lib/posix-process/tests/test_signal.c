/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>

#include <uk/arch/ctx.h>
#if CONFIG_ARCH_X86_64
#include <uk/arch/x86_64.h>
#elif CONFIG_ARCH_ARM_64
#include <uk/arch/arm64.h>
#endif
#include <uk/errptr.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "../signal/signal.h"

/* Queue tests use the syscall bodies to inspect signals before delivery. */
#define SIGNAL_SET(signum)	((uk_sigset_t)1 << ((signum) - 1))
#define SIGNAL_PAUSE_NSEC	10000000UL

static void signal_handler(int signum __unused)
{
	UK_BUG();
}

static void signal_set(int signum, void *handler)
{
	struct kern_sigaction ks = { .ks_handler = handler };

	uk_syscall_do_rt_sigaction(signum, (long)&ks, 0, sizeof(ks.ks_mask));
}

static void signal_mask(int how, uk_sigset_t set)
{
	uk_syscall_do_rt_sigprocmask(how, (long)&set, 0, sizeof(set));
}

static long signal_timedwait(uk_sigset_t set, siginfo_t *si, long nsec)
{
	struct timespec ts = { .tv_nsec = nsec };

	return uk_syscall_do_rt_sigtimedwait((long)&set, (long)si, (long)&ts,
					    sizeof(set));
}

/* Take a signal off the queue of a thread or, with NULL, of the process */
static bool signal_take(struct posix_thread *thread, int signum)
{
	struct uk_signal *sig;

	sig = pprocess_signal_dequeue(uk_pprocess_current(), thread, signum);
	if (!sig)
		return false;
	uk_signal_free(sig);
	return true;
}

/* A second thread of this process that waits for a signal */
struct signal_waiter {
	struct posix_thread *pthread;
	uk_sigset_t set; /* rt_sigtimedwait(), or else pause() */
	siginfo_t si;
	struct timespec sleep; /* nanosleep(), gets the remaining time */
	long rc;
	unsigned int done;
};

static void __noreturn signal_waiter_main(void *arg)
{
	struct signal_waiter *w = arg;
	uk_sigset_t mask __maybe_unused = w->pthread->signal->mask;

	if (w->set) {
		w->rc = uk_syscall_do_rt_sigtimedwait((long)&w->set,
						      (long)&w->si, 0,
						      sizeof(w->set));
#if CONFIG_LIBPOSIX_TIME
	} else if (w->sleep.tv_sec || w->sleep.tv_nsec) {
		w->rc = uk_syscall_do_nanosleep((long)&w->sleep,
						(long)&w->sleep);
#endif /* CONFIG_LIBPOSIX_TIME */
	} else {
#ifdef __NR_pause
		w->rc = uk_syscall_do_pause();
#else /* !__NR_pause */
		w->rc = uk_syscall_do_rt_sigsuspend((long)&mask, sizeof(mask));
		pprocess_signal_restore_mask(w->pthread);
#endif /* !__NR_pause */
	}
	/* The thread stays until the test has looked at its signals */
	uk_store_n(&w->done, 1);
	while (uk_load_n(&w->done) == 1)
		uk_sched_yield();
	uk_store_n(&w->done, 3);
	uk_sched_thread_exit();
}

static bool signal_waiter_create(struct signal_waiter *w)
{
	struct clone_args args = {
		.flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
			 CLONE_THREAD,
	};
	struct uk_sched *s = uk_sched_current();
	struct posix_process_clone_event_data event;
	struct uk_thread *thread;

	thread = uk_thread_create_fn1(s->a, signal_waiter_main, w, s->a_stack,
				      0, s->a_auxstack, 0, s->a_uktls, false,
				      "signal-test", NULL, NULL);
	if (!thread)
		return false;
	w->pthread = pprocess_create_pthread(uk_pprocess_current(), thread);
	if (PTRISERR(w->pthread)) {
		uk_thread_uktls_var(thread, pthread_self) = NULL;
		uk_thread_release(thread);
		return false;
	}
	event = (struct posix_process_clone_event_data){
		.cl_args = &args,
		.cl_args_len = sizeof(args),
		.child = thread,
		.parent = uk_thread_current(),
		.ppid = w->pthread->process->pid,
		.pid = w->pthread->process->pid,
		.tid = w->pthread->tid,
	};
	return pprocess_raise_clone_event(&event) >= 0;
}

/* Start the thread and return as soon as it waits */
static bool signal_waiter_start(struct signal_waiter *w, uk_sigset_t mask)
{
	__nsec deadline = ukplat_monotonic_clock() + UKARCH_NSEC_PER_SEC;

	if (!signal_waiter_create(w))
		return false;
	w->pthread->signal->mask = mask;
	uk_sched_thread_add(uk_sched_current(), w->pthread->thread);
	while (uk_load_n(&w->pthread->state) != POSIX_THREAD_BLOCKED_SIGNAL &&
	       !uk_thread_is_interruptible(w->pthread->thread)) {
		if (uk_load_n(&w->done) || ukplat_monotonic_clock() > deadline)
			return false;
		uk_sched_yield();
	}
	return true;
}

static bool signal_waiter_returns(struct signal_waiter *w)
{
	__nsec deadline = ukplat_monotonic_clock() + UKARCH_NSEC_PER_SEC;

	while (!uk_load_n(&w->done)) {
		if (ukplat_monotonic_clock() > deadline)
			return false;
		uk_sched_yield();
	}
	return true;
}

static bool signal_waiter_sleeps(struct signal_waiter *w)
{
	uk_sched_thread_sleep(SIGNAL_PAUSE_NSEC);
	return !uk_load_n(&w->done);
}

static void signal_waiter_finish(struct signal_waiter *w)
{
	uk_store_n(&w->done, 2);
	while (uk_load_n(&w->done) != 3)
		uk_sched_yield();
}

static void __noreturn signal_child(void *argc __unused, void *argv __unused)
{
	/* The mask of the parent tells whether it has arrived here */
	uk_syscall_r_exit_group(uk_pthread_current()->signal->mask ==
				SIGNAL_SET(SIGUSR1));
	UK_BUG(); /* noreturn */
}

UK_TESTCASE(posix_process_signal, clone_inherits_mask)
{
	struct signal_waiter w = { .set = SIGNAL_SET(SIGUSR1) };
	int status = 0;
	pid_t pid;

	signal_mask(SIG_BLOCK, SIGNAL_SET(SIGUSR1));

	/* A child process */
	pid = uk_posix_process_run(signal_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_do_wait4(pid, (long)&status, 0, 0),
			       pid);
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), 1);

	/* A thread */
	UK_TEST_ASSERT(signal_waiter_create(&w));
	UK_TEST_EXPECT(w.pthread->signal->mask == SIGNAL_SET(SIGUSR1));
	uk_sched_thread_add(uk_sched_current(), w.pthread->thread);
	uk_syscall_do_kill(uk_syscall_do_getpid(), SIGUSR1);
	UK_TEST_EXPECT(signal_waiter_returns(&w));
	signal_waiter_finish(&w);

	signal_mask(SIG_UNBLOCK, SIGNAL_SET(SIGUSR1));
}

static long signal_altstack_call(const stack_t *ss, stack_t *old, __uptr sp)
{
	__u8 buf[ALIGN_UP(UKARCH_EXECENV_SIZE, UKARCH_EXECENV_END_ALIGN)]
		__align(UKARCH_EXECENV_END_ALIGN) = { 0 };
	struct ukarch_execenv *env;

	env = (struct ukarch_execenv *)(buf + sizeof(buf) -
					 UKARCH_EXECENV_SIZE);
	uk_lcpu_regs_set(env->regs, SP, sp);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg0, (__uptr)ss);
	_UK_EXECENV_REGS_SET(env, __syscall_rarg1, (__uptr)old);
	return uk_syscall_do_e_sigaltstack((long)env);
}

static void __noreturn signal_altstack_child(void *argc __unused,
					     void *argv __unused)
{
	const stack_t *altstack = &uk_pthread_current()->signal->altstack;

	uk_syscall_r_exit_group(altstack->ss_flags == SS_DISABLE);
	UK_BUG(); /* noreturn */
}

UK_TESTCASE(posix_process_signal, altstack_is_thread_local)
{
	static __u8 alt_mem[16 * 1024];
	const stack_t installed = {
		.ss_sp = alt_mem,
		.ss_size = sizeof(alt_mem),
	};
	const stack_t disabled = { .ss_flags = SS_DISABLE };
	const __uptr nested_sp = (__uptr)(alt_mem + sizeof(alt_mem) / 2);
	struct signal_waiter w = { 0 };
	stack_t previous, actual, autodisarm = installed;
	int status = 0;
	bool created;
	pid_t pid;

	UK_TEST_ASSERT(signal_altstack_call(&installed, &previous, 0) == 0);
	UK_TEST_EXPECT_ZERO(signal_altstack_call(NULL, &actual, nested_sp));
	UK_TEST_EXPECT_SNUM_EQ(actual.ss_flags, SS_ONSTACK);
	UK_TEST_EXPECT(actual.ss_sp == installed.ss_sp);
	UK_TEST_EXPECT_SNUM_EQ(signal_altstack_call(&disabled, NULL, nested_sp),
			       -EPERM);
	UK_TEST_EXPECT(pprocess_signal_switch_altstack(&installed, 0,
						       SA_ONSTACK));
	UK_TEST_EXPECT(!pprocess_signal_switch_altstack(&installed, nested_sp,
							SA_ONSTACK));

	created = signal_waiter_create(&w);
	UK_TEST_EXPECT(created);
	if (created) {
		UK_TEST_EXPECT_SNUM_EQ(w.pthread->signal->altstack.ss_flags,
				       SS_DISABLE);
		uk_thread_release(w.pthread->thread);
	}

	/* A new program */
	pid = uk_posix_process_run(signal_altstack_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_r_wait4(pid, (long)&status, 0, 0),
			       pid);
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(status), 1);

	UK_TEST_EXPECT_ZERO(signal_altstack_call(&disabled, &actual, 0));
	UK_TEST_EXPECT(actual.ss_sp == installed.ss_sp);
	UK_TEST_EXPECT_ZERO(signal_altstack_call(NULL, &actual, 0));
	UK_TEST_EXPECT_SNUM_EQ(actual.ss_flags, SS_DISABLE);

	autodisarm.ss_flags = SS_AUTODISARM;
	UK_TEST_EXPECT_ZERO(signal_altstack_call(&autodisarm, NULL, 0));
	UK_TEST_EXPECT_ZERO(signal_altstack_call(NULL, &actual, nested_sp));
	UK_TEST_EXPECT((unsigned int)actual.ss_flags == SS_AUTODISARM);
	UK_TEST_EXPECT_ZERO(signal_altstack_call(&previous, NULL, 0));
}

UK_TESTCASE(posix_process_signal, user_context_preserves_control_registers)
{
	struct ukarch_execenv interrupted = { 0 };
	struct ukarch_execenv resumed = { 0 };
	ucontext_t context = { 0 };

	uk_lcpu_regs_set(interrupted.regs, SP, 0x1000);
	uk_lcpu_regs_set(interrupted.regs, PC, 0x2000);
#if CONFIG_ARCH_X86_64
	uk_lcpu_regs_set(interrupted.regs, RFLAGS, UK_ARCH_X86_64_RFLAGS_CF);
	uk_lcpu_regs_set(resumed.regs, RFLAGS, UK_ARCH_X86_64_RFLAGS_IF);
#elif CONFIG_ARCH_ARM_64
	uk_lcpu_regs_set(interrupted.regs, LR, 0x3000);
	uk_lcpu_regs_set(interrupted.regs, SPSR_EL1, 1UL << 31);
	uk_lcpu_regs_set(resumed.regs, SPSR_EL1, UK_ARCH_ARM64_SPSR_EL1_I);
#endif
	pprocess_signal_arch_set_ucontext(&interrupted, &context);
	pprocess_signal_arch_get_ucontext(&context, &resumed);
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(resumed.regs, SP), 0x1000);
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(resumed.regs, PC), 0x2000);
#if CONFIG_ARCH_X86_64
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(resumed.regs, RFLAGS),
			       UK_ARCH_X86_64_RFLAGS_IF |
			       UK_ARCH_X86_64_RFLAGS_CF);
#elif CONFIG_ARCH_ARM_64
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(resumed.regs, LR), 0x3000);
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(resumed.regs, SPSR_EL1),
			       UK_ARCH_ARM64_SPSR_EL1_I | (1UL << 31));
#endif
}

/* Send a signal and deliver it: of the native system calls, only those with
 * an execution environment deliver signals.
 */
static long signal_raise(pid_t tid, int signum)
{
	long rc = uk_syscall_do_tkill(tid, signum);

	return rc ? rc : uk_syscall_r_sigaltstack(0, 0);
}

struct signal_frame_probe {
	struct ukarch_ctx caller;
	struct ukarch_ctx program;
	pid_t tid;
	unsigned int calls;
	bool nested;
	bool leave;
	bool clean_depth;
	bool correct_stack;
};

static __thread struct signal_frame_probe *frame_probe;

static void signal_frame_handler(int signum)
{
	struct signal_frame_probe *probe = frame_probe;
	const stack_t *stack = &uk_pthread_current()->signal->altstack;
	unsigned int flags;

	probe->calls++;
	probe->clean_depth &= uk_syscall_nested_depth == 0;
	flags = pprocess_signal_altstack_flags(stack, uk_arch_read_sp());
	probe->correct_stack &= (flags == SS_ONSTACK) == probe->nested;
	if (probe->nested && signum == SIGUSR1) {
		signal_raise(probe->tid, SIGUSR2);
		return;
	}

	if (probe->leave)
		ukarch_ctx_switch(&probe->program, &probe->caller);
}

static void signal_frame_program(void)
{
	struct signal_frame_probe *probe = frame_probe;

	signal_raise(probe->tid, SIGUSR1);
	ukarch_ctx_switch(&probe->program, &probe->caller);
	UK_BUG();
}

/* Return the frame of a handler that has not run yet */
static __uptr signal_frame_addr(struct ukarch_execenv *execenv)
{
	__uptr sp = uk_lcpu_regs_get(execenv->regs, SP);

#if CONFIG_ARCH_X86_64
	/* The return address lies below the frame */
	sp += sizeof(__uptr);
#endif /* CONFIG_ARCH_X86_64 */
	return sp;
}

UK_TESTCASE(posix_process_signal, signal_frame_saves_state)
{
	static __u8 program_stack[32768] __align(UKARCH_SP_ALIGN);
	static __u8 alternate_stack[32768] __align(UKARCH_SP_ALIGN);
	const __uptr program_sp = ukarch_gen_sp(program_stack,
						sizeof(program_stack));
	const __uptr pc = (__uptr)signal_handler;
	const uk_sigset_t mask = SIGNAL_SET(SIGTERM);
	const stack_t stack = {
		.ss_sp = alternate_stack,
		.ss_size = sizeof(alternate_stack),
		.ss_flags = SS_AUTODISARM,
	};
	struct kern_sigaction action = { .ks_handler = signal_handler };
	const siginfo_t info = { .si_signo = SIGUSR1 };
	struct uk_signal_tdesc td = { .altstack = stack };
	struct ukarch_execenv execenv = { 0 };
	__uptr frame;

	/* Without SA_ONSTACK, the frame lies on the interrupted stack */
	uk_lcpu_regs_set(execenv.regs, SP, program_sp);
	uk_lcpu_regs_set(execenv.regs, PC, pc);
	memset(program_stack, 0xa5, sizeof(program_stack));
	UK_TEST_EXPECT_ZERO(pprocess_signal_setup_frame(&td, &execenv, &action,
							&info, mask));
	UK_TEST_EXPECT(uk_lcpu_regs_get(execenv.regs, SP) < program_sp);
#if CONFIG_ARCH_X86_64
	/* The interrupted function owns the red zone */
	UK_TEST_EXPECT_SNUM_EQ(program_stack[sizeof(program_stack) - 1], 0xa5);
	UK_TEST_EXPECT_SNUM_EQ(program_stack[sizeof(program_stack) - 128],
			       0xa5);
#endif /* CONFIG_ARCH_X86_64 */

	/* A handler returns to the state from before the signal */
	action.ks_flags = SA_ONSTACK;
	td.altstack = stack;
	uk_lcpu_regs_set(execenv.regs, SP, program_sp);
	uk_lcpu_regs_set(execenv.regs, PC, pc);
	memset(execenv.ectx, 0, sizeof(execenv.ectx));
	if (sizeof(execenv.ectx) > 32)
		execenv.ectx[32] = 0x5a;
	UK_TEST_EXPECT_ZERO(pprocess_signal_setup_frame(&td, &execenv, &action,
							&info, mask));
	frame = signal_frame_addr(&execenv);
	UK_TEST_EXPECT(RANGE_CONTAIN((__uptr)alternate_stack,
				     sizeof(alternate_stack), frame, 1));
	UK_TEST_EXPECT_SNUM_EQ(td.altstack.ss_flags, SS_DISABLE);
	if (sizeof(execenv.ectx) > 32)
		execenv.ectx[32] = 0;
	UK_TEST_EXPECT_ZERO(pprocess_signal_restore_frame(&td, &execenv,
							  frame));
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(execenv.regs, SP), program_sp);
	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_regs_get(execenv.regs, PC), pc);
	UK_TEST_EXPECT(td.mask == mask);
	UK_TEST_EXPECT_PTR_EQ(td.altstack.ss_sp, stack.ss_sp);
	UK_TEST_EXPECT_SNUM_EQ(td.altstack.ss_flags, stack.ss_flags);
	if (sizeof(execenv.ectx) > 32)
		UK_TEST_EXPECT_SNUM_EQ(execenv.ectx[32], 0x5a);

#if CONFIG_ARCH_X86_64
	/* Loading a reserved bit of MXCSR would fault in the kernel */
	execenv.ectx[27] = 0x80;
	UK_TEST_EXPECT_ZERO(pprocess_signal_setup_frame(&td, &execenv, &action,
							&info, mask));
	frame = signal_frame_addr(&execenv);
	UK_TEST_EXPECT_SNUM_EQ(pprocess_signal_restore_frame(&td, &execenv,
							     frame), -EFAULT);
	execenv.ectx[27] = 0;
	td.altstack = stack;
	uk_lcpu_regs_set(execenv.regs, SP, program_sp);
#endif /* CONFIG_ARCH_X86_64 */

	/* Something else than a frame does not change the state */
	UK_TEST_EXPECT_ZERO(pprocess_signal_setup_frame(&td, &execenv, &action,
							&info, mask));
	frame = signal_frame_addr(&execenv);
	*(__u64 *)frame = 0;
	td.mask = 0;
	UK_TEST_EXPECT_SNUM_EQ(pprocess_signal_restore_frame(&td, &execenv,
							     frame), -EFAULT);
	UK_TEST_EXPECT_SNUM_EQ(signal_frame_addr(&execenv), frame);
	UK_TEST_EXPECT(td.mask == 0);
}

static unsigned int nested_signals;

static void signal_count_handler(int signum __unused)
{
	nested_signals++;
}

UK_TESTCASE(posix_process_signal, nested_call_delays_handler)
{
	struct kern_sigaction action = { .ks_handler = signal_count_handler };
	struct kern_sigaction old;
	pid_t tid = uk_syscall_do_gettid();

	nested_signals = 0;
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&action,
						       (long)&old,
						       sizeof(action.ks_mask)));

	/* A system call that the kernel makes within another one */
	uk_syscall_nested_depth++;
	UK_TEST_EXPECT_ZERO(signal_raise(tid, SIGUSR1));
	uk_syscall_nested_depth--;
	UK_TEST_EXPECT_SNUM_EQ(nested_signals, 0);
	UK_TEST_EXPECT_ZERO(uk_syscall_r_sigaltstack(0, 0));
	UK_TEST_EXPECT_SNUM_EQ(nested_signals, 1);

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&old, 0,
						       sizeof(action.ks_mask)));
}

UK_TESTCASE(posix_process_signal, abandoned_signal_frames)
{
	static __u8 program_stack[32768] __align(UKARCH_SP_ALIGN);
	static __u8 alternate_stack[32768] __align(UKARCH_SP_ALIGN);
	struct uk_signal_tdesc *td = uk_pthread_current()->signal;
	struct ukarch_auxspcb *aux;
	__uptr initial_aux_fp;
	uk_sigset_t initial_mask = td->mask;
	const stack_t initial_stack = td->altstack;
	struct kern_sigaction action = { .ks_handler = signal_frame_handler };
	struct kern_sigaction old1, old2;
	struct signal_frame_probe probe = {
		.tid = uk_syscall_do_gettid(),
		.clean_depth = true,
		.correct_stack = true,
		.leave = true,
	};
	const __uptr program_sp = ukarch_gen_sp(program_stack,
					       sizeof(program_stack));

	aux = ukarch_auxsp_get_cb(uk_thread_current()->auxsp);
	initial_aux_fp = ukarch_auxspcb_get_curr_fp(aux);
	frame_probe = &probe;
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&action,
						       (long)&old1,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&action,
						       (long)&old2,
						       sizeof(action.ks_mask)));

	/* Each switch discards the handler and the interrupted C call. */
	for (unsigned int i = 0; i < 128; i++) {
		td->mask = initial_mask & ~(SIGNAL_SET(SIGUSR1) |
					   SIGNAL_SET(SIGUSR2));
		ukarch_ctx_init_entry0(&probe.program, program_sp, 0,
				       signal_frame_program);
		ukarch_ctx_switch(&probe.caller, &probe.program);
	}
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 128);
	UK_TEST_EXPECT_SNUM_EQ(ukarch_auxspcb_get_curr_fp(aux), initial_aux_fp);

	td->altstack = (stack_t){
		.ss_sp = alternate_stack,
		.ss_size = sizeof(alternate_stack),
	};
	action.ks_flags = SA_ONSTACK;
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1,
						       (long)&action, 0,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2,
						       (long)&action, 0,
						       sizeof(action.ks_mask)));
	probe.nested = true;
	for (unsigned int i = 0; i < 128; i++) {
		td->mask = initial_mask & ~(SIGNAL_SET(SIGUSR1) |
					   SIGNAL_SET(SIGUSR2));
		ukarch_ctx_init_entry0(&probe.program, program_sp, 0,
				       signal_frame_program);
		ukarch_ctx_switch(&probe.caller, &probe.program);
	}
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 384);
	UK_TEST_EXPECT_SNUM_EQ(ukarch_auxspcb_get_curr_fp(aux), initial_aux_fp);

	/* Normal nested return must restore the mask before the caller runs. */
	probe.leave = false;
	td->mask = SIGNAL_SET(SIGTERM);
	UK_TEST_EXPECT_ZERO(signal_raise(probe.tid, SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 386);
	UK_TEST_EXPECT(probe.clean_depth);
	UK_TEST_EXPECT(probe.correct_stack);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_nested_depth, 0);
	UK_TEST_EXPECT(td->mask == SIGNAL_SET(SIGTERM));

	/* The handler returns to the mask from before rt_sigsuspend(). */
	td->mask = SIGNAL_SET(SIGTERM);
	td->saved_mask = SIGNAL_SET(SIGUSR1);
	td->restore_mask = true;
	UK_TEST_EXPECT_ZERO(signal_raise(probe.tid, SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 388);
	UK_TEST_EXPECT(td->mask == SIGNAL_SET(SIGUSR1));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&old1, 0,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&old2, 0,
						       sizeof(action.ks_mask)));
	td->mask = initial_mask;
	td->altstack = initial_stack;
	frame_probe = NULL;
}

static __thread int handler_interrupt_state;

static void signal_capture_interrupt_state(int signum)
{
	if (signum == SIGUSR1)
		handler_interrupt_state =
			uk_thread_is_interrupted(uk_thread_current());
}

UK_TESTCASE(posix_process_signal, handler_mask_clears_interruption)
{
	struct uk_signal_tdesc *td = uk_pthread_current()->signal;
	uk_sigset_t initial_mask = td->mask;
	struct kern_sigaction action = {
		.ks_handler = signal_capture_interrupt_state,
		.ks_mask = SIGNAL_SET(SIGUSR2),
	};
	struct kern_sigaction old1, old2;
	pid_t tid = uk_syscall_do_gettid();

	td->mask &= ~(SIGNAL_SET(SIGUSR1) | SIGNAL_SET(SIGUSR2));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&action,
						       (long)&old1,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&action,
						       (long)&old2,
						       sizeof(action.ks_mask)));
	handler_interrupt_state = -1;
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(tid, SIGUSR1));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(tid, SIGUSR2));

	/* The first handler runs with the other queued signal masked. */
	UK_TEST_EXPECT_ZERO(uk_syscall_r_sigaltstack(0, 0));
	UK_TEST_EXPECT_SNUM_EQ(handler_interrupt_state, 0);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(uk_thread_current()));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&old1, 0,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&old2, 0,
						       sizeof(action.ks_mask)));
	td->mask = initial_mask;
}

static void signal_add_blocked(int signum)
{
	pid_t tid = uk_syscall_do_gettid();

	if (signum != SIGUSR1)
		return;

	/* Only this handler can take the second signal, but it returns first */
	signal_mask(SIG_UNBLOCK, SIGNAL_SET(SIGUSR2));
	uk_syscall_do_tkill(tid, SIGUSR2);
	handler_interrupt_state =
		uk_thread_is_interrupted(uk_thread_current());
}

UK_TESTCASE(posix_process_signal, restored_mask_clears_interruption)
{
	struct uk_signal_tdesc *td = uk_pthread_current()->signal;
	uk_sigset_t initial_mask = td->mask;
	struct kern_sigaction action = { .ks_handler = signal_add_blocked };
	struct kern_sigaction old1, old2;
	pid_t tid = uk_syscall_do_gettid();
	siginfo_t si;

	td->mask &= ~SIGNAL_SET(SIGUSR1);
	td->mask |= SIGNAL_SET(SIGUSR2);
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&action,
						       (long)&old1,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&action,
						       (long)&old2,
						       sizeof(action.ks_mask)));
	handler_interrupt_state = -1;
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(tid, SIGUSR1));
	UK_TEST_EXPECT_ZERO(uk_syscall_r_sigaltstack(0, 0));

	/* The mask from before the handler blocks the second signal again */
	UK_TEST_EXPECT_SNUM_EQ(handler_interrupt_state, 1);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(uk_thread_current()));
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(SIGNAL_SET(SIGUSR2), &si, 0),
			       SIGUSR2);

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&old1, 0,
						       sizeof(action.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR2, (long)&old2, 0,
						       sizeof(action.ks_mask)));
	td->mask = initial_mask;
}

UK_TESTCASE(posix_process_signal, sigaction_mask)
{
	struct kern_sigaction ks = {
		.ks_handler = signal_handler,
		.ks_mask = SIGNAL_SET(SIGKILL) | SIGNAL_SET(SIGSTOP) |
			   SIGNAL_SET(SIGUSR2),
	};
	struct kern_sigaction old = { 0 };

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&ks, 0,
						       sizeof(ks.ks_mask)));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, 0, (long)&old,
						       sizeof(ks.ks_mask)));
	UK_TEST_EXPECT_PTR_EQ(old.ks_handler, signal_handler);
	UK_TEST_EXPECT(old.ks_mask == SIGNAL_SET(SIGUSR2));
	signal_set(SIGUSR1, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, sigaction_resethand)
{
	struct kern_sigaction ks = {
		.ks_handler = signal_handler,
		.ks_flags = SA_RESETHAND,
	};
	struct kern_sigaction act = { 0 };

	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, (long)&ks, 0,
						       sizeof(ks.ks_mask)));

	/* The default is back before the handler runs */
	pprocess_signal_action_take(uk_pprocess_current(), SIGUSR1, &act);
	UK_TEST_EXPECT_PTR_EQ(act.ks_handler, signal_handler);
	UK_TEST_EXPECT_ZERO(uk_syscall_do_rt_sigaction(SIGUSR1, 0, (long)&act,
						       sizeof(ks.ks_mask)));
	UK_TEST_EXPECT_PTR_EQ(act.ks_handler, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, pause_returns_on_child_exit)
{
	struct signal_waiter w = { 0 };
	pid_t pid;

	signal_take(NULL, SIGCHLD);
	signal_set(SIGCHLD, signal_handler);
	UK_TEST_EXPECT(signal_waiter_start(&w, 0));

	pid = uk_posix_process_run(signal_child, 0, NULL);
	UK_TEST_EXPECT(pid > 0);
	UK_TEST_EXPECT(signal_waiter_returns(&w));
	UK_TEST_EXPECT_SNUM_EQ(w.rc, -EINTR);
	UK_TEST_EXPECT(signal_take(w.pthread, SIGCHLD));

	/* Do not leave the thread behind if the test fails */
	uk_syscall_do_tkill(w.pthread->tid, SIGCHLD);
	signal_waiter_finish(&w);
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_do_wait4(pid, 0, 0, 0), pid);
	signal_set(SIGCHLD, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, pause_skips_masked_signal)
{
	struct signal_waiter w = { 0 };
	pid_t self = uk_syscall_do_getpid();

	signal_set(SIGUSR1, signal_handler);
	signal_set(SIGUSR2, signal_handler);
	UK_TEST_EXPECT(signal_waiter_start(&w, SIGNAL_SET(SIGUSR2)));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGUSR2));
	UK_TEST_EXPECT(signal_waiter_sleeps(&w));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(w.pthread->tid, SIGUSR2));
	UK_TEST_EXPECT(signal_waiter_sleeps(&w));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGUSR1));
	UK_TEST_EXPECT(signal_waiter_returns(&w));

	/* The process keeps the signal that nobody waits for */
	UK_TEST_EXPECT(signal_take(NULL, SIGUSR2));
	UK_TEST_EXPECT(signal_take(w.pthread, SIGUSR2));
	UK_TEST_EXPECT(signal_take(w.pthread, SIGUSR1));
	UK_TEST_EXPECT(!signal_take(NULL, SIGUSR1));
	signal_waiter_finish(&w);
	signal_set(SIGUSR1, SIG_DFL);
	signal_set(SIGUSR2, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, pause_wakes_one_thread)
{
	struct signal_waiter w[2] = { 0 };
	pid_t self = uk_syscall_do_getpid();
	unsigned int first;

	signal_set(SIGRTMIN, signal_handler);
	UK_TEST_EXPECT(signal_waiter_start(&w[0], 0));
	UK_TEST_EXPECT(signal_waiter_start(&w[1], 0));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGRTMIN));
	while (!uk_load_n(&w[0].done) && !uk_load_n(&w[1].done))
		uk_sched_yield();
	first = !uk_load_n(&w[0].done);
	UK_TEST_EXPECT(signal_waiter_sleeps(&w[!first]));
	UK_TEST_EXPECT(signal_take(w[first].pthread, SIGRTMIN));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGRTMIN));
	UK_TEST_EXPECT(signal_waiter_returns(&w[!first]));
	UK_TEST_EXPECT(signal_take(w[!first].pthread, SIGRTMIN));
	UK_TEST_EXPECT(!signal_take(NULL, SIGRTMIN));

	signal_waiter_finish(&w[0]);
	signal_waiter_finish(&w[1]);
	signal_set(SIGRTMIN, SIG_DFL);
}

#if CONFIG_LIBPOSIX_TIME
UK_TESTCASE(posix_process_signal, signal_ends_sleep)
{
	pid_t self = uk_syscall_do_getpid();

	signal_set(SIGUSR1, signal_handler);

	/* A signal that is sent to the process or to the thread */
	for (int i = 0; i < 2; i++) {
		struct signal_waiter w = { .sleep.tv_sec = 2 };

		UK_TEST_EXPECT(signal_waiter_start(&w, 0));
		if (i)
			UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(w.pthread->tid,
								SIGUSR1));
		else
			UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGUSR1));
		UK_TEST_EXPECT(signal_waiter_returns(&w));
		UK_TEST_EXPECT_SNUM_EQ(w.rc, -EINTR);
		UK_TEST_EXPECT(w.sleep.tv_sec == 1 && w.sleep.tv_nsec);

		/* The process did not give the signal to another thread */
		UK_TEST_EXPECT(!uk_thread_is_interrupted(uk_thread_current()));
		UK_TEST_EXPECT(!signal_take(NULL, SIGUSR1));
		UK_TEST_EXPECT(signal_take(w.pthread, SIGUSR1));
		signal_waiter_finish(&w);
	}

	signal_set(SIGUSR1, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, signal_keeps_sleep)
{
	struct signal_waiter w = { .sleep.tv_nsec = 20 * SIGNAL_PAUSE_NSEC };
	pid_t self = uk_syscall_do_getpid();
	bool sleeps[2];
	long rc;

	signal_set(SIGUSR1, signal_handler);
	signal_set(SIGUSR2, SIG_IGN);
	UK_TEST_EXPECT(signal_waiter_start(&w, SIGNAL_SET(SIGUSR1)));

	/* Test output can take longer than the sleep, check at the end */

	/* Masked */
	rc = uk_syscall_do_kill(self, SIGUSR1);
	rc |= uk_syscall_do_tkill(w.pthread->tid, SIGUSR1);
	sleeps[0] = signal_waiter_sleeps(&w);

	/* Ignored, by the process or by default */
	rc |= uk_syscall_do_tkill(w.pthread->tid, SIGUSR2);
	rc |= uk_syscall_do_tkill(w.pthread->tid, SIGCHLD);
	sleeps[1] = signal_waiter_sleeps(&w);

	UK_TEST_EXPECT(signal_waiter_returns(&w));
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(sleeps[0]);
	UK_TEST_EXPECT(sleeps[1]);
	UK_TEST_EXPECT_ZERO(w.rc);
	UK_TEST_EXPECT(signal_take(NULL, SIGUSR1));
	UK_TEST_EXPECT(signal_take(w.pthread, SIGUSR1));
	signal_take(w.pthread, SIGCHLD);
	signal_waiter_finish(&w);
	signal_set(SIGUSR1, SIG_DFL);
	signal_set(SIGUSR2, SIG_DFL);
}
#endif /* CONFIG_LIBPOSIX_TIME */

UK_TESTCASE(posix_process_signal, signal_interrupts_until_taken)
{
	struct posix_thread *self = uk_pthread_current();

	signal_set(SIGUSR1, signal_handler);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(self->thread));

	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self->process->pid, SIGUSR1));
	UK_TEST_EXPECT(uk_thread_is_interrupted(self->thread));
	UK_TEST_EXPECT(pprocess_signal_is_pending(self));
	UK_TEST_EXPECT(signal_take(NULL, SIGUSR1));
	UK_TEST_EXPECT(!uk_thread_is_interrupted(self->thread));
	UK_TEST_EXPECT(!pprocess_signal_is_pending(self));

	/* The thread masks the signal in the meantime */
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(self->tid, SIGUSR1));
	signal_mask(SIG_BLOCK, SIGNAL_SET(SIGUSR1));
	UK_TEST_EXPECT(!pprocess_signal_is_pending(self));
	UK_TEST_EXPECT(!uk_thread_is_interrupted(self->thread));
	signal_mask(SIG_UNBLOCK, SIGNAL_SET(SIGUSR1));
	UK_TEST_EXPECT(pprocess_signal_is_pending(self));
	UK_TEST_EXPECT(signal_take(self, SIGUSR1));

	signal_set(SIGUSR1, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, sigsuspend_pending_signal)
{
	struct posix_thread *self = uk_pthread_current();
	uk_sigset_t mask = SIGNAL_SET(SIGUSR2);

	signal_set(SIGUSR1, signal_handler);
	signal_mask(SIG_BLOCK, SIGNAL_SET(SIGUSR1));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(uk_syscall_do_getpid(),
					       SIGUSR1));

	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_do_rt_sigsuspend((long)&mask,
							   sizeof(mask)),
			       -EINTR);
	pprocess_signal_restore_mask(self);
	UK_TEST_EXPECT(self->signal->mask == SIGNAL_SET(SIGUSR1));
	UK_TEST_EXPECT(signal_take(self, SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(uk_syscall_do_rt_sigsuspend(0, sizeof(mask)),
			       -EFAULT);

	signal_mask(SIG_UNBLOCK, SIGNAL_SET(SIGUSR1));
	signal_set(SIGUSR1, SIG_DFL);
}

UK_TESTCASE(posix_process_signal, sigtimedwait_pending_signals)
{
	const uk_sigset_t set = SIGNAL_SET(SIGUSR1) | SIGNAL_SET(SIGUSR2);
	struct posix_process *process = uk_pprocess_current();
	__sz queued = process->signal->queued_count;
	pid_t self = uk_syscall_do_getpid();
	siginfo_t si = { 0 };

	signal_mask(SIG_BLOCK, set | SIGNAL_SET(SIGTERM));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGTERM));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGUSR2));
	UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(uk_syscall_do_gettid(),
						SIGUSR1));

	/* Only signals of the set, sent to the thread or to the process */
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(set, &si, 0), SIGUSR1);
	UK_TEST_EXPECT_SNUM_EQ(si.si_signo, SIGUSR1);
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(set, NULL, 0), SIGUSR2);
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(set, &si, 0), -EAGAIN);
	UK_TEST_EXPECT(signal_take(NULL, SIGTERM));
	UK_TEST_EXPECT_SNUM_EQ(process->signal->queued_count, queued);

	signal_mask(SIG_UNBLOCK, set | SIGNAL_SET(SIGTERM));
}

UK_TESTCASE(posix_process_signal, sigtimedwait_timeout)
{
	struct posix_thread *self = uk_pthread_current();
	__nsec start = ukplat_monotonic_clock();

	signal_mask(SIG_BLOCK, SIGNAL_SET(SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(SIGNAL_SET(SIGUSR1), NULL,
						SIGNAL_PAUSE_NSEC), -EAGAIN);
	UK_TEST_EXPECT(ukplat_monotonic_clock() - start >= SIGNAL_PAUSE_NSEC);
	UK_TEST_EXPECT_SNUM_EQ(self->state, POSIX_THREAD_RUNNING);

	/* The timeout is checked even if there is a signal */
	UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(uk_syscall_do_getpid(),
					       SIGUSR1));
	UK_TEST_EXPECT_SNUM_EQ(signal_timedwait(SIGNAL_SET(SIGUSR1), NULL, -1),
			       -EINVAL);
	UK_TEST_EXPECT(signal_take(NULL, SIGUSR1));
	signal_mask(SIG_UNBLOCK, SIGNAL_SET(SIGUSR1));
}

UK_TESTCASE(posix_process_signal, sigtimedwait_wakes_on_signal)
{
	const uk_sigset_t mask = SIGNAL_SET(SIGUSR1) | SIGNAL_SET(SIGUSR2);
	pid_t self = uk_syscall_do_getpid();

	signal_set(SIGTERM, signal_handler);

	/* A signal of the set, sent to the process or to the thread */
	for (int i = 0; i < 2; i++) {
		struct signal_waiter w = { .set = SIGNAL_SET(SIGUSR1) };

		UK_TEST_EXPECT(signal_waiter_start(&w, mask));
		UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(w.pthread->tid,
							SIGUSR2));
		UK_TEST_EXPECT(signal_waiter_sleeps(&w));
		if (i)
			UK_TEST_EXPECT_ZERO(uk_syscall_do_tkill(w.pthread->tid,
								SIGUSR1));
		else
			UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGUSR1));
		UK_TEST_EXPECT(signal_waiter_returns(&w));
		UK_TEST_EXPECT_SNUM_EQ(w.rc, SIGUSR1);
		UK_TEST_EXPECT_SNUM_EQ(w.si.si_signo, SIGUSR1);
		UK_TEST_EXPECT(!signal_take(w.pthread, SIGUSR1));
		signal_waiter_finish(&w);
	}

	/* Another signal that is delivered to the thread */
	{
		struct signal_waiter w = { .set = SIGNAL_SET(SIGUSR1) };

		UK_TEST_EXPECT(signal_waiter_start(&w, mask));
		UK_TEST_EXPECT_ZERO(uk_syscall_do_kill(self, SIGTERM));
		UK_TEST_EXPECT(signal_waiter_returns(&w));
		UK_TEST_EXPECT_SNUM_EQ(w.rc, -EINTR);
		UK_TEST_EXPECT(signal_take(w.pthread, SIGTERM));
		signal_waiter_finish(&w);
	}

	signal_set(SIGTERM, SIG_DFL);
}

uk_testsuite_register(posix_process_signal, NULL);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
