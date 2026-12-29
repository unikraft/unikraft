/* SPDX-License-Identifier: BSD-3-Clause */

#include <stdbool.h>

#include <uk/test.h>

#include "../virtiofs-iomem-transfer.h"

#define PAGE UK_PAGING_PAGE_SIZE

struct transfer_probe {
	unsigned char *buffer;
	size_t offset;
	size_t length;
	size_t step;
	size_t done;
	bool write;
};

static ssize_t short_transfer(void *arg, size_t offset, const struct iovec *iov)
{
	struct transfer_probe *probe = arg;
	size_t count;

	/* Reject a wrong address before touching its contents. */
	if (offset != probe->offset + probe->done ||
	    iov->iov_base != probe->buffer + probe->done)
		return -EFAULT;
	count = MIN(probe->step,
		    MIN(iov->iov_len, probe->length - probe->done));
	for (size_t i = 0; i < count; i++) {
		unsigned char *byte = &probe->buffer[probe->done + i];
		const unsigned char value = (probe->done + i) % 251 + 1;

		if (!probe->write)
			*byte = value;
		else if (*byte != value)
			return -EIO;
	}
	probe->done += count;
	return count;
}

UK_TESTCASE(virtiofs_iomem, write_short_at_nonzero_offset)
{
	static unsigned char buffer[2 * PAGE];
	struct transfer_probe probe = {
		.buffer = buffer, .offset = PAGE, .length = PAGE,
		.step = PAGE / 2, .write = true,
	};
	ssize_t result;

	for (size_t i = 0; i < PAGE; i++)
		buffer[i] = i % 251 + 1;
	result = virtiofs_iomem_writeback(buffer, 1, 1, 2 * PAGE,
					  short_transfer, &probe);
	UK_TEST_EXPECT_SNUM_EQ(result, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.done, PAGE);
}

UK_TESTCASE(virtiofs_iomem, read_short_and_zero_eof_padding)
{
	static unsigned char buffer[3 * PAGE];
	struct transfer_probe probe = {
		.buffer = buffer, .offset = 2 * PAGE, .length = 3, .step = 2,
	};
	ssize_t result;

	memset(buffer, 9, PAGE);
	result = virtiofs_iomem_pagein(buffer, 1, UK_PAGING_PADDR_INV, 2,
				       2 * PAGE + 3, short_transfer, &probe);
	UK_TEST_EXPECT_SNUM_EQ(result, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.done, 3);
	UK_TEST_EXPECT_SNUM_EQ(buffer[2], 3);
	UK_TEST_EXPECT_ZERO(buffer[3]);
	UK_TEST_EXPECT_ZERO(buffer[PAGE - 1]);
}

UK_TESTCASE(virtiofs_iomem, write_partial_last_page)
{
	static unsigned char buffer[PAGE];
	struct transfer_probe probe = {
		.buffer = buffer, .length = 3, .step = 2, .write = true,
	};
	ssize_t result;

	buffer[0] = 1;
	buffer[1] = 2;
	buffer[2] = 3;
	result = virtiofs_iomem_writeback(buffer, 1, 0, 3,
					  short_transfer, &probe);
	UK_TEST_EXPECT_SNUM_EQ(result, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.done, 3);
}

UK_TESTCASE(virtiofs_iomem, write_without_progress)
{
	static unsigned char buffer[PAGE];
	struct transfer_probe probe = {
		.buffer = buffer, .step = 2, .write = true,
	};
	ssize_t result;

	result = virtiofs_iomem_writeback(buffer, 1, 0, PAGE,
					  short_transfer, &probe);
	UK_TEST_EXPECT_SNUM_EQ(result, -EIO);
}

uk_testsuite_prio(virtiofs_iomem, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
