/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/arch/ctx.h>
#include <uk/lcpu.h>
#include <uk/nofault.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>

#if CONFIG_ARCH_X86_64
#include <uk/arch/x86_64.h>
#endif /* CONFIG_ARCH_X86_64 */

#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif /* CONFIG_LIBUKPAGING */

#include "signal.h"

#define SIGNAL_FRAME_TAG	0x554b53494746524dULL

struct signal_frame {
	__u64 tag;
	ucontext_t context;
	siginfo_t info;
	__u8 ectx[];
};

static __sz signal_ectx_size(void)
{
#if CONFIG_ARCH_X86_64
	__u32 a, b, c, d;

	uk_arch_x86_64_cpuid(1, 0, &a, &b, &c, &d);
	if (c & UK_ARCH_X86_64_CPUID1_ECX_OSXSAVE) {
		uk_arch_x86_64_cpuid(0xd, 0, &a, &b, &c, &d);
		UK_ASSERT(b <= UK_LCPU_ECTX_SIZE);
		return b;
	}
	return d & UK_ARCH_X86_64_CPUID1_EDX_FXSR ? 512 : 108;
#else /* !CONFIG_ARCH_X86_64 */
	return UK_LCPU_ECTX_SIZE;
#endif /* !CONFIG_ARCH_X86_64 */
}

static bool signal_context_address_valid(__uptr addr)
{
	if (!addr)
		return false;
#if CONFIG_LIBUKPAGING
	return uk_paging_vaddr_isvalid(addr);
#else /* !CONFIG_LIBUKPAGING */
	return true;
#endif /* !CONFIG_LIBUKPAGING */
}

int pprocess_signal_setup_frame(struct uk_signal_tdesc *td,
				struct ukarch_execenv *execenv,
				const struct kern_sigaction *action,
				const siginfo_t *info, uk_sigset_t mask)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct signal_frame *frame;
	__sz ectx_size = signal_ectx_size();
	__sz frame_size = sizeof(*frame) + ectx_size;
	__uptr sp = uk_lcpu_regs_get(execenv->regs, SP);
	const stack_t *stack = &td->altstack;
	__uptr base = (__uptr)stack->ss_sp;
	__uptr handler_sp, frame_addr, siginfo = 0, ucontext = 0;
	bool switching, on_altstack;
	int rc = -EFAULT;

	switching = pprocess_signal_switch_altstack(stack, sp,
						    action->ks_flags);
	on_altstack = switching ||
		      pprocess_signal_altstack_flags(stack, sp) == SS_ONSTACK;
	if (switching) {
		if (base + stack->ss_size < base)
			return -EFAULT;
		sp = ukarch_gen_sp(stack->ss_sp, stack->ss_size);
	}
#if CONFIG_ARCH_X86_64
	/* Preserve the SysV ABI red zone of the interrupted stack. */
	if (!switching) {
		if (sp < 128)
			return -EFAULT;
		sp -= 128;
	}
#endif /* CONFIG_ARCH_X86_64 */

	if (sp < frame_size + UKARCH_SP_ALIGN)
		return -EFAULT;
	frame_addr = ALIGN_DOWN(sp - frame_size, UKARCH_SP_ALIGN);
#if CONFIG_ARCH_X86_64
	handler_sp = frame_addr - sizeof(__uptr);
#else /* !CONFIG_ARCH_X86_64 */
	handler_sp = frame_addr;
#endif /* !CONFIG_ARCH_X86_64 */
	if (on_altstack && handler_sp < base)
		return -EFAULT;
	if (!signal_context_address_valid(handler_sp))
		return -EFAULT;

	frame = uk_zalloc(a, frame_size);
	if (!frame)
		return -ENOMEM;
	frame->tag = SIGNAL_FRAME_TAG;
	frame->context.uc_stack = *stack;
	memcpy(&frame->context.uc_sigmask, &mask, sizeof(mask));
	pprocess_signal_arch_set_ucontext(execenv, &frame->context);
	frame->info = *info;
	memcpy(frame->ectx, execenv->ectx, ectx_size);

	if (uk_nofault_memcpy((char *)frame_addr, (const char *)frame,
			      frame_size, 0) != frame_size)
		goto out;
#if CONFIG_ARCH_X86_64
	if (!uk_nofault_try_write((__uptr)pprocess_signal_restorer,
				  (__uptr *)handler_sp))
		goto out;
#elif CONFIG_ARCH_ARM_64
	uk_lcpu_regs_set(execenv->regs, LR, (__uptr)pprocess_signal_restorer);
#endif

	if (action->ks_flags & SA_SIGINFO) {
		siginfo = frame_addr + __offsetof(struct signal_frame, info);
		ucontext = frame_addr +
			   __offsetof(struct signal_frame, context);
	}
#if CONFIG_ARCH_X86_64
	uk_lcpu_regs_set(execenv->regs, RDI, info->si_signo);
	uk_lcpu_regs_set(execenv->regs, RSI, siginfo);
	uk_lcpu_regs_set(execenv->regs, RDX, ucontext);
	uk_lcpu_regs_set(execenv->regs, RFLAGS,
			 uk_lcpu_regs_get(execenv->regs, RFLAGS) &
			 ~UK_ARCH_X86_64_RFLAGS_DF);
#elif CONFIG_ARCH_ARM_64
	uk_lcpu_regs_set(execenv->regs, X0, info->si_signo);
	uk_lcpu_regs_set(execenv->regs, X1, siginfo);
	uk_lcpu_regs_set(execenv->regs, X2, ucontext);
#endif
	uk_lcpu_regs_set(execenv->regs, PC, (__uptr)action->ks_handler);
	uk_lcpu_regs_set(execenv->regs, SP, handler_sp);

	if (stack->ss_flags & SS_AUTODISARM)
		pprocess_signal_altstack_reset(td);
	rc = 0;
out:
	uk_free(a, frame);
	return rc;
}

int pprocess_signal_restore_frame(struct uk_signal_tdesc *td,
				  struct ukarch_execenv *execenv, __uptr addr)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct signal_frame *frame;
	__sz ectx_size = signal_ectx_size();
	__sz frame_size = sizeof(*frame) + ectx_size;
	__u8 saved_regs[UK_LCPU_REGS_SIZE] __align(8);
	unsigned int mode;
	__uptr sp, pc;
	uk_sigset_t mask;
	int rc = -EFAULT;

	if (!signal_context_address_valid(addr) ||
	    addr + frame_size < addr ||
	    !IS_ALIGNED(addr, UKARCH_SP_ALIGN))
		return -EFAULT;

	frame = uk_malloc(a, frame_size);
	if (!frame)
		return -ENOMEM;
	if (uk_nofault_memcpy((char *)frame, (const char *)addr,
			      frame_size, 0) != frame_size ||
	    frame->tag != SIGNAL_FRAME_TAG)
		goto out;

	mode = (unsigned int)frame->context.uc_stack.ss_flags & ~SS_AUTODISARM;
	if (mode && mode != SS_DISABLE)
		goto out;
	if (!pprocess_signal_arch_valid_ectx(frame->ectx))
		goto out;
	memcpy(saved_regs, execenv->regs, sizeof(saved_regs));
	pprocess_signal_arch_get_ucontext(&frame->context, execenv);
	sp = uk_lcpu_regs_get(execenv->regs, SP);
	pc = uk_lcpu_regs_get(execenv->regs, PC);
	if (!signal_context_address_valid(sp) ||
	    !signal_context_address_valid(pc))
		goto restore_regs;
#if CONFIG_ARCH_ARM_64
	if (!IS_ALIGNED(sp, UKARCH_SP_ALIGN) ||
	    !IS_ALIGNED(pc, sizeof(__u32)))
		goto restore_regs;
#endif /* CONFIG_ARCH_ARM_64 */

	memcpy(&mask, &frame->context.uc_sigmask, sizeof(mask));
	uk_sigdelset(&mask, SIGKILL);
	uk_sigdelset(&mask, SIGSTOP);
	uk_sigcopyset(&td->mask, &mask);
	td->altstack = frame->context.uc_stack;
	memcpy(execenv->ectx, frame->ectx, ectx_size);
	rc = 0;
	goto out;
restore_regs:
	memcpy(execenv->regs, saved_regs, sizeof(saved_regs));
out:
	uk_free(a, frame);
	return rc;
}

#if CONFIG_LIBSYSCALL_SHIM_HANDLER
UK_LLSYSCALL_R_E_DEFINE(int, rt_sigreturn)
{
	struct posix_thread *thread = uk_pthread_current();
	__uptr sp = uk_lcpu_regs_get(execenv->regs, SP);
	int rc;

	rc = uk_syscall_mark_regs_restored(execenv);
	if (unlikely(rc))
		return rc;
	rc = pprocess_signal_restore_frame(thread->signal, execenv, sp);
	if (unlikely(rc)) {
		pprocess_exit(thread->process, POSIX_PROCESS_KILLED, SIGSEGV);
		uk_sched_thread_exit();
	}
	return 0;
}
#else /* !CONFIG_LIBSYSCALL_SHIM_HANDLER */
long pprocess_signal_native_restore(struct ukarch_execenv *execenv);
UK_SYSCALL_EXECENV_PROLOGUE_DEFINE(pprocess_signal_restore_native,
				   pprocess_signal_native_restore, 2,
				   long, frame)

long pprocess_signal_native_restore(struct ukarch_execenv *execenv)
{
	struct posix_thread *thread = uk_pthread_current();
	struct uk_syscall_exit_ctx exit_ctx;
	__uptr addr = _UK_EXECENV_REGS_GET(execenv, __syscall_rarg0);
	int rc;

	rc = pprocess_signal_restore_frame(thread->signal, execenv, addr);
	if (unlikely(rc)) {
		pprocess_exit(thread->process, POSIX_PROCESS_KILLED, SIGSEGV);
		uk_sched_thread_exit();
	}
	uk_syscall_exit_ctx_init(&exit_ctx, execenv, 1, 0);
	uk_syscall_exittab_run(&exit_ctx);
	ukarch_execenv_load((long)execenv);
	UK_BUG();
}
#endif /* !CONFIG_LIBSYSCALL_SHIM_HANDLER */
