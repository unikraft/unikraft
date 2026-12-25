/* TODO: SPDX Header */
/*
 * Authors: Simon Kuenzer <simon.kuenzer@neclab.eu>
 *          Hugo Lefeuvre <hugo.lefeuvre@neclab.eu>
 *
 * Copyright (c) 2018, NEC Europe Ltd., NEC Corporation. All rights reserved.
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
/* Some code was derived from Solo5: */
/*
 * Copyright (c) 2015-2017 Contributors as noted in the AUTHORS file
 *
 * This file is part of Solo5, a unikernel base layer.
 *
 * Permission to use, copy, modify, and/or distribute this software
 * for any purpose with or without fee is hereby granted, provided
 * that the above copyright notice and this permission notice appear
 * in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS
 * OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT,
 * NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <errno.h>
#include <string.h>
#include <uk/errptr.h>
#include <uk/print.h>
#include <uk/bus/pci.h>

#include "pci_internal.h"
#if CONFIG_ARCH_ARM_64 && CONFIG_LIBUKPAGING
#include "pci_ecam.h"
#endif

#define PCI_BAR_IO			0x1U
#define PCI_BAR_MEM_TYPE_MASK		0x6U
#define PCI_BAR_MEM_BELOW_1M		0x2U
#define PCI_BAR_MEM_64			0x4U
#define PCI_BAR_IO_ADDR_MASK		(~0x3U)
#define PCI_BAR_MEM_ADDR_MASK		(~0xfU)
#define PCI_BAR_MEM_BELOW_1M_MASK	0x000ffff0U

__spinlock pci_cfg_lock = UKARCH_SPINLOCK_INITIALIZER();

static int pci_cfg_validate(const struct pci_address *addr, __u16 offset,
			    __u8 width)
{
	if (!addr || addr->devid >= PCI_MAX_DEVICES ||
	    addr->function >= PCI_MAX_FUNCTIONS ||
	    (width != 1 && width != 2 && width != 4) ||
	    offset > 256 - width || (offset & (width - 1)))
		return -EINVAL;
	if (addr->domain)
		return -EOPNOTSUPP;
	return 0;
}

int pci_cfg_read(const struct pci_address *addr, __u16 offset, __u8 width,
		 __u32 *value)
{
	unsigned long flags;
	int rc;

	if (!value)
		return -EINVAL;
	rc = pci_cfg_validate(addr, offset, width);
	if (rc)
		return rc;
	ukplat_spin_lock_irqsave(&pci_cfg_lock, flags);
	rc = arch_pci_cfg_read(addr, offset, width, value);
	ukplat_spin_unlock_irqrestore(&pci_cfg_lock, flags);
	return rc;
}

int pci_cfg_write(const struct pci_address *addr, __u16 offset, __u8 width,
		  __u32 value)
{
	unsigned long flags;
	int rc;

	rc = pci_cfg_validate(addr, offset, width);
	if (rc)
		return rc;
	ukplat_spin_lock_irqsave(&pci_cfg_lock, flags);
	rc = arch_pci_cfg_write(addr, offset, width, value);
	ukplat_spin_unlock_irqrestore(&pci_cfg_lock, flags);
	return rc;
}

static bool pci_bar_is_64(__u32 low)
{
	return !(low & PCI_BAR_IO) &&
	       (low & PCI_BAR_MEM_TYPE_MASK) == PCI_BAR_MEM_64;
}

static int pci_bar_probe_mask(const struct pci_address *addr, __u16 offset,
			      __u32 low, __u32 high, __u32 *mask_low,
			      __u32 *mask_high)
{
	bool wide = pci_bar_is_64(low);
	__u32 command, disabled;
	int rc, restore, err;

	rc = arch_pci_cfg_read(addr, PCI_COMMAND, 2, &command);
	if (rc)
		return rc;
	disabled = command & ~PCI_COMMAND_DECODE_ENABLE;
	if (disabled != command) {
		rc = arch_pci_cfg_write(addr, PCI_COMMAND, 2, disabled);
		if (rc)
			return rc;
	}

	rc = arch_pci_cfg_write(addr, offset, 4, __U32_MAX);
	if (!rc && wide)
		rc = arch_pci_cfg_write(addr, offset + 4, 4, __U32_MAX);
	if (!rc)
		rc = arch_pci_cfg_read(addr, offset, 4, mask_low);
	if (!rc && wide)
		rc = arch_pci_cfg_read(addr, offset + 4, 4, mask_high);

	restore = wide ? arch_pci_cfg_write(addr, offset + 4, 4, high) : 0;
	err = arch_pci_cfg_write(addr, offset, 4, low);
	if (!restore)
		restore = err;
	if (disabled != command) {
		err = arch_pci_cfg_write(addr, PCI_COMMAND, 2, command);
		if (!restore)
			restore = err;
	}
	return rc ? rc : restore;
}

static int pci_bar_decode(__u32 low, __u32 high, __u32 mask_low,
			  __u32 mask_high, struct pci_bar_region *bar)
{
	__u32 attr = low & PCI_BAR_MEM_TYPE_MASK;
	bool io = low & PCI_BAR_IO;
	__u64 mask, base, size;

	if (io) {
		base = low & PCI_BAR_IO_ADDR_MASK;
		mask = mask_low & PCI_BAR_IO_ADDR_MASK;
		if (mask && !(mask & 0xffff0000U))
			mask |= 0xffff0000U;
		size = ((__u64)1 << 32) - mask;
	} else if (attr == PCI_BAR_MEM_64) {
		base = ((__u64)high << 32) | (low & PCI_BAR_MEM_ADDR_MASK);
		mask = ((__u64)mask_high << 32) |
		       (mask_low & PCI_BAR_MEM_ADDR_MASK);
		size = ~mask + 1;
	} else {
		base = low & PCI_BAR_MEM_ADDR_MASK;
		mask = mask_low & PCI_BAR_MEM_ADDR_MASK;
		if (attr == PCI_BAR_MEM_BELOW_1M) {
			base &= PCI_BAR_MEM_BELOW_1M_MASK;
			mask = (mask & PCI_BAR_MEM_BELOW_1M_MASK) | 0xfff00000U;
		}
		size = ((__u64)1 << 32) - mask;
	}
	if (!base || !mask)
		return -ENXIO;
	if (!size || (size & (size - 1)) || (base & (size - 1)))
		return -EINVAL;
	bar->base = base;
	bar->size = size;
	bar->io = io;
	return 0;
}

static int pci_bar_read(const struct pci_address *addr, __u8 index,
			struct pci_bar_region *bar)
{
	__u16 offset = PCI_BASE_ADDRESS_0 + index * 4;
	__u32 hdr, low, high = 0, mask_low, mask_high = 0;
	unsigned int limit, i;
	int rc;

	rc = arch_pci_cfg_read(addr, PCI_HEADER_TYPE, 1, &hdr);
	if (rc)
		return rc;
	if (hdr == 0xff)
		return -ENODEV;
	hdr &= ~PCI_HEADER_MULTI_FUNC;
	if (hdr > 1)
		return -EOPNOTSUPP;
	limit = hdr ? 2 : 6;
	if (index >= limit)
		return -EINVAL;

	/* The upper word of a 64-bit BAR is not an independent BAR. */
	for (i = 0; i < index; i++) {
		rc = arch_pci_cfg_read(addr, PCI_BASE_ADDRESS_0 + i * 4,
				       4, &low);
		if (rc)
			return rc;
		if (pci_bar_is_64(low))
			i++;
	}
	if (i != index)
		return -EINVAL;
	rc = arch_pci_cfg_read(addr, offset, 4, &low);
	if (rc)
		return rc;
	if (!(low & PCI_BAR_IO) &&
	    (low & PCI_BAR_MEM_TYPE_MASK) == PCI_BAR_MEM_TYPE_MASK)
		return -EOPNOTSUPP;
	if (pci_bar_is_64(low)) {
		if (index + 1U == limit)
			return -EINVAL;
		rc = arch_pci_cfg_read(addr, offset + 4, 4, &high);
		if (rc)
			return rc;
	}
	rc = pci_bar_probe_mask(addr, offset, low, high, &mask_low, &mask_high);
	if (rc)
		return rc;
	return pci_bar_decode(low, high, mask_low, mask_high, bar);
}

int pci_bar_get(struct pci_device *dev, __u8 index, struct pci_bar_region *bar)
{
	unsigned long flags;
	int rc;

	if (!dev || !bar || index >= 6)
		return -EINVAL;
	rc = pci_cfg_validate(&dev->addr, 0, 4);
	if (rc)
		return rc;
	ukplat_spin_lock_irqsave(&pci_cfg_lock, flags);
	rc = pci_bar_read(&dev->addr, index, bar);
	ukplat_spin_unlock_irqrestore(&pci_cfg_lock, flags);
	return rc;
}

int pci_bar_map(const struct pci_bar_region *bar, __vaddr_t *vaddr)
{
#if CONFIG_LIBUKPAGING
	__paddr_t paddr;
	__vaddr_t mapped;
#if CONFIG_ARCH_ARM_64
	int rc;
#endif
#endif

	if (!bar || !vaddr || !bar->size || !bar->base)
		return -EINVAL;
	if (bar->io)
		return -EOPNOTSUPP;

#if CONFIG_LIBUKPAGING
	paddr = bar->base;
#if CONFIG_ARCH_ARM_64
	rc = pci_ecam_translate_mem(bar->base, bar->size, &paddr);
	if (rc)
		return rc;
#endif
	mapped = uk_bus_devmap(paddr, bar->size);
	if (PTRISERR(mapped))
		return PTR2ERR(mapped);
	*vaddr = mapped;
	return 0;
#else
	return -EOPNOTSUPP;
#endif
}

static inline int pci_device_id_match(const struct pci_device_id *id0,
					const struct pci_device_id *id1)
{
	if ((id0->class_id != PCI_CLASS_ANY_ID) &&
	    (id1->class_id != PCI_CLASS_ANY_ID) &&
	    (id0->class_id != id1->class_id)) {
		return 0;
	}
	if ((id0->sub_class_id != PCI_CLASS_ANY_ID) &&
	    (id1->sub_class_id != PCI_CLASS_ANY_ID) &&
	    (id0->sub_class_id != id1->sub_class_id)) {
		return 0;
	}
	if ((id0->vendor_id != PCI_ANY_ID) &&
	    (id1->vendor_id != PCI_ANY_ID) &&
	    (id0->vendor_id != id1->vendor_id)) {
		return 0;
	}
	if ((id0->device_id != PCI_ANY_ID) &&
	    (id1->device_id != PCI_ANY_ID) &&
	    (id0->device_id != id1->device_id)) {
		return 0;
	}
	if ((id0->subsystem_vendor_id != PCI_ANY_ID) &&
	    (id1->subsystem_vendor_id != PCI_ANY_ID) &&
	    (id0->subsystem_vendor_id != id1->subsystem_vendor_id)) {
		return 0;
	}
	if ((id0->subsystem_device_id != PCI_ANY_ID) &&
	    (id1->subsystem_device_id != PCI_ANY_ID) &&
	    (id0->subsystem_device_id != id1->subsystem_device_id)) {
		return 0;
	}
	return 1;
}

static inline int pci_device_id_is_any(const struct pci_device_id *id)
{
	if ((id->class_id == PCI_CLASS_ANY_ID) &&
	    (id->sub_class_id == PCI_CLASS_ANY_ID) &&
	    (id->vendor_id == PCI_ANY_ID) &&
	    (id->device_id == PCI_ANY_ID) &&
	    (id->subsystem_vendor_id == PCI_ANY_ID) &&
	    (id->subsystem_device_id == PCI_ANY_ID)) {
		return 1;
	}
	return 0;
}

struct pci_driver *pci_find_driver(struct pci_device_id *id)
{
	struct pci_driver *drv;
	const struct pci_device_id *drv_id;

	uk_list_for_each_entry(drv, &ph.drv_list, list) {
		for (drv_id = drv->device_ids;
		     !pci_device_id_is_any(drv_id);
		     drv_id++) {
			if (pci_device_id_match(id, drv_id))
				return drv;
		}
	}
	return NULL; /* no driver found */
}

static int pci_probe(void)
{
	return arch_pci_probe(ph.a);
}


static int pci_init(struct uk_alloc *a)
{
	struct pci_driver *drv, *drv_next;
	int ret = 0;

	UK_ASSERT(a != NULL);

	ph.a = a;

	uk_list_for_each_entry_safe(drv, drv_next, &ph.drv_list, list) {
		if (drv->init) {
			ret = drv->init(a);
			if (ret == 0)
				continue;
			uk_pr_err("Failed to initialize driver %p: %d\n",
				  drv, ret);
			uk_list_del_init(&drv->list);
		}
	}

	return 0;
}

void _pci_register_driver(struct pci_driver *drv)
{
	UK_ASSERT(drv != NULL);
	uk_list_add_tail(&drv->list, &ph.drv_list);
}


/* Register this bus driver to libukbus:
 */
static struct pci_bus_handler ph = {
	.b.init = pci_init,
	.b.probe = pci_probe,
	.drv_list = UK_LIST_HEAD_INIT(ph.drv_list),
	.dev_list = UK_LIST_HEAD_INIT(ph.dev_list),
};
UK_BUS_REGISTER(&ph.b);
