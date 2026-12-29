/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <uk/atomic.h>
#include <uk/paging.h>
#include <uk/posix-fdtab.h>
#include <uk/test.h>
#include <uk/vmem/process.h>

#define PAGE UK_PAGING_PAGE_SIZE
#define FILE_PATH CONFIG_LIBPOSIX_MMAP_FILE_TEST_DIR "/.uk-test-file-cow"

static void select_vas(struct uk_vas *vas)
{
	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot switch file mmap test address space\n");
}

UK_TESTCASE(posix_mmap_file_cow, clones_resident_file_pages)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_vas *src = NULL, *dst = NULL, *next = NULL;
	unsigned char *private, value;
#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED && CONFIG_LIBUKPOD_DEFAULT_EAGER
	unsigned char *shared;
#endif
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__pte_t pte;
	int fd, rc;

	fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		return;
	rc = ftruncate(fd, 3 * PAGE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	UK_TEST_EXPECT_SNUM_EQ(pwrite(fd, "A", 1, PAGE), 1);
	UK_TEST_EXPECT_SNUM_EQ(pwrite(fd, "B", 1, 2 * PAGE), 1);

	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	select_vas(src);
	private = mmap(NULL, 2 * PAGE, PROT_NONE, MAP_PRIVATE, fd, PAGE);
	UK_TEST_EXPECT(private != MAP_FAILED);
	if (private == MAP_FAILED)
		goto out;
	rc = uk_paging_pt_walk(src->pt, (__vaddr_t)private, &level, NULL, &pte);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc)
		UK_TEST_EXPECT(!UK_PAGING_PT_Lx_PTE_PRESENT(pte, level));

	rc = mprotect(private, PAGE, PROT_READ | PROT_WRITE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'A');
	uk_store_n(private, 'P');

#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED && CONFIG_LIBUKPOD_DEFAULT_EAGER
	shared = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED,
		      fd, PAGE);
	UK_TEST_EXPECT(shared != MAP_FAILED);
	if (shared == MAP_FAILED)
		goto out;
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(shared), 'A');
#endif

	select_vas(kernel);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	select_vas(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'P');
	uk_store_n(private, 'C');
	rc = mprotect(private + PAGE, PAGE, PROT_READ);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc)
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private + PAGE), 'B');

#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED && CONFIG_LIBUKPOD_DEFAULT_EAGER
	uk_store_n(shared, 'S');
	UK_TEST_EXPECT_ZERO(msync(shared, PAGE, MS_SYNC));
	UK_TEST_EXPECT_SNUM_EQ(pread(fd, &value, 1, PAGE), 1);
	UK_TEST_EXPECT_SNUM_EQ(value, 'S');
#else
	value = 'S';
	UK_TEST_EXPECT_SNUM_EQ(pwrite(fd, &value, 1, PAGE), 1);
#endif
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'C');
	UK_TEST_EXPECT_ZERO(madvise(private, PAGE, MADV_DONTNEED));

	/* Clone the prepared resident page before its first translation. */
	select_vas(kernel);
	rc = uk_vas_clone_process(dst, &next);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	select_vas(next);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'S');
	uk_store_n(private, 'G');
	select_vas(dst);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'S');
	select_vas(src);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'P');
#if CONFIG_LIBPOSIX_FDIO_VMA_SHARED && CONFIG_LIBUKPOD_DEFAULT_EAGER
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(shared), 'S');
#endif

out:
	select_vas(kernel);
	if (next)
		uk_vas_put(next);
	if (dst)
		uk_vas_put(dst);
	if (src)
		uk_vas_put(src);
	UK_TEST_EXPECT_ZERO(close(fd));
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

UK_TESTCASE(posix_mmap_file_cow, copies_untranslated_page_on_write)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	unsigned char *private;
	int fd, rc;

	fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		return;
	rc = ftruncate(fd, PAGE);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(pwrite(fd, "AB", 2, 0), 2);

	for (int none = 0; none < 2; none++) {
		src = NULL;
		dst = NULL;
		rc = uk_vas_create_process(kernel->a, &src);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			break;
		select_vas(src);
		private = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE,
			       fd, 0);
		UK_TEST_EXPECT(private != MAP_FAILED);
		if (private == MAP_FAILED)
			goto next;
		/* Both calls leave the page resident without a translation */
		if (none)
			rc = mprotect(private, PAGE, PROT_NONE);
		else
			rc = madvise(private, PAGE, MADV_DONTNEED);
		UK_TEST_EXPECT_ZERO(rc);
		rc = uk_vas_clone_process(src, &dst);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto next;
		rc = mprotect(private, PAGE, PROT_READ | PROT_WRITE);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto next;
		uk_store_n(private, 'W');
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'W');
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private + 1), 'B');
		uk_store_n(private + 1, 'X');

		select_vas(dst);
		rc = mprotect(private, PAGE, PROT_READ | PROT_WRITE);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto next;
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private), 'A');
		UK_TEST_EXPECT_SNUM_EQ(uk_load_n(private + 1), 'B');
next:
		select_vas(kernel);
		if (dst)
			uk_vas_put(dst);
		uk_vas_put(src);
	}
	UK_TEST_EXPECT_ZERO(close(fd));
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

struct read_probe {
	unsigned char value;
	bool fail;
	unsigned int reads;
};

static ssize_t probe_read(const struct uk_file *f, const struct iovec *iov,
			  size_t iovcnt __unused, size_t off __unused,
			  long flags __unused)
{
	struct read_probe *probe = f->node;

	probe->reads++;
	if (probe->fail)
		return -EIO;
	memset(iov[0].iov_base, probe->value, iov[0].iov_len);
	return iov[0].iov_len;
}

static void probe_release(const struct uk_file *f __unused,
			  int what __unused)
{
}

UK_TESTCASE(posix_mmap_file_cow, read_failure_leaves_private_data)
{
	struct uk_vas *kernel = uk_vas_get_kernel(), *vas = NULL;
	struct read_probe probe = { .value = 'a' };
	struct uk_file_state state = UK_FILE_STATE_INIT_VALUE(state);
	uk_file_refcnt ref = UK_FILE_REFCNT_INIT_VALUE(ref);
	const struct uk_file_ops ops = { .read = probe_read };
	const struct uk_file file = {
		.node = &probe, .state = &state, .refcnt = &ref,
		.ops = &ops, ._release = probe_release,
	};
	unsigned char *mapping;
	unsigned int reads;
	int fd, rc;

	fd = uk_fdtab_open(&file, O_RDONLY);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		goto out;
	rc = uk_vas_create_process(kernel->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	select_vas(vas);
	mapping = mmap(NULL, PAGE, PROT_NONE, MAP_PRIVATE, fd, 0);
	UK_TEST_EXPECT(mapping != MAP_FAILED);
	if (mapping == MAP_FAILED)
		goto out;
	reads = probe.reads;
	UK_TEST_EXPECT_SNUM_EQ(reads, 1);
	probe.fail = true;
	rc = mprotect(mapping, PAGE, PROT_READ | PROT_WRITE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'a');
	uk_store_n(mapping, 'p');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, reads);

	rc = madvise(mapping, PAGE, MADV_DONTNEED);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EIO);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'p');

	probe.fail = false;
	probe.value = 'b';
	UK_TEST_EXPECT_ZERO(madvise(mapping, PAGE, MADV_DONTNEED));
	reads = probe.reads;
	probe.fail = true;
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'b');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, reads);
out:
	select_vas(kernel);
	if (vas)
		uk_vas_put(vas);
	if (fd >= 0)
		UK_TEST_EXPECT_ZERO(close(fd));
	uk_file_release(&file);
}

uk_testsuite_prio(posix_mmap_file_cow, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
