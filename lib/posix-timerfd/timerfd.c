/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <sys/time.h>
#include <poll.h>

#include <uk/plat/time.h>
#include <uk/assert.h>
#include <uk/essentials.h>
#include <uk/errptr.h>
#include <uk/file/nops.h>
#include <uk/posix-fd.h>
#include <uk/posix-time.h>
#include <uk/posix-timerfd.h>
#include <uk/refcount.h>
#include <uk/sched.h>
#include <uk/timeutil.h>

#if CONFIG_LIBPOSIX_FDTAB
#include <uk/posix-fdtab.h>
#include <uk/syscall.h>
#endif /* CONFIG_LIBPOSIX_FDTAB */


static const char TIMERFD_VOLID[] = "timerfd_vol";

#define TIMERFD_FNAME "timerfd"
#define TIMERFD_FNAME_LEN (sizeof(TIMERFD_FNAME) - 1)

struct timerfd_node {
	struct itimerspec set;
	__u64 val;
	__u64 total;
	clockid_t clkid;
	struct uk_thread *upthread;
};

struct timerfd_alloc {
	struct uk_alloc *alloc;
	/* One reference for the file object, one for its update thread */
	__atomic memref;
	struct uk_file f;
	uk_file_refcnt frefcnt;
	struct uk_file_state fstate;
	struct timerfd_node node;
};

struct timerfd_status {
	__u64 exp;
	__nsec next;
};

/* Internal */

static inline
struct timerfd_status _timerfd_valnext(const struct itimerspec *set,
				       const struct timespec *now)
{
	struct timerfd_status ret;
	__snsec passed = uk_time_spec_nsecdiff(&set->it_value, now);

	if (passed >= 0) {
		/* Now is after set */
		__nsec period = uk_time_spec_to_nsec(&set->it_interval);

		ret.exp = 1;
		if (period) {
			ret.exp += passed/period;
			ret.next = ret.exp * period - passed;
		} else {
			ret.next = 0;
		}
	} else {
		/* Now is before set */
		ret.exp = 0;
		ret.next = -passed;
	}
	return ret;
}

static __nsec _timerfd_update(const struct uk_file *f)
{
	__nsec deadline;
	struct timespec t;
	__nsec now;
	struct timerfd_status st;
	struct timerfd_node *d = (struct timerfd_node *)f->node;
	struct itimerspec set = d->set;

	/* Clear & sleep if timer disarmed */
	if (!set.it_value.tv_sec && !set.it_value.tv_nsec) {
		if (d->val) {
			uk_file_event_clear(f, UKFD_POLLIN);
			d->val = 0;
		}
		return 0;
	}

	/* Get time & decide value & deadline */
	uk_sys_clock_gettime(d->clkid, &t);
	now = ukplat_monotonic_clock();
	st = _timerfd_valnext(&set, &t);
	deadline = now + st.next;

	/* Update val & events */
	UK_ASSERT(st.exp >= d->total);
	if (st.exp > d->total) {
		d->val += st.exp - d->total;
		d->total = st.exp;
		uk_file_event_set(f, UKFD_POLLIN);
	}
	return deadline;
}

static void _timerfd_set(struct timerfd_node *d, const struct itimerspec *set)
{
	if (!set->it_value.tv_sec && !set->it_value.tv_nsec) {
		/* Disarm */
		if (d->set.it_value.tv_sec || d->set.it_value.tv_nsec) {
			d->set.it_value = set->it_value;
			uk_thread_wake(d->upthread);
		}
	} else {
		/* Arm */
		d->set.it_value = set->it_value;
		d->set.it_interval = set->it_interval;
		d->total = 0;
		uk_thread_wake(d->upthread);
	}
}

/* Ops */

static ssize_t timerfd_read(const struct uk_file *f,
			    const struct iovec *iov, size_t iovcnt,
			    size_t off, long flags __unused)
{
	struct timerfd_node *d;
	__u64 v;

	if (unlikely(f->vol != TIMERFD_VOLID))
		return -EINVAL;
	if (unlikely(off))
		return -EINVAL;
	if (unlikely(!iovcnt || iov[0].iov_len < sizeof(__u64)))
		return -EINVAL;
	if (unlikely(!iov[0].iov_base))
		return -EFAULT;

	d = (struct timerfd_node *)f->node;
	uk_file_event_clear(f, UKFD_POLLIN);
	v = uk_exchange_n(&d->val, 0);
	if (!v)
		return -EAGAIN;
	*(__u64 *)(iov[0].iov_base) = v;
	return sizeof(v);
}

static __noreturn void timerfd_updatefn(void *arg)
{
	__nsec deadline;
	const struct uk_file *f = (struct uk_file *)arg;

	UK_ASSERT(f->vol == TIMERFD_VOLID);
	for (;;) {
		uk_file_wlock(f);
		deadline = _timerfd_update(f);
		/* Unlock & wait */
		uk_thread_block_until(uk_thread_current(), deadline);
		uk_file_wunlock(f);

		uk_sched_yield();
	}
}

static void timerfd_put(struct timerfd_alloc *al)
{
	if (uk_refcount_release(&al->memref))
		uk_free(al->alloc, al);
}

/* Use the priv field in `struct uk_thread` to store current
 * `struct timerfd_node` and mark the pointer to update thread as NULL to avoid
 * terminating it twice.
 */
static void timerfd_updatefn_dtor(struct uk_thread *t)
{
	struct timerfd_node *tn;

	UK_ASSERT(t);
	UK_ASSERT(t->priv);

	tn = (struct timerfd_node *)t->priv;
	tn->upthread = NULL;
	timerfd_put(__containerof(tn, struct timerfd_alloc, node));
}

static void timerfd_release(const struct uk_file *f, int what)
{
	struct timerfd_node *d;

	UK_ASSERT(f);
	UK_ASSERT(f->vol == TIMERFD_VOLID);

	d = (struct timerfd_node *)f->node;
	if (d->upthread && (what & UK_FILE_RELEASE_RES)) {

		/* Disarm. If the update thread belongs to another CPU, it can
		 * still use the file until its scheduler has released it.
		 */
		uk_file_rlock(f);
		uk_thread_terminate(d->upthread);
		uk_file_runlock(f);
	}
	if (what & UK_FILE_RELEASE_OBJ)
		timerfd_put(__containerof(f, struct timerfd_alloc, f));
}

static const struct uk_file_ops timerfd_ops = {
	.read = timerfd_read,
	.write = uk_file_nop_write,
	.mem = uk_file_nop_mem,
	.getstat = uk_file_nop_getstat,
	.setstat = uk_file_nop_setstat,
	.ctl = uk_file_nop_ctl
};

/* File creation */

struct uk_file *uk_timerfile_create(clockid_t id)
{
	struct uk_alloc *a;
	struct timerfd_alloc *al;
	struct uk_thread *ut;

	/* Check clock id */
	if (unlikely(uk_sys_clock_getres(id, NULL)))
		return ERR2PTR(-EINVAL);

	/* Alloc stuff */
	a = uk_alloc_get_default();
	al = uk_malloc(a, sizeof(*al));
	if (unlikely(!al))
		return ERR2PTR(-ENOMEM);

	/* Fill in fields */
	al->alloc = a;
	uk_refcount_init(&al->memref, 1);
	al->node = (struct timerfd_node){
		.set = {
			.it_interval = {0, 0},
			.it_value = {0, 0},
		},
		.val = 0,
		.clkid = id,
		.upthread = NULL
	};
	al->fstate = UK_FILE_STATE_INIT_VALUE(al->fstate);
	al->frefcnt = UK_FILE_REFCNT_INIT_VALUE(al->frefcnt);
	al->f = (struct uk_file){
		.vol = TIMERFD_VOLID,
		.node = &al->node,
		.refcnt = &al->frefcnt,
		.state = &al->fstate,
		.ops = &timerfd_ops,
		._release = timerfd_release
	};

	ut = uk_sched_thread_create_fn1(
		uk_sched_current(),
		timerfd_updatefn, &al->f,
		0x0, 0x0, false, false,
		"timerfd_update_thread",
		NULL, &timerfd_updatefn_dtor);
	if (unlikely(!ut)) {
		uk_free(a, al);
		return ERR2PTR(-ENODEV);
	}
	/* We store in `struct timerfd_node` a reference to this very thread
	 * so that we can terminate it on a specific timer fd's release.
	 * However this thread may be terminated by other process or
	 * scheduling events, that are not timerfd aware.
	 * So use this to mark this reference as NULL in such cases so that
	 * we do not double terminate a thread.
	 */
	uk_refcount_acquire(&al->memref);
	ut->priv = &al->node;
	al->node.upthread = ut;

	return &al->f;
}

/* Internal API */

#if CONFIG_LIBPOSIX_FDTAB

int uk_sys_timerfd_create(clockid_t id, int flags)
{
	int ret;
	struct uk_file *timerf;
	unsigned int mode = O_RDONLY|UKFD_O_NOSEEK;

	/* Get file */
	timerf = uk_timerfile_create(id);
	if (unlikely(PTRISERR(timerf)))
		return PTR2ERR(timerf);

	/* Register fd */
	if (flags & TFD_NONBLOCK)
		mode |= O_NONBLOCK;
	if (flags & TFD_CLOEXEC)
		mode |= O_CLOEXEC;
	ret = uk_fdtab_open_named(timerf, mode, TIMERFD_FNAME,
				  TIMERFD_FNAME_LEN);
	uk_file_release(timerf);
	return ret;
}

#endif /* CONFIG_LIBPOSIX_FDTAB */

/**
 * Return non-zero if `val` contains either negative or non-canonical times.
 */
static inline
int timerfd_check_settime(const struct itimerspec *val)
{
	return !uk_time_spec_canonical(&val->it_value) ||
	       !uk_time_spec_canonical(&val->it_interval) ||
	       !uk_time_spec_positive(&val->it_value) ||
	       !uk_time_spec_positive(&val->it_interval);
}

int uk_sys_timerfd_settime(const struct uk_file *f, int flags,
			   const struct itimerspec *new_value,
			   struct itimerspec *old_value)
{
	struct timerfd_node *d;
	const struct itimerspec *set;
	struct itimerspec absset;
	struct timespec t;
	const int disarm = !new_value->it_value.tv_sec &&
			   !new_value->it_value.tv_nsec;
	const int abstime = !!(flags & TFD_TIMER_ABSTIME);

	if (unlikely(flags & ~TFD_TIMER_ABSTIME))
		return -EINVAL;
	if (unlikely(f->vol != TIMERFD_VOLID))
		return -EINVAL;
	if (unlikely(timerfd_check_settime(new_value)))
		return -EINVAL;

	d = f->node;
	uk_file_wlock(f);
	if (old_value || !(disarm || abstime))
		uk_sys_clock_gettime(d->clkid, &t);

	if (disarm || abstime) {
		set = new_value;
	} else {
		absset.it_interval = new_value->it_interval;
		absset.it_value = uk_time_spec_sum(&new_value->it_value, &t);
		set = &absset;
	}
	if (old_value) {
		struct timerfd_status st = _timerfd_valnext(&d->set, &t);

		old_value->it_interval = d->set.it_interval;
		old_value->it_value = uk_time_spec_from_nsec(st.next);
	}
	_timerfd_set(d, set);
	(void)_timerfd_update(f);
	uk_file_wunlock(f);
	return 0;
}

int uk_sys_timerfd_gettime(const struct uk_file *f,
			   struct itimerspec *curr_value)
{
	struct timerfd_node *d;
	struct timespec t;
	struct timerfd_status st;
	struct itimerspec set;

	if (unlikely(f->vol != TIMERFD_VOLID))
		return -EINVAL;

	d = f->node;
	uk_file_rlock(f);
	uk_sys_clock_gettime(d->clkid, &t);
	set = d->set;
	st = _timerfd_valnext(&set, &t);
	uk_file_runlock(f);

	curr_value->it_interval = set.it_interval;
	curr_value->it_value = uk_time_spec_from_nsec(st.next);
	return 0;
}

#if CONFIG_LIBPOSIX_FDTAB
/* Syscalls */

UK_SYSCALL_R_DEFINE(int, timerfd_create, int, id, int, flags)
{
	return uk_sys_timerfd_create(id, flags);
}

UK_SYSCALL_R_DEFINE(int, timerfd_settime, int, fd, int, flags,
		    const struct itimerspec *, new_value,
		    struct itimerspec *, old_value)
{
	int r;
	struct uk_ofile *of;

	if (unlikely(!new_value))
		return -EFAULT;

	of = uk_fdtab_get(fd);
	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_timerfd_settime(of->file, flags, new_value, old_value);
	uk_ofile_release(of);
	return r;
}

UK_SYSCALL_R_DEFINE(int, timerfd_gettime, int, fd,
		    struct itimerspec *, curr_value)
{
	int r;
	struct uk_ofile *of;

	if (unlikely(!curr_value))
		return -EFAULT;

	of = uk_fdtab_get(fd);
	if (unlikely(!of))
		return -EBADF;
	r = uk_sys_timerfd_gettime(of->file, curr_value);
	uk_ofile_release(of);
	return r;
}
#endif /* CONFIG_LIBPOSIX_FDTAB */
