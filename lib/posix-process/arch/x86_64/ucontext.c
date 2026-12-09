/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <signal.h>
#include <string.h>

#include <uk/arch/ctx.h>
#include <uk/arch/util.h>
#include <uk/arch/x86_64.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/syscall.h>

#include "../../signal/signal.h"

/* A handler's frame, Linux's struct rt_sigframe: the handler's return
 * address (where its stack pointer is when it starts), the context it
 * interrupted and the signal's information. The extended state (FPU, SSE,
 * AVX) the context's fpregs points to lies above it.
 */
struct pprocess_signal_frame {
	void *pretcode;
	ucontext_t uc;
	siginfo_t info;
};

/* The flags a handler may change in the context it returns to: Linux's
 * FIX_EFLAGS. The others (IF above all) stay as the kernel has them.
 */
#define FRAME_RFLAGS_FIX						\
	(UK_ARCH_X86_64_RFLAGS_CF | UK_ARCH_X86_64_RFLAGS_PF |		\
	 UK_ARCH_X86_64_RFLAGS_AF | UK_ARCH_X86_64_RFLAGS_ZF |		\
	 UK_ARCH_X86_64_RFLAGS_SF | UK_ARCH_X86_64_RFLAGS_TF |		\
	 UK_ARCH_X86_64_RFLAGS_DF | UK_ARCH_X86_64_RFLAGS_OF |		\
	 UK_ARCH_X86_64_RFLAGS_RF | UK_ARCH_X86_64_RFLAGS_AC)

/* Offset of MXCSR in an FXSAVE/XSAVE image, and the bits that may be set */
#define FRAME_MXCSR_OFFSET	24
#define FRAME_MXCSR_MASK	0xffffU
/* The legacy (FXSAVE) part of the image, which fpregs describes */
#define FRAME_FXSAVE_SIZE	512
/* Within it: the x87 registers ST0-7, the XMM registers, and the x87
 * control word's initial value (FNINIT's)
 */
#define FRAME_X87_REGS_OFFSET	32
#define FRAME_X87_REGS_SIZE	128
#define FRAME_XMM_OFFSET	160
#define FRAME_XMM_SIZE		256
#define FRAME_FCW_INIT		0x037fU
/* The AVX area (YMM upper halves): where standard-format XSAVE puts it */
#define FRAME_AVX_OFFSET	576
#define FRAME_AVX_SIZE		256

/* The extended state's record in the frame, as Linux writes it when XSAVE
 * is on (struct _fpx_sw_bytes, in the bytes FXSAVE leaves to software),
 * and the word past the image that confirms it: a program (the .NET
 * runtime does) looks there for the AVX state, and rt_sigreturn() for the
 * image's size.
 */
#define FRAME_SW_BYTES_OFFSET	464
#define FRAME_FP_XSTATE_MAGIC1	0x46505853U
#define FRAME_FP_XSTATE_MAGIC2	0x46505845U
#define FRAME_UC_FP_XSTATE	0x1UL

struct frame_sw_bytes {
	__u32 magic1;
	__u32 extended_size;
	__u64 xfeatures;
	__u32 xstate_size;
	__u32 padding[7];
};

/* The XSAVE header that follows the FXSAVE part: which components the
 * image holds, the format (0: standard, the only one the kernel uses), and
 * bytes XRSTOR wants zero
 */
struct frame_xsave_hdr {
	__u64 xstate_bv;
	__u64 xcomp_bv;
	__u64 reserved[6];
};

#define FRAME_XSAVE_HDR(_img)						\
	((struct frame_xsave_hdr *)((__uptr)(_img) + FRAME_FXSAVE_SIZE))
#define FRAME_XFEATURES_FPSSE						\
	(UK_ARCH_X86_64_XCR0_X87 | UK_ARCH_X86_64_XCR0_SSE)

/* The components XSAVE saves (XCR0), 0 while it is off: a platform may
 * turn it on late (Hyperlight does, on the first AVX instruction), so it is
 * read each time, from the registers, which no hypervisor traps.
 */
static __u64 frame_xfeatures(void)
{
	__u64 cr4;
	__u32 lo, hi;

	__asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
	if (!(cr4 & UK_ARCH_X86_64_CR4_OSXSAVE))
		return 0;
	__asm__ __volatile__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	return ((__u64)hi << 32) | lo;
}

/* The size of the extended state the CPU saves for @xfeatures: what XSAVE
 * writes for them (as the kernel's own ectx store does), else FXSAVE's
 * with the XSAVE header the kernel gives it. The frame takes no more of
 * the program's stack than that (as on Linux). CPUID leaves the guest, so
 * its answer is kept until XCR0 changes.
 */
static __sz frame_fpstate_size(__u64 xfeatures)
{
	static __u64 known_xfeatures;
	static __sz known_size;
	__u32 eax, ebx, ecx, edx;
	__sz size;

	if (!xfeatures)
		return MIN((__sz)FRAME_FXSAVE_SIZE + 64,
			   (__sz)UK_LCPU_ECTX_SIZE);
	if (likely(xfeatures == known_xfeatures))
		return known_size;

	uk_arch_x86_64_cpuid(0xd, 0, &eax, &ebx, &ecx, &edx);
	size = MIN((__sz)ebx, (__sz)UK_LCPU_ECTX_SIZE);
	known_xfeatures = 0;
	__barrier();
	known_size = size;
	__barrier();
	known_xfeatures = xfeatures;
	return size;
}

int pprocess_signal_arch_frame_push(struct ukarch_execenv *execenv,
				    __uptr sp, __uptr lo, const siginfo_t *si,
				    void *handler, void *restorer,
				    const uk_sigset_t *mask,
				    const stack_t *ss)
{
	struct pprocess_signal_frame *frame;
	struct uk_lcpu_regs *regs;
	struct frame_sw_bytes *sw;
	__u64 xfeatures, *bv;
	__sz fpsize;
	greg_t *gregs;
	__uptr fpstate;

	UK_ASSERT(execenv);
	UK_ASSERT(si);
	UK_ASSERT(mask);
	UK_ASSERT(ss);

	regs = (struct uk_lcpu_regs *)execenv->regs;

	/* As Linux lays it out: the extended state at the top, aligned as
	 * XSAVE wants it, then the frame, placed so that the stack pointer
	 * is as just after a call when the handler starts.
	 */
	xfeatures = frame_xfeatures();
	fpsize = frame_fpstate_size(xfeatures);
	fpstate = ALIGN_DOWN(sp - fpsize - (xfeatures ? 4 : 0),
			     UK_LCPU_ECTX_ALIGN);
	frame = (struct pprocess_signal_frame *)
		(ALIGN_DOWN(fpstate - sizeof(*frame), 16) - 8);
	if (unlikely((__uptr)frame < lo || (__uptr)frame > sp))
		return -1;

	memcpy((void *)fpstate, execenv->ectx, fpsize);

	memset(frame, 0, sizeof(*frame));
	if (xfeatures) {
		/* As Linux: x87 and SSE always count as saved, so what a
		 * handler writes to them is what it returns to; and the
		 * record that tells the image's size and features. XSAVEOPT
		 * leaves the area of a component in its initial state as it
		 * was (old bytes from the stack the image was stored on):
		 * the initial values go there first, as Linux's do.
		 */
		bv = &FRAME_XSAVE_HDR(fpstate)->xstate_bv;
		if (!(*bv & UK_ARCH_X86_64_XCR0_X87)) {
			memset((void *)fpstate, 0, FRAME_MXCSR_OFFSET);
			*(__u16 *)fpstate = FRAME_FCW_INIT;
			memset((void *)(fpstate + FRAME_X87_REGS_OFFSET), 0,
			       FRAME_X87_REGS_SIZE);
		}
		if (!(*bv & UK_ARCH_X86_64_XCR0_SSE))
			memset((void *)(fpstate + FRAME_XMM_OFFSET), 0,
			       FRAME_XMM_SIZE);
		/* Past the header the initial values are zeros. The AVX
		 * area has a fixed place; the ones after it are cleared
		 * when none of them is in use (where each lies is CPUID's
		 * to tell, one exit per component)
		 */
		if (fpsize >= FRAME_AVX_OFFSET + FRAME_AVX_SIZE &&
		    !(*bv & UK_ARCH_X86_64_XCR0_AVX))
			memset((void *)(fpstate + FRAME_AVX_OFFSET), 0,
			       FRAME_AVX_SIZE);
		if (fpsize > FRAME_AVX_OFFSET + FRAME_AVX_SIZE &&
		    !(*bv & ~(__u64)(FRAME_XFEATURES_FPSSE |
				     UK_ARCH_X86_64_XCR0_AVX)))
			memset((void *)(fpstate + FRAME_AVX_OFFSET +
					FRAME_AVX_SIZE), 0,
			       fpsize - FRAME_AVX_OFFSET - FRAME_AVX_SIZE);
		*bv |= FRAME_XFEATURES_FPSSE;
		sw = (struct frame_sw_bytes *)(fpstate + FRAME_SW_BYTES_OFFSET);
		memset(sw, 0, sizeof(*sw));
		sw->magic1 = FRAME_FP_XSTATE_MAGIC1;
		sw->extended_size = fpsize + 4;
		sw->xfeatures = xfeatures;
		sw->xstate_size = fpsize;
		*(__u32 *)(fpstate + fpsize) = FRAME_FP_XSTATE_MAGIC2;
		frame->uc.uc_flags = FRAME_UC_FP_XSTATE;
	}
	frame->pretcode = restorer;
	frame->info = *si;
	frame->uc.uc_stack = *ss;
	memcpy(&frame->uc.uc_sigmask, mask, sizeof(*mask));
	frame->uc.uc_mcontext.fpregs = (struct _fpstate *)fpstate;

	gregs = frame->uc.uc_mcontext.gregs;
	gregs[REG_R8] = uk_lcpu_regs_get(regs, R8);
	gregs[REG_R9] = uk_lcpu_regs_get(regs, R9);
	gregs[REG_R10] = uk_lcpu_regs_get(regs, R10);
	gregs[REG_R11] = uk_lcpu_regs_get(regs, R11);
	gregs[REG_R12] = uk_lcpu_regs_get(regs, R12);
	gregs[REG_R13] = uk_lcpu_regs_get(regs, R13);
	gregs[REG_R14] = uk_lcpu_regs_get(regs, R14);
	gregs[REG_R15] = uk_lcpu_regs_get(regs, R15);
	gregs[REG_RDI] = uk_lcpu_regs_get(regs, RDI);
	gregs[REG_RSI] = uk_lcpu_regs_get(regs, RSI);
	gregs[REG_RBP] = uk_lcpu_regs_get(regs, RBP);
	gregs[REG_RBX] = uk_lcpu_regs_get(regs, RBX);
	gregs[REG_RDX] = uk_lcpu_regs_get(regs, RDX);
	gregs[REG_RAX] = uk_lcpu_regs_get(regs, RAX);
	gregs[REG_RCX] = uk_lcpu_regs_get(regs, RCX);
	gregs[REG_RSP] = uk_lcpu_regs_get(regs, RSP);
	gregs[REG_RIP] = uk_lcpu_regs_get(regs, RIP);
	gregs[REG_EFL] = uk_lcpu_regs_get(regs, RFLAGS);
	if (si->si_signo == SIGSEGV || si->si_signo == SIGBUS)
		gregs[REG_CR2] = (greg_t)si->si_addr;

	/* Into the handler: handler(signo, &info, &uc), returning to the
	 * restorer, which makes rt_sigreturn(). A system call returns to
	 * rcx, a fault to rip: both are set.
	 */
	uk_lcpu_regs_set(regs, RIP, (__uptr)handler);
	uk_lcpu_regs_set(regs, RCX, (__uptr)handler);
	uk_lcpu_regs_set(regs, RSP, (__uptr)frame);
	uk_lcpu_regs_set(regs, RDI, si->si_signo);
	uk_lcpu_regs_set(regs, RSI, (__uptr)&frame->info);
	uk_lcpu_regs_set(regs, RDX, (__uptr)&frame->uc);
	uk_lcpu_regs_set(regs, RAX, 0);
	/* The ABI wants DF clear at a call; Linux clears TF and AC too */
	uk_lcpu_regs_set(regs, RFLAGS,
			 uk_lcpu_regs_get(regs, RFLAGS) &
			 ~(UK_ARCH_X86_64_RFLAGS_DF | UK_ARCH_X86_64_RFLAGS_TF |
			   UK_ARCH_X86_64_RFLAGS_RF | UK_ARCH_X86_64_RFLAGS_AC));
	return 0;
}

/* Whether @addr is canonical: an iretq to one that is not faults in the
 * kernel, before the program is reached
 */
static inline __bool frame_canonical(__u64 addr)
{
	return (__u64)((__s64)(addr << 16) >> 16) == addr;
}

int pprocess_signal_arch_frame_pop(struct ukarch_execenv *execenv,
				   uk_sigset_t *mask, long *ret)
{
	struct pprocess_signal_frame *frame;
	const struct frame_sw_bytes *sw;
	struct frame_xsave_hdr *hdr;
	struct uk_lcpu_regs *regs;
	const greg_t *gregs;
	__u64 xfeatures;
	__sz fpsize, size;
	__uptr fpregs;
	__u64 bad;
	__u32 *mxcsr;

	UK_ASSERT(execenv);
	UK_ASSERT(mask);
	UK_ASSERT(ret);

	regs = (struct uk_lcpu_regs *)execenv->regs;

	/* The handler returned to the restorer: ret took pretcode */
	frame = (struct pprocess_signal_frame *)
		(uk_lcpu_regs_get(regs, RSP) - 8);
	gregs = frame->uc.uc_mcontext.gregs;

	if (unlikely(!frame_canonical(gregs[REG_RIP])))
		return -1;

	uk_lcpu_regs_set(regs, R8, gregs[REG_R8]);
	uk_lcpu_regs_set(regs, R9, gregs[REG_R9]);
	uk_lcpu_regs_set(regs, R10, gregs[REG_R10]);
	uk_lcpu_regs_set(regs, R11, gregs[REG_R11]);
	uk_lcpu_regs_set(regs, R12, gregs[REG_R12]);
	uk_lcpu_regs_set(regs, R13, gregs[REG_R13]);
	uk_lcpu_regs_set(regs, R14, gregs[REG_R14]);
	uk_lcpu_regs_set(regs, R15, gregs[REG_R15]);
	uk_lcpu_regs_set(regs, RDI, gregs[REG_RDI]);
	uk_lcpu_regs_set(regs, RSI, gregs[REG_RSI]);
	uk_lcpu_regs_set(regs, RBP, gregs[REG_RBP]);
	uk_lcpu_regs_set(regs, RBX, gregs[REG_RBX]);
	uk_lcpu_regs_set(regs, RDX, gregs[REG_RDX]);
	uk_lcpu_regs_set(regs, RAX, gregs[REG_RAX]);
	uk_lcpu_regs_set(regs, RCX, gregs[REG_RCX]);
	uk_lcpu_regs_set(regs, RSP, gregs[REG_RSP]);
	uk_lcpu_regs_set(regs, RIP, gregs[REG_RIP]);
	uk_lcpu_regs_set(regs, RFLAGS,
			 (uk_lcpu_regs_get(regs, RFLAGS) & ~FRAME_RFLAGS_FIX) |
			 (gregs[REG_EFL] & FRAME_RFLAGS_FIX));

	/* The extended state, from where fpregs points. All of it if the
	 * image says, as Linux's does, how large it is and that it is no
	 * larger than what the CPU saves now; else its FXSAVE part, which
	 * is all that fpregs describes, with the other components reset,
	 * as on Linux. A handler that cleared fpregs keeps what it has now,
	 * as on Linux, where it then gets a clean state.
	 */
	fpregs = (__uptr)frame->uc.uc_mcontext.fpregs;
	if (fpregs) {
		xfeatures = frame_xfeatures();
		fpsize = frame_fpstate_size(xfeatures);
		size = FRAME_FXSAVE_SIZE;
		sw = (const struct frame_sw_bytes *)
			(fpregs + FRAME_SW_BYTES_OFFSET);
		if (xfeatures && sw->magic1 == FRAME_FP_XSTATE_MAGIC1 &&
		    sw->xstate_size >= FRAME_FXSAVE_SIZE + 64 &&
		    sw->xstate_size <= fpsize &&
		    sw->xstate_size <= sw->extended_size &&
		    *(const __u32 *)(fpregs + sw->xstate_size) ==
		    FRAME_FP_XSTATE_MAGIC2)
			size = sw->xstate_size;
		memcpy(execenv->ectx, (void *)fpregs, size);

		/* What XRSTOR would fault on in the kernel, Linux's in the
		 * program, which ends of a SIGSEGV: a reserved MXCSR bit, a
		 * header with a component XSAVE is not on for, the compacted
		 * format or a reserved byte set. Checked on the kernel's
		 * copy, which no other thread can change after the check;
		 * a bad one is made harmless before the process ends.
		 */
		mxcsr = (__u32 *)(execenv->ectx + FRAME_MXCSR_OFFSET);
		hdr = FRAME_XSAVE_HDR(execenv->ectx);
		bad = *mxcsr & ~FRAME_MXCSR_MASK;
		if (size > FRAME_FXSAVE_SIZE)
			bad |= (hdr->xstate_bv & ~xfeatures) | hdr->xcomp_bv |
			       hdr->reserved[0] | hdr->reserved[1] |
			       hdr->reserved[2] | hdr->reserved[3] |
			       hdr->reserved[4] | hdr->reserved[5];
		if (unlikely(bad)) {
			*mxcsr &= FRAME_MXCSR_MASK;
			size = FRAME_FXSAVE_SIZE;
		}

		/* x87 and SSE as the image has them, as on Linux; with only
		 * the FXSAVE part, the other components reset; else those
		 * the record names (the kernel's copy of it), the others reset
		 */
		if (xfeatures) {
			if (size == FRAME_FXSAVE_SIZE) {
				hdr->xstate_bv = FRAME_XFEATURES_FPSSE;
				hdr->xcomp_bv = 0;
				memset(hdr->reserved, 0,
				       sizeof(hdr->reserved));
			} else {
				sw = (const struct frame_sw_bytes *)
					(execenv->ectx + FRAME_SW_BYTES_OFFSET);
				hdr->xstate_bv = (hdr->xstate_bv &
						  sw->xfeatures) |
						 FRAME_XFEATURES_FPSSE;
			}
		}
		if (unlikely(bad))
			return -1;
	}

	memcpy(mask, &frame->uc.uc_sigmask, sizeof(*mask));

	*ret = gregs[REG_RAX];
	return 0;
}

void pprocess_signal_arch_restart(struct ukarch_execenv *execenv, long rret0)
{
	struct uk_lcpu_regs *regs;
	__uptr ip;

	UK_ASSERT(execenv);

	regs = (struct uk_lcpu_regs *)execenv->regs;

	/* A system call returns to rcx; rip is the same, and is what a
	 * frame records (see above)
	 */
	ip = uk_lcpu_regs_get(regs, RCX) - __syscall_insn_len;
	uk_lcpu_regs_set(regs, RCX, ip);
	uk_lcpu_regs_set(regs, RIP, ip);
	uk_lcpu_regs_set(regs, RAX, rret0);
}
