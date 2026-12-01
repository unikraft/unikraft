/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Hyperlight shutdown / power-management ops.
 *
 * Halt: writes to port 108 with the dispatch function address in EAX
 * (x0 on arm64).  The host intercepts this VM exit to know the guest has
 * finished initialisation and is ready to receive function calls.
 *
 * RAX (x0) holds the address of hyperlight_dispatch_function — the host
 * captures this during evolve() and uses it as the RIP (PC) for subsequent
 * guest function calls via Sandbox::call().
 */

#include <uk/boot/earlytab.h>
#include <uk/init.h>
#include <uk/lcpu.h>
#include <uk/lcpu/pm.h>
#include <uk/pm.h>
#include <uk/prio.h>
#include <uk/print.h>
#include <uk/plat/common/bootinfo.h>

#include <hyperlight/dispatch.h>
#include <hyperlight/hcall.h>
#include <hyperlight/outb.h>
#include <hyperlight/setup.h>
#include <hyperlight/step.h>
#include <hyperlight/transport.h>

#ifdef CONFIG_LIBHOSTSOCK
extern int hostsock_rescan_events(void);
#endif

/*
 * Halt via port 108.  The host intercepts this VM exit.
 * RAX = dispatch function address — the host stores this
 * and sets RIP here for each call() after evolve().
 * cli + hlt after outl is a backstop — the VM exit from
 * outl already stops the vCPU.
 *
 * On arm64 the address goes in x0 and the halt is a store to the port's
 * slot in the I/O page (see hyperlight_out32()).  The host takes the
 * stack pointer the call ends with as the one to start later calls on
 * and checks its alignment: KVM reads SP_EL0 whatever the stack in use,
 * HVF the one in use, so halt on SP_EL0 with it pointing at an aligned
 * stack and both see the same.  The thread pointer is saved for the next
 * entry (hl_halt_tpidr_el0, see arm/entry64.S).  There is no backstop: a
 * WFI is an error under HVF and never wakes under KVM, which has no
 * interrupts to send.
 *
 * This is the bare halt: no result is pushed and no shutdown work is
 * done.  hyperlight_halt_boot_done() ends boot with it.
 */
static void __noreturn hyperlight_halt_to_host(void)
{
#if defined(__x86_64__)
	__asm__ volatile(
		/* Hyperlight checks RSP alignment after halt */
		"andq $~0xf, %%rsp\n\t"
		"movq %0, %%rax\n\t"
		"movw $108, %%dx\n\t"
		"outl %%eax, %%dx\n\t"
		"cli\n\t"
		"hlt\n\t"
		/* "memory": what the guest stored before the halt is in the
		 * snapshot the host may take next (hl_booted, say).
		 */
		: : "r"((__u64)hyperlight_dispatch_function)
		: "rax", "rdx", "memory"
	);
#elif defined(__aarch64__)
	extern __u64 hl_halt_tpidr_el0;	/* arm/entry64.S */

	__asm__ volatile(
		"mrs x9, tpidr_el0\n\t"
		"str x9, [%2]\n\t"
		"mov x9, sp\n\t"
		"and x9, x9, #~0xf\n\t"
		"msr sp_el0, x9\n\t"
		"msr spsel, #0\n\t"
		"mov x0, %0\n\t"
		"str x0, [%1]\n\t"
		"1: b 1b\n\t"
		: : "r"((__u64)hyperlight_dispatch_function),
		    "r"(HL_IO_PAGE_GVA + 8 * HYPERLIGHT_PORT_HALT),
		    "r"(&hl_halt_tpidr_el0)
		: "x0", "x9", "memory"
	);
#endif
	__builtin_unreachable();
}

/* Set just before the boot halt; later entries are calls or snapshot
 * checkpoints.
 */
static int hl_booted;

int hyperlight_booted(void)
{
	return hl_booted;
}

/*
 * The halt that ends initialisation.  Hyperlight takes the guest as it
 * leaves this entry for the boot snapshot. Report initialization complete
 * through the mailbox without resetting live queues: the host generates
 * bootstrap images separately, and may continue this source guest.
 */
void __noreturn hyperlight_halt_boot_done(void)
{
	/* A boot that overflowed its stack fails here, as the boot, rather
	 * than at the first entry after it.  The host still takes host calls,
	 * so the report goes the console's usual way.
	 */
	if (unlikely(!hyperlight_boot_stack_intact()))
		hyperlight_boot_stack_crash();
	/* Interrupts off from here to the halt so no handler posts to G2H
	 * after initialization is reported complete.
	 */
	uk_lcpu_disable_irq();
	/* The host refuses the boot on a mailbox left pending; this says
	 * why, through DebugPrint: a failed checkpoint leaves G2H unusable.
	 */
	if (hl_transport_checkpoint() < 0)
		uk_pr_err("transport: cannot ready the rings for the boot snapshot\n");
	hl_booted = 1;
	hyperlight_halt_to_host();
}

/* ── Exit status ─────────────────────────────────────────────────── */

/* The exit status ukboot is shutting down with, captured from the term
 * context on the way down.  Term handlers run in reverse init order, so
 * this one is registered at the platform class to run after the library
 * handlers: posix-process's (a late initcall) has by then replaced
 * main()'s return value with the init process's exit status, which is
 * the one that matters under the elfloader, where main() never returns.
 */
static int hl_exit_code;

static int hl_exit_init(struct uk_init_ctx *ictx __unused)
{
	return 0;
}

static void hl_record_exit(struct uk_term_ctx *tctx)
{
	hl_exit_code = tctx->exit_code;
}

uk_plat_initcall(hl_exit_init, hl_record_exit);

/* Tell the host the process is gone and with what status: the `Exited`
 * host function, sent by every kernel on this platform, whether or not
 * it runs the step model.  Best-effort, like the step model's events: a
 * host without the function reads the halt as an exit of unknown status.
 */
static void hyperlight_report_exit(void)
{
	struct hl_param p[1];
	__s32 out;

	/* A call the process returned from before exiting has not been
	 * reported yet: that goes out with a Yield, and none follows.
	 */
	hyperlight_step_flush();
	p[0].type = HL_PV_HLINT;
	p[0].i32_val = hl_exit_code;
	(void)hl_hcall_int("Exited", p, 1, &out);
}

static int hyperlight_shutdown(void)
{
	/*
	 * A halt in the middle of a guest function call (the workload's
	 * main thread exited and ukboot is shutting the system down, under
	 * the step pump or not) completes that call with an empty byte vector too,
	 * so the host reads a clean exit rather than a truncated call; a
	 * halt before boot has ended (a program that exits during it) is
	 * the end of boot.  The report goes first: it is a host call, and
	 * none can follow the result.
	 *
	 * The boot stack's canary is checked before either: the init thread,
	 * whose stack it is, usually runs the shutdown (without
	 * LIBPOSIX_PROCESS, nolibc's exit() runs it on the exiting thread),
	 * and a native main() without LIBUKBOOT_MAINTHREAD that ran the stack
	 * down during a call ends here, where the call would otherwise end
	 * cleanly.  A shutdown runs from guest code, inside a call's entry or
	 * during boot, where host calls are taken, so the report goes the
	 * console's usual way.  One reached by a crash under the reboot crash
	 * action, in an entry that may be a checkpoint, finds the transport
	 * already abandoned or the canary already checked.
	 */
	if (unlikely(!hyperlight_boot_stack_intact()))
		hyperlight_boot_stack_crash();
	hyperlight_report_exit();
	if (!hyperlight_booted())
		hyperlight_halt_boot_done();
	hyperlight_dispatch_push_empty_result();
	hyperlight_halt_to_host();
}

/* Port 102 is Abort.  Since Hyperlight 0.17 the word carries up to three
 * bytes of an abort message: the low byte is their count, the next ones
 * the bytes, and 0xFF ends the message and stops the vCPU.  A bare 0xFF
 * reads as "three zero bytes", the host resumes the guest, and execution
 * falls off the end of this function into whatever follows it: a crash
 * turned into a busy loop.  One byte, the terminator.
 */
static int hyperlight_crash(void)
{
	hyperlight_out32(102, 0x0000FF01);
	__builtin_unreachable();
}

/* The crash for a boot stack canary found overwritten, at any of its
 * checks (setup.c): the report, then the abort, without UK_CRASH.  With
 * LIBUKDEBUG_CRASH_ACTION_REBOOT, UK_CRASH ends in uk_pm_sysrestart(),
 * which is hyperlight_shutdown(); that checks the canary again, finds it
 * gone, and would crash again, for good.
 */
void __noreturn hyperlight_boot_stack_crash(void)
{
	uk_pr_crit("Boot stack canary overwritten (stack overflow?)\n");
	hyperlight_crash();
	__builtin_unreachable();
}

static const struct uk_pm_ops hyperlight_pm_ops = {
	.syshalt    = hyperlight_shutdown,
	.sysrestart = hyperlight_shutdown,
	.syscrash   = hyperlight_crash,
};

/*
 * LCPU halt_irq — called by the cooperative scheduler's idle thread
 * when no thread has a timed wakeup (wake_up_time == 0).
 * Poll hostsock to discover ready sockets and wake blocked threads.
 */
static void hyperlight_halt_irq(void)
{
	/* Under a step pump the idle thread yields the vCPU back to the
	 * host here (and at boot, the first idle hands it over).  Only a
	 * kernel without the step model falls through to the busy-wait.
	 */
	if (hyperlight_step_halt(0))
		return;

	uk_pal_enable_irq();
#ifdef CONFIG_LIBHOSTSOCK
	hostsock_rescan_events();
#endif
	uk_arch_spinwait();
}

static const struct uk_lcpu_pm_ops hyperlight_lcpu_pm_ops = {
	.halt_irq = hyperlight_halt_irq,
};

static int hyperlight_register_pm_ops(struct ukplat_bootinfo __unused *bi)
{
	int rc;

	rc = uk_pm_ops_register(&hyperlight_pm_ops);
	if (rc)
		return rc;
	return uk_lcpu_pm_ops_register(&hyperlight_lcpu_pm_ops);
}

/* After plat/native's registration, which runs at UK_PRIO_EARLIEST too:
 * the later one wins, and native's halt_irq is `sti; hlt`, which under
 * Hyperlight is not an idle wait but the guest halting for good -- the
 * host reads the hlt as the entry completing, from the middle of the
 * idle loop.  Only the untimed idle reaches the hook (the timed one calls
 * time_block_until() directly), so a guest with a timer pending never
 * noticed.
 */
UK_BOOT_EARLYTAB_ENTRY(hyperlight_register_pm_ops,
		       UK_PRIO_AFTER(UK_PRIO_EARLIEST));
