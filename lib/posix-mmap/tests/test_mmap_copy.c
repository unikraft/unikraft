/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <uk/atomic.h>
#include <uk/lcpu.h>
#include <uk/paging.h>
#include <uk/posix-fdtab.h>
#include <uk/sched.h>
#include <uk/test.h>

struct copy_probe {
	unsigned char value;
	unsigned int reads;
	/* Mapping to replace during the next read, and its file descriptor */
	void *replace;
	int fd;
	bool map_other;
	bool fail;
	bool masked;
};

static ssize_t probe_read(const struct uk_file *f, const struct iovec *iov,
			  size_t iovcnt __unused, size_t off __unused,
			  long flags __unused)
{
	struct copy_probe *probe = f->node;
	const unsigned char value = probe->value;

	probe->reads++;
	if (uk_lcpu_irqs_disabled()) {
		probe->masked = true;
		return -EWOULDBLOCK;
	}
	uk_sched_yield();
	if (probe->fail)
		return -EIO;
	if (probe->map_other) {
		void *other;

		probe->map_other = false;
		other = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ,
			     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
		if (other == MAP_FAILED)
			return -errno;
		if (munmap(other, UK_PAGING_PAGE_SIZE))
			return -errno;
		probe->value = 'X';
	}
	if (probe->replace) {
		void *page = probe->replace;

		probe->replace = NULL;
		probe->value = 'X';
		if (mmap(page, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
			 MAP_FIXED | MAP_PRIVATE, probe->fd, 0) != page)
			return -errno;
		probe->value = 'C';
	}
	memset(iov[0].iov_base, value, iov[0].iov_len);
	return iov[0].iov_len;
}

static void probe_release(const struct uk_file *f __unused,
			  int how __unused)
{
}

UK_TESTCASE(posix_mmap_copy, reloads_outside_address_space_lock)
{
	struct copy_probe probe = { .value = 'A' };
	struct uk_file_state state = UK_FILE_STATE_INIT_VALUE(state);
	uk_file_refcnt ref = UK_FILE_REFCNT_INIT_VALUE(ref);
	const struct uk_file_ops ops = { .read = probe_read };
	const struct uk_file file = {
		.node = &probe, .state = &state, .refcnt = &ref,
		.ops = &ops, ._release = probe_release,
	};
	unsigned char *mapping;
	int fd, rc;

	fd = uk_fdtab_open(&file, O_RDONLY);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		goto release;

	mapping = mmap(NULL, UK_PAGING_PAGE_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE, fd, 0);
	UK_TEST_EXPECT(mapping != MAP_FAILED);
	if (mapping == MAP_FAILED)
		goto close;
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'A');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, 1);
	uk_store_n(mapping, 'P');

	/* Other mappings may change without another read */
	probe.value = 'B';
	probe.map_other = true;
	rc = madvise(mapping, UK_PAGING_PAGE_SIZE, MADV_DONTNEED);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'B');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, 2);

	/* A page mapped during the read must not get the older contents */
	probe.value = 'A';
	probe.fd = fd;
	probe.replace = mapping;
	rc = madvise(mapping, UK_PAGING_PAGE_SIZE, MADV_DONTNEED);
	UK_TEST_EXPECT_ZERO(rc);
	probe.value = 'D';
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'C');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, 5);

	probe.fail = true;
	rc = madvise(mapping, UK_PAGING_PAGE_SIZE, MADV_DONTNEED);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EIO);
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(mapping), 'C');
	UK_TEST_EXPECT_SNUM_EQ(probe.reads, 6);
	UK_TEST_EXPECT(!probe.masked);

	UK_TEST_EXPECT_ZERO(munmap(mapping, UK_PAGING_PAGE_SIZE));
close:
	UK_TEST_EXPECT_ZERO(close(fd));
release:
	uk_file_release(&file);
}

uk_testsuite_prio(posix_mmap_copy, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
