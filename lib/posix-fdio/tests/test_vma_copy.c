/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>

#include <uk/file.h>
#include <uk/lcpu.h>
#include <uk/paging.h>
#include <uk/posix-fd.h>
#include <uk/posix-file-vma.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/vmem.h>

#define PG		UK_PAGING_PAGE_SIZE

/* Every byte of the test file holds its page number plus `version`. Reading
 * yields like a file system that waits for a device.
 */
static struct {
	size_t size;		/* File size */
	size_t fail_at;		/* Fail reads from this offset on */
	unsigned int reads;	/* Number of reads */
	unsigned int atomic;	/* Number of reads with IRQs disabled */
	unsigned char version;
	__vaddr_t unmap;	/* Page to unmap during the next read */
} tf;

static ssize_t tf_read(const struct uk_file *f __unused,
		       const struct iovec *iov, size_t iovcnt __unused,
		       size_t off, long flags __unused)
{
	unsigned char *buf = iov[0].iov_base;
	size_t len, i;

	tf.reads++;
	if (uk_lcpu_irqs_disabled())
		tf.atomic++;
	else
		uk_sched_yield();

	if (tf.unmap) {
		uk_vma_unmap(uk_vas_get_active(), tf.unmap, PG, 0);
		tf.unmap = 0;
	}
	if (off >= tf.fail_at)
		return -EIO;
	if (off >= tf.size)
		return 0;

	len = MIN(iov[0].iov_len, tf.size - off);
	for (i = 0; i < len; i++)
		buf[i] = (off + i) / PG + tf.version;
	return len;
}

static void tf_release(const struct uk_file *f __unused, int what __unused)
{
}

static struct uk_file_state tf_state = UK_FILE_STATE_INIT_VALUE(tf_state);
static uk_file_refcnt tf_ref = UK_FILE_REFCNT_INIT_VALUE(tf_ref);
static const struct uk_file_ops tf_ops = { .read = tf_read };
static const struct uk_file tf_file = {
	.state = &tf_state,
	.refcnt = &tf_ref,
	.ops = &tf_ops,
	._release = tf_release,
};

static __vaddr_t tf_map(size_t size, __sz len, unsigned long attr,
			unsigned long flags)
{
	struct uk_ofile *of = uk_ofile_new(&tf_file, O_RDONLY, 0);
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	int rc;

	if (!of)
		return 0;

	memset(&tf, 0, sizeof(tf));
	tf.size = size;
	tf.fail_at = -1;
	tf.version = 1;
	rc = uk_fdio_map_file(uk_vas_get_active(), &vaddr, len, attr, flags,
			      of, 0);
	uk_ofile_release(of);
	return rc ? 0 : vaddr;
}

static int tf_dontneed(__vaddr_t vaddr, __sz len)
{
	return uk_vma_advise(uk_vas_get_active(), vaddr, len,
			     UK_VMA_ADV_DONTNEED, UK_VMA_FLAG_STRICT_VMA_CHECK);
}

/* Counts the bytes in a range that differ from `val` */
static size_t tf_diff(__vaddr_t vaddr, __sz len, unsigned char val)
{
	const unsigned char *p = (const unsigned char *)vaddr;
	size_t diff = 0;

	while (len--)
		diff += *p++ != val;
	return diff;
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_reads_file_again)
{
	__vaddr_t addr = tf_map(2 * PG + PG / 2, 3 * PG,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0);

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	memset((void *)addr, 'p', 3 * PG);
	tf.version = 11;

	/* Pages outside of the range keep their private contents */
	UK_TEST_EXPECT_ZERO(tf_dontneed(addr + PG, PG));
	UK_TEST_EXPECT_ZERO(tf_diff(addr, PG, 'p'));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + PG, PG, 12));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + 2 * PG, PG, 'p'));

	/* The space after the end of the file reads as zeros */
	UK_TEST_EXPECT_ZERO(tf_dontneed(addr, 3 * PG));
	UK_TEST_EXPECT_ZERO(tf_diff(addr, PG, 11));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + PG, PG, 12));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + 2 * PG, PG / 2, 13));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + 2 * PG + PG / 2, PG / 2, 0));

	UK_TEST_EXPECT_ZERO(tf.atomic);
	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr, 3 * PG, 0));
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_read_only_mapping)
{
	const __sz len = 40 * PG;
	__vaddr_t addr = tf_map(len, len, UK_PAGING_PAGE_ATTR_PROT_READ, 0);
	size_t diff = 0;
	unsigned int i;

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	tf.version = 21;
	UK_TEST_EXPECT_ZERO(tf_dontneed(addr, len));
	for (i = 0; i < 40; i++)
		diff += tf_diff(addr + i * PG, PG, 21 + i);
	UK_TEST_EXPECT_ZERO(diff);

	UK_TEST_EXPECT_ZERO(tf.atomic);
	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr, len, 0));
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_large_page)
{
	const __sz len = 1UL << 21;
	__vaddr_t addr = tf_map(len, len, UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_SIZE_2MB);

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	memset((void *)addr, 'p', len);
	tf.version = 31;
	UK_TEST_EXPECT_ZERO(tf_dontneed(addr, len));
	UK_TEST_EXPECT_ZERO(tf_diff(addr, PG, 31));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + 17 * PG, PG, 48));
	UK_TEST_EXPECT_ZERO(tf_diff(addr + len - PG, PG,
				    (unsigned char)(len / PG - 1 + 31)));

	UK_TEST_EXPECT_ZERO(tf.atomic);
	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr, len, 0));
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_read_error)
{
	__vaddr_t addr = tf_map(2 * PG, 2 * PG, UK_PAGING_PAGE_ATTR_PROT_RW, 0);

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	memset((void *)addr, 'p', 2 * PG);
	tf.fail_at = 0;
	UK_TEST_EXPECT_SNUM_EQ(tf_dontneed(addr, 2 * PG), -EIO);
	UK_TEST_EXPECT_ZERO(tf_diff(addr, 2 * PG, 'p'));

	UK_TEST_EXPECT_ZERO(tf.atomic);
	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr, 2 * PG, 0));
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_unmapped_during_read)
{
	__vaddr_t addr = tf_map(2 * PG, 2 * PG, UK_PAGING_PAGE_ATTR_PROT_RW, 0);

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	memset((void *)addr, 'p', 2 * PG);
	tf.version = 41;
	tf.unmap = addr;
	UK_TEST_EXPECT_SNUM_EQ(tf_dontneed(addr, 2 * PG), -ENOMEM);
	UK_TEST_EXPECT_ZERO(tf_diff(addr + PG, PG, 'p'));

	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr + PG, PG,
					 0));
}

UK_TESTCASE(posix_fdio_vma_copy, dontneed_next_area_unmapped)
{
	__vaddr_t addr = tf_map(2 * PG, 2 * PG, UK_PAGING_PAGE_ATTR_PROT_RW, 0);

	UK_TEST_EXPECT_NOT_ZERO(addr);
	if (!addr)
		return;

	/* Split the mapping, and unmap the second part while the first one
	 * is being read
	 */
	UK_TEST_EXPECT_ZERO(uk_vma_set_attr(uk_vas_get_active(), addr + PG, PG,
					    UK_PAGING_PAGE_ATTR_PROT_READ, 0));
	tf.version = 51;
	tf.unmap = addr + PG;
	UK_TEST_EXPECT_SNUM_EQ(tf_dontneed(addr, 2 * PG), -ENOENT);
	UK_TEST_EXPECT_ZERO(tf_diff(addr, PG, 51));

	UK_TEST_EXPECT_ZERO(uk_vma_unmap(uk_vas_get_active(), addr, PG, 0));
}

uk_testsuite_register(posix_fdio_vma_copy, NULL);
