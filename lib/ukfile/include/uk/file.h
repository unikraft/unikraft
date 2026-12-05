/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Fundamental abstraction for files in Unikraft. */

#ifndef __UKFILE_FILE_H__
#define __UKFILE_FILE_H__

#include <fcntl.h>
#include <sys/uio.h>

#include <uk/rwlock.h>
#include <uk/file/pollqueue.h>
#include <uk/file/statx.h>

#if CONFIG_LIBUKFILE_FINALIZERS
#include <uk/file/final.h>
#else /* !CONFIG_LIBUKFILE_FINALIZERS */
#include <uk/weak_refcount.h>
#endif /* !CONFIG_LIBUKFILE_FINALIZERS */


struct uk_file;

/* File operations, to be provided by drivers */

/* Access to file data is exposed through two interfaces:
 * - traditional I/O: driver provides familiar read/write functions that shuttle
 *   data to and from caller-provided buffers. This model is simple and most
 *   likely supported by all file types.
 * - shared memory (mem): driver provides direct access to its authoritative
 *   copy of the file contents in memory, giving the caller unmediated access.
 *   This requires special support and may not be implemented by all files.
 */

/* I/O functions are non-blocking & return -EAGAIN when unable to perform.
 * The behavior of concurrent calls to these functions is driver-dependent and
 * no general assumptions can be made about their ordering and/or interleaving.
 * Callers should themselves use the state->iolock (and/or other locks)
 * as appropriate in order to provide the desired concurrency guarantees.
 */

/* Traditional I/O; read/write */
typedef ssize_t (*uk_file_io_func)(const struct uk_file *f,
				   const struct iovec *iov, size_t iovcnt,
				   size_t off, long flags);

/* Memory mapping */
enum uk_file_mem_op {
	UKFILE_MEM_BORROW,
	UKFILE_MEM_RETRIEVE,
	UKFILE_MEM_ACQUIRE,
	UKFILE_MEM_ACQUIRE_PINNED,
	UKFILE_MEM_RELEASE,
	UKFILE_MEM_BUFCOUNT,
	UKFILE_MEM_GIFT
};

/**
 * Retrieve or manipulate memory backing the contents of file `f`.
 *
 * Operation is determined by `op`:
 * - UKFILE_MEM_ACQUIRE: Acquire backing memory region(s) for file contents
 *   starting at `off` going for `len` bytes.
 *   - memory must be ACQUIREd before it can be RETRIEVEd
 *   - `off` and `len` must be page-aligned
 *   - `iov` and `iovcnt` are ignored
 *   - may not be supported by all files
 *
 * - UKFILE_MEM_ACQUIRE_PINNED: Like ACQUIRE, additionally guarantees that
 *   backing pages remain resident at unchanged physical addresses until
 *   RELEASE. Required for MMU aliases. Drivers without a pinning mechanism
 *   must reject this operation. Uses the same locking and return contract
 *   as ACQUIRE, and the same RELEASE operation.
 *
 * - UKFILE_MEM_RELEASE: Release previously acquired memory region(s)
 *   starting at `off` going for `len` bytes.
 *   - must only be called on memory regions previously returned by ACQUIRE
 *   - memory acquisitions must be released either in whole, or partially along
 *     page boundaries; drivers are thus free to account for memory acquisitions
 *     only at page granularity
 *   - `iov` and `iovcnt` are ignored
 *   - always succeeds
 *
 * - UKFILE_MEM_RETRIEVE: Retrieve previously ACQUIREd backing memory regions
 *   for file contents starting at `off` going for `len` bytes.
 *   - `off` & `len` must describe a buffer that has been successfully ACQUIREd
 *   - iov[] is populated up to iovcnt with memory regions
 *   - memory regions are valid for the lifetime of the file, or until RELEASEd
 *   - sparse areas of a file might become allocated as a result of RETRIEVE
 *   - multiple calls to RETRIEVE on the same contents are guaranteed to return
 *     the same memory region(s) throughout the lifetime of an acquisition
 *   - immutable files (e.g., from read-only filesystems) that support ACQUIRE
 *     return -EROFS on RETRIEVE, providing the buffers via BORROW
 *
 * - UKFILE_MEM_BORROW: Similar to RETRIEVE, except the returned memory is
 *   read-only and no guarantees are made about its lifetime.
 *   - returned buffers may be NULL, representing sparse areas
 *   - writing to the returned memory is undefined behavior
 *   - unless the memory region has been previously ACQUIREd, buffers are only
 *     valid until the next operation that changes file state; in this case
 *     callers must ensure mutual exclusion
 *   - unlike with RETRIEVE, this memory may not need to be ACQUIREd & RELEASEd
 *   - may be more widely supported than ACQUIRE + RETRIEVE
 *   - may be implemented more efficiently than ACQUIRE + RETRIEVE + RELEASE
 *   - must not be provided for mutable files by drivers that handle I/O
 *     synchronization internally and do not honor state->iolock
 *   - drivers that require memory to be ACQUIREd before it is BORROWed return
 *     -ENOENT when requesting unacquired memory
 *
 * - UKFILE_MEM_BUFCOUNT: Count the number of buffers that a call to BORROW or
 *   RETRIEVE would use to describe `len` bytes starting at `off`.
 *   - `off` & `len` have same requirements as for BORROW
 *   - `iov` and `iovcnt` are ignored
 *
 * - UKFILE_MEM_GIFT: Gift memory regions to the file to use as backing
 *   starting at `off` going for `len` bytes.
 *   - if `off+len` is larger than file size, `f` is enlarged to fit
 *   - if `off` is after the end of file, the difference is left as a hole,
 *     if supported by the file type, otherwise may error
 *   - `len` must equal the total memory size described by `iov`
 *   - the memory regions provided must be valid for the lifetime of the file or
 *     until they are released with a call to ctl
 *   - the caller must not touch these regions while they are in use
 *   - the memory regions are not freed when no longer used, the caller remains
 *     responsible for this
 *   - may fail if any addresses or lengths are not page aligned
 *
 * No synchronization is performed by the file driver, callers should ensure
 * mutual exclusion during the call (using e.g., file iolocks) as such:
 * - ACQUIRE/ACQUIRE_PINNED/RELEASE/GIFT: exclusive access
 * - RETRIEVE/BORROW/BUFCOUNT: lock out the above + file state change ops
 *   (e.g., write)
 *
 * @return
 *   > 0: (BORROW/RETRIEVE) number of iov entries written
 *   > 0: (ACQUIRE) number of bytes acquired
 *  >= 0: (BUFCOUNT) number of iov entries required
 *  >= 0: (GIFT) number of iov entries successfully gifted
 *  == 0: (RELEASE) success
 *  == 0: (ACQUIRE/BORROW/RETRIEVE) requested 0 bytes of memory; no-op
 *  == 0: (ACQUIRE/BORROW/RETRIEVE) requested memory beyond the end of file
 *   < 0: negative errno:
 *   -ENODEV: operation not supported by file
 *   -ENOENT: (BORROW/RETRIEVE) requested memory must first be ACQUIREd
 *   -EROFS: (RETRIEVE) read-write memory unavailable; use BORROW instead
 */
typedef ssize_t (*uk_file_mem_func)(const struct uk_file *f,
				    enum uk_file_mem_op op,
				    size_t off, size_t len,
				    struct iovec *iov, size_t iovcnt);

/* Info (stat-like & chXXX-like) */
typedef int (*uk_file_getstat_func)(const struct uk_file *f,
				    unsigned int mask,
				    struct uk_statx *arg);
typedef int (*uk_file_setstat_func)(const struct uk_file *f,
				    unsigned int mask,
				    const struct uk_statx *arg);

/* Control */
/* Values for the `fam` argument of file_ctl */
#define UKFILE_CTL_FILE  0    /* File controls (sync, allocation, etc.) */
#define UKFILE_CTL_IOCTL 1    /* Linux-compatible ioctl() requests */

/*
 * SYNC((int)all, void, void)
 * Flush modified file data & metadata to storage.
 * If all is 0, flush minimum of metadata, if 1 flush all metadata.
 */
#define UKFILE_CTL_FILE_SYNC 0

/*
 * TRUNC((off_t)len, void, void)
 * Truncate file to `len` bytes.
 */
#define UKFILE_CTL_FILE_TRUNC 1

/*
 * FALLOC((int)mode, (off_t)offset, (off_t)len)
 * Linux-compatible fallocate operation.
 */
#define UKFILE_CTL_FILE_FALLOC 2

/*
 * FADVISE((off_t)offset, (off_t)len, (int)advice)
 * Linux-compatible fadvise operations.
 */
#define UKFILE_CTL_FILE_FADVISE 3

/*
 * IO_TIMEOUT((bool)output, (__nsec *)duration, void)
 * Return a positive value if a timeout applies to blocking input or output.
 * If duration is provided, store the timeout in nanoseconds (0 if unlimited).
 * A file that does not implement this control has no timeout to report.
 */
#define UKFILE_CTL_FILE_IO_TIMEOUT 4

/*
 * PWRITE_SHARED(struct uk_file_pwrite *request, void, void)
 * Try a positioned write with the shared file I/O lock held. On success
 * place the write result in the request. Return -ENOTSUP before transferring
 * any data if the write requires the exclusive file I/O lock.
 */
#define UKFILE_CTL_FILE_PWRITE_SHARED 5

struct uk_file_pwrite {
	const struct iovec *iov;
	size_t iovcnt;
	size_t offset;
	long flags;
	ssize_t result;
};

typedef int (*uk_file_ctl_func)(const struct uk_file *f, int fam, int req,
				uintptr_t arg1, uintptr_t arg2, uintptr_t arg3);

/* Destructor */
/* what - bitwise OR of what to release:
 * UK_FILE_RELEASE_RES - file resources
 * UK_FILE_RELEASE_OBJ - file object
 */
#define UK_FILE_RELEASE_RES UK_SWREFCOUNT_LAST_STRONG
#define UK_FILE_RELEASE_OBJ UK_SWREFCOUNT_LAST_REF

typedef void (*uk_file_release_func)(const struct uk_file *f, int what);

struct uk_file_ops {
	uk_file_io_func read;
	uk_file_io_func write;
	uk_file_mem_func mem;
	uk_file_getstat_func getstat;
	uk_file_setstat_func setstat;
	uk_file_ctl_func ctl;
};

/* File struct */

struct uk_file_state {
	/* Synchronization for higher-level operations */
	struct uk_rwlock iolock;
	/* Polling & events */
	struct uk_pollq pollq;
	/* Voluntary locks (flock) */
	/* TODO */
};

static inline void uk_file_state_rlock(struct uk_file_state *st)
{
	uk_rwlock_rlock(&st->iolock);
}

static inline void uk_file_state_runlock(struct uk_file_state *st)
{
	uk_rwlock_runlock(&st->iolock);
}

static inline void uk_file_state_wlock(struct uk_file_state *st)
{
	uk_rwlock_wlock(&st->iolock);
}

static inline void uk_file_state_wunlock(struct uk_file_state *st)
{
	uk_rwlock_wunlock(&st->iolock);
}

/*
 * File state contains one crucial aspect of files: event handling.
 *
 * This can be done by drivers in two ways: managed and polled.
 * Managed (the default) requires the driver to signal both rising and falling
 * edges of events, leaving ukfile to manage everything else.
 * Polled drivers, conversely, maintain events internally and provide a callback
 * for retrieving their instantaneous levels, and are thus only required to
 * signal rising edges of events.
 * Polled drivers are configured via LIBUKFILE_POLLED.
 */
/*
 * We define initializers separate from an initial values.
 * The former can only be used in (static) variable initializations, while the
 * latter is meant for assigning to variables or as anonymous data structures.
 */
#if CONFIG_LIBUKFILE_POLLED
#define UK_FILE_POLLED_STATE_INITIALIZER(name, pollfunc) { \
	.iolock = UK_RWLOCK_INITIALIZER((name).iolock, 0), \
	.pollq = UK_POLLQ_POLLED_INITIALIZER((name).pollq, (pollfunc)) \
}
#define UK_FILE_POLLED_STATE_INIT_VALUE(name, pollfunc) \
	((struct uk_file_state)UK_FILE_POLLED_STATE_INITIALIZER( \
		(name), (pollfunc)))
#endif /* CONFIG_LIBUKFILE_POLLED */

#define UK_FILE_STATE_EVENTS_INITIALIZER(name, ev) { \
	.iolock = UK_RWLOCK_INITIALIZER((name).iolock, 0), \
	.pollq = UK_POLLQ_MANAGED_EVENTS_INITIALIZER((name).pollq, (ev)) \
}
#define UK_FILE_STATE_EVENTS_INIT_VALUE(name, ev) \
	((struct uk_file_state)UK_FILE_STATE_EVENTS_INITIALIZER((name), (ev)))

#define UK_FILE_STATE_INITIALIZER(name) \
	UK_FILE_STATE_EVENTS_INITIALIZER((name), 0)
#define UK_FILE_STATE_INIT_VALUE(name) \
	UK_FILE_STATE_EVENTS_INIT_VALUE((name), 0)

static inline
uk_pollevent uk_file_state_event_clear(struct uk_file_state *st,
				       uk_pollevent ev)
{
	return uk_pollq_clear(&st->pollq, ev);
}

static inline
uk_pollevent uk_file_state_event_set(struct uk_file_state *st, uk_pollevent ev)
{
	return uk_pollq_set(&st->pollq, ev);
}

static inline
uk_pollevent uk_file_state_event_assign(struct uk_file_state *st,
					uk_pollevent ev)
{
	return uk_pollq_assign(&st->pollq, ev);
}

/*
 * Reference count type used by uk_file.
 *
 * The exact reference count is an implementation detail that we do not wish to
 * expose to consumers. Drivers may, however, need to allocate and initialize
 * this structure; we therefore provide a typedef and initializer.
 */
#if CONFIG_LIBUKFILE_FINALIZERS
typedef struct uk_file_finref uk_file_refcnt;

#define UK_FILE_REFCNT_INITIALIZER_V(name, v) \
	UK_FILE_FINREF_INITIALIZER((name), (v))
#define UK_FILE_REFCNT_INIT_VALUE_V(name, v) \
	UK_FILE_FINREF_INIT_VALUE((name), (v))

#define uk_file_refcnt_finalize uk_file_finref_finalize

#define uk_file_refcnt_acquire		uk_file_finref_acquire
#define uk_file_refcnt_acquire_weak	uk_file_finref_acquire_weak
#define uk_file_refcnt_try_acquire	uk_file_finref_try_acquire
#define uk_file_refcnt_release		uk_file_finref_release
#define uk_file_refcnt_release_weak	uk_file_finref_release_weak

#else /* !CONFIG_LIBUKFILE_FINALIZERS */
typedef struct uk_swrefcount uk_file_refcnt;

#define UK_FILE_REFCNT_INITIALIZER_V(name, v) \
	UK_SWREFCOUNT_INITIALIZER((v), (v))
#define UK_FILE_REFCNT_INIT_VALUE_V(name, v) \
	UK_SWREFCOUNT_INIT_VALUE((v), (v))

#define uk_file_refcnt_acquire		uk_swrefcount_acquire
#define uk_file_refcnt_acquire_weak	uk_swrefcount_acquire_weak
#define uk_file_refcnt_try_acquire	uk_swrefcount_try_acquire
#define uk_file_refcnt_release		uk_swrefcount_release
#define uk_file_refcnt_release_weak	uk_swrefcount_release_weak

#endif /* !CONFIG_LIBUKFILE_FINALIZERS */
/* Files always get created with one strong reference held */
/* See above comment for file state on initializers vs initial values */
#define UK_FILE_REFCNT_INITIALIZER(name) UK_FILE_REFCNT_INITIALIZER_V((name), 1)
#define UK_FILE_REFCNT_INIT_VALUE(name) UK_FILE_REFCNT_INIT_VALUE_V((name), 1)

#if CONFIG_LIBUKFS
struct uk_fs_ops;
#endif /* CONFIG_LIBUKFS */

/* Main file struct.
 *
 * Drivers should always use designated initializers or zero the memory when
 * populating the struct. Optional fields may be added in the future, but always
 * with the guarantee that a NULL / all-zero value remains backwards-compatible.
 */

struct uk_file {
	/* Identity */
	const void *vol; /* Driver-private volume state */
	void *node; /* Driver-private file data */
	/* Ops table */
	const struct uk_file_ops *ops;
#if CONFIG_LIBUKFS
	/* Filesystem ops table; must be NULL for non-filesystem files */
	const struct uk_fs_ops *fsops;
#endif /* CONFIG_LIBUKFS */
	/* Mutable state (refcounting, poll events & locks) */
	uk_file_refcnt *refcnt;
	struct uk_file_state *state;
	/* Destructor, never call directly */
	uk_file_release_func _release;
};

/* Operations inlines */
static inline
ssize_t uk_file_read(const struct uk_file *f,
		     const struct iovec *iov, size_t iovcnt,
		     size_t off, long flags)
{
	return f->ops->read(f, iov, iovcnt, off, flags);
}

static inline
ssize_t uk_file_write(const struct uk_file *f,
		      const struct iovec *iov, size_t iovcnt,
		      size_t off, long flags)
{
	return f->ops->write(f, iov, iovcnt, off, flags);
}

static inline
ssize_t uk_file_mem(const struct uk_file *f, enum uk_file_mem_op op,
		    size_t off, size_t len, struct iovec *iov, size_t iovcnt)
{
	return f->ops->mem(f, op, off, len, iov, iovcnt);
}

static inline
int uk_file_getstat(const struct uk_file *f,
		    unsigned int mask, struct uk_statx *arg)
{
	return f->ops->getstat(f, mask, arg);
}

static inline
int uk_file_setstat(const struct uk_file *f,
		    unsigned int mask, const struct uk_statx *arg)
{
	return f->ops->setstat(f, mask, arg);
}

static inline
int uk_file_ctl(const struct uk_file *f, int fam, int req,
		uintptr_t arg1, uintptr_t arg2, uintptr_t arg3)
{
	return f->ops->ctl(f, fam, req, arg1, arg2, arg3);
}

/* Refcounting & destruction */

static inline
void uk_file_acquire(const struct uk_file *f)
{
	uk_file_refcnt_acquire(f->refcnt);
}

static inline
void uk_file_acquire_weak(const struct uk_file *f)
{
	uk_file_refcnt_acquire_weak(f->refcnt);
}

static inline
int uk_file_try_acquire(const struct uk_file *f)
{
	return uk_file_refcnt_try_acquire(f->refcnt);
}

static inline
void uk_file_release_weak(const struct uk_file *f)
{
	int r = uk_file_refcnt_release_weak(f->refcnt);

	if (r)
		f->_release(f, r);
}

static inline
void uk_file_release(const struct uk_file *f)
{
#if CONFIG_LIBUKFILE_FINALIZERS
	if (uk_file_refcnt_release(f->refcnt)) {
		f->_release(f, UK_FILE_RELEASE_RES);
		uk_file_refcnt_finalize(f->refcnt);
	}
	uk_file_release_weak(f);
#else
	int r = uk_file_refcnt_release(f->refcnt);

	if (r)
		f->_release(f, r);
#endif
}

#if CONFIG_LIBUKFILE_FINALIZERS
static inline
void uk_file_finalizer_register(const struct uk_file *f,
				struct uk_file_finalize_cb *cb)
{
	uk_file_finref_register(f->refcnt, cb);
}

static inline
void uk_file_finalizer_unregister(const struct uk_file *f,
				  struct uk_file_finalize_cb *cb)
{
	uk_file_finref_unregister(f->refcnt, cb);
}
#endif /* CONFIG_LIBUKFILE_FINALIZERS */

/* High-level I/O locking */

static inline void uk_file_rlock(const struct uk_file *f)
{
	uk_file_state_rlock(f->state);
}

static inline void uk_file_runlock(const struct uk_file *f)
{
	uk_file_state_runlock(f->state);
}

static inline void uk_file_wlock(const struct uk_file *f)
{
	uk_file_state_wlock(f->state);
}

static inline void uk_file_wunlock(const struct uk_file *f)
{
	uk_file_state_wunlock(f->state);
}

/* Events & polling */

static inline
uk_pollevent uk_file_poll_immediate(const struct uk_file *f, uk_pollevent req)
{
	return uk_pollq_poll_level(&f->state->pollq, req, f);
}

static inline
uk_pollevent uk_file_poll_until(const struct uk_file *f, uk_pollevent req,
				__nsec deadline)
{
	return uk_pollq_poll_until(&f->state->pollq, req, deadline, f);
}

static inline
uk_pollevent uk_file_poll(const struct uk_file *f, uk_pollevent req)
{
	return uk_file_poll_until(f, req, 0);
}

/* Wait for file readiness. The optional out mask is zero on timeout. */
static inline int
uk_file_poll_interruptible(const struct uk_file *f, uk_pollevent req,
			   __nsec deadline, uk_pollevent *events)
{
	return _uk_pollq_poll_until(&f->state->pollq, req, deadline, f,
				    UK_THREAD_WAIT_TERM, events);
}

/* Like uk_file_poll_interruptible(), but a pending signal handler also ends
 * the wait with -EINTR, as for epoll_wait(2) on Linux.
 */
static inline int
uk_file_poll_sigintr(const struct uk_file *f, uk_pollevent req,
		     __nsec deadline, uk_pollevent *events)
{
	return _uk_pollq_poll_until(&f->state->pollq, req, deadline, f,
				    UK_THREAD_WAIT_SIGINTR, events);
}

static inline int uk_file_wait_interruptible(const struct uk_file *f,
					     uk_pollevent req)
{
	return uk_file_poll_interruptible(f, req, 0, NULL);
}

static inline
uk_pollevent uk_file_event_clear(const struct uk_file *f, uk_pollevent clr)
{
	return uk_file_state_event_clear(f->state, clr);
}

static inline
uk_pollevent uk_file_event_set(const struct uk_file *f, uk_pollevent set)
{
	return uk_file_state_event_set(f->state, set);
}

static inline
uk_pollevent uk_file_event_assign(const struct uk_file *f, uk_pollevent set)
{
	return uk_file_state_event_assign(f->state, set);
}

#endif /* __UKFILE_FILE_H__ */
