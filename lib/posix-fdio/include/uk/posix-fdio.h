/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* File I/O and control */

#ifndef __UK_POSIX_FDIO_H__
#define __UK_POSIX_FDIO_H__

#include <sys/stat.h>
#include <sys/time.h>

#include <uk/posix-fd.h>

/* Utils */

/**
 * Copy info out of a struct statx and into a struct stat.
 *
 * Fields whose bits are present in `statxbuf->stx_mask` will be copied over,
 * all others will be left untouched.
 */
void uk_fdio_statx_cpyout(struct stat *statbuf,
			  const struct uk_statx *statxbuf);

/* Internal syscalls */
/* I/O */

ssize_t uk_sys_preadv(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		      off_t offset);

ssize_t uk_sys_pread(struct uk_ofile *of, void *buf, size_t count,
		     off_t offset);

ssize_t uk_sys_readv(struct uk_ofile *of, const struct iovec *iov, int iovcnt);

ssize_t uk_sys_read(struct uk_ofile *of, void *buf, size_t count);

/* Wait for an I/O operation that has made no progress. */
int uk_sys_wait_io(const struct uk_file *file, uk_pollevent events);

/* Initialize once per I/O operation and retain across its retries. */
struct uk_sys_io_wait {
	__nsec deadline;
	bool initialized;
};

int uk_sys_wait_io_retry(const struct uk_file *file, uk_pollevent events,
			 struct uk_sys_io_wait *wait);

ssize_t uk_sys_preadv2(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		       off_t offset, int flags);

ssize_t uk_sys_pwritev(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		       off_t offset);

ssize_t uk_sys_pwrite(struct uk_ofile *of, const void *buf, size_t count,
		  off_t offset);

ssize_t uk_sys_writev(struct uk_ofile *of, const struct iovec *iov, int iovcnt);

ssize_t uk_sys_write(struct uk_ofile *of, const void *buf, size_t count);

ssize_t uk_sys_pwritev2(struct uk_ofile *of, const struct iovec *iov,
			int iovcnt, off_t offset, int flags);


off_t uk_sys_lseek(struct uk_ofile *of, off_t offset, int whence);

ssize_t uk_sys_sendfile(struct uk_ofile *outof, struct uk_ofile *inof,
			off_t *offset, size_t count);
/* Metadata */

int uk_sys_fstat(struct uk_ofile *of, struct stat *statbuf);

int uk_sys_fstatx(struct uk_ofile *of, unsigned int mask,
		  struct uk_statx *statxbuf);

int uk_sys_fchmod(struct uk_ofile *of, mode_t mode);

int uk_sys_fchown(struct uk_ofile *of, uid_t owner, gid_t group);

int uk_sys_futimes(struct uk_ofile *of, const struct timeval *tv);

int uk_sys_futimens(struct uk_ofile *of, const struct timespec *times);

/* Control */

int uk_sys_ioctl(struct uk_ofile *of, int cmd, void *arg);

int uk_sys_fcntl(struct uk_ofile *of, int cmd, unsigned long arg);

int uk_sys_flock(struct uk_ofile *of, int cmd);

int uk_sys_fsync(struct uk_ofile *of);

int uk_sys_fdatasync(struct uk_ofile *of);

int uk_sys_ftruncate(struct uk_ofile *of, off_t len);

int uk_sys_fallocate(struct uk_ofile *of, int mode, off_t offset, off_t len);

int uk_sys_fadvise(struct uk_ofile *of, off_t offset, off_t len, int advice);

#endif /* __UK_POSIX_FDIO_H__ */
