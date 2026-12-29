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

#define UK_SYSCALL_EXIT_RESTART_MASK					\
	(UK_SYSCALL_EXIT_CTX_RESTART | UK_SYSCALL_EXIT_CTX_RESTART_ALWAYS)

struct uk_syscall_binary_exit {
	struct uk_syscall_exit_ctx ctx;
	__uptr pc;
	__uptr restart_value;
};

/* Installed only while running the binary syscall body. */
static __thread struct uk_syscall_exit_ctx *binary_exit_ctx;

int uk_syscall_mark_regs_restored(struct ukarch_execenv *execenv)
{
	struct uk_syscall_exit_ctx *ctx = binary_exit_ctx;

	if (!ctx || ctx->execenv != execenv || ctx->nested_depth != 1)
		return -EINVAL;
	ctx->flags |= UK_SYSCALL_EXIT_CTX_REGS_RESTORED |
		      UK_SYSCALL_EXIT_CTX_FULL_RETURN;
	return 0;
}

int uk_syscall_request_restart(bool always)
{
	struct uk_syscall_exit_ctx *ctx = binary_exit_ctx;

	if (ctx && ctx->nested_depth == uk_syscall_nested_depth)
		ctx->flags |= always ? UK_SYSCALL_EXIT_CTX_RESTART_ALWAYS :
				       UK_SYSCALL_EXIT_CTX_RESTART;

	return -EINTR;
}

void uk_syscall_exit_resolve_restart(struct uk_syscall_exit_ctx *exit_ctx,
				     bool restart)
{
	struct uk_syscall_binary_exit *binary_exit;
	struct ukarch_execenv *execenv;
	__u32 flags;
	__uptr pc;

	if (!exit_ctx)
		return;
	flags = exit_ctx->flags & UK_SYSCALL_EXIT_RESTART_MASK;
	if (!flags)
		return;

	/* Only the first caught handler decides. */
	exit_ctx->flags &= ~UK_SYSCALL_EXIT_RESTART_MASK;
	if (!restart && !(flags & UK_SYSCALL_EXIT_CTX_RESTART_ALWAYS))
		return;

	binary_exit = __containerof(exit_ctx, struct uk_syscall_binary_exit,
				    ctx);
	execenv = exit_ctx->execenv;
	pc = binary_exit->pc - __syscall_insn_len;
	_UK_EXECENV_REGS_SET(execenv, __syscall_rret0,
			     binary_exit->restart_value);
	_UK_EXECENV_REGS_SET(execenv, __syscall_rip, pc);
#if defined __X86_64__
	/* The saved user PC is also exposed through ucontext. */
	uk_lcpu_regs_set(execenv->regs, RIP, pc);
#endif /* __X86_64__ */
}

void ukplat_syscall_handler(struct uk_syscall_ctx *usc)
{
	struct uk_syscall_enter_ctx enter_ctx;
	struct uk_syscall_binary_exit binary_exit;
	struct uk_syscall_exit_ctx *outer_exit;
	struct ukarch_auxspcb *auxspcb;
	struct ukarch_execenv *execenv;
	long ret;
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

	uk_syscall_exit_ctx_init(&binary_exit.ctx, execenv,
				 uk_syscall_nested_depth,
				 UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL);
	binary_exit.pc = _UK_EXECENV_REGS_GET(execenv, __syscall_rip);
	binary_exit.restart_value =
		_UK_EXECENV_REGS_GET(execenv, __syscall_rrestart);
	/* A successful execve() does not return to the end of this function.
	 * Without an outer system call, the pointer is stale then.
	 */
	outer_exit = uk_syscall_nested_depth > 1 ? binary_exit_ctx : NULL;
	binary_exit_ctx = &binary_exit.ctx;
	ret = uk_syscall6_do_e(execenv);
	binary_exit_ctx = outer_exit;
	if (ret != -EINTR)
		binary_exit.ctx.flags &= ~UK_SYSCALL_EXIT_RESTART_MASK;
	if (!(binary_exit.ctx.flags & UK_SYSCALL_EXIT_CTX_REGS_RESTORED))
		_UK_EXECENV_REGS_SET(execenv, __syscall_rret0, ret);

	uk_syscall_exittab_run(&binary_exit.ctx);
	/* A signal taken by another thread did not execute a handler here. */
	uk_syscall_exit_resolve_restart(&binary_exit.ctx, true);
	uk_syscall_nested_depth--;

#if CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS
	t->tlsp = uk_lcpu_sysctx_get(execenv->sysctx, TLSP);
#endif /* CONFIG_LIBSYSCALL_SHIM_HANDLER_ULTLS */
	if (binary_exit.ctx.flags & UK_SYSCALL_EXIT_CTX_FULL_RETURN)
		ukarch_execenv_load((long)execenv);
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
