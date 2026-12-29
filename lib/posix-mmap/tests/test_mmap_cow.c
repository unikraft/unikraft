/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#include <uk/atomic.h>
#if CONFIG_LIBPOSIX_PIPE
#include <uk/posix-pipe.h>
#endif /* CONFIG_LIBPOSIX_PIPE */
#include <uk/test.h>
#include <uk/vmem/process.h>

static void select_vas(struct uk_vas *vas)
{
	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot switch mmap test address space\n");
}

UK_TESTCASE(posix_mmap_cow, shared_offsets_and_first_touch)
{
	const __sz size = UK_PAGING_PAGE_SIZE;
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	unsigned int *left, *right;
	void *ptr;
	int rc;

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	select_vas(src);
	ptr = mmap(NULL, 3 * size, PROT_READ | PROT_WRITE,
		   MAP_ANONYMOUS | MAP_SHARED, -1, 0);
	UK_TEST_EXPECT(ptr != MAP_FAILED);
	if (ptr == MAP_FAILED)
		goto restore_src;
	left = ptr;
	right = (unsigned int *)((__vaddr_t)ptr + 2 * size);
	uk_store_n(left, 17);
	rc = mprotect((void *)((__vaddr_t)ptr + size), size, PROT_READ);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto restore_src;
	select_vas(kernel);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	select_vas(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(left), 17);
	uk_store_n(left, 22);
	UK_TEST_EXPECT_ZERO(uk_load_n(right));
	uk_store_n(right, 38);
	select_vas(src);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(left), 22);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(right), 38);
	uk_store_n(right, 49);
	select_vas(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(right), 49);
	select_vas(kernel);
	uk_vas_put(dst);
	goto put_src;

restore_src:
	select_vas(kernel);
put_src:
	uk_vas_put(src);
}

#if CONFIG_LIBPOSIX_PIPE
UK_TESTCASE(posix_mmap_cow, read_into_private_clone)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	unsigned char incoming = 0x28;
	unsigned char *buf;
	int fd[2];
	int rc;

	rc = uk_sys_pipe(fd, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto close_pipe;
	select_vas(src);
	buf = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	UK_TEST_EXPECT(buf != MAP_FAILED);
	if (buf == MAP_FAILED) {
		select_vas(kernel);
		goto put_src;
	}
	uk_store_n(buf, 0x73);
	select_vas(kernel);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = (int)write(fd[1], &incoming, 1);
	UK_TEST_EXPECT_SNUM_EQ(rc, 1);
	if (rc == 1) {
		select_vas(dst);
		UK_TEST_EXPECT_SNUM_EQ(read(fd[0], buf, 1), 1);
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(buf), incoming);
		select_vas(src);
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(buf), 0x73);
		select_vas(kernel);
	}
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
close_pipe:
	close(fd[0]);
	close(fd[1]);
}
#endif /* CONFIG_LIBPOSIX_PIPE */

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(posix_mmap_cow, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
