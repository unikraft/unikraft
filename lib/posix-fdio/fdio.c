/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Internal syscalls for file I/O */

#include <poll.h>

#include <uk/plat/time.h>
#include <uk/posix-fdio.h>
#include <uk/syscall.h>

#include "fdio-impl.h"

/* Stable mode bits to pass onto the read/write implementations */
#define _READ_MODEMASK (O_DIRECT | O_NOATIME)
#define _WRITE_MODEMASK (O_DIRECT | O_NOATIME | O_SYNC | O_DSYNC)


#define _buf2iov(buf, count) \
	((struct iovec){ .iov_base = (buf), .iov_len = (count) })

#define _SHOULD_BLOCK(r, m) ((r) == -EAGAIN && _IS_BLOCKING((m)))

static int wait_io(const struct uk_file *file, uk_pollevent events,
		   __nsec deadline, bool has_timeout)
{
	uk_pollevent ready;
	int ret;

	if (deadline && ukplat_monotonic_clock() >= deadline)
		return -EAGAIN;

	ret = uk_file_poll_sigintr(file, events, deadline, &ready);
	if (ret == -EINTR && !has_timeout &&
	    uk_thread_wait_signalled(uk_thread_current()))
		return -UK_SYSCALL_ERESTARTSYS;
	if (!ret && deadline && !ready)
		return -EAGAIN;
	return ret;
}

int uk_sys_wait_io(const struct uk_file *file, uk_pollevent events)
{
	bool output = events & UKFD_POLLOUT;
	int timeout;

	timeout = uk_file_ctl(file, UKFILE_CTL_FILE, UKFILE_CTL_FILE_IO_TIMEOUT,
			      output, 0, 0);
	return wait_io(file, events, 0, timeout > 0);
}

int uk_sys_wait_io_retry(const struct uk_file *file, uk_pollevent events,
			 struct uk_sys_io_wait *wait)
{
	bool output = events & UKFD_POLLOUT;
	__nsec duration = 0;
	__nsec now;
	int ret;

	if (!wait->initialized) {
		ret = uk_file_ctl(file, UKFILE_CTL_FILE,
				  UKFILE_CTL_FILE_IO_TIMEOUT, output,
				  (uintptr_t)&duration, 0);
		if (ret > 0 && duration) {
			now = ukplat_monotonic_clock();
			/* The scheduler uses signed wakeup times. */
			if (now >= (__nsec)__SNSEC_MAX ||
			    duration > (__nsec)__SNSEC_MAX - now)
				wait->deadline = __SNSEC_MAX;
			else
				wait->deadline = now + duration;
		}
		wait->initialized = true;
	}

	return wait_io(file, events, wait->deadline, wait->deadline != 0);
}

/* RWF flags not supported by our libc's yet; defining them for bincompat */
#ifndef RWF_NOWAIT
#define RWF_NOWAIT	0x08
#endif /* RWF_NOWAIT */

#ifndef RWF_SYNC
#define RWF_SYNC	0x04
#endif /* RWF_SYNC */

#ifndef RWF_DSYNC
#define RWF_DSYNC	0x02
#endif /* RWF_DSYNC */

#ifndef RWF_APPEND
#define RWF_APPEND	0x10
#endif /* RWF_APPEND */

static inline
ssize_t fdio_get_eof(const struct uk_file *f)
{
	struct uk_statx statx;
	int r = uk_file_getstat(f, UK_STATX_SIZE, &statx);

	if (unlikely(r))
		return r;
	else
		return statx.stx_size;
}


ssize_t uk_sys_preadv(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		      off_t offset)
{
	struct uk_sys_io_wait wait = { 0 };
	ssize_t r;
	long flags;
	int iolock;
	const struct uk_file *f;

	unsigned int mode = of->mode;

	if (unlikely(!_CAN_READ(mode)))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;
	if (unlikely(offset < 0))
		return -EINVAL;

	flags = mode & _READ_MODEMASK;
	iolock = _SHOULD_LOCK(mode);
	f = of->file;
	for (;;) {
		if (iolock)
			uk_file_rlock(f);
		r = uk_file_read(f, iov, (size_t)iovcnt, offset, flags);
		if (iolock)
			uk_file_runlock(f);
		if (!_SHOULD_BLOCK(r, mode))
			break;
		r = uk_sys_wait_io_retry(f, UKFD_POLLIN | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}
	return r;
}

ssize_t uk_sys_pread(struct uk_ofile *of, void *buf, size_t count, off_t offset)
{
	return uk_sys_preadv(of, &_buf2iov(buf, count), 1, offset);
}

ssize_t uk_sys_readv(struct uk_ofile *of, const struct iovec *iov, int iovcnt)
{
	struct uk_sys_io_wait wait = { 0 };
	ssize_t r;
	long flags;
	size_t off;
	const struct uk_file *f;
	int seekable;
	int iolock;

	unsigned int mode = of->mode;

	if (unlikely(!_CAN_READ(mode)))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;

	seekable = _IS_SEEKABLE(mode);
	iolock = _SHOULD_LOCK(mode);

	off = 0;
	flags = mode & _READ_MODEMASK;
	f = of->file;
	for (;;) {
		if (seekable) {
			_of_lock(of);
			off = of->pos;
		}

		if (iolock)
			uk_file_rlock(f);
		r = uk_file_read(f, iov, (size_t)iovcnt, off, flags);
		if (iolock)
			uk_file_runlock(f);
		if (!_SHOULD_BLOCK(r, mode))
			break;
		if (seekable)
			_of_unlock(of);
		r = uk_sys_wait_io_retry(f, UKFD_POLLIN | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}

	if (seekable) {
		if (r > 0)
			of->pos = off + r;
		_of_unlock(of);
	}

	return r;
}

ssize_t uk_sys_read(struct uk_ofile *of, void *buf, size_t count)
{
	return uk_sys_readv(of, &_buf2iov(buf, count), 1);
}

ssize_t uk_sys_preadv2(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		       off_t offset, int flags)
{
	struct uk_sys_io_wait wait = { 0 };
	ssize_t r;
	size_t off;
	long xflags;
	const struct uk_file *f;
	unsigned int mode;
	int seekable;
	int use_pos;
	int iolock;

	if (unlikely(flags & RWF_NOWAIT)) {
		uk_pr_warn_once("STUB: preadv2 flag RWF_NOWAIT not supported");
		return -EINVAL; /* Not supported */
	}

	mode = of->mode;

	if (unlikely(!_CAN_READ(mode)))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;
	if (unlikely(offset < 0))
		return -EINVAL;

	seekable = _IS_SEEKABLE(mode);
	use_pos = offset == -1 && seekable;
	iolock = _SHOULD_LOCK(mode);

	off = offset != -1 ? offset : 0;
	xflags = mode & _READ_MODEMASK;
	f = of->file;

	for (;;) {
		if (use_pos) {
			_of_lock(of);
			off = of->pos;
		}

		if (iolock)
			uk_file_rlock(f);
		r = uk_file_read(f, iov, (size_t)iovcnt, off, xflags);
		if (iolock)
			uk_file_runlock(f);
		if (!_SHOULD_BLOCK(r, mode))
			break;
		if (use_pos)
			_of_unlock(of);
		r = uk_sys_wait_io_retry(f, UKFD_POLLIN | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}

	if (use_pos) {
		if (r > 0)
			of->pos = off + r;
		_of_unlock(of);
	}

	return r;
}


static
ssize_t fdio_pwritev(struct uk_ofile *of, const struct iovec *iov,
		     size_t iovcnt, off_t offset, long flags)
{
	struct uk_sys_io_wait wait = { 0 };
	const unsigned int mode = of->mode;
	const struct uk_file *f = of->file;
	const int iolock = _SHOULD_LOCK(mode);
	ssize_t r;

	for (;;) {
		bool written = false;

		if (iolock && (mode & UKFD_O_SHARED_PWRITE) &&
		    !_IS_APPEND(mode)) {
			struct uk_file_pwrite req = {
				.iov = iov,
				.iovcnt = iovcnt,
				.offset = offset,
				.flags = flags,
			};
			int ret;

			uk_file_rlock(f);
			ret = uk_file_ctl(f, UKFILE_CTL_FILE,
					  UKFILE_CTL_FILE_PWRITE_SHARED,
					  (uintptr_t)&req, 0, 0);
			uk_file_runlock(f);
			written = ret != -ENOTSUP;
			r = ret ? ret : req.result;
		}
		if (!written) {
			if (iolock)
				uk_file_wlock(f);
			r = uk_file_write(f, iov, iovcnt, offset, flags);
			if (iolock)
				uk_file_wunlock(f);
		}
		if (!_SHOULD_BLOCK(r, mode))
			break;
		r = uk_sys_wait_io_retry(f, UKFD_POLLOUT | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}
	return r;
}

ssize_t uk_sys_pwritev(struct uk_ofile *of, const struct iovec *iov, int iovcnt,
		       off_t offset)
{
	const unsigned int mode = of->mode;

	if (!_CAN_WRITE(mode))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;
	if (unlikely(offset < 0))
		return -EINVAL;

	return fdio_pwritev(of, iov, (size_t)iovcnt, offset,
			     mode & _WRITE_MODEMASK);
}

ssize_t uk_sys_pwrite(struct uk_ofile *of, const void *buf, size_t count,
		  off_t offset)
{
	return uk_sys_pwritev(of, &_buf2iov((void *)buf, count), 1, offset);
}

ssize_t uk_sys_writev(struct uk_ofile *of, const struct iovec *iov, int iovcnt)
{
	struct uk_sys_io_wait wait = { 0 };
	ssize_t r;
	off_t off;
	long flags;
	const struct uk_file *f;
	int seekable;
	int iolock;

	unsigned int mode = of->mode;

	if (!_CAN_WRITE(mode))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;

	seekable = _IS_SEEKABLE(mode);
	iolock = _SHOULD_LOCK(mode);

	off = 0;
	flags = mode & _WRITE_MODEMASK;
	f = of->file;
	for (;;) {
		if (seekable)
			_of_lock(of);
		if (iolock)
			uk_file_wlock(f);

		if (seekable) {
			if (_IS_APPEND(mode))
				off = fdio_get_eof(f);
			else
				off = of->pos;
		}

		if (likely(off >= 0))
			r = uk_file_write(f, iov, (size_t)iovcnt, off, flags);
		else
			r = off;

		if (iolock)
			uk_file_wunlock(f);
		if (!_SHOULD_BLOCK(r, mode))
			break;
		if (seekable)
			_of_unlock(of);
		r = uk_sys_wait_io_retry(f, UKFD_POLLOUT | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}

	if (seekable) {
		if (r >= 0)
			of->pos = off + r;
		_of_unlock(of);
	}

	return r;
}

ssize_t uk_sys_write(struct uk_ofile *of, const void *buf, size_t count)
{
	return uk_sys_writev(of, &_buf2iov((void *)buf, count), 1);
}

ssize_t uk_sys_pwritev2(struct uk_ofile *of, const struct iovec *iov,
			int iovcnt, off_t offset, int flags)
{
	struct uk_sys_io_wait wait = { 0 };
	ssize_t r;
	off_t off;
	long xflags;
	const struct uk_file *f;
	int seekable;
	int use_pos;
	int iolock;

	unsigned int mode = of->mode;

	if (!_CAN_WRITE(mode))
		return -EINVAL;
	if (unlikely(iovcnt < 0))
		return -EINVAL;
	if (unlikely(!iov && iovcnt))
		return -EFAULT;
	if (unlikely(offset < 0))
		return -EINVAL;

	seekable = _IS_SEEKABLE(mode);
	use_pos = seekable && offset == -1;
	iolock = _SHOULD_LOCK(mode);

	off = seekable ? offset : 0;
	xflags = mode & _WRITE_MODEMASK;
	if (flags & RWF_SYNC)
		xflags |= O_SYNC;
	if (flags & RWF_DSYNC)
		xflags |= O_DSYNC;
	if (seekable && !use_pos && !(flags & RWF_APPEND))
		return fdio_pwritev(of, iov, (size_t)iovcnt, off, xflags);
	f = of->file;

	for (;;) {
		if (use_pos)
			_of_lock(of);
		if (iolock)
			uk_file_wlock(f);

		if (seekable) {
			if (flags & RWF_APPEND)
				off = fdio_get_eof(f);
			else
				if (offset == -1) {
					if (_IS_APPEND(mode))
						off = fdio_get_eof(f);
					else
						off = of->pos;
				}
		}

		if (likely(off >= 0))
			r = uk_file_write(f, iov, (size_t)iovcnt, off, xflags);
		else
			r = off;

		if (iolock)
			uk_file_wunlock(f);
		if (!_SHOULD_BLOCK(r, mode))
			break;
		if (use_pos)
			_of_unlock(of);
		r = uk_sys_wait_io_retry(f, UKFD_POLLOUT | UKFD_POLL_ALWAYS,
					 &wait);
		if (r)
			return r;
	}

	if (use_pos) {
		if (r >= 0) {
			UK_ASSERT(off >= 0);
			of->pos = off + r;
		}
		_of_unlock(of);
	}

	return r;
}


off_t uk_sys_lseek(struct uk_ofile *of, off_t offset, int whence)
{
	unsigned int mode;
	int iolock;

	if (unlikely(!(whence == SEEK_SET ||
		       whence == SEEK_CUR ||
		       whence == SEEK_END)))
		return -EINVAL;

	mode = of->mode;

	if (unlikely(!_IS_SEEKABLE(mode)))
		return -ESPIPE;

	iolock = _SHOULD_LOCK(mode);

	_of_lock(of);
	if (whence == SEEK_END) {
		const struct uk_file *f = of->file;
		ssize_t eof;

		if (iolock)
			uk_file_rlock(f);
		eof = fdio_get_eof(f);
		if (iolock)
			uk_file_runlock(f);
		if (eof >= 0)
			offset += eof;
		else
			offset = eof;
	} else if (whence == SEEK_CUR) {
		offset += of->pos;
	}
	if (likely(offset >= 0))
		of->pos = offset;
	else
		offset = -EINVAL;
	_of_unlock(of);

	return offset;
}

ssize_t uk_sys_sendfile(struct uk_ofile *outof __unused,
			struct uk_ofile *inof __unused,
			off_t *offset __unused, size_t count __unused)
{
	/* True sendfile requires ukfile direct memory I/O.
	 *
	 * Until then, error (truthfully) that input files are un-mmap-able.
	 */
	return -EINVAL;
}
