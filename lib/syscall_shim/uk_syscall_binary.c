/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Binary system call handler (Linux ABI)
 *
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *          Sergiu Moga <sergiu@unikraft.io>
 *
 * Copyright (c) 2020, NEC Laboratories Europe GmbH, NEC Corporation.
 *                     All rights reserved.
 * Copyright (c) 2024, Unikraft GmbH. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include <uk/syscall.h>
#include <uk/plat/syscall.h>
#include <uk/arch/ctx.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/prio.h>
#include <uk/thread.h>
#if CONFIG_LIBSYSCALL_SHIM_STRACE
#include <uk/print.h>
#endif /* CONFIG_LIBSYSCALL_SHIM_STRACE */

/**
 * This is a convenience structure. The earlier architecture specific system
 * call entry call chain ensures that the execenv's of the caller is fully
 * stored, **BUT** it does not touch the current values so the C entry here
 * receiving this structure should ensure that the system registers are those
 * of Unikraft and not of the application.
 * This structure also contains `auxsp` because the previous caller needed
 * to know this value anyway in order to switch stacks so we can get that
 * value from here instead of re-fetching it from a system register. This
 * would have otherwise been costly, e.g. for x86 it could have meant a
 * wrmsr/rdgsbase which is significantly slower than a memory read so avoid
 * doing it again and choose the ugly design of adding this additional `auxsp`
 * field in favor of less CPU cycles wasted on the syscall hotpath.
 */
struct uk_syscall_ctx {
	struct ukarch_execenv execenv;
	__uptr auxsp;
};

void ukplat_syscall_handler(struct uk_syscall_ctx *usc)
{
	struct uk_syscall_enter_ctx enter_ctx;
	struct uk_syscall_exit_ctx exit_ctx;
	struct ukarch_auxspcb *auxspcb;
	struct ukarch_execenv *execenv;
#if CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS
	struct uk_thread *t;
#endif /* CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS */

	UK_ASSERT(usc);

	execenv = &usc->execenv;
	UK_ASSERT(execenv);

	/**
	 * The earlier architecture specific system call entry call chain
	 * ensures that the execenv's of the caller is fully stored, **BUT** it
	 * does not touch the current values so the C entry here receiving this
	 * uk_syscall_ctx structure should ensure that the **ACTIVE** system
	 * registers are those of Unikraft and not of the application.
	 */
	auxspcb = ukarch_auxsp_get_cb(usc->auxsp);
	uk_lcpu_sysctx_load((struct uk_lcpu_sysctx *)auxspcb->uksysctx);

#if CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS
	t = uk_thread_current();
	UK_ASSERT(t);
	t->tlsp = t->uktlsp;
	UK_ASSERT(t->uktlsp == ukarch_auxspcb_get_uktlsp(auxspcb));
#endif /* CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS */

	uk_syscall_nested_depth++;
	uk_syscall_enter_ctx_init(&enter_ctx,
				  execenv, uk_syscall_nested_depth,
				  UK_SYSCALL_ENTER_CTX_BINARY_SYSCALL);
	uk_syscall_entertab_run(&enter_ctx);

	_UK_EXECENV_REGS_SET(execenv, __syscall_rret0,
			     uk_syscall6_do_e(execenv));

	uk_syscall_exit_ctx_init(&exit_ctx,
				 execenv, uk_syscall_nested_depth,
				 UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL);
	uk_syscall_exittab_run(&exit_ctx);
	uk_syscall_nested_depth--;

#if CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS
	t->tlsp = uk_lcpu_sysctx_get(execenv->sysctx, TLSP);
#endif /* CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS */

#if CONFIG_ARCH_X86_64
	/* The way back from a system call (syscall.S) jumps to rcx, which
	 * leaves rcx and the flags as the call left them: an exit handler
	 * that set the whole context has it loaded instead, as by iretq.
	 * arm64 goes back from its exception, which loads them all.
	 */
	if (unlikely(exit_ctx.flags & UK_SYSCALL_EXIT_CTX_LOAD))
		ukarch_execenv_load((long)execenv);
#endif /* CONFIG_ARCH_X86_64 */
}

#if CONFIG_LIBSYSCALL_SHIM_DEBUG_HANDLER
static void binary_syscall_debug_handler(struct uk_syscall_enter_ctx *enter_ctx)
{
	struct ukarch_execenv *execenv;

	UK_ASSERT(enter_ctx);

	if (!(enter_ctx->flags & UK_SYSCALL_ENTER_CTX_BINARY_SYSCALL))
		return;

	execenv = enter_ctx->execenv;

	_uk_printk(UK_PRINT_KLVL_DEBUG,
		   uk_libid_self(), __STR_BASENAME__, __LINE__,
		   "Binary system call request \"%s\" (%lu) at ip:%p (arg0=0x%lx, arg1=0x%lx, ...)\n",
		   uk_syscall_name(_UK_EXECENV_REGS_GET(execenv,
							__syscall_rsyscall)),
		   _UK_EXECENV_REGS_GET(execenv, __syscall_rsyscall),
		   (void *)_UK_EXECENV_REGS_GET(execenv, __syscall_rip),
		   _UK_EXECENV_REGS_GET(execenv, __syscall_rarg0),
		   _UK_EXECENV_REGS_GET(execenv, __syscall_rarg1));
}

uk_syscall_entertab_prio(binary_syscall_debug_handler, UK_PRIO_EARLIEST);
#endif /* CONFIG_LIBSYSCALL_SHIM_DEBUG_HANDLER */

#if CONFIG_LIBSYSCALL_SHIM_STRACE
static void binary_syscall_strace(struct uk_syscall_exit_ctx *exit_ctx)
{
#if CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR
	char prsyscallbuf[512]; /* ANSI color is pretty hungry */
#else /* !CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR */
	char prsyscallbuf[256];
#endif /* !CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR */
	int prsyscalllen __maybe_unused;
	struct ukarch_execenv *execenv;

	UK_ASSERT(exit_ctx);

	if (!(exit_ctx->flags & UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL))
		return;

	execenv = exit_ctx->execenv;

	prsyscalllen = uk_snprsyscall(prsyscallbuf, ARRAY_SIZE(prsyscallbuf),
#if CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR
		     UK_PRSYSCALL_FMTF_ANSICOLOR | UK_PRSYSCALL_FMTF_NEWLINE,
#else /* !CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR */
		     UK_PRSYSCALL_FMTF_NEWLINE,
#endif /* !CONFIG_LIBSYSCALL_SHIM_STRACE_ANSI_COLOR */
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rsyscall),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rret0),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg0),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg1),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg2),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg3),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg4),
		     _UK_EXECENV_REGS_GET(execenv, __syscall_rarg5));
	uk_printk(UK_PRINT_RAW, "%s", prsyscallbuf);
}

uk_syscall_exittab_prio(binary_syscall_strace, UK_PRIO_LATEST);
#endif /* CONFIG_LIBSYSCALL_SHIM_STRACE */
