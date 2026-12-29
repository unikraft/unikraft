/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <signal.h>
#include <string.h>

#include <uk/arch/ctx.h>
#include <uk/arch/x86_64.h>
#include <uk/lcpu.h>
#include <uk/syscall.h>

#define SIGNAL_RFLAGS_MASK	(UK_ARCH_X86_64_RFLAGS_CF | \
				 UK_ARCH_X86_64_RFLAGS_PF | \
				 UK_ARCH_X86_64_RFLAGS_AF | \
				 UK_ARCH_X86_64_RFLAGS_ZF | \
				 UK_ARCH_X86_64_RFLAGS_SF | \
				 UK_ARCH_X86_64_RFLAGS_DF | \
				 UK_ARCH_X86_64_RFLAGS_OF)

void pprocess_signal_arch_set_ucontext(struct ukarch_execenv *execenv,
				       ucontext_t *ucontext)
{
	UK_ASSERT(execenv);
	UK_ASSERT(ucontext);

	ucontext->uc_mcontext.gregs[REG_R8] = uk_lcpu_regs_get(execenv->regs,
							       R8);
	ucontext->uc_mcontext.gregs[REG_R9] = uk_lcpu_regs_get(execenv->regs,
							       R9);
	ucontext->uc_mcontext.gregs[REG_R10] = uk_lcpu_regs_get(execenv->regs,
								R10);
	ucontext->uc_mcontext.gregs[REG_R11] = uk_lcpu_regs_get(execenv->regs,
								R11);
	ucontext->uc_mcontext.gregs[REG_R12] = uk_lcpu_regs_get(execenv->regs,
								R12);
	ucontext->uc_mcontext.gregs[REG_R13] = uk_lcpu_regs_get(execenv->regs,
								R13);
	ucontext->uc_mcontext.gregs[REG_R14] = uk_lcpu_regs_get(execenv->regs,
								R14);
	ucontext->uc_mcontext.gregs[REG_R15] = uk_lcpu_regs_get(execenv->regs,
								R15);
	ucontext->uc_mcontext.gregs[REG_RDI] = uk_lcpu_regs_get(execenv->regs,
								RDI);
	ucontext->uc_mcontext.gregs[REG_RSI] = uk_lcpu_regs_get(execenv->regs,
								RSI);
	ucontext->uc_mcontext.gregs[REG_RBP] = uk_lcpu_regs_get(execenv->regs,
								RBP);
	ucontext->uc_mcontext.gregs[REG_RBX] = uk_lcpu_regs_get(execenv->regs,
								RBX);
	ucontext->uc_mcontext.gregs[REG_RDX] = uk_lcpu_regs_get(execenv->regs,
								RDX);
	ucontext->uc_mcontext.gregs[REG_RAX] = uk_lcpu_regs_get(execenv->regs,
								RAX);
	ucontext->uc_mcontext.gregs[REG_RCX] = uk_lcpu_regs_get(execenv->regs,
								RCX);
	ucontext->uc_mcontext.gregs[REG_RSP] = uk_lcpu_regs_get(execenv->regs,
								RSP);
	ucontext->uc_mcontext.gregs[REG_RIP] = uk_lcpu_regs_get(execenv->regs,
								RIP);

	ucontext->uc_mcontext.gregs[REG_EFL] =
		uk_lcpu_regs_get(execenv->regs, RFLAGS);

	/* TODO Populate the rest of the context */
}

void pprocess_signal_arch_get_ucontext(ucontext_t *ucontext,
				       struct ukarch_execenv *execenv)
{
	__u64 rflags;

	UK_ASSERT(ucontext);
	UK_ASSERT(execenv);

	uk_lcpu_regs_set(execenv->regs, R8,
			 ucontext->uc_mcontext.gregs[REG_R8]);
	uk_lcpu_regs_set(execenv->regs, R9,
			 ucontext->uc_mcontext.gregs[REG_R9]);
	uk_lcpu_regs_set(execenv->regs, R10,
			 ucontext->uc_mcontext.gregs[REG_R10]);
	uk_lcpu_regs_set(execenv->regs, R11,
			 ucontext->uc_mcontext.gregs[REG_R11]);
	uk_lcpu_regs_set(execenv->regs, R12,
			 ucontext->uc_mcontext.gregs[REG_R12]);
	uk_lcpu_regs_set(execenv->regs, R13,
			 ucontext->uc_mcontext.gregs[REG_R13]);
	uk_lcpu_regs_set(execenv->regs, R14,
			 ucontext->uc_mcontext.gregs[REG_R14]);
	uk_lcpu_regs_set(execenv->regs, R15,
			 ucontext->uc_mcontext.gregs[REG_R15]);
	uk_lcpu_regs_set(execenv->regs, RDI,
			 ucontext->uc_mcontext.gregs[REG_RDI]);
	uk_lcpu_regs_set(execenv->regs, RSI,
			 ucontext->uc_mcontext.gregs[REG_RSI]);
	uk_lcpu_regs_set(execenv->regs, RBP,
			 ucontext->uc_mcontext.gregs[REG_RBP]);
	uk_lcpu_regs_set(execenv->regs, RBX,
			 ucontext->uc_mcontext.gregs[REG_RBX]);
	uk_lcpu_regs_set(execenv->regs, RDX,
			 ucontext->uc_mcontext.gregs[REG_RDX]);
	uk_lcpu_regs_set(execenv->regs, RAX,
			 ucontext->uc_mcontext.gregs[REG_RAX]);
	uk_lcpu_regs_set(execenv->regs, RCX,
			 ucontext->uc_mcontext.gregs[REG_RCX]);
	uk_lcpu_regs_set(execenv->regs, RSP,
			 ucontext->uc_mcontext.gregs[REG_RSP]);
	uk_lcpu_regs_set(execenv->regs, RIP,
			 ucontext->uc_mcontext.gregs[REG_RIP]);

	/* Preserve interrupt and other kernel-controlled state. */
	rflags = uk_lcpu_regs_get(execenv->regs, RFLAGS) & ~SIGNAL_RFLAGS_MASK;
	rflags |= ucontext->uc_mcontext.gregs[REG_EFL] & SIGNAL_RFLAGS_MASK;
	uk_lcpu_regs_set(execenv->regs, RFLAGS, rflags);

	/* TODO Populate the rest of the context */
}

/* The frame carries a standard (non-compacted) FXSAVE or XSAVE image. */
bool pprocess_signal_arch_valid_ectx(const __u8 *saved)
{
	__u8 fxsave[512] __align(16);
	const __u8 *header = saved + sizeof(fxsave);
	__u32 a, b, c, d, mxcsr, mxcsr_mask;
	__u64 bv;

	uk_arch_x86_64_cpuid(1, 0, &a, &b, &c, &d);
	if (!(d & UK_ARCH_X86_64_CPUID1_EDX_FXSR))
		return true;

	memcpy(&mxcsr, saved + 24, sizeof(mxcsr));
	/* Get the CPU's writable bits from a fresh, trusted FXSAVE image. */
	__asm__ volatile ("fxsave %0" : "=m"(fxsave));
	memcpy(&mxcsr_mask, fxsave + 28, sizeof(mxcsr_mask));
	if (!mxcsr_mask)
		mxcsr_mask = 0xffbf;
	if (mxcsr & ~mxcsr_mask)
		return false;
	if (!(c & UK_ARCH_X86_64_CPUID1_ECX_OSXSAVE))
		return true;

	__asm__ volatile ("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
	memcpy(&bv, header, sizeof(bv));
	if (bv & ~(((__u64)d << 32) | a))
		return false;

	/* XCOMP_BV and the reserved XSAVE header bytes must be zero. */
	for (__sz i = sizeof(bv); i < 64; i++)
		if (header[i])
			return false;
	return true;
}
