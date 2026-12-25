/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __UKBUS_PCI_INTERNAL_H__
#define __UKBUS_PCI_INTERNAL_H__

#include <uk/bus/pci.h>
#include <uk/plat/spinlock.h>

extern __spinlock pci_cfg_lock;

int arch_pci_probe(struct uk_alloc *pha);

/* Call with pci_cfg_lock held and local interrupts disabled. */
int arch_pci_cfg_read(const struct pci_address *addr, __u16 offset, __u8 width,
		      __u32 *value);
int arch_pci_cfg_write(const struct pci_address *addr, __u16 offset, __u8 width,
		       __u32 value);

#endif /* __UKBUS_PCI_INTERNAL_H__ */
