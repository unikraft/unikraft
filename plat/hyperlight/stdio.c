/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors. */

#include <uk/config.h>

#if CONFIG_LIBPOSIX_TTY_STDIO && CONFIG_LIBPOSIX_TTY_SERIAL
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <uk/console.h>
#include <uk/init.h>
#include <uk/lcpu.h>
#include <uk/posix-fd.h>
#include <uk/posix-fdtab.h>
#include <uk/posix-serialfile.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <hyperlight/console.h>
#include <hyperlight/hcall.h>

#if CONFIG_LIBPOSIX_TTY_DEVFS
#include <uk/devfs.h>
#include <uk/errptr.h>
#include <uk/fs.h>
#endif

static struct uk_file streams[3];
static struct uk_file_ops stream_ops[3];
static const struct uk_file *serial[3];
static uk_file_refcnt refs[3] = {
	UK_FILE_REFCNT_INITIALIZER(refs[0]),
	UK_FILE_REFCNT_INITIALIZER(refs[1]),
	UK_FILE_REFCNT_INITIALIZER(refs[2]),
};
static struct uk_file_state states[3] = {
	UK_FILE_STATE_EVENTS_INITIALIZER(states[0], UKFD_POLLIN | UKFD_POLLOUT),
	UK_FILE_STATE_EVENTS_INITIALIZER(states[1], UKFD_POLLIN | UKFD_POLLOUT),
	UK_FILE_STATE_EVENTS_INITIALIZER(states[2], UKFD_POLLIN | UKFD_POLLOUT),
};
static int input_eof;

static int stream_stat(const struct uk_file *f, unsigned int mask,
		       struct uk_statx *stat)
{
	const struct uk_file *base = serial[f - streams];

	return base->ops->getstat(base, mask, stat);
}

static int stream_ctl(const struct uk_file *f, int fam, int req,
		      uintptr_t a, uintptr_t b, uintptr_t c)
{
	const struct uk_file *base = serial[f - streams];

	return base->ops->ctl(base, fam, req, a, b, c);
}

/* A write is a scheduling point, as it was when it parked for the host's
 * reply: a thread that only writes must not keep the others from running.
 * It yields holding nothing. The streams' own descriptors take no I/O lock
 * (see hl_stdio_init()); one opened by name does, in posix-fdio, around
 * this call, and a thread that has yielded can be ended as one that parked
 * could (its process exits), which would leave that lock held for every
 * process: so with the lock taken there is no yield.
 *
 * By-name streams exist only with CONFIG_LIBPOSIX_TTY_DEVFS, which the
 * shipped vfscore configuration leaves off: there the check never fires.
 * A by-name read would still park with that lock held; it needs the same
 * treatment before a configuration that enables it ships.
 */
static void stream_yield(const struct uk_file *f)
{
	if (f->state->iolock.nactive)
		return;
	if (!uk_thread_current()->sched || uk_lcpu_irqs_disabled())
		return;
	uk_sched_yield();
}

static ssize_t stream_write(const struct uk_file *f, const struct iovec *iov,
			    size_t count, size_t off, long flags __unused)
{
	ssize_t total = 0;
	int err = f == &streams[2];

	if (off)
		return -ESPIPE;
	for (size_t i = 0; i < count; i++) {
		ssize_t n;

		if (!iov[i].iov_base && iov[i].iov_len)
			return total ? total : -EFAULT;
		n = hyperlight_stdio_write(iov[i].iov_base, iov[i].iov_len, err);
		if (n < 0)
			return total ? total : n;
		total += n;
		if ((size_t)n < iov[i].iov_len)
			break;
	}
	stream_yield(f);
	return total;
}

static ssize_t stream_read(const struct uk_file *f, const struct iovec *iov,
			   size_t count, size_t off, long flags __unused)
{
	ssize_t total = 0;
	struct termios tc;
	int terminal, echo = 0;

	if (off)
		return -ESPIPE;
	if (input_eof || !uk_file_poll_immediate(f, UKFD_POLLIN))
		return 0;
	terminal = uk_console_is_terminal(f == &streams[2] ?
					 UK_CONSOLE_STREAM_ERR : UK_CONSOLE_STREAM_INOUT);
	if (terminal) {
		int rc = stream_ctl(f, UKFILE_CTL_IOCTL, TCGETS,
				    (uintptr_t)&tc, 0, 0);

		if (rc < 0)
			return rc;
		echo = tc.c_lflag & ECHO;
	}
	for (size_t i = 0; i < count; i++) {
		char *buf = iov[i].iov_base;
		int n, eot;

		if (!iov[i].iov_len)
			continue;
		if (!buf)
			return total ? total : -EFAULT;
		n = hl_call_read_stdin_async(buf, iov[i].iov_len);
		if (n < 0)
			return total ? total : n;
		eot = !n || buf[n - 1] == '\004';
		if (n && eot)
			n--;
		if (eot) {
#if CONFIG_LIBPOSIX_TTY_SERIAL_EOF_FINAL
			input_eof = 1;
#else
			uk_file_event_clear(f, UKFD_POLLIN);
#endif
		}
		if (n && terminal && buf[n - 1] == '\r')
			buf[n - 1] = '\n';
		total += n;
		if (n && echo) {
			ssize_t rc = hyperlight_stdio_write(buf, n, 0);

			if (rc < 0)
				return rc;
		}
		if (eot || (n && buf[n - 1] == '\n'))
			break;
	}
	return total;
}

/* Wrap the standard serial files after TTY setup, before application threads.
 * Keep their metadata/termios implementation, but own the I/O.
 * Kernel diagnostics continue to use the immediate console callbacks.
 */
static int hl_stdio_init(struct uk_init_ctx *ictx __unused)
{
	static const char *const names[] = { "stdin", "stdout", "stderr" };
	int rc = 0;

	for (int i = 0; i < 3; i++) {
		struct uk_ofile *old = uk_fdtab_get(i);
		const struct uk_file *base;
		int fd;

		if (!old) {
			rc = -EBADF;
			goto fail;
		}
		base = old->file;
		if (base != &uk_file_serial
#if CONFIG_LIBPOSIX_TTY_SERIAL_STDERR
		    && base != &uk_file_serial_err
#endif
		    ) {
			uk_ofile_release(old);
			continue;
		}
		serial[i] = base;
		stream_ops[i] = *base->ops;
		stream_ops[i].read = stream_read;
		stream_ops[i].write = stream_write;
		stream_ops[i].getstat = stream_stat;
		stream_ops[i].ctl = stream_ctl;
		streams[i] = *base;
		streams[i].ops = &stream_ops[i];
		streams[i].refcnt = &refs[i];
		streams[i].state = &states[i];
		/* No I/O lock: a write makes its host calls without a
		 * scheduling point in between, so it needs none to stay
		 * whole, and a read owns its reply. A lock held across a
		 * read's wait for the host, or a write's yield, would stay
		 * held if the thread were ended there.
		 */
		fd = uk_fdtab_open_named(&streams[i],
					 old->mode | UKFD_O_NOIOLOCK,
					 names[i], strlen(names[i]));
		uk_ofile_release(old);
		if (fd < 0) {
			rc = fd;
			goto fail;
		}
		rc = uk_sys_dup2(fd, i);
		{
			int closed = uk_sys_close(fd);

			if (rc >= 0)
				rc = closed;
		}
		if (rc < 0)
			goto fail;
#if CONFIG_LIBPOSIX_TTY_DEVFS
		rc = uk_fs_unlinkat(uk_fs_devfs_root, names[i], strlen(names[i]), 0);
		if (rc < 0)
			goto fail;
		const struct uk_file *node = uk_fs_createat(uk_fs_devfs_root,
			names[i], strlen(names[i]), i ? 0222 : 0444, O_EXCL,
			(union uk_fs_create_target){ .file = &streams[i] });

		if (PTRISERR(node)) {
			rc = PTR2ERR(node);
			goto fail;
		}
#endif
	}
	return 0;
fail:
	uk_pr_err("hyperlight: cannot install async stdio: %d\n", rc);
	return rc;
}

uk_late_initcall(hl_stdio_init, 0x0);
#endif
