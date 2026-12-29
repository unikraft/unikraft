/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <signal.h>

#include <uk/essentials.h>
#include <uk/syscall.h>

#define SIGNAL_PSTATE_NZCV	(0xfUL << 28)

void pprocess_signal_arch_set_ucontext(struct ukarch_execenv *execenv,
				       ucontext_t *ucontext)
{
	UK_ASSERT(execenv);
	UK_ASSERT(ucontext);

	ucontext->uc_mcontext.regs[0] = uk_lcpu_regs_get(execenv->regs, X0);
	ucontext->uc_mcontext.regs[1] = uk_lcpu_regs_get(execenv->regs, X1);
	ucontext->uc_mcontext.regs[2] = uk_lcpu_regs_get(execenv->regs, X2);
	ucontext->uc_mcontext.regs[3] = uk_lcpu_regs_get(execenv->regs, X3);
	ucontext->uc_mcontext.regs[4] = uk_lcpu_regs_get(execenv->regs, X4);
	ucontext->uc_mcontext.regs[5] = uk_lcpu_regs_get(execenv->regs, X5);
	ucontext->uc_mcontext.regs[6] = uk_lcpu_regs_get(execenv->regs, X6);
	ucontext->uc_mcontext.regs[7] = uk_lcpu_regs_get(execenv->regs, X7);
	ucontext->uc_mcontext.regs[8] = uk_lcpu_regs_get(execenv->regs, X8);
	ucontext->uc_mcontext.regs[9] = uk_lcpu_regs_get(execenv->regs, X9);
	ucontext->uc_mcontext.regs[10] = uk_lcpu_regs_get(execenv->regs, X10);
	ucontext->uc_mcontext.regs[11] = uk_lcpu_regs_get(execenv->regs, X11);
	ucontext->uc_mcontext.regs[12] = uk_lcpu_regs_get(execenv->regs, X12);
	ucontext->uc_mcontext.regs[13] = uk_lcpu_regs_get(execenv->regs, X13);
	ucontext->uc_mcontext.regs[14] = uk_lcpu_regs_get(execenv->regs, X14);
	ucontext->uc_mcontext.regs[15] = uk_lcpu_regs_get(execenv->regs, X15);
	ucontext->uc_mcontext.regs[16] = uk_lcpu_regs_get(execenv->regs, X16);
	ucontext->uc_mcontext.regs[17] = uk_lcpu_regs_get(execenv->regs, X17);
	ucontext->uc_mcontext.regs[18] = uk_lcpu_regs_get(execenv->regs, X18);
	ucontext->uc_mcontext.regs[19] = uk_lcpu_regs_get(execenv->regs, X19);
	ucontext->uc_mcontext.regs[20] = uk_lcpu_regs_get(execenv->regs, X20);
	ucontext->uc_mcontext.regs[21] = uk_lcpu_regs_get(execenv->regs, X21);
	ucontext->uc_mcontext.regs[22] = uk_lcpu_regs_get(execenv->regs, X22);
	ucontext->uc_mcontext.regs[23] = uk_lcpu_regs_get(execenv->regs, X23);
	ucontext->uc_mcontext.regs[24] = uk_lcpu_regs_get(execenv->regs, X24);
	ucontext->uc_mcontext.regs[25] = uk_lcpu_regs_get(execenv->regs, X25);
	ucontext->uc_mcontext.regs[26] = uk_lcpu_regs_get(execenv->regs, X26);
	ucontext->uc_mcontext.regs[27] = uk_lcpu_regs_get(execenv->regs, X27);
	ucontext->uc_mcontext.regs[28] = uk_lcpu_regs_get(execenv->regs, X28);
	ucontext->uc_mcontext.regs[29] = uk_lcpu_regs_get(execenv->regs, X29);
	ucontext->uc_mcontext.regs[30] = uk_lcpu_regs_get(execenv->regs, LR);
	ucontext->uc_mcontext.sp = uk_lcpu_regs_get(execenv->regs, SP);
	ucontext->uc_mcontext.pc = uk_lcpu_regs_get(execenv->regs, ELR_EL1);
	ucontext->uc_mcontext.pstate =
		uk_lcpu_regs_get(execenv->regs, SPSR_EL1) & SIGNAL_PSTATE_NZCV;

	/* TODO Populate the rest of the context */
}

void pprocess_signal_arch_get_ucontext(ucontext_t *ucontext,
				       struct ukarch_execenv *execenv)
{
	__u64 pstate;

	UK_ASSERT(ucontext);
	UK_ASSERT(execenv);

	uk_lcpu_regs_set(execenv->regs, X0, ucontext->uc_mcontext.regs[0]);
	uk_lcpu_regs_set(execenv->regs, X1, ucontext->uc_mcontext.regs[1]);
	uk_lcpu_regs_set(execenv->regs, X2, ucontext->uc_mcontext.regs[2]);
	uk_lcpu_regs_set(execenv->regs, X3, ucontext->uc_mcontext.regs[3]);
	uk_lcpu_regs_set(execenv->regs, X4, ucontext->uc_mcontext.regs[4]);
	uk_lcpu_regs_set(execenv->regs, X5, ucontext->uc_mcontext.regs[5]);
	uk_lcpu_regs_set(execenv->regs, X6, ucontext->uc_mcontext.regs[6]);
	uk_lcpu_regs_set(execenv->regs, X7, ucontext->uc_mcontext.regs[7]);
	uk_lcpu_regs_set(execenv->regs, X8, ucontext->uc_mcontext.regs[8]);
	uk_lcpu_regs_set(execenv->regs, X9, ucontext->uc_mcontext.regs[9]);
	uk_lcpu_regs_set(execenv->regs, X10, ucontext->uc_mcontext.regs[10]);
	uk_lcpu_regs_set(execenv->regs, X11, ucontext->uc_mcontext.regs[11]);
	uk_lcpu_regs_set(execenv->regs, X12, ucontext->uc_mcontext.regs[12]);
	uk_lcpu_regs_set(execenv->regs, X13, ucontext->uc_mcontext.regs[13]);
	uk_lcpu_regs_set(execenv->regs, X14, ucontext->uc_mcontext.regs[14]);
	uk_lcpu_regs_set(execenv->regs, X15, ucontext->uc_mcontext.regs[15]);
	uk_lcpu_regs_set(execenv->regs, X16, ucontext->uc_mcontext.regs[16]);
	uk_lcpu_regs_set(execenv->regs, X17, ucontext->uc_mcontext.regs[17]);
	uk_lcpu_regs_set(execenv->regs, X18, ucontext->uc_mcontext.regs[18]);
	uk_lcpu_regs_set(execenv->regs, X19, ucontext->uc_mcontext.regs[19]);
	uk_lcpu_regs_set(execenv->regs, X20, ucontext->uc_mcontext.regs[20]);
	uk_lcpu_regs_set(execenv->regs, X21, ucontext->uc_mcontext.regs[21]);
	uk_lcpu_regs_set(execenv->regs, X22, ucontext->uc_mcontext.regs[22]);
	uk_lcpu_regs_set(execenv->regs, X23, ucontext->uc_mcontext.regs[23]);
	uk_lcpu_regs_set(execenv->regs, X24, ucontext->uc_mcontext.regs[24]);
	uk_lcpu_regs_set(execenv->regs, X25, ucontext->uc_mcontext.regs[25]);
	uk_lcpu_regs_set(execenv->regs, X26, ucontext->uc_mcontext.regs[26]);
	uk_lcpu_regs_set(execenv->regs, X27, ucontext->uc_mcontext.regs[27]);
	uk_lcpu_regs_set(execenv->regs, X28, ucontext->uc_mcontext.regs[28]);
	uk_lcpu_regs_set(execenv->regs, X29, ucontext->uc_mcontext.regs[29]);
	uk_lcpu_regs_set(execenv->regs, LR, ucontext->uc_mcontext.regs[30]);
	uk_lcpu_regs_set(execenv->regs, SP, ucontext->uc_mcontext.sp);
	uk_lcpu_regs_set(execenv->regs, ELR_EL1, ucontext->uc_mcontext.pc);

	/* Preserve exception level and interrupt masks from the kernel. */
	pstate = uk_lcpu_regs_get(execenv->regs, SPSR_EL1);
	pstate &= ~SIGNAL_PSTATE_NZCV;
	pstate |= ucontext->uc_mcontext.pstate & SIGNAL_PSTATE_NZCV;
	uk_lcpu_regs_set(execenv->regs, SPSR_EL1, pstate);

	/* TODO Populate the rest of the context */
}

bool pprocess_signal_arch_valid_ectx(const __u8 *saved __unused)
{
	/* AArch64 has a fixed FP/SIMD layout with no format header. */
	return true;
}
