/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Guest function dispatch for Hyperlight.
 *
 * After the initial boot (evolve), the guest halts with the address
 * of hyperlight_dispatch_function in RAX (x0 on arm64).  The host can
 * then invoke guest functions by writing a Postcard FunctionCall into
 * the H2G virtqueue (transport.h), setting RIP (PC) to that address, and
 * running the vCPU.
 *
 * The dispatch handler takes the FunctionCall off H2G, hands it to the
 * cooperative step pump (step.c), queues its byte-vector report on G2H, and
 * halts via port 108.  The host also enters here to have the transport
 * put in its canonical state before a snapshot; that message gets no
 * result.
 *
 * The pump is the sole consumer of guest function calls: it
 * runs the scheduler until it would go idle and hands the vCPU back with
 * a next-wakeup deadline.  Named calls (anything but `step`) are queued
 * on /dev/hlcall for a driver blocked in read() on it, so the workload
 * serves them on its own thread rather than on this dispatch stack.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uk/arch/types.h>
#include <uk/arch/limits.h>
#if defined(__x86_64__)
#include <uk/arch/x86_64.h>
#elif defined(__aarch64__)
#include <uk/plat/config.h>
#endif
#include <uk/alloc.h>
#include <uk/assert.h>
#include <uk/init.h>
#include <uk/print.h>
#include <uk/plat/native/except.h>

#include <hyperlight/dispatch.h>
#include <hyperlight/hcall.h>
#include <hyperlight/postcard.h>
#include <hyperlight/mem.h>
#include <hyperlight/outb.h>
#include <hyperlight/setup.h>
#include <hyperlight/step.h>
#include <hyperlight/time.h>
#include <hyperlight/transport.h>

#ifdef CONFIG_LIBHOSTFS
/* Drop every file hostfs mapped from the host.  Defined in lib/hostfs. */
extern void hostfs_map_reset(void);
#endif /* CONFIG_LIBHOSTFS */

/* Correlation ID of the guest function call in flight, 0 if none. */
static __u32 g_call_cid;

/*
 * Scratch exception stack top GVA — queried from the host at init
 * via GetExnStackTop.  The host reads the value from hyperlight-common
 * so the guest does not hardcode layout constants.
 */
__u64 g_exn_stack_top;

#ifdef __x86_64__
/*
 * Restore resets XCR0 to x87 only, so the snapshot fixup in
 * hyperlight_dispatch_function() sets it back before anything saves or
 * loads the extended context.
 */
__u64 g_xcr0;
#endif /* __x86_64__ */

/* ── Host-provided environment variables ─────────────────────────── */

/* setenv() each KEY=VALUE entry of @buf (@len bytes, NUL-separated). */
static void hyperlight_dispatch_setenv(char *buf, __sz len)
{
	char *p, *end;

	for (p = buf, end = buf + len; p < end; p += strlen(p) + 1) {
		char *eq = strchr(p, '=');

		if (!eq || eq == p)
			continue;
		*eq = '\0';
		setenv(p, eq + 1, 1);
		*eq = '=';
	}
}

#if CONFIG_HYPERLIGHT_STEP
/* Only when the environment changed: the call carries the host's version
 * of it, and the step model keeps the copy it last fetched.
 */
static void hyperlight_dispatch_apply_host_env_version(__u64 version)
{
	const char *buf;
	__sz len;

	if (hyperlight_step_env(version, &buf, &len) == 1 && len)
		hyperlight_dispatch_setenv((char *)buf, len);
}
#endif /* CONFIG_HYPERLIGHT_STEP */

/*
 * Bring the host-provided environment into the process: GetEnvVars
 * returns KEY=VALUE entries separated by NUL, and each is setenv()ed
 * over whatever was there.  A step kernel fetches into the step model's
 * copy (hyperlight_step_env()), which named calls reuse; any other keeps
 * a buffer of its own, sized on first use to what one host call carries
 * (an environment of hl_hcall_max_payload() bytes or more is not
 * applied).
 *
 * Runs as a late initcall, after posix-environ and before the ELF
 * loader's main(), so the loaded program starts with the variables; and
 * again ahead of every named call (hyperlight_dispatch_inner), since the
 * initcall does not re-run after a snapshot restore and that is how the
 * variables the new host set get in.  A loaded program has a libc
 * environ of its own that this cannot reach; drivers refresh it through
 * the HLCALL_IOC_GETENV ioctl (step.c).
 */
static void hyperlight_dispatch_apply_host_env(void)
{
#if CONFIG_HYPERLIGHT_STEP
	/* Version 0 always fetches. */
	hyperlight_dispatch_apply_host_env_version(0);
#else /* !CONFIG_HYPERLIGHT_STEP */
	/* Not throttled: a kernel without the step model serves no call, and
	 * already warns on each (hyperlight_dispatch_inner()).
	 */
	static char *buf;
	static __sz cap;
	int len;

	if (!buf) {
		cap = hl_hcall_max_payload();
		buf = cap ? uk_malloc(uk_alloc_get_default(), cap) : NULL;
		if (unlikely(!buf)) {
			uk_pr_err("dispatch: no memory for the host environment\n");
			return;
		}
	}

	len = hl_call_get_env_vars(buf, cap);
	if (len <= 0)
		return; /* none, or no such host function: not an error */
	if (unlikely((__sz)len >= cap)) {
		uk_pr_err("dispatch: host environment (%d bytes) does not fit\n",
			  len);
		return;
	}
	hyperlight_dispatch_setenv(buf, len);
#endif /* !CONFIG_HYPERLIGHT_STEP */
}

static int hyperlight_dispatch_env_init(struct uk_init_ctx *ictx __unused)
{
	hyperlight_dispatch_apply_host_env();
	return 0;
}
uk_late_initcall(hyperlight_dispatch_env_init, 0x0);

/* Postcard WireResult::Ok(WireValue::Void). */
static const __u8 HL_VOID_RESULT[] = { 0, 8 };

/*
 * GuestError FunctionCallResult (ErrorCode::GuestError, "the kernel could
 * not receive the call") -- Postcard Err, code, string length, UTF-8.
 * The answer
 * to a call the guest could not take off H2G: too large for the call
 * buffer, no call buffer at all, or a message malformed or cut short
 * (see hl_transport_recv()); or one too short to be a FunctionCall.
 */
static const __u8 HL_REFUSED_RESULT[] = {
	1, 15, 37,
	0x74, 0x68, 0x65, 0x20, 0x6b, 0x65, 0x72, 0x6e,
	0x65, 0x6c, 0x20, 0x63, 0x6f, 0x75, 0x6c, 0x64,
	0x20, 0x6e, 0x6f, 0x74, 0x20, 0x72, 0x65, 0x63,
	0x65, 0x69, 0x76, 0x65, 0x20, 0x74, 0x68, 0x65,
	0x20, 0x63, 0x61, 0x6c, 0x6c,
};

/* ── Call size ─────────────────────────────────────────────────── */

/*
 * A FunctionCall arrives in the H2G receive buffers, so it can never be
 * larger than all of them together.  Their size is chosen by the host
 * when it creates the sandbox and published in scratch: it is the one
 * limit on a call, and nothing in the guest guesses it separately.
 * The dispatch copy below is sized from it, and so must be any other
 * guest-side buffer that has to hold a whole call (the step queue, and
 * through /dev/hlcall's ioctl the driver's read buffer).
 */
__u64 hyperlight_dispatch_max_call(void)
{
	return hl_transport_max_recv();
}

/* ── Public init ──────────────────────────────────────────────── */

void hyperlight_dispatch_init(void)
{
	g_exn_stack_top = hl_call_get_exn_stack_top();
	if (!g_exn_stack_top)
		UK_CRASH("GetExnStackTop host function failed\n");
}

/* ── Dispatch inner ─────────────────────────────────────────────── */

/* Answer the call in flight, if any, with @res, once. */
static void hyperlight_dispatch_push_result(const __u8 *res, __sz len, int bytes)
{
	if (!g_call_cid)
		return;
	if (hl_hcall_respond(g_call_cid, res, len, bytes) < 0)
		UK_CRASH("dispatch: cannot send the result of call %u\n", g_call_cid);
	g_call_cid = 0;
}

int hyperlight_dispatch_active(void)
{
	return g_call_cid != 0;
}

/* Answer the call in flight with an empty byte vector.
 * Also used by the shutdown path, so the host's
 * call in flight (`step` under the pump) completes normally when the
 * guest process exits.
 */
void hyperlight_dispatch_push_empty_result(void)
{
	hyperlight_dispatch_push_result(NULL, 0, 1);
}

/* Answer the call in flight with an error: it never ran. */
static void hyperlight_dispatch_push_refused_result(void)
{
	hyperlight_dispatch_push_result(HL_REFUSED_RESULT,
					sizeof(HL_REFUSED_RESULT), 0);
}

/*
 * Buffer for the Postcard FunctionCall and external values.
 *
 * The message is copied out of the H2G buffers, which go straight back
 * to the host.  Allocated at boot, at the largest call H2G can carry
 * (see hyperlight_dispatch_max_call), rather than on the first entry:
 * that may be a snapshot checkpoint, during which the host refuses the
 * console output a failure would make.  The dispatch entry runs on the
 * exception stack, which is too small to hold a call.  NULL if there was
 * no memory: every call is then refused.
 */
static __u8 *fc_buf;

static int hyperlight_dispatch_buf_init(struct uk_init_ctx *ictx __unused)
{
	fc_buf = uk_malloc(uk_alloc_get_default(),
			   hyperlight_dispatch_max_call());
	if (unlikely(!fc_buf))
		uk_pr_err("dispatch: no memory for a %lu-byte call buffer\n",
			  (unsigned long)hyperlight_dispatch_max_call());
	return 0;
}
uk_late_initcall(hyperlight_dispatch_buf_init, 0x0);

/* Entries the host has made since boot.  What the host can only do between
 * two of them (give the sandbox a memory region) cannot have happened
 * while this stands still: see hostfs_map_consider().
 */
__u64 hyperlight_dispatch_entries;

void __attribute__((used))
hyperlight_dispatch_inner(void)
{
	__s64 fc_len;
	__u8 kind;
	__u32 cid;
	__u64 control_len;
	struct hl_pc_call call;

	hyperlight_dispatch_entries++;

	/* Taken off H2G even without a buffer to copy it to, so the next
	 * entry finds its own message; answered whenever its ID is known,
	 * so the host is not left waiting for a result.
	 */
	fc_len = hl_transport_recv(fc_buf,
				   fc_buf ? hyperlight_dispatch_max_call() : 0,
				   &kind, &cid, &control_len);
	if (kind == HL_MSG_REQUEST)
		g_call_cid = cid;

	/* Check the boot stack's canary on every entry, whatever its message,
	 * once recv has said what it is: the boot halt checked the boot, this
	 * catches later use of the stack, and the check before a call's result
	 * below catches the call's own (setup.c lists every check).
	 * Only an ordinary call may make host calls.  A snapshot checkpoint
	 * runs restricted: the host refuses a host call, the console's
	 * HostWriteErr and HostWrite included, and ends the run before the
	 * report reaches it; a message that could not be read may be one.
	 * For those, give up on the transport first, so the report goes out
	 * through DebugPrint.  On an ordinary call's entry, it goes the
	 * console's usual way, to the output the host collects.
	 */
	if (unlikely(!hyperlight_boot_stack_intact())) {
		if (kind != HL_MSG_REQUEST)
			hl_transport_abandon();
		hyperlight_boot_stack_crash();
	}

	if (kind == HL_MSG_SNAPSHOT_CHECKPOINT) {
		/* It carries nothing to copy, so it runs whatever recv said.
		 * The host refuses a host call during a checkpoint; a failure
		 * marks the transport lost, so its report goes out through
		 * DebugPrint, which the host takes, and the mailbox left
		 * pending fails the snapshot.
		 */
		if (hl_transport_checkpoint() < 0)
			uk_pr_err("dispatch: snapshot checkpoint failed\n");
		return;
	}
	if (unlikely(fc_len < 0)) {
		/* Reported once its header was read.  Kind 0 means none was
		 * (a completion shorter than a header, or no H2G message for
		 * this entry): nothing to report, and nothing says the entry
		 * allows the host call a report makes.
		 */
		if (kind)
			uk_pr_err("dispatch: no call to run (message kind %u, cid %u)\n",
				  kind, cid);
		hyperlight_dispatch_push_refused_result();
		return;
	}
	if (unlikely(kind != HL_MSG_REQUEST || !cid)) {
		/* Not a call: there is no correlation ID to answer. */
		uk_pr_err("dispatch: unexpected message kind %u\n", kind);
		return;
	}
	if (unlikely(hl_pc_decode_call(fc_buf, fc_len, control_len, &call) < 0)) {
		uk_pr_err("dispatch: call %u is malformed (%ld bytes)\n",
			  cid, (long)fc_len);
		hyperlight_dispatch_push_refused_result();
		return;
	}

#ifdef CONFIG_LIBHOSTFS
	/*
	 * The host is about to take a snapshot, which keeps a copy of every
	 * page the guest has mapped: give up the files hostfs has mapped
	 * from the host first, so none of their pages are frozen into the
	 * snapshot, or into this guest, which carries on from it.  No guest
	 * thread runs for this, and no host call is made.
	 */
	if (hl_pc_name_is(&call, "hostfs_unmap")) {
		hostfs_map_reset();
		hyperlight_dispatch_push_empty_result();
		return;
	}
#endif /* CONFIG_LIBHOSTFS */

	/*
	 * Bring the environment up to date ahead of a named call: after a
	 * snapshot restore the initcall does not re-run, and this is what
	 * picks up the variables the new host set.  Skipped for the pump's
	 * own `step` entry: it carries no workload of its own and can run
	 * thousands of times a second.
	 */
#if CONFIG_HYPERLIGHT_STEP
#if defined(__aarch64__)
	/* The entry after a restore re-anchored the monotonic clock.  Only
	 * `resume` follows a restore, and keeps it; any other call follows
	 * a snapshot this sandbox took and carried on from, and gets its
	 * clock back.
	 */
	hyperlight_time_continue(hl_pc_name_is(&call, "resume"));
#endif /* __aarch64__ */
	/* A named call carries the host's environment version: the kernel
	 * fetches only when it changed.  `resume` skips it: the host gives
	 * the first call after a restore a new version.
	 */
	if (!hl_pc_name_is(&call, "step") &&
	    !hl_pc_name_is(&call, "step_async") &&
	    !hl_pc_name_is(&call, "resume"))
		hyperlight_dispatch_apply_host_env_version(
			hl_pc_env_version(&call));

	hyperlight_step_pump(fc_buf, fc_len, &call);
#else /* !CONFIG_HYPERLIGHT_STEP */
	hyperlight_dispatch_apply_host_env();
	/* No scheduler, so nothing can serve a guest function: the workload
	 * of such a kernel is a native main() that already ran at boot.
	 */
	uk_pr_warn("dispatch: no scheduler to run a guest function (fc_len=%lu)\n",
		   (unsigned long)fc_len);
#endif /* !CONFIG_HYPERLIGHT_STEP */

	/* The call's work ran on guest threads, the init thread's included:
	 * check the canary again before its result, so a call that ran the
	 * boot stack down fails rather than returning.  Host calls are still
	 * taken here, so the report goes the console's usual way.  The
	 * refused paths above ran no guest code since the check at entry.
	 */
	if (unlikely(!hyperlight_boot_stack_intact()))
		hyperlight_boot_stack_crash();
#if CONFIG_HYPERLIGHT_STEP
	{
		const __u8 *report;
		__sz len = hyperlight_step_result(&report);

		hyperlight_dispatch_push_result(report, len, 1);
	}
#else
	hyperlight_dispatch_push_empty_result();
#endif
}

/* ── Snapshot pre-fault ─────────────────────────────────────────── */

/* Make every page of [start, start + len) writable. */
static void hyperlight_dispatch_touch(void *start, __sz len, int contents,
				      void *arg __unused)
{
	__uptr p = (__uptr)start & ~(__uptr)(__PAGE_SIZE - 1);
	__uptr end = (__uptr)start + len;

	for (; p < end; p += __PAGE_SIZE) {
		/* Pages whose contents do not matter get a fresh page; one
		 * shared with other data (the object's first and last) is
		 * copied like the rest.
		 */
		if (!contents && p >= (__uptr)start &&
		    p + __PAGE_SIZE <= end) {
			hyperlight_cow_fresh(p);
			continue;
		}
		{
			__u8 tmp = *(volatile __u8 *)p;
			*(volatile __u8 *)p = tmp;
		}
	}
}

/*
 * Pre-fault the kernel pages exception delivery writes, after snapshot
 * restore.
 *
 * Snapshot/restore marks every writable page Copy-on-Write (read-only
 * in its PTE).  The first write triggers a page fault.  The rest of
 * this comment is x86's (arm64 has no IST; see the function body).
 * Unikraft's IDT uses IST stacks for the #PF handler — but those
 * stacks are themselves CoW after restore.  The CPU can't push the
 * exception frame onto a read-only IST stack, so a CoW fault while
 * IST stacks are still CoW causes:
 *
 *   #PF → push to IST2 (CoW) → #PF → #DF → push to IST3 (CoW)
 *       → #PF → triple fault → shutdown
 *
 * This function runs under a temporary IDT whose #PF entry uses
 * IST=0 (current RSP on the scratch stack, always writable).  It
 * pre-faults what delivering an exception writes — the IST stacks,
 * the IDT, the nesting state, the TSS and the GDT — so the full
 * Unikraft IDT/IST mechanism works for subsequent CoW faults.  The IST
 * stacks' contents do not matter, so they get fresh pages instead of
 * copies, and the host backs only the ones an exception uses.  The rest
 * of .data and .bss faults in when first written, if ever: each page
 * pre-faulted costs a copy and a fresh scratch page on every restore.
 *
 * Called from hyperlight_dispatch_function's snapshot-restore path.
 */
void __attribute__((used))
hyperlight_dispatch_prefault(void)
{
#if defined(__x86_64__)
	uk_plat_native_except_state(hyperlight_dispatch_touch, NULL);
#elif defined(__aarch64__)
	/* On arm64 the CPU writes nothing on exception entry: the vectors
	 * store the registers on the native PAL's exception stacks (one
	 * each for critical, trap and IRQ), and those are all.
	 */
	hyperlight_dispatch_touch(
		(void *)uk_plat_native_except_get_except_stack_base(),
		3 * CPU_EXCEPT_STACK_SIZE, 0, NULL);
#endif
}

/* The SYSCALL MSRs and the dispatch entry are x86's; the arm64 entry is
 * in arm/entry64.S.
 */
#if defined(__x86_64__)
/* ── SYSCALL MSR fixup ─────────────────────────────────────────── */

/*
 * Re-program SYSCALL MSRs after snapshot restore.
 *
 * Hyperlight's snapshot/restore preserves segment registers and
 * control registers (via CommonSpecialRegisters) but does NOT
 * save or restore the declared guest MSRs (LSTAR, STAR,
 * SYSCALL_MASK) — they are reset to their baseline (0) on restore.
 * The standard Hyperlight guest uses OUT/HLT instead of SYSCALL, so
 * this was never needed.  Unikraft programs these MSRs during boot
 * (setup.c) to support ring-3 ELFs via elfloader.  After
 * snapshot/restore they are 0, causing any SYSCALL to jump to RIP=0.
 *
 * EFER is NOT re-programmed here: hyperlight restores it (with SCE)
 * as part of the special-register state, and it cannot be written by
 * the guest under the 0.17.0 default-deny MSR filter — see setup.c.
 *
 * Called from the snapshot fixup path in hyperlight_dispatch_function.
 */
#ifdef CONFIG_HAVE_SYSCALL
extern void _ukplat_syscall(void);
#endif

void __attribute__((used))
hyperlight_dispatch_fixup_syscall(void)
{
#ifdef CONFIG_HAVE_SYSCALL
	uk_arch_x86_64_wrmsrl(UK_ARCH_X86_64_MSR_STAR,
		(0x08ULL << 48) | (0x08ULL << 32));
	uk_arch_x86_64_wrmsrl(UK_ARCH_X86_64_MSR_LSTAR,
		(__uptr)_ukplat_syscall);
	uk_arch_x86_64_wrmsrl(UK_ARCH_X86_64_MSR_SYSCALL_MASK,
		UK_ARCH_X86_64_RFLAGS_TF |
		UK_ARCH_X86_64_RFLAGS_DF |
		UK_ARCH_X86_64_RFLAGS_IF |
		UK_ARCH_X86_64_RFLAGS_AC |
		UK_ARCH_X86_64_RFLAGS_NT);
#endif
}

/* ── Dispatch entry point ───────────────────────────────────────── */

/*
 * Entry point for guest function calls.  The host sets RIP here
 * and runs the vCPU.  This function never returns — it halts the
 * vCPU after pushing the result.
 *
 * On entry, RFLAGS.ZF indicates whether a TLB flush is needed
 * (set by the host after snapshot/restore when page tables changed).
 *
 * RSP is loaded from g_exn_stack_top (the scratch exception stack
 * address queried from the host at init).  After evolve, the host
 * captures the guest's boot stack address (in BSS) as rsp_gva;
 * after snapshot/restore, that BSS page is Copy-on-Write (read-only).
 * Any push to a CoW page triggers #PF, but the IST stacks are also
 * CoW, causing a triple fault.  The scratch stack avoids this.
 *
 * Reading g_exn_stack_top (a BSS variable) before flushing the TLB
 * is safe: CoW pages are readable, and on a fresh-from-snapshot
 * vCPU the TLB is empty so the load fills from the new page tables.
 *
 * After snapshot/restore (ZF set), we must:
 *   1. Flush the TLB (page tables relocated to scratch)
 *   2. Install a temporary IDT with a #PF handler that uses IST=0
 *      (runs on the current scratch stack, always writable)
 *   3. Pre-fault all writable kernel pages so the IST stacks,
 *      IDT, TSS, and GDT become writable again
 *   4. Restore the full Unikraft IDT
 *   5. Continue with normal dispatch
 *
 * The temporary IDT reuses _cow_asm_pf_handler from entry64.S.
 */
void __attribute__((noreturn, naked))
hyperlight_dispatch_function(void)
{
	__asm__ volatile(
		/*
		 * Load RSP from the scratch exception stack top.
		 * The value was queried from the host at init.
		 *
		 * On the normal dispatch path (ZF=0) the TLB is valid,
		 * so this read of the BSS variable is correct.  On the
		 * snapshot/restore path (ZF=1) the vCPU may be reused
		 * with a STALE TLB (in-place Sandbox::restore
		 * relocates the page tables into fresh scratch but does
		 * not flush our TLB), so this read can return a stale
		 * value — we re-load it below after flushing the TLB.
		 */
		"movq g_exn_stack_top(%%rip), %%rsp\n\t"

		/*
		 * ZF=1: snapshot/restore path (needs fixup).
		 * ZF=0: normal dispatch (skip to 1f).
		 */
		"jnz 1f\n\t"

		/* ── Snapshot fixup ────────────────────────────── */

		/* Flush TLB: reload CR3.  Page tables are in new
		 * scratch; stale TLB entries must go.
		 */
		"movq %%cr3, %%rax\n\t"
		"movq %%rax, %%cr3\n\t"

		/*
		 * Re-load RSP from g_exn_stack_top now that the TLB is
		 * fresh: the load above may have used a stale entry that
		 * mapped the BSS to a pre-restore physical page, yielding
		 * 0 and a wild RSP (→ #PF on the sidt below → triple
		 * fault).  With the TLB flushed this reads the restored
		 * value from the new page tables.
		 */
		"movq g_exn_stack_top(%%rip), %%rsp\n\t"

		/*
		 * Restore reset XCR0 to x87 only: set back what
		 * x86/xsave.c enabled, before the extended context is
		 * saved or loaded with the AVX state it now holds.
		 */
		"movq g_xcr0(%%rip), %%rax\n\t"
		"testq %%rax, %%rax\n\t"
		"jz 2f\n\t"
		"movq %%rax, %%rdx\n\t"
		"shrq $32, %%rdx\n\t"
		"xorl %%ecx, %%ecx\n\t"
		"xsetbv\n\t"
		"2:\n\t"

		/* Save the original IDTR (10 bytes, 16 allocated). */
		"subq $16, %%rsp\n\t"
		"sidt (%%rsp)\n\t"

		/*
		 * Build a temporary 15-entry IDT on the stack.
		 * Only entry #14 (#PF) is populated — everything
		 * else is zeroed (absent → #GP on delivery, which
		 * is fine: we only need #PF during pre-fault).
		 *
		 * IST=0 means the handler runs on the current
		 * (scratch) stack, not the CoW IST stacks.
		 */
		"subq $240, %%rsp\n\t"
		"movq %%rsp, %%rbx\n\t"
		"movq %%rsp, %%rdi\n\t"
		"xorq %%rax, %%rax\n\t"
		"movq $30, %%rcx\n\t"
		"cld\n\t"
		"rep stosq\n\t"

		/* Populate entry #14: _cow_asm_pf_handler, IST=0 */
		"leaq _cow_asm_pf_handler(%%rip), %%rax\n\t"
		"movw %%ax, 224(%%rbx)\n\t"
		"movw $0x08, 226(%%rbx)\n\t"
		"movb $0, 228(%%rbx)\n\t"
		"movb $0x8E, 229(%%rbx)\n\t"
		"shrq $16, %%rax\n\t"
		"movw %%ax, 230(%%rbx)\n\t"
		"shrq $16, %%rax\n\t"
		"movl %%eax, 232(%%rbx)\n\t"

		/* Load the temporary IDTR. */
		"subq $16, %%rsp\n\t"
		"movw $239, (%%rsp)\n\t"
		"movq %%rbx, 2(%%rsp)\n\t"
		"lidt (%%rsp)\n\t"
		"addq $16, %%rsp\n\t"

		/*
		 * Pre-fault all writable kernel pages (.data/.bss).
		 * This resolves CoW for IST stacks, IDT, TSS, and
		 * GDT arrays so the full Unikraft IDT works again.
		 */
		"callq hyperlight_dispatch_prefault\n\t"

		/* Restore the original IDTR (saved above the IDT). */
		"lidt 240(%%rbx)\n\t"

		/* Pop temp IDT (240) + saved IDTR (16). */
		"addq $256, %%rsp\n\t"

		/*
		 * Re-program SYSCALL MSRs (LSTAR, STAR, SYSCALL_MASK).
		 * Hyperlight does not save/restore MSRs across snapshots.
		 */
		"callq hyperlight_dispatch_fixup_syscall\n\t"

		/*
		 * Re-initialise the paging frame allocator.
		 * The FA lives entirely in scratch, which was zeroed on
		 * restore.  Without this, demand paging (mmap, stack
		 * growth) crashes on NULL FA function pointers.
		 */
		"callq hyperlight_paging_reinit\n\t"

		"1:\n\t"
		/* ── Normal dispatch ───────────────────────────── */
		"callq hyperlight_dispatch_inner\n\t"

		/* Halt — port 108 = dispatch complete. */
		"movw $108, %%dx\n\t"
		"outl %%eax, %%dx\n\t"
		"cli\n\t"
		"hlt\n\t"
		: : : "rax", "rbx", "rcx", "rdx", "rdi", "rsi", "memory"
	);
	__builtin_unreachable();
}
#endif /* __x86_64__ */
