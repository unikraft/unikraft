/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/acpi.h>
#include <uk/arch/util.h>
#include <uk/bitops.h>
#include <uk/essentials.h>
#include <uk/init.h>
#include <uk/intctlr.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/pm.h>
#include <uk/print.h>

#define PM1_PWRBTN		UK_BIT(8)
#define PM1_SCI_EN		1U
#define PM1_ENABLE_OFFSET	2
#define SCI_ENABLE_TIMEOUT_NS	1000000000ULL

static struct {
	__u16 events[2];
	bool was_enabled[2];
	unsigned int irq;
	bool registered;
} button;

static int power_button_irq(void *arg __unused)
{
	bool pressed = false;

	for (unsigned int i = 0; i < ARRAY_SIZE(button.events); i++) {
		__u16 port = button.events[i];
		__u16 enable_port = port + PM1_ENABLE_OFFSET;

		if (!port || !(uk_arch_x86_64_inw(port) & PM1_PWRBTN) ||
		    !(uk_arch_x86_64_inw(enable_port) & PM1_PWRBTN))
			continue;

		/* The power button status bit is write-one-to-clear. */
		uk_arch_x86_64_outw(port, PM1_PWRBTN);
		pressed = true;
	}
	if (!pressed)
		return 0;

	uk_pm_raise_shutdown_event(UK_PM_SHUTDOWN_OP_SYSHALT);
	return 1;
}

static bool power_button_enable_sci(const struct uk_acpi_fadt *fadt)
{
	__nsec started;
	__u16 port = fadt->pm1a_ctlr_blk;

	if (uk_arch_x86_64_inw(port) & PM1_SCI_EN)
		return true;
	if (!fadt->smi_cmd || fadt->smi_cmd > 0xffff || !fadt->acpi_enable)
		return false;

	uk_arch_x86_64_outb(fadt->smi_cmd, fadt->acpi_enable);
	started = ukplat_monotonic_clock();
	while (!(uk_arch_x86_64_inw(port) & PM1_SCI_EN)) {
		if (ukplat_monotonic_clock() - started >= SCI_ENABLE_TIMEOUT_NS)
			return false;
	}
	return true;
}

static int power_button_init(struct uk_init_ctx *ctx __unused)
{
	const struct uk_acpi_fadt *fadt = uk_acpi_get_fadt();
	unsigned long flags;
	int rc;

	if (!fadt || fadt->hdr.tab_len < __offsetof(struct uk_acpi_fadt, flags)
					 + sizeof(fadt->flags))
		return 0;
	if (fadt->flags & (UK_ACPI_FADT_FLAGS_PWR_BUTTON |
			   UK_ACPI_FADT_FLAGS_HW_REDUCED))
		return 0;
	if (!fadt->sci_irq || fadt->sci_irq >= 16 || fadt->pm1_evt_sz != 4 ||
	    fadt->pm1_ctlr_sz < 2 || !fadt->pm1a_ctlr_blk ||
	    fadt->pm1a_ctlr_blk > 0xfffe || !fadt->pm1a_evt_blk ||
	    fadt->pm1a_evt_blk > 0xfffc || fadt->pm1b_evt_blk > 0xfffc)
		return 0;

	if (!power_button_enable_sci(fadt)) {
		uk_pr_warn("Could not enable ACPI SCI\n");
		return 0;
	}
	button.events[0] = fadt->pm1a_evt_blk;
	button.events[1] = fadt->pm1b_evt_blk;
	button.irq = fadt->sci_irq;
	flags = uk_lcpu_save_irqf();
	rc = uk_intctlr_irq_register(button.irq, power_button_irq, NULL);
	if (rc) {
		uk_lcpu_restore_irqf(flags);
		uk_pr_warn("Could not register ACPI SCI %u: %d\n",
			   button.irq, rc);
		return 0;
	}
	button.registered = true;

	for (unsigned int i = 0; i < ARRAY_SIZE(button.events); i++) {
		__u16 port = button.events[i];
		__u16 enable_port = port + PM1_ENABLE_OFFSET;
		__u16 enable;

		if (!port)
			continue;
		enable = uk_arch_x86_64_inw(enable_port);
		button.was_enabled[i] = enable & PM1_PWRBTN;
		uk_arch_x86_64_outw(port, PM1_PWRBTN);
		uk_arch_x86_64_outw(enable_port, enable | PM1_PWRBTN);
	}
	uk_lcpu_restore_irqf(flags);
	return 0;
}

static void power_button_term(struct uk_term_ctx *ctx __unused)
{
	unsigned long flags;

	if (!button.registered)
		return;

	flags = uk_lcpu_save_irqf();
	for (unsigned int i = 0; i < ARRAY_SIZE(button.events); i++) {
		__u16 port = button.events[i] + PM1_ENABLE_OFFSET;
		__u16 enable;

		if (!button.events[i] || button.was_enabled[i])
			continue;
		enable = uk_arch_x86_64_inw(port);
		uk_arch_x86_64_outw(port, enable & ~PM1_PWRBTN);
	}
	uk_intctlr_irq_unregister(button.irq, power_button_irq);
	button.registered = false;
	uk_lcpu_restore_irqf(flags);
}

uk_sys_initcall(power_button_init, power_button_term);
