/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>

#include <uk/lcpu.h>
#include <uk/process.h>
#include <uk/sched.h>

#include "../process.h"
#include "vas_process.h"

#if CONFIG_ARCH_X86_64
#include <uk/arch/x86_64.h>
#endif /* CONFIG_ARCH_X86_64 */

pid_t vas_process_start(struct uk_vas *vas, uk_thread_fn0_t fn)
{
	struct clone_args args = {
		.flags = CLONE_VM | CLONE_VFORK,
		.exit_signal = SIGCHLD,
	};
	struct uk_thread *parent = uk_thread_current();
	struct posix_process_clone_event_data event;
	struct uk_sched *sched = uk_sched_current();
	struct posix_process *process;
	struct uk_thread *thread;
	pid_t pid;
	int rc;

	thread = uk_thread_create_container(sched->a, sched->a_stack, 0,
					    sched->a_auxstack, 0,
					    sched->a_uktls, false, "vas-process",
					    NULL, NULL);
	if (!thread)
		return -ENOMEM;
	process = pprocess_create(sched->a, thread, parent);
	if (PTRISERR(process)) {
		rc = PTR2ERR(process);
		goto release;
	}
	process->exit_signal = SIGCHLD;
	pprocess_set_vas(process, vas);
	pid = process->pid;
	event = (struct posix_process_clone_event_data) {
		.cl_args = &args,
		.cl_args_len = sizeof(args),
		.child = thread,
		.parent = parent,
		.ppid = ukthread2pid(parent),
		.pid = pid,
		.tid = ukthread2tid(thread),
	};
	rc = pprocess_raise_clone_event(&event);
	if (rc < 0)
		goto abort;
	uk_thread_container_init_fn0(thread, fn);
	rc = pprocess_bind_thread_vas(thread);
	if (!rc)
		rc = uk_sched_thread_add(sched, thread);
	if (rc)
		goto abort;
	return pid;

abort:
	uk_thread_uktls_var(thread, pthread_self)->clone_aborted = true;
release:
	uk_thread_release(thread);
	return rc;
}

void vas_process_env_init(struct ukarch_execenv *env, void (*pc)(void),
			  __uptr sp, __uptr tlsp)
{
	memset(env, 0, sizeof(*env));
	uk_lcpu_ectx_sanitize((struct uk_lcpu_ectx *)env->ectx);
	uk_lcpu_ectx_store((struct uk_lcpu_ectx *)env->ectx);
	uk_lcpu_sysctx_store((struct uk_lcpu_sysctx *)env->sysctx);
	uk_lcpu_sysctx_set(env->sysctx, TLSP, tlsp);
	uk_lcpu_regs_set(env->regs, PC, (__uptr)pc);
#if CONFIG_ARCH_X86_64
	/* A function expects the return address on an aligned stack */
	sp -= sizeof(__uptr);
	uk_lcpu_regs_set(env->regs, RFLAGS, UK_ARCH_X86_64_RFLAGS_IF);
	uk_lcpu_regs_set(env->regs, CS,
			 UK_ARCH_X86_64_GDT_DESC_OFFSET(UK_ARCH_X86_64_GDT_DESC_CODE));
	uk_lcpu_regs_set(env->regs, SS,
			 UK_ARCH_X86_64_GDT_DESC_OFFSET(UK_ARCH_X86_64_GDT_DESC_DATA));
#elif CONFIG_ARCH_ARM_64
	uk_lcpu_regs_set(env->regs, SPSR_EL1, 0x5); /* EL1 with SP_EL1 */
#endif /* CONFIG_ARCH_ARM_64 */
	uk_lcpu_regs_set(env->regs, SP, sp);
}

void __noreturn vas_process_enter_kernel(ukarch_ctx_entry1 fn)
{
	struct uk_thread *self = uk_thread_current();
	struct ukarch_ctx ctx;

	uk_lcpu_tlsp_set(self->uktlsp);
	ukarch_ctx_init_entry1(&ctx,
			       ukarch_auxspcb_get_curr_fp(
					ukarch_auxsp_get_cb(self->auxsp)),
			       1, fn, 0);
	ukarch_ctx_jump(&ctx);
}

__sz vas_process_stack_limit(void)
{
	struct rlimit limit;

	if (uk_sys_getrlimit(RLIMIT_STACK, &limit) ||
	    limit.rlim_cur != limit.rlim_max)
		return 0;
	return limit.rlim_cur;
}
