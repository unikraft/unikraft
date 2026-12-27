/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <uk/test.h>
#include <uk/vmem/vma_test.h>
#include <vfscore/vma.h>

/**
 * Tests file mappings
 */
#define VMEM_TEST_FILENAME "/test_vma_file"
UK_TESTCASE(vfscore, test_vma_file)
{
	struct uk_vas *vas = uk_vmem_test_vas_init();
	unsigned char *buf;
	int fd, i, rc;
	__vaddr_t va1, va2;
	__ssz len;

	/* First create a dummy file which we can map. We fill the file with
	 * pages that start with an incrementing number. This way, we can check
	 * if we are mapping the correct offset. We also append an incomplete
	 * page of data at the end, to check if the mapping returns zeroed
	 * memory for the remainder of the page.
	 */
	fd = creat(VMEM_TEST_FILENAME, 0700);
	uk_vmem_test_bug_on(fd < 0);

	buf = malloc(UK_PAGING_PAGE_SIZE);
	uk_vmem_test_bug_on(!buf);

	memset(buf, 0xdd, UK_PAGING_PAGE_SIZE);

	for (i = 0; i < 3; i++) {
		buf[0] = (char)i;

		len = write(fd, buf, UK_PAGING_PAGE_SIZE);
		uk_vmem_test_bug_on(len != UK_PAGING_PAGE_SIZE);
	}

	buf[0] = (char)i;
	len = write(fd, buf, UK_PAGING_PAGE_SIZE / 2);
	uk_vmem_test_bug_on(len != UK_PAGING_PAGE_SIZE / 2);

	free(buf);

	/* Create the mapping */
	va1 = UK_PAGING_VADDR_ANY;

	rc = uk_vma_map_file(vas, &va1, 3 * UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_READ, 0, fd, 0);
	UK_TEST_EXPECT_ZERO(rc);

	len = uk_vmem_test_probe_r(va1, 3 * UK_PAGING_PAGE_SIZE);
	uk_vmem_test_bug_on(len != 3 * UK_PAGING_PAGE_SIZE);

	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1)), 0);
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1 + 1)), 0xdd);
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1 + UK_PAGING_PAGE_SIZE)), 1);
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1 + 2 * UK_PAGING_PAGE_SIZE)), 2);

	rc = uk_vma_set_attr(vas, va1 + 2 * UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_RW,
			     0);
	UK_TEST_EXPECT_ZERO(rc);

	UK_TEST_EXPECT_ZERO(uk_vmem_test_check_vas(vas,
		(struct uk_vmem_test_vma[]){
			{va1, va1 + 2 * UK_PAGING_PAGE_SIZE,
			 UK_PAGING_PAGE_ATTR_PROT_READ},
			{va1 + 2 * UK_PAGING_PAGE_SIZE,
			 va1 + 3 * UK_PAGING_PAGE_SIZE,
			 UK_PAGING_PAGE_ATTR_PROT_RW},
		}, 2));

	/* Unmap the first two pages of the file. Then map the last half page
	 * of the file directly after the last VMA. They should merge.
	 */
	rc = uk_vma_unmap(vas, va1, 2 * UK_PAGING_PAGE_SIZE, 0);
	UK_TEST_EXPECT_ZERO(rc);

	va2 = va1 + 3 * UK_PAGING_PAGE_SIZE;
	rc = uk_vma_map_file(vas, &va2, UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_RW,
			     0, fd, 3 * UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_ZERO(rc);

	UK_TEST_EXPECT_ZERO(uk_vmem_test_check_vas(vas,
		(struct uk_vmem_test_vma[]){
			{va1 + 2 * UK_PAGING_PAGE_SIZE,
			 va1 + 4 * UK_PAGING_PAGE_SIZE,
			 UK_PAGING_PAGE_ATTR_PROT_RW},
		}, 1));

	/* Check if we correctly read the last bits and if the remainder of the
	 * page is zeroed (we just check two bytes here).
	 */
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va2)), 3);

	va1 = va2 + UK_PAGING_PAGE_SIZE / 2 - 1;
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1)), 0xdd);
	UK_TEST_EXPECT_SNUM_EQ(*((unsigned char *)(va1 + 1)), 0x00);

	/* Clean up */
	close(fd);
	unlink(VMEM_TEST_FILENAME);

	uk_vmem_test_vas_clean(vas);
}

/**
 * Tests that dropping the pages of a file mapping reads the file again. The
 * pages must stay present because the page fault handler must not wait for the
 * file system. The mapping is longer than the buffer used for reading and
 * consists of a writable and a read-only part. The file ends in its last page.
 */
#define VMEM_TEST_DONTNEED_PAGES 20
UK_TESTCASE(vfscore, test_vma_file_dontneed)
{
	struct uk_vas *vas = uk_vmem_test_vas_init();
	const __sz len = VMEM_TEST_DONTNEED_PAGES * UK_PAGING_PAGE_SIZE;
	const __sz flen = len - UK_PAGING_PAGE_SIZE / 2;
	unsigned int i, level, present = 0, reloaded = 0;
	__vaddr_t va = UK_PAGING_VADDR_ANY;
	unsigned char *buf;
	__pte_t pte;
	int fd, rc;

	fd = open(VMEM_TEST_FILENAME, O_CREAT | O_TRUNC | O_RDWR, 0700);
	uk_vmem_test_bug_on(fd < 0);

	buf = malloc(flen);
	uk_vmem_test_bug_on(!buf);

	memset(buf, 0xdd, flen);
	uk_vmem_test_bug_on(pwrite(fd, buf, flen, 0) != (ssize_t)flen);

	rc = uk_vma_map_file(vas, &va, len, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			     fd, 0);
	UK_TEST_EXPECT_ZERO(rc);

	/* Change the private pages, also behind the end of the file */
	memset((void *)va, 0xee, len);

	rc = uk_vma_set_attr(vas, va + 18 * UK_PAGING_PAGE_SIZE,
			     2 * UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_READ, 0);
	UK_TEST_EXPECT_ZERO(rc);

	/* Give every page of the file different contents */
	for (i = 0; i < flen; i++)
		buf[i] = i / UK_PAGING_PAGE_SIZE + 1;
	uk_vmem_test_bug_on(pwrite(fd, buf, flen, 0) != (ssize_t)flen);

	rc = uk_vma_advise(vas, va, len, UK_VMA_ADV_DONTNEED, 0);
	UK_TEST_EXPECT_ZERO(rc);

	for (i = 0; i < VMEM_TEST_DONTNEED_PAGES; i++) {
		level = UK_PAGING_PAGE_LEVEL;
		rc = uk_paging_pt_walk(vas->pt, va + i * UK_PAGING_PAGE_SIZE,
				       &level, __NULL, &pte);
		if (!rc && UK_PAGING_PT_Lx_PTE_PRESENT(pte, level))
			present++;
	}
	UK_TEST_EXPECT_SNUM_EQ(present, VMEM_TEST_DONTNEED_PAGES);

	for (i = 0; i < flen; i++)
		reloaded += ((unsigned char *)va)[i] == buf[i];
	UK_TEST_EXPECT_SNUM_EQ(reloaded, flen);

	/* The rest of the last page is zeroed again */
	for (reloaded = 0; i < len; i++)
		reloaded += ((unsigned char *)va)[i] == 0;
	UK_TEST_EXPECT_SNUM_EQ(reloaded, len - flen);

	/* The attributes do not change */
	UK_TEST_EXPECT_ZERO(uk_vmem_test_check_vas(vas,
		(struct uk_vmem_test_vma[]){
			{va, va + 18 * UK_PAGING_PAGE_SIZE,
			 UK_PAGING_PAGE_ATTR_PROT_RW},
			{va + 18 * UK_PAGING_PAGE_SIZE, va + len,
			 UK_PAGING_PAGE_ATTR_PROT_READ},
		}, 2));

	/* Clean up */
	free(buf);
	close(fd);
	unlink(VMEM_TEST_FILENAME);

	uk_vmem_test_vas_clean(vas);
}

uk_testsuite_register(vfscore, NULL);
