/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef __VIRTIO_PCI_INTERNAL_H__
#define __VIRTIO_PCI_INTERNAL_H__

#include <uk/arch/types.h>
#include <uk/config.h>

struct virtio_dev;
struct pci_device;
struct uk_alloc;

#define VIRTIO_PCI_MODERN_DEVICEID_START	0x1040
#define VIRTIO_PCI_MODERN_DEVICEID_END	0x107f

int virtio_pci_irq_dispatch(struct virtio_dev *vdev, __u8 status);
#if CONFIG_LIBVIRTIO_PCI_MODERN
int virtio_pci_modern_add_dev(struct pci_device *pdev, struct uk_alloc *a);
#endif

#endif
