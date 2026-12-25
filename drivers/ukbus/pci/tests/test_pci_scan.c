/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/bus/pci.h>
#include <uk/test.h>

#define TESTDEV_VENDOR	0x1b36
#define TESTDEV_DEVICE	0x0005

/* These slots are set by the QEMU guest fixture. */
#define MULTIFUNCTION_SLOT	8
#define SINGLE_FUNCTION_SLOT	9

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

UK_TESTCASE(x86_pci_scan, multifunction_with_gap)
{
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(0, MULTIFUNCTION_SLOT, 0), 1);
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(0, MULTIFUNCTION_SLOT, 1), 0);
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(0, MULTIFUNCTION_SLOT, 2), 1);
}

UK_TESTCASE(x86_pci_scan, single_function)
{
	UK_TEST_EXPECT_SNUM_EQ(count_testdev(0, SINGLE_FUNCTION_SLOT, 0), 1);
}

uk_testsuite_register(x86_pci_scan, NULL);
