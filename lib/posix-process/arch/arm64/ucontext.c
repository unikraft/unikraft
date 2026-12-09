/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <signal.h>
#include <string.h>

#include <uk/arch/ctx.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/syscall.h>

#include "../../signal/signal.h"

/* Linux's struct ucontext on arm64, which a C library's ucontext_t
 * matches: the signal mask has 1024 bits of room before the registers.
 * The kernel's own ucontext_t (nolibc's) has a 64-bit sigset_t there, so
 * its uc_mcontext sits 128 bytes too low for a program reading the frame.
 */
struct pprocess_signal_ucontext {
	unsigned long uc_flags;
	void *uc_link;
	stack_t uc_stack;
	uk_sigset_t uc_sigmask;
	__u8 __pad[1024 / 8 - sizeof(uk_sigset_t)];
	mcontext_t uc_mcontext __align(16);
};

UK_CTASSERT(__offsetof(struct pprocess_signal_ucontext, uc_sigmask) == 40);
UK_CTASSERT(__offsetof(struct pprocess_signal_ucontext, uc_mcontext) == 176);
UK_CTASSERT(__offsetof(mcontext_t, sp) == 256);
UK_CTASSERT(__offsetof(mcontext_t, __reserved) == 288);
UK_CTASSERT(sizeof(struct pprocess_signal_ucontext) == 4560);
UK_CTASSERT(sizeof(siginfo_t) == 128);

/* A handler's frame, Linux's struct rt_sigframe, followed by the frame
 * record (x29, x30 of the code interrupted) the handler's x29 points to,
 * as Linux lays them out
 */
struct pprocess_signal_frame {
	siginfo_t info;
	struct pprocess_signal_ucontext uc;
	__u64 fp;
	__u64 lr;
};

/* The condition flags, which a handler may change in the context it
 * returns to; the rest of PSTATE stays as the kernel has it
 */
#define FRAME_PSTATE_NZCV	0xf0000000UL

/* The extended state (struct uk_plat_native_ectx): V0-V31, FPSR, FPCR */
#define FRAME_ECTX_VREGS	0
#define FRAME_ECTX_FPSR		512
#define FRAME_ECTX_FPCR		516

UK_CTASSERT(UK_LCPU_ECTX_SIZE >= FRAME_ECTX_FPCR + 4);

#define REGS_TO_UC(_gregs, _regs)					\
	do {								\
		(_gregs)[0] = uk_lcpu_regs_get(_regs, X0);		\
		(_gregs)[1] = uk_lcpu_regs_get(_regs, X1);		\
		(_gregs)[2] = uk_lcpu_regs_get(_regs, X2);		\
		(_gregs)[3] = uk_lcpu_regs_get(_regs, X3);		\
		(_gregs)[4] = uk_lcpu_regs_get(_regs, X4);		\
		(_gregs)[5] = uk_lcpu_regs_get(_regs, X5);		\
		(_gregs)[6] = uk_lcpu_regs_get(_regs, X6);		\
		(_gregs)[7] = uk_lcpu_regs_get(_regs, X7);		\
		(_gregs)[8] = uk_lcpu_regs_get(_regs, X8);		\
		(_gregs)[9] = uk_lcpu_regs_get(_regs, X9);		\
		(_gregs)[10] = uk_lcpu_regs_get(_regs, X10);		\
		(_gregs)[11] = uk_lcpu_regs_get(_regs, X11);		\
		(_gregs)[12] = uk_lcpu_regs_get(_regs, X12);		\
		(_gregs)[13] = uk_lcpu_regs_get(_regs, X13);		\
		(_gregs)[14] = uk_lcpu_regs_get(_regs, X14);		\
		(_gregs)[15] = uk_lcpu_regs_get(_regs, X15);		\
		(_gregs)[16] = uk_lcpu_regs_get(_regs, X16);		\
		(_gregs)[17] = uk_lcpu_regs_get(_regs, X17);		\
		(_gregs)[18] = uk_lcpu_regs_get(_regs, X18);		\
		(_gregs)[19] = uk_lcpu_regs_get(_regs, X19);		\
		(_gregs)[20] = uk_lcpu_regs_get(_regs, X20);		\
		(_gregs)[21] = uk_lcpu_regs_get(_regs, X21);		\
		(_gregs)[22] = uk_lcpu_regs_get(_regs, X22);		\
		(_gregs)[23] = uk_lcpu_regs_get(_regs, X23);		\
		(_gregs)[24] = uk_lcpu_regs_get(_regs, X24);		\
		(_gregs)[25] = uk_lcpu_regs_get(_regs, X25);		\
		(_gregs)[26] = uk_lcpu_regs_get(_regs, X26);		\
		(_gregs)[27] = uk_lcpu_regs_get(_regs, X27);		\
		(_gregs)[28] = uk_lcpu_regs_get(_regs, X28);		\
		(_gregs)[29] = uk_lcpu_regs_get(_regs, X29);		\
		(_gregs)[30] = uk_lcpu_regs_get(_regs, LR);		\
	} while (0)

#define UC_TO_REGS(_regs, _gregs)					\
	do {								\
		uk_lcpu_regs_set(_regs, X0, (_gregs)[0]);		\
		uk_lcpu_regs_set(_regs, X1, (_gregs)[1]);		\
		uk_lcpu_regs_set(_regs, X2, (_gregs)[2]);		\
		uk_lcpu_regs_set(_regs, X3, (_gregs)[3]);		\
		uk_lcpu_regs_set(_regs, X4, (_gregs)[4]);		\
		uk_lcpu_regs_set(_regs, X5, (_gregs)[5]);		\
		uk_lcpu_regs_set(_regs, X6, (_gregs)[6]);		\
		uk_lcpu_regs_set(_regs, X7, (_gregs)[7]);		\
		uk_lcpu_regs_set(_regs, X8, (_gregs)[8]);		\
		uk_lcpu_regs_set(_regs, X9, (_gregs)[9]);		\
		uk_lcpu_regs_set(_regs, X10, (_gregs)[10]);		\
		uk_lcpu_regs_set(_regs, X11, (_gregs)[11]);		\
		uk_lcpu_regs_set(_regs, X12, (_gregs)[12]);		\
		uk_lcpu_regs_set(_regs, X13, (_gregs)[13]);		\
		uk_lcpu_regs_set(_regs, X14, (_gregs)[14]);		\
		uk_lcpu_regs_set(_regs, X15, (_gregs)[15]);		\
		uk_lcpu_regs_set(_regs, X16, (_gregs)[16]);		\
		uk_lcpu_regs_set(_regs, X17, (_gregs)[17]);		\
		uk_lcpu_regs_set(_regs, X18, (_gregs)[18]);		\
		uk_lcpu_regs_set(_regs, X19, (_gregs)[19]);		\
		uk_lcpu_regs_set(_regs, X20, (_gregs)[20]);		\
		uk_lcpu_regs_set(_regs, X21, (_gregs)[21]);		\
		uk_lcpu_regs_set(_regs, X22, (_gregs)[22]);		\
		uk_lcpu_regs_set(_regs, X23, (_gregs)[23]);		\
		uk_lcpu_regs_set(_regs, X24, (_gregs)[24]);		\
		uk_lcpu_regs_set(_regs, X25, (_gregs)[25]);		\
		uk_lcpu_regs_set(_regs, X26, (_gregs)[26]);		\
		uk_lcpu_regs_set(_regs, X27, (_gregs)[27]);		\
		uk_lcpu_regs_set(_regs, X28, (_gregs)[28]);		\
		uk_lcpu_regs_set(_regs, X29, (_gregs)[29]);		\
		uk_lcpu_regs_set(_regs, LR, (_gregs)[30]);		\
	} while (0)

int pprocess_signal_arch_frame_push(struct ukarch_execenv *execenv,
				    __uptr sp, __uptr lo, const siginfo_t *si,
				    void *handler, void *restorer,
				    const uk_sigset_t *mask,
				    const stack_t *ss)
{
	struct pprocess_signal_frame *frame;
	struct fpsimd_context *fpsimd;
	struct uk_lcpu_regs *regs;

	UK_ASSERT(execenv);
	UK_ASSERT(si);
	UK_ASSERT(mask);
	UK_ASSERT(ss);

	regs = (struct uk_lcpu_regs *)execenv->regs;

	frame = (struct pprocess_signal_frame *)
		ALIGN_DOWN(sp - sizeof(*frame), 16);
	if (unlikely((__uptr)frame < lo || (__uptr)frame > sp))
		return -1;

	memset(frame, 0, sizeof(*frame));
	frame->info = *si;
	frame->uc.uc_stack = *ss;
	memcpy(&frame->uc.uc_sigmask, mask, sizeof(*mask));

	REGS_TO_UC(frame->uc.uc_mcontext.regs, regs);
	frame->uc.uc_mcontext.sp = uk_lcpu_regs_get(regs, SP);
	frame->uc.uc_mcontext.pc = uk_lcpu_regs_get(regs, ELR_EL1);
	frame->uc.uc_mcontext.pstate = uk_lcpu_regs_get(regs, SPSR_EL1);
	if (si->si_signo == SIGSEGV || si->si_signo == SIGBUS)
		frame->uc.uc_mcontext.fault_address = (__uptr)si->si_addr;

	/* The FP/SIMD registers as Linux records them: a record in
	 * __reserved, the record after it zero, which ends the list
	 */
	fpsimd = (struct fpsimd_context *)frame->uc.uc_mcontext.__reserved;
	fpsimd->head.magic = FPSIMD_MAGIC;
	fpsimd->head.size = sizeof(*fpsimd);
	memcpy(fpsimd->vregs, execenv->ectx + FRAME_ECTX_VREGS,
	       sizeof(fpsimd->vregs));
	memcpy(&fpsimd->fpsr, execenv->ectx + FRAME_ECTX_FPSR,
	       sizeof(fpsimd->fpsr));
	memcpy(&fpsimd->fpcr, execenv->ectx + FRAME_ECTX_FPCR,
	       sizeof(fpsimd->fpcr));

	frame->fp = uk_lcpu_regs_get(regs, X29);
	frame->lr = uk_lcpu_regs_get(regs, LR);

	/* Into the handler: handler(signo, &info, &uc), returning to the
	 * restorer, which makes rt_sigreturn()
	 */
	uk_lcpu_regs_set(regs, ELR_EL1, (__uptr)handler);
	uk_lcpu_regs_set(regs, SP, (__uptr)frame);
	uk_lcpu_regs_set(regs, X0, si->si_signo);
	uk_lcpu_regs_set(regs, X1, (__uptr)&frame->info);
	uk_lcpu_regs_set(regs, X2, (__uptr)&frame->uc);
	uk_lcpu_regs_set(regs, X29, (__uptr)&frame->fp);
	uk_lcpu_regs_set(regs, LR, (__uptr)restorer);
	return 0;
}

int pprocess_signal_arch_frame_pop(struct ukarch_execenv *execenv,
				   uk_sigset_t *mask, long *ret)
{
	struct pprocess_signal_frame *frame;
	struct fpsimd_context *fpsimd;
	struct uk_lcpu_regs *regs;

	UK_ASSERT(execenv);
	UK_ASSERT(mask);
	UK_ASSERT(ret);

	regs = (struct uk_lcpu_regs *)execenv->regs;

	/* The handler returned to the restorer with its stack pointer
	 * where it started: on the frame
	 */
	frame = (struct pprocess_signal_frame *)uk_lcpu_regs_get(regs, SP);

	UC_TO_REGS(regs, frame->uc.uc_mcontext.regs);
	uk_lcpu_regs_set(regs, SP, frame->uc.uc_mcontext.sp);
	uk_lcpu_regs_set(regs, ELR_EL1, frame->uc.uc_mcontext.pc);
	uk_lcpu_regs_set(regs, SPSR_EL1,
			 (uk_lcpu_regs_get(regs, SPSR_EL1) &
			  ~FRAME_PSTATE_NZCV) |
			 (frame->uc.uc_mcontext.pstate & FRAME_PSTATE_NZCV));

	fpsimd = (struct fpsimd_context *)frame->uc.uc_mcontext.__reserved;
	if (fpsimd->head.magic == FPSIMD_MAGIC &&
	    fpsimd->head.size == sizeof(*fpsimd)) {
		memcpy(execenv->ectx + FRAME_ECTX_VREGS, fpsimd->vregs,
		       sizeof(fpsimd->vregs));
		memcpy(execenv->ectx + FRAME_ECTX_FPSR, &fpsimd->fpsr,
		       sizeof(fpsimd->fpsr));
		memcpy(execenv->ectx + FRAME_ECTX_FPCR, &fpsimd->fpcr,
		       sizeof(fpsimd->fpcr));
	}

	memcpy(mask, &frame->uc.uc_sigmask, sizeof(*mask));

	*ret = frame->uc.uc_mcontext.regs[0];
	return 0;
}

void pprocess_signal_arch_restart(struct ukarch_execenv *execenv, long rret0)
{
	struct uk_lcpu_regs *regs;

	UK_ASSERT(execenv);

	regs = (struct uk_lcpu_regs *)execenv->regs;
	uk_lcpu_regs_set(regs, ELR_EL1,
			 uk_lcpu_regs_get(regs, ELR_EL1) - __syscall_insn_len);
	uk_lcpu_regs_set(regs, X0, rret0);
}
