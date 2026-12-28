/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <fcntl.h>
#include <uk/errptr.h>
#include <uk/posix-fdio.h>
#include <uk/posix-vfs.h>
#include <uk/test.h>

UK_TESTCASE(vfs_fstab_shm, creates_and_shares_an_object_under_devshm)
{
	static const char path[] = "/dev/shm/.uk-test-fstab";
	static const char payload[] = "shared memory object";
	struct uk_ofile *writer, *reader;
	struct stat st;
	char data[sizeof(payload)] = { 0 };

	writer = uk_sys_open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
	UK_TEST_EXPECT(!PTRISERR(writer));
	if (PTRISERR(writer))
		return;

	UK_TEST_EXPECT_SNUM_EQ(uk_sys_write(writer, payload, sizeof(payload)),
			       sizeof(payload));
	reader = uk_sys_open(path, O_RDONLY, 0);
	UK_TEST_EXPECT(!PTRISERR(reader));
	if (!PTRISERR(reader)) {
		UK_TEST_EXPECT_SNUM_EQ(uk_sys_read(reader, data, sizeof(data)),
				       sizeof(data));
		UK_TEST_EXPECT_BYTES_EQ(data, payload, sizeof(data));
		uk_ofile_release(reader);
	}
	UK_TEST_EXPECT_ZERO(uk_sys_unlink(path));
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_stat(path, &st), -ENOENT);
	uk_ofile_release(writer);
}

uk_testsuite_register(vfs_fstab_shm, NULL);
