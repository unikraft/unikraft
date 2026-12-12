/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/arch/ctx.h>
#include <uk/arch/tls.h>
#include <uk/essentials.h>
#include <uk/event.h>
#include <uk/plat/common/sections.h>
#include <uk/plat/config.h>
#include <uk/lcpu.h>

#include "signal.h"

void sys_error_handler(struct ukarch_execenv *ee __unused, long arg);

static int has_posix_process(void *arg __unused)
{
	return pthread_self && pthread_self->process;
}

/* Jumps away from exception context to the actual handler.
 *
 * Notice: isr-safe calls here only
 */
static
int sys_error_handler_except(int signum,
			     struct uk_lcpu_except_err_ctx *trap_ctx)
{
	__uptr auxsp, handler_sp, pc, sp;
	struct sys_error_desc *handler_desc;
	struct ukarch_auxspcb *auxspcb;
	struct uk_lcpu_regs *regs;
	struct uk_thread *thread;
	struct ukarch_ctx ctx;
	__u64 cpu;

	UK_ASSERT(trap_ctx);

	regs = uk_lcpu_except_err_ctx_get_regs(trap_ctx);
	pc = uk_lcpu_regs_get(regs, PC);
	sp = uk_lcpu_regs_get(regs, SP);
	cpu = uk_lcpu_get_current_idx_in_except();
	auxsp = uk_pcpuvar_lval(cpu, UK_LCPU_AUXSP_SYM);

	/* Kernel code and system calls can run in a POSIX thread's context.
	 * Leave their exceptions to the crash handler with the original
	 * register frame.
	 */
	if (!auxsp || SP_IN_AUXSP(sp, auxsp) ||
	    (pc >= __TEXT && pc < __ETEXT))
		return UK_EVENT_NOT_HANDLED;

	thread = uk_pcpuvar_lval(cpu, __uk_sched_thread_current);
	if (!thread || thread->auxsp != auxsp ||
	    !(thread->flags & UK_THREADF_UKTLS))
		return UK_EVENT_NOT_HANDLED;

	/* Read pthread_self with kernel TLS, then restore the interrupted
	 * TLS before saving the application context.
	 */
	if (!ukarch_tlsp_exec(thread->uktlsp, has_posix_process, NULL))
		return UK_EVENT_NOT_HANDLED;

	/* The signal trampoline runs on the auxiliary stack. */
	auxspcb = ukarch_auxsp_get_cb(auxsp);
	handler_sp = ukarch_auxspcb_get_curr_fp(auxspcb);
	handler_sp = ALIGN_DOWN(handler_sp - sizeof(*handler_desc),
				UKARCH_EXECENV_END_ALIGN);

	handler_desc = (struct sys_error_desc *)handler_sp;
	handler_desc->signum = signum;
	handler_desc->auxsp = auxsp;
	handler_desc->vaddr = uk_lcpu_except_err_ctx_get_fault_addr(trap_ctx);

	/* Jump away from the exception context */
	ukarch_ctx_init_ehtrampo(&ctx, regs, handler_sp, sys_error_handler,
				 (long)handler_desc);
	ukarch_ctx_jump(&ctx);
	UK_BUG(); /* noreturn */

	return 0;
}

static int pprocess_signal_pf_handler(void *arg)
{
	return sys_error_handler_except(SIGSEGV, arg);
}

static int pprocess_signal_invop_handler(void *arg)
{
	return sys_error_handler_except(SIGILL, arg);
}

static int pprocess_signal_dbg_handler(void *arg)
{
	return sys_error_handler_except(SIGTRAP, arg);
}

static int pprocess_signal_bus_handler(void *arg)
{
	return sys_error_handler_except(SIGBUS, arg);
}

static int pprocess_signal_math_handler(void *arg)
{
	return sys_error_handler_except(SIGFPE, arg);
}

/* Execute system fault handlers last, as:
 * 1. We want to give other kernel components the chance to handle the error
 *    first (page faults, fpu emulation, gdb stub).
 * 2. We cannot return from the isr-safe context if we can't handle the signal.
 */
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_PAGE_FAULT,
		      pprocess_signal_pf_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_INVALID_OP,
		      pprocess_signal_invop_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_DEBUG,
		      pprocess_signal_dbg_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_BUS_ERROR,
		      pprocess_signal_bus_handler, UK_PRIO_LATEST);
UK_EVENT_HANDLER_PRIO(UK_LCPU_EXCEPT_EVENT_ERR_MATH,
		      pprocess_signal_math_handler, UK_PRIO_LATEST);
