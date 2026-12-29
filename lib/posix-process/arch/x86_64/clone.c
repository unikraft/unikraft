/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>
#include <uk/process.h>
#include <uk/arch/ctx.h>
#include <uk/lcpu.h>

#if CONFIG_HAVE_SMP
#include <uk/plat/common/sections.h>

static void __noreturn clone_start_native_child(long state)
{
	struct ukarch_execenv *execenv = (struct ukarch_execenv *)state;
	__u8 sysctx[UK_LCPU_SYSCTX_SIZE] __align(sizeof(__u64));

	/* The native continuation needs the per-CPU base of this CPU. */
	uk_lcpu_sysctx_store((struct uk_lcpu_sysctx *)sysctx);
	uk_lcpu_sysctx_set(execenv->sysctx, GSBASE,
			   uk_lcpu_sysctx_get(sysctx, GSBASE));
	ukarch_execenv_load(state);
}
#endif /* CONFIG_HAVE_SMP */

void clone_setup_child_ctx(struct ukarch_execenv *pexecenv,
			   struct uk_thread *child, __uptr sp)
{
	struct ukarch_execenv *cexecenv;
	struct ukarch_auxspcb *auxspcb;
	ukarch_ctx_entry1 entry = ukarch_execenv_load;
	__u64 gsbase, fsbase;
#if CONFIG_HAVE_SMP
	__uptr pc;
#endif
	__uptr auxsp_pos;

	UK_ASSERT(pexecenv);
	UK_ASSERT(child);
	UK_ASSERT(sp);

	auxspcb = ukarch_auxsp_get_cb(child->auxsp);
	UK_ASSERT(auxspcb);

	auxsp_pos = ukarch_auxspcb_get_curr_fp(auxspcb);
	UK_ASSERT(auxsp_pos);

	/* Create a child context whose stack pointer is that of the auxiliary
	 * stack, minus the parent's `struct ukarch_execenv` saved on the
	 * auxiliary stack that we will have to first patch now and then pop off
	 */

	/* Make room for child's copy of `struct ukarch_execenv` */
	auxsp_pos = ALIGN_DOWN(auxsp_pos, UKARCH_EXECENV_END_ALIGN);
	auxsp_pos -= UKARCH_EXECENV_SIZE;

	/* Now patch the child's return registers */
	cexecenv = (struct ukarch_execenv *)auxsp_pos;
	*cexecenv = *pexecenv;

	/* Child must see %rax as 0 */
	uk_lcpu_regs_set(cexecenv->regs, RAX, 0x0);

	/* Use new stack pointer */
	uk_lcpu_regs_set(cexecenv->regs, RSP, sp);

	/* Use parent's userland gsbase */
	gsbase = uk_lcpu_sysctx_get(pexecenv->sysctx, GSBASE);
	uk_lcpu_sysctx_set(cexecenv->sysctx, GSBASE, gsbase);

	/* Use parent's fsbase if clone did not have SETTLS */
	if (!child->tlsp)
		fsbase = uk_lcpu_sysctx_get(pexecenv->sysctx, FSBASE);
	else
		fsbase = child->tlsp;

	uk_lcpu_sysctx_set(cexecenv->sysctx, FSBASE, fsbase);

#if CONFIG_HAVE_SMP
	pc = uk_lcpu_regs_get(cexecenv->regs, RIP);
	if (pc >= __TEXT && pc < __ETEXT)
		entry = clone_start_native_child;
#endif

	ukarch_ctx_init_entry1(&child->ctx, auxsp_pos, 1, entry, auxsp_pos);
}
