/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Internal syscalls for file control operations */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <limits.h>
#include <sys/file.h>
#include <sys/ioctl.h>

#include <uk/atomic.h>
#include <uk/posix-fdio.h>
#include <uk/print.h>

#include "fdio-impl.h"

/* Needed for IOCTL_CMD_ISTYPE */
#include <vfscore/vnode.h>

int uk_sys_ioctl(struct uk_ofile *of, int cmd, void *arg)
{
	int r;
	int iolock;
	const struct uk_file *f;

	if (cmd == FIONBIO) {
		int val = *(int *)arg;

		if (val)
			uk_or(&of->mode, O_NONBLOCK);
		else
			uk_and(&of->mode, ~O_NONBLOCK);
		return 0;
	}
#if CONFIG_LIBPOSIX_FDIO_SIGIO
	if (cmd == FIOASYNC) {
		if (unlikely(!arg))
			return -EFAULT;
		return fdio_sigio_set(of, *(int *)arg);
	}
#endif /* CONFIG_LIBPOSIX_FDIO_SIGIO */

	iolock = _SHOULD_LOCK(of->mode);
	f = of->file;
	if (iolock)
		uk_file_wlock(f);
	r = uk_file_ctl(f, UKFILE_CTL_IOCTL, cmd, (uintptr_t)arg, 0, 0);
	if (iolock)
		uk_file_wunlock(f);

	/* Universally return -ENOTTY for unimplemented TTY ioctls */
	if (unlikely(r == -ENOSYS && IOCTL_CMD_ISTYPE(cmd, IOCTL_CMD_TYPE_TTY)))
		return -ENOTTY;
	return r;
}

/* File flags that fcntl can change, according to POSIX */
#define _FCNTL_MASK (O_APPEND|O_ASYNC|O_DIRECT|O_NOATIME|O_NONBLOCK)
/* File flags we actually support & care about changing */
#define _SETFL_MASK (_FCNTL_MASK & UKFD_MODE_MASK)

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL && CONFIG_LIBPOSIX_FD_HEAPOFD
uk_spinlock fdio_owner_lock = UK_SPINLOCK_INITIALIZER();

static int ofile_set_owner(struct uk_ofile *of, struct uk_sigowner owner)
{
	struct uk_sigowner prev;
	unsigned long flags;
	int rc;

	rc = uk_sigowner_acquire(owner);
	if (unlikely(rc))
		return rc;

	uk_spin_lock_irqsave(&fdio_owner_lock, flags);
	prev = of->signal_owner;
	of->signal_owner = owner;
	uk_spin_unlock_irqrestore(&fdio_owner_lock, flags);

	uk_sigowner_release(prev);
	return 0;
}

static struct f_owner_ex ofile_get_owner(struct uk_ofile *of)
{
	struct f_owner_ex owner;
	unsigned long flags;

	uk_spin_lock_irqsave(&fdio_owner_lock, flags);
	owner.type = of->signal_owner.type;
	owner.pid = uk_sigowner_getid(of->signal_owner);
	uk_spin_unlock_irqrestore(&fdio_owner_lock, flags);
	return owner;
}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL && CONFIG_LIBPOSIX_FD_HEAPOFD */

int uk_sys_fcntl(struct uk_ofile *of, int cmd, unsigned long arg)
{
	switch (cmd) {
	case F_GETFL:
		return (of->mode & UKFD_MODE_MASK) | fdio_sigio_flag(of);
	case F_SETFL:
	{
		unsigned int mode = of->mode;
		unsigned int newmode;
		int r;

		r = fdio_sigio_set(of, arg & O_ASYNC);
		if (unlikely(r))
			return r;

		do {
			newmode = mode & ~_SETFL_MASK;
			newmode |= arg & _SETFL_MASK;
		} while (!uk_compare_exchange_n(&of->mode, &mode, newmode));
		return 0;
	}
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL && CONFIG_LIBPOSIX_FD_HEAPOFD
	case F_SETOWN:
	{
		const int id = (int)arg;

		/* A negative number names a process group */
		if (unlikely(id == INT_MIN))
			return -EINVAL;
		return ofile_set_owner(of, (struct uk_sigowner){
			.id = id < 0 ? -id : id,
			.type = id < 0 ? F_OWNER_PGRP : F_OWNER_PID
		});
	}
	case F_GETOWN:
	{
		const struct f_owner_ex owner = ofile_get_owner(of);

		return owner.type == F_OWNER_PGRP ? -owner.pid : owner.pid;
	}
	case F_SETOWN_EX:
	{
		const struct f_owner_ex *owner = (const void *)arg;

		if (unlikely(!owner))
			return -EFAULT;
		return ofile_set_owner(of, (struct uk_sigowner){
			.id = owner->pid,
			.type = owner->type
		});
	}
	case F_GETOWN_EX:
	{
		struct f_owner_ex *owner = (void *)arg;

		if (unlikely(!owner))
			return -EFAULT;
		*owner = ofile_get_owner(of);
		return 0;
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL && CONFIG_LIBPOSIX_FD_HEAPOFD */
	case F_SETLK:
	case F_SETLKW:
		/* We currently stub file locking; revisit if needed */
		uk_pr_warn_once("STUB: F_SETLK(W) is NOP\n");
		return 0;
	case F_GETLK:
	{
		/* We report all file regions as immediately lockable */
		struct flock *flk = (struct flock *)arg;

		if (unlikely(!flk))
			return -EFAULT;
		flk->l_type = F_UNLCK;
		uk_pr_warn_once("STUB: F_GETLK always reports unlocked\n");
		return 0;
	}
	default:
		uk_pr_warn("STUB: fcntl(%d)\n", cmd);
		return -EINVAL;
	}
}

int uk_sys_flock(struct uk_ofile *of __unused, int cmd)
{
	/* We implement all locking ops as NOP stubs; revisit if needed */
	switch (cmd) {
	case LOCK_SH:
	case LOCK_SH | LOCK_NB:
	case LOCK_EX:
	case LOCK_EX | LOCK_NB:
	case LOCK_UN:
	case LOCK_UN | LOCK_NB:
		uk_pr_warn_once("STUB: flock always succeeds\n");
		return 0;
	default:
		return -EINVAL;
	}
}

static int file_sync(struct uk_ofile *of, uintptr_t full)
{
#if CONFIG_LIBUKFILE_PINNED_MMAP
	const struct uk_file *f = of->file;
	int r;

	if (_SHOULD_LOCK(of->mode)) {
		uk_file_wlock(f);
		r = uk_file_mmap_sync(f, full);
		uk_file_wunlock(f);
		return r;
	}
#endif
	return uk_file_ctl(of->file, UKFILE_CTL_FILE, UKFILE_CTL_FILE_SYNC,
			   full, 0, 0);
}

int uk_sys_fsync(struct uk_ofile *of)
{
	return file_sync(of, -1);
}

int uk_sys_fdatasync(struct uk_ofile *of)
{
	return file_sync(of, 0);
}

int uk_sys_ftruncate(struct uk_ofile *of, off_t len)
{
	unsigned int mode;
	const struct uk_file *f;
	int r;
	int iolock;

	if (len < 0)
		return -EINVAL;

	mode = of->mode;
	if (!_CAN_WRITE(mode))
		return -EINVAL;

	iolock = _SHOULD_LOCK(mode);
	f = of->file;
	if (iolock)
		uk_file_wlock(f);
	r = uk_file_ctl(f, UKFILE_CTL_FILE, UKFILE_CTL_FILE_TRUNC,
			len, 0, 0);
	if (iolock)
		uk_file_wunlock(f);
	return r;
}

int uk_sys_fallocate(struct uk_ofile *of, int mode, off_t offset, off_t len)
{
	const struct uk_file *f;
	int r;
	int iolock;

	if (offset < 0 || len <= 0)
		return -EINVAL;

	iolock = _SHOULD_LOCK(of->mode);
	f = of->file;
	if (iolock)
		uk_file_wlock(f);
	r = uk_file_ctl(f, UKFILE_CTL_FILE, UKFILE_CTL_FILE_FALLOC,
			mode, offset, len);
	if (iolock)
		uk_file_wunlock(f);
	return r;
}

int uk_sys_fadvise(struct uk_ofile *of, off_t offset, off_t len, int advice)
{
	return uk_file_ctl(of->file, UKFILE_CTL_FILE, UKFILE_CTL_FILE_FADVISE,
			   offset, len, advice);
}
