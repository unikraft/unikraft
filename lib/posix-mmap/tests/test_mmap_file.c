/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <uk/file.h>
#include <uk/paging.h>
#include <uk/test.h>
#include <uk/vmem.h>

#define PAGE UK_PAGING_PAGE_SIZE
#define FILE_PATH CONFIG_LIBPOSIX_MMAP_FILE_TEST_DIR "/.uk-test-file-mmap"

UK_TESTCASE(posix_mmap_file, shared_alias_and_truncation)
{
	unsigned char *rw = MAP_FAILED, *alias = MAP_FAILED;
	unsigned char value = 0;
	int fd, rc, truncated = -1;

	fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		return;

	rc = ftruncate(fd, 3 * PAGE - 1);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	rw = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_POPULATE, fd, PAGE);
	alias = mmap(NULL, 2 * PAGE, PROT_NONE, MAP_SHARED, fd, PAGE);
	UK_TEST_EXPECT(rw != MAP_FAILED);
	UK_TEST_EXPECT(alias != MAP_FAILED);
	if (rw == MAP_FAILED || alias == MAP_FAILED)
		goto out;

	rc = mprotect(alias, 2 * PAGE, PROT_READ);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	rw[0] = 17;
	rw[PAGE - 1] = 23;
	rw[PAGE] = 42;
	UK_TEST_EXPECT_SNUM_EQ(alias[0], 17);
	UK_TEST_EXPECT_ZERO(madvise(alias, 2 * PAGE, MADV_DONTNEED));
	UK_TEST_EXPECT_SNUM_EQ(alias[PAGE], 42);
	UK_TEST_EXPECT_ZERO(alias[2 * PAGE - 1]);
	UK_TEST_EXPECT_ZERO(msync(rw, 2 * PAGE, MS_SYNC));
	UK_TEST_EXPECT_SNUM_EQ(pread(fd, &value, 1, 2 * PAGE), 1);
	UK_TEST_EXPECT_SNUM_EQ(value, 42);

	UK_TEST_EXPECT_ZERO(ftruncate(fd, 2 * PAGE - 1));
	UK_TEST_EXPECT_ZERO(alias[PAGE - 1]);
	UK_TEST_EXPECT_ZERO(alias[PAGE]);
	rw[PAGE - 1] = 99;
	rw[PAGE] = 99;
	UK_TEST_EXPECT_ZERO(msync(rw, 2 * PAGE, MS_SYNC));
	UK_TEST_EXPECT_ZERO(pread(fd, &value, 1, 2 * PAGE - 1));
	UK_TEST_EXPECT_ZERO(ftruncate(fd, 3 * PAGE - 1));
	UK_TEST_EXPECT_ZERO(alias[PAGE - 1]);
	UK_TEST_EXPECT_ZERO(alias[PAGE]);
	rw[PAGE] = 71;
	UK_TEST_EXPECT_SNUM_EQ(alias[PAGE], 71);

	truncated = open(FILE_PATH, O_WRONLY | O_TRUNC);
	UK_TEST_EXPECT_SNUM_GE(truncated, 0);
	if (truncated >= 0) {
		UK_TEST_EXPECT_ZERO(alias[0]);
		UK_TEST_EXPECT_ZERO(alias[PAGE]);
	}
out:
	if (truncated >= 0)
		UK_TEST_EXPECT_ZERO(close(truncated));
	if (alias != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(alias, 2 * PAGE));
	if (rw != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(rw, 2 * PAGE));
	UK_TEST_EXPECT_ZERO(close(fd));
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

UK_TESTCASE(posix_mmap_file, shared_memory_identity)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned char *first = MAP_FAILED, *second = MAP_FAILED;
	unsigned char *private = MAP_FAILED;
	struct uk_vma_shared_id a, b;
	bool shared;
	int fd, rc;

	fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		return;
	rc = ftruncate(fd, 3 * PAGE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto out;
	first = mmap(NULL, 3 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
	second = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED,
		      fd, PAGE);
	private = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
	UK_TEST_EXPECT(first != MAP_FAILED);
	UK_TEST_EXPECT(second != MAP_FAILED);
	UK_TEST_EXPECT(private != MAP_FAILED);
	if (first == MAP_FAILED || second == MAP_FAILED ||
	    private == MAP_FAILED)
		goto out;

	shared = uk_vma_shared_id(vas, (__vaddr_t)private, &a);
	UK_TEST_EXPECT(!shared);
	shared = uk_vma_shared_id(vas, (__vaddr_t)&first[2 * PAGE + 4], &a) &&
		 uk_vma_shared_id(vas, (__vaddr_t)&second[PAGE + 4], &b);
	UK_TEST_EXPECT(shared);
	if (!shared)
		goto out;
	UK_TEST_EXPECT(a.memory == b.memory);
	UK_TEST_EXPECT(a.offset == b.offset);

	/* Both mappings keep the page while the file is shorter. */
	UK_TEST_EXPECT_ZERO(ftruncate(fd, PAGE));
	UK_TEST_EXPECT_ZERO(ftruncate(fd, 3 * PAGE));
	UK_TEST_EXPECT_ZERO(munmap(first, PAGE));
	shared = uk_vma_shared_id(vas, (__vaddr_t)&first[2 * PAGE + 4], &b);
	UK_TEST_EXPECT(shared && a.offset == b.offset);
	shared = uk_vma_shared_id(vas, (__vaddr_t)&second[4], &b);
	UK_TEST_EXPECT(shared && a.offset != b.offset);
out:
	if (private != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(private, PAGE));
	if (second != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(second, 2 * PAGE));
	if (first != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(first, 3 * PAGE));
	UK_TEST_EXPECT_ZERO(close(fd));
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

/* Mapping a file again must not change the identity that others already use. */
UK_TESTCASE(posix_mmap_file, identity_of_reopened_file)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_vma_shared_id id[3] = { };
	void *map[2] = { MAP_FAILED, MAP_FAILED };
	int fd[2] = { -1, -1 };
	int i;

	for (i = 0; i < 2; i++) {
		fd[i] = open(FILE_PATH, i ? O_RDWR : O_CREAT | O_EXCL | O_RDWR,
			     0600);
		UK_TEST_EXPECT_SNUM_GE(fd[i], 0);
		if (fd[i] < 0)
			goto out;
		UK_TEST_EXPECT_ZERO(ftruncate(fd[i], PAGE));
		map[i] = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd[i], 0);
		UK_TEST_EXPECT(map[i] != MAP_FAILED);
		if (map[i] == MAP_FAILED)
			goto out;
		UK_TEST_EXPECT(uk_vma_shared_id(vas, (__vaddr_t)map[i],
						&id[i]));
	}
	UK_TEST_EXPECT(uk_vma_shared_id(vas, (__vaddr_t)map[0], &id[2]));
	UK_TEST_EXPECT(id[0].memory == id[1].memory);
	UK_TEST_EXPECT(id[0].memory == id[2].memory);
out:
	for (i = 0; i < 2; i++) {
		if (map[i] != MAP_FAILED)
			UK_TEST_EXPECT_ZERO(munmap(map[i], PAGE));
		if (fd[i] >= 0)
			UK_TEST_EXPECT_ZERO(close(fd[i]));
	}
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

/* Another file can reuse the pages of a deleted file, but not its identity. */
UK_TESTCASE(posix_mmap_file, identity_of_deleted_file)
{
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_vma_shared_id id[2] = { };
	void *map;
	int fd, i;

	for (i = 0; i < 2; i++) {
		fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
		UK_TEST_EXPECT_SNUM_GE(fd, 0);
		if (fd < 0)
			return;
		UK_TEST_EXPECT_ZERO(ftruncate(fd, PAGE));
		map = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, 0);
		UK_TEST_EXPECT(map != MAP_FAILED);
		if (map != MAP_FAILED) {
			UK_TEST_EXPECT(uk_vma_shared_id(vas, (__vaddr_t)map,
							&id[i]));
			UK_TEST_EXPECT_ZERO(munmap(map, PAGE));
		}
		UK_TEST_EXPECT_ZERO(close(fd));
		UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
	}
	UK_TEST_EXPECT(id[0].memory != id[1].memory);
}

UK_TESTCASE(posix_mmap_file, access_errors_and_read_copy)
{
	struct uk_vas *vas = uk_vas_get_active();
	unsigned char *range = MAP_FAILED, *copy = MAP_FAILED;
	void *map;
	int fd, rc, ro = -1;

	fd = open(FILE_PATH, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT_SNUM_GE(fd, 0);
	if (fd < 0)
		return;
	UK_TEST_EXPECT_SNUM_EQ(write(fd, "A", 1), 1);
	ro = open(FILE_PATH, O_RDONLY);
	UK_TEST_EXPECT_SNUM_GE(ro, 0);
	if (ro < 0)
		goto out;

	range = mmap(NULL, 3 * PAGE, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE,
		     -1, 0);
	UK_TEST_EXPECT(range != MAP_FAILED);
	if (range == MAP_FAILED)
		goto out;
	map = mmap(range + PAGE, PAGE, PROT_READ, MAP_SHARED | MAP_FIXED,
		   ro, 0);
	UK_TEST_EXPECT_PTR_EQ(map, range + PAGE);
	if (map == MAP_FAILED)
		goto out;
	UK_TEST_EXPECT_ZERO(close(ro));
	ro = -1;
	UK_TEST_EXPECT_SNUM_EQ(range[PAGE], 'A');

	rc = mprotect(range, 2 * PAGE, PROT_READ | PROT_WRITE);
	UK_TEST_EXPECT_SNUM_EQ(rc, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EACCES);
	UK_TEST_EXPECT_ZERO(uk_vma_find(vas, (__vaddr_t)range)->attr &
			    UK_PAGING_PAGE_ATTR_PROT_WRITE);

	copy = mmap(NULL, 2 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
	UK_TEST_EXPECT(copy != MAP_FAILED);
	if (copy != MAP_FAILED) {
		UK_TEST_EXPECT_SNUM_EQ(copy[0], 'A');
		UK_TEST_EXPECT_ZERO(copy[PAGE]);
		UK_TEST_EXPECT_ZERO(msync(copy, 2 * PAGE, MS_SYNC));
		rc = mprotect(copy, PAGE, PROT_READ | PROT_WRITE);
		UK_TEST_EXPECT_SNUM_EQ(rc, -1);
		UK_TEST_EXPECT_SNUM_EQ(errno, ENOTSUP);
	}

	map = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	UK_TEST_EXPECT_PTR_EQ(map, MAP_FAILED);
	UK_TEST_EXPECT_SNUM_EQ(errno, ENXIO);
	if (map != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(map, 2 * PAGE));

	UK_TEST_EXPECT_ZERO(munmap(range + PAGE, PAGE));
	UK_TEST_EXPECT_ZERO(msync(range, 3 * PAGE, MS_ASYNC));
	UK_TEST_EXPECT_SNUM_EQ(msync(range, 3 * PAGE, MS_SYNC), -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, ENOMEM);
out:
	if (copy != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(copy, 2 * PAGE));
	if (range != MAP_FAILED)
		UK_TEST_EXPECT_ZERO(munmap(range, 3 * PAGE));
	if (ro >= 0)
		UK_TEST_EXPECT_ZERO(close(ro));
	UK_TEST_EXPECT_ZERO(close(fd));
	UK_TEST_EXPECT_ZERO(unlink(FILE_PATH));
}

static unsigned int sync_probe_calls;
static int sync_probe_result;

static int sync_probe(const struct uk_file *f __unused, int fam __unused,
		      int req __unused, uintptr_t full __unused,
		      uintptr_t arg2 __unused, uintptr_t arg3 __unused)
{
	sync_probe_calls++;
	return sync_probe_result;
}

UK_TESTCASE(posix_mmap_file, reports_saved_error_once)
{
	struct uk_file_state state = UK_FILE_STATE_INIT_VALUE(state);
	const struct uk_file_ops ops = { .ctl = sync_probe };
	const struct uk_file file = { .state = &state, .ops = &ops };

	uk_file_wlock(&file);
	uk_file_state_mmap_record_error(&state, -EIO);
	uk_file_state_mmap_record_error(&state, -EBUSY);

	/* A saved error does not replace the synchronization itself. */
	sync_probe_calls = 0;
	sync_probe_result = -ENOSPC;
	UK_TEST_EXPECT_SNUM_EQ(uk_file_mmap_sync(&file, 1), -EIO);
	UK_TEST_EXPECT_SNUM_EQ(sync_probe_calls, 1);

	/* The error of that synchronization is reported by the next one. */
	sync_probe_result = 0;
	UK_TEST_EXPECT_SNUM_EQ(uk_file_mmap_sync(&file, 1), -ENOSPC);
	UK_TEST_EXPECT_SNUM_EQ(sync_probe_calls, 2);
	UK_TEST_EXPECT_ZERO(uk_file_mmap_sync(&file, 1));
	UK_TEST_EXPECT_SNUM_EQ(sync_probe_calls, 3);
	uk_file_wunlock(&file);
}

uk_testsuite_prio(posix_mmap_file, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
