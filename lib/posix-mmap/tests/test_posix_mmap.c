/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/mman.h>
#include <errno.h>

#include <uk/test.h>
#include <uk/list.h>
#include <uk/paging.h>
#include <uk/vmem.h>
#include <uk/falloc.h>

#define pr_info(fmt, ...)						\
	_uk_printk(UK_PRINT_KLVL_INFO, __NULL, __NULL, 0x0, fmt, ##__VA_ARGS__)

#define pm_bug_on(cond)							\
	do {								\
		if (unlikely(cond))					\
			UK_CRASH("'%s' during test execution.\n",	\
				 STRINGIFY(cond));			\
	} while (0)

static struct uk_vas *vas_init(void)
{
	struct uk_vas *vas = uk_vas_get_active();

	pm_bug_on(vas == __NULL);
	return vas;
}

static void vas_clean(struct uk_vas *vas)
{
	struct uk_vma *vma;
	int restart, rc;

	do {
		restart = 0;
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
			if (vma->name && strcmp("heap", vma->name) == 0)
				continue;

			rc = uk_vma_unmap(vas, vma->start,
					  vma->end - vma->start, 0);
			pm_bug_on(rc != 0);

			restart = 1;
			break;
		}
	} while (restart);
}

/* Return 1 if the page at address pg is in RAM, 0 otherwise */
static int page_in_ram(struct uk_vas *vas, __vaddr_t pg)
{
	int rc;
	unsigned int level;
	__pte_t pte;

	level = UK_PAGING_PAGE_LEVEL;
	rc = uk_paging_pt_walk(vas->pt, pg, &level, __NULL, &pte);

	if (unlikely(rc))
		return 0;

	return UK_PAGING_PT_Lx_PTE_PRESENT(pte, level);
}

UK_TESTCASE(posix_mmap, test_mmap)
{
	struct uk_vas *vas = vas_init();
	void *addr;
	int rc;

	addr = mmap(NULL, 2 * UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	rc = munmap(addr, 2 * UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_ZERO(rc);

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlock_prefault)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc, i;

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE * 3, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	UK_TEST_EXPECT_ZERO(page_in_ram(vas, (__vaddr_t)addr +
						UK_PAGING_PAGE_SIZE));

	addr[0] = 'A';
	rc = mlock(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(addr[0], 'A');
	for (i = 0; i < 3; i++)
		UK_TEST_EXPECT(page_in_ram(vas, (__vaddr_t)addr +
					   i * UK_PAGING_PAGE_SIZE));

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlock_errors)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc;

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE * 3, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	rc = munmap(addr + UK_PAGING_PAGE_SIZE, UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_ZERO(rc);

	errno = 0;
	rc = mlock(addr + UK_PAGING_PAGE_SIZE, UK_PAGING_PAGE_SIZE);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, ENOMEM);

	errno = 0;
	rc = mlock(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, ENOMEM);

	errno = 0;
	rc = mlock(addr, 0);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_ZERO(errno);

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlock_no_memory)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc;
	__sz invalid_len, free_mem_before;

	free_mem_before = vas->pt->fa->free_memory;
	invalid_len = free_mem_before + UK_PAGING_PAGE_SIZE;

	addr = mmap(NULL, invalid_len, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	errno = 0;
	rc = mlock(addr, invalid_len);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EAGAIN);
	UK_TEST_EXPECT_SNUM_EQ(free_mem_before, vas->pt->fa->free_memory);

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_munlock)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc;

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE * 3, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	addr[0] = 'A';
	rc = mlock(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(addr[0], 'A');

	rc = munlock(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(addr[0], 'A');

	rc = munmap(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_ZERO(rc);

	errno = 0;
	rc = munlock(addr, UK_PAGING_PAGE_SIZE * 3);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, ENOMEM);

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlock2)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc;

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE * 3, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);

	errno = 0;
	rc = mlock2(addr, UK_PAGING_PAGE_SIZE * 3, 2);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

	rc = mlock2(addr, UK_PAGING_PAGE_SIZE * 3, MLOCK_ONFAULT);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_ZERO(page_in_ram(vas, (__vaddr_t)addr));

	rc = mlock2(addr, UK_PAGING_PAGE_SIZE * 3, 0);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(page_in_ram(vas, (__vaddr_t)addr), 1);

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlockall_current)
{
	struct uk_vas *vas = vas_init();
	char *addr_normal, *addr_restricted;
	int rc;

	addr_normal = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr_normal != MAP_FAILED);

	addr_restricted = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_NONE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr_restricted != MAP_FAILED);

	errno = 0;
	rc = mlockall(0);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

	errno = 0;
	rc = mlockall(MCL_ONFAULT);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

	errno = 0;
	rc = mlockall(MCL_CURRENT);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(page_in_ram(vas, (__vaddr_t)addr_normal), 1);
	UK_TEST_EXPECT_ZERO(page_in_ram(vas, (__vaddr_t)addr_restricted));

	vas_clean(vas);
}

UK_TESTCASE(posix_mmap, test_mlockall_future)
{
	struct uk_vas *vas = vas_init();
	char *addr;
	int rc;

	rc = mlockall(MCL_FUTURE);
	UK_TEST_EXPECT_ZERO(rc);

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);
	UK_TEST_EXPECT(page_in_ram(vas, (__vaddr_t)addr));

	rc = munlockall();
	UK_TEST_EXPECT_ZERO(rc);

	addr = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	UK_TEST_EXPECT(addr != MAP_FAILED);
	UK_TEST_EXPECT_ZERO(page_in_ram(vas, (__vaddr_t)addr));

	vas_clean(vas);
}

uk_testsuite_register(posix_mmap, NULL);
