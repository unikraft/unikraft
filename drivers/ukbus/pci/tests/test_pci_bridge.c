/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/arch/util.h>
#include <uk/bus/pci.h>
#include <uk/test.h>

#define TESTDEV_VENDOR	0x1b36
#define TESTDEV_DEVICE	0x0005

/* These slots are set by the QEMU guest fixture. */
#define ROOT_DEVICE_SLOT	9
#define ROOT_BRIDGE_SLOT	10
#define NESTED_BRIDGE_SLOT	2
#define DOWNSTREAM_DEVICE_SLOT	3

static const struct pci_device *seen[4];
static unsigned int seen_count;

static int record_testdev(struct pci_device *dev)
{
	if (seen_count >= ARRAY_SIZE(seen))
		return -ENOSPC;

	seen[seen_count++] = dev;
	return 0;
}

static const struct pci_device_id testdev_ids[] = {
	{ PCI_DEVICE_ID(TESTDEV_VENDOR, TESTDEV_DEVICE) },
	{ PCI_ANY_DEVICE_ID },
};

static struct pci_driver testdev_driver = {
	.device_ids = testdev_ids,
	.add_dev = record_testdev,
};

PCI_REGISTER_DRIVER(&testdev_driver);

static unsigned int count_testdev(__u8 bus, __u8 slot, __u8 function)
{
	unsigned int count = 0;

	for (unsigned int i = 0; i < seen_count; i++) {
		const struct pci_address *addr = &seen[i]->addr;

		if (addr->bus == bus && addr->devid == slot &&
		    addr->function == function)
			count++;
	}
	return count;
}

static __u8 firmware_secondary_bus(__u8 bus, __u8 slot)
{
	__u32 config_addr = PCI_ENABLE_BIT | ((__u32)bus << PCI_BUS_SHIFT) |
			    ((__u32)slot << PCI_DEVICE_SHIFT) |
			    (PCI_CONFIG_SECONDARY_BUS & ~3U);

	uk_arch_x86_64_outl(PCI_CONFIG_ADDR, config_addr);
	return uk_arch_x86_64_inb(PCI_CONFIG_DATA +
				(PCI_CONFIG_SECONDARY_BUS & 3U));
}

UK_TESTCASE(x86_pci_bridge, root_bus)
{
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(0, ROOT_DEVICE_SLOT, 0), 1);
}

UK_TESTCASE(x86_pci_bridge, nested_bridges)
{
	__u8 first = firmware_secondary_bus(0, ROOT_BRIDGE_SLOT);
	__u8 second = firmware_secondary_bus(first, NESTED_BRIDGE_SLOT);

	UK_TEST_EXPECT(first != 0 && first != 0xff);
	UK_TEST_EXPECT(second != 0 && second != 0xff && second != first);
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(first, DOWNSTREAM_DEVICE_SLOT, 0),
			       1);
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(second, DOWNSTREAM_DEVICE_SLOT, 0),
			       1);
}

uk_testsuite_register(x86_pci_bridge, NULL);
