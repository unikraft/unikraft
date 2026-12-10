/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Cooperative "step" execution model for Hyperlight guests.
 * See include/hyperlight/step.h for the design.
 */

#include <string.h>
#include <errno.h>
#include <uk/arch/types.h>
#include <uk/arch/time.h>
#include <uk/plat/time.h>
#include <uk/alloc.h>
#include <uk/essentials.h>
#include <uk/init.h>
#include <uk/lcpu.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#if CONFIG_LIBDEVFS && CONFIG_LIBPOSIX_PROCESS_MULTITHREADING && \
	CONFIG_LIBSYSCALL_SHIM_HANDLER
#include <uk/prio.h>
#include <uk/process.h>
#include <uk/syscall.h>
#include <uk/wait.h>
#define HL_ENDING 1
#else
#define HL_ENDING 0
#endif
#if CONFIG_LIBDEVFS
#include <vfscore/uio.h>
#include <devfs/device.h>
#endif /* CONFIG_LIBDEVFS */

#if CONFIG_LIBUKRANDOM
#include <uk/random.h>
#endif /* CONFIG_LIBUKRANDOM */

#include <hyperlight/console.h>
#include <hyperlight/dispatch.h>
#include <hyperlight/hcall.h>
#include <hyperlight/postcard.h>
#include <hyperlight/resolv.h>
#include <hyperlight/step.h>
#include <hyperlight/time.h>
#include <hyperlight/transport.h>

#ifdef CONFIG_LIBHOSTFS
/* Make the hostfs mounts match the host's after a snapshot restore.
 * Defined in lib/hostfs.
 */
extern void hostfs_resume(void);
/* Drop every file mapping: the host's window starts empty. */
extern void hostfs_map_reset(void);
extern void hostfs_resume_list(const char *mounts, __sz mounts_len);
#endif /* CONFIG_LIBHOSTFS */

#ifdef CONFIG_LIBHOSTSOCK
/* Re-poll every host-proxied socket and post readiness events, waking any
 * thread parked on one (a blocking recv/accept that returned EAGAIN and
 * yielded via uk_file_poll).  Defined in lib/hostsock.
 */
extern int hostsock_rescan_events(void);
/* Re-create the guest's host sockets after a snapshot restore. */
extern void hostsock_resume(void);
#endif /* CONFIG_LIBHOSTSOCK */

/* The relative delay reported when a deadline fell due while control was
 * switching back to the yield thread.  The protocol is "0 = no timer, N =
 * re-enter within N ns", so the smallest positive delay says "already due,
 * come straight back"; the host needs no matching constant.
 */
#define HL_STEP_DUE_NS 1ULL

/* What the guest tells the host, each as a named host function: the
 * protocol is the names and their typed arguments, nothing is encoded.
 *
 *   Yield(ns, flags, status, result)
 *                     every thread is blocked; the next timer fires in ns
 *                     (0: none).  Sent at every boundary, and once at boot
 *                     complete.  It also carries what the entry saw of the
 *                     call in flight, so a call costs no exit of its own:
 *                     HL_YIELD_STARTED, the reader took the call and it
 *                     is still running; HL_YIELD_DONE, it returned, with
 *                     status (0, or what the driver wrote to the device)
 *                     and result (what it returned; empty: nothing).
 *   DriverReady()     /dev/hlcall was opened: named calls are served.
 *   CallStarted()     the reader took a named call; sent on its own only
 *                     when no Yield follows (hyperlight_step_flush()).
 *   CallDone(status, result)
 *                     that call returned; likewise on its own only when no
 *                     Yield follows.
 *   CallRejected()    a named call had no reader, or did not fit.
 *
 * Exited(status), the process exit, is not the step model's: every
 * kernel on this platform sends it from the shutdown path (shutdown.c).
 *
 * After a restore, DriverReady and CallStarted are sent again if they
 * hold, so the new host learns them (see hl_resume()).  Every send is
 * best-effort: a host lacking one of these functions does not learn that
 * fact, and nothing else breaks.
 */
static void hl_emit(const char *event)
{
	__s32 out;

	(void)hl_hcall_int(event, NULL, 0, &out);
}

static void hl_emit_done(__s32 status, const __u8 *buf, __u64 len)
{
	struct hl_param p[2];
	__s32 out;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = status;
	p[1].type = HL_PV_HLVECBYTES;
	p[1].vec.ptr = buf;
	p[1].vec.len = (__u32)len;
	(void)hl_hcall_int("CallDone", p, 2, &out);
}

#define HL_YIELD_STARTED 1
#define HL_YIELD_DONE    2

/* What the entry saw of the call in flight, for its Yield. */
static int hl_start_pending;
static int hl_done_pending;
static __s32 hl_call_fail_status;      /* from the driver's write(); 0 = success */
static __u8 *hl_result_buf;            /* the result the driver wrote */
static __u64 hl_result_len;            /* 0 = none */

/* The call's report went out: clear it, and the result it carried. */
static void hl_step_forget_pending(void)
{
	if (hl_done_pending) {
		hl_result_len = 0;
		hl_call_fail_status = 0;
	}
	hl_done_pending = 0;
	hl_start_pending = 0;
}

/* A boundary: every thread is blocked and the next timer fires in @ns
 * (0: none), with what this entry saw of the call in flight.  The call's
 * start is reported only if it is still running: a return implies it.
 */
#if CONFIG_LIBDEVFS
static int hl_async_flush(void);
static int hl_async_can_yield(void);
static void hl_async_return_yield(__u64 ns);
static void hl_async_batch_init(void);
#endif

static void hl_emit_yield(__u64 ns)
{
	struct hl_param p[4];
	__s32 out, flags = 0;

#if CONFIG_LIBDEVFS
	if (hyperlight_dispatch_active()) {
		hl_async_return_yield(ns);
		hl_step_forget_pending();
		return;
	}
#endif
	if (hl_done_pending)
		flags = HL_YIELD_DONE;
	else if (hl_start_pending)
		flags = HL_YIELD_STARTED;

	p[0].type = HL_PV_HLULONG;
	p[0].u64_val = ns;
	p[1].type = HL_PV_HLINT;
	p[1].i32_val = flags;
	p[2].type = HL_PV_HLINT;
	p[2].i32_val = hl_done_pending ? hl_call_fail_status : 0;
	p[3].type = HL_PV_HLVECBYTES;
	p[3].vec.ptr = hl_done_pending && hl_result_len ? hl_result_buf : (const __u8 *)"";
	p[3].vec.len = hl_done_pending ? (__u32)hl_result_len : 0;
#if CONFIG_LIBDEVFS
	hl_async_flush();
#endif
	(void)hl_hcall_int("Yield", p, 4, &out);
	hl_step_forget_pending();
}

/* The guest function that drives the scheduler, and the one the host
 * uses in its place for the first entry after restoring this guest from a
 * snapshot.  Any other name is an application-level call for the
 * /dev/hlcall reader.
 */
static const char hl_step_fn_name[] = "step";
static const char hl_async_step_fn_name[] = "step_async";
static void hl_async_init(void)
{
#if CONFIG_LIBDEVFS
	struct hl_param p = { .type = HL_PV_HLULONG, .u64_val = 1 };
	__u64 version = 0;

	if (hl_hcall_ulong("AsyncHostCallInit", &p, 1, &version) < 0 ||
	    version != 1)
		UK_CRASH("incompatible async host-call ABI\n");
	hl_async_batch_init();
#endif
}
static const char hl_resume_fn_name[] = "resume";

/* ── Pump state ──────────────────────────────────────────────────── */

/* The yield thread: the guest thread that is "current" whenever the VM
 * is halted.  Created at boot, parked until the first idle, and from
 * then on the thread every host entry runs on (see the header).
 */
static struct uk_thread *hl_yield_thread;

/* The deadline the scheduler went idle with at boot, reported by the
 * boot-complete halt: a workload that sleeps before anything else happens
 * is waiting on it.
 */
static __nsec hl_boot_wakeup;

/* Meaningful only while a pump is in flight. */
static int hl_pump_active;
static struct uk_thread *hl_pump_idle;
static __nsec hl_pump_wakeup;

/* ── Named-call queue (/dev/hlcall) ──────────────────────────────── */

/* Sized from the H2G buffers (hyperlight_dispatch_max_call) at init:
 * the host decides how large a call can be, the guest never guesses.
 */
static __u8 *hl_call_buf;
static __u64 hl_call_cap;
static __u64 hl_call_len;              /* 0 = nothing queued */
static struct uk_thread *hl_call_reader; /* thread blocked in read() */
static int hl_call_opened;             /* a driver has opened the device */
static __u64 hl_restores;              /* HLCALL_IOC_RESTORES */

/* The host's environment as the kernel last fetched it, and its version:
 * HLCALL_IOC_GETENV answers from here, with no host call, while the call
 * in flight carries the same version.  The host bumps it whenever the
 * environment changes, and on every restore.
 */
static __u64 hl_call_env_version;
static char *hl_env_cache;
static __u64 hl_env_cache_len;
static __u64 hl_env_cache_version;

/* The environment the kernel last could not take, by the version the
 * call carried and the size the host reported: reported once, not on
 * each named call that runs this, since the console is the workload's
 * output.  Under a nonzero version it is not fetched again either until
 * the host bumps the version, as it does for a new host (after a
 * restore) or a changed environment; a host that sends no version gets
 * a fetch every time, and a report when the size changes.
 */
static __u64 hl_env_failed_version;
static int hl_env_failed_len = -1;

/* An allocation failure is the kernel's own, not the environment's:
 * reported once, and the allocation retried every time.
 */
static int hl_env_nomem_reported;

/* The host's environment for @version, fetched with GetEnvVars only when
 * the version is not the one the copy was fetched under (0: always).
 * Returns 1 if it was fetched, 0 if the copy stood, -1 if it cannot be
 * had (no GetEnvVars on the host or the host call failed, no memory for
 * the copy, or hl_hcall_max_payload() bytes or more; under the nonzero
 * version that did not fit, -1 again with no host call);
 * *buf is NUL-terminated, *len without the final NUL.
 */
int hyperlight_step_env(__u64 version, const char **buf, __sz *len)
{
	__u64 cap = hl_hcall_max_payload();
	int n;

	if (version && version == hl_env_failed_version)
		return -1;
	if (!hl_env_cache) {
		hl_env_cache = cap ? uk_malloc(uk_alloc_get_default(), cap) : NULL;
		if (unlikely(!hl_env_cache)) {
			if (!hl_env_nomem_reported) {
				hl_env_nomem_reported = 1;
				uk_pr_err("step: no memory for the host environment\n");
			}
			return -1;
		}
	}
	if (version && version == hl_env_cache_version) {
		*buf = hl_env_cache;
		*len = hl_env_cache_len;
		return 0;
	}
	n = hl_call_get_env_vars(hl_env_cache, cap);
	if (n < 0) {
		/* No GetEnvVars on this host, or the call failed: no report,
		 * as a host may well serve no environment.
		 */
		hl_env_cache_version = 0;
		return -1;
	}
	if ((__u64)n >= cap) {
		if (version != hl_env_failed_version || n != hl_env_failed_len)
			uk_pr_err("step: host environment (%d bytes) does not fit\n",
				  n);
		hl_env_failed_version = version;
		hl_env_failed_len = n;
		hl_env_cache_version = 0;
		return -1;
	}
	hl_env_failed_version = 0;
	hl_env_failed_len = -1;
	hl_env_cache[n] = '\0';
	hl_env_cache_len = n;
	hl_env_cache_version = version;
	*buf = hl_env_cache;
	*len = hl_env_cache_len;
	return 1;
}

/* Queue a named FunctionCall for the device reader.
 *
 * A guest that never opens the device (a plain Linux binary run under the
 * pump) has nobody to serve the call; report it rejected at once so the
 * host fails the call instead of waiting forever for a reader.
 */
static void hl_route_call(const __u8 *fc, __u64 fc_len,
			  const struct hl_pc_call *call)
{
	if (!hl_call_opened) {
		uk_pr_warn("hyperlight: named call rejected, no /dev/hlcall reader\n");
		hl_emit("CallRejected");
		return;
	}
	if (unlikely(!hl_call_buf || fc_len > hl_call_cap)) {
		uk_pr_err("hyperlight: cannot queue a %llu-byte named call\n",
			  (unsigned long long)fc_len);
		hl_emit("CallRejected");
		return;
	}
	/* One call at a time: the host drives a named call to completion
	 * before issuing the next, so an unconsumed one here is a host bug.
	 */
	if (unlikely(hl_call_len)) {
		uk_pr_warn("hyperlight: named call dropped, previous one not yet consumed\n");
		return;
	}
	memcpy(hl_call_buf, fc, fc_len);
	hl_call_len = fc_len;
	hl_call_env_version = hl_pc_env_version(call);
	if (hl_call_reader)
		uk_thread_wake(hl_call_reader);
}

/* A call has been handed to the reader and not yet completed. */
static int hl_call_in_flight;

#if CONFIG_LIBDEVFS
/* The device's buffers, sized when it is first opened. */
/* What CallDone carries: hl_hcall_max_payload(). */
static __u64 hl_result_cap;
/* A HostCall reply, hl_reply_cap bytes. */
static __u8 *hl_reply_buf;
/* What a reply holds: hl_transport_payload_cap(). */
static __u64 hl_reply_cap;
/* A HostCall's name and args, hl_hcall_max_payload() bytes. */
static __u8 *hl_args_buf;

static int hlcall_open(struct device *dev __unused, int mode __unused)
{
	/* The buffers for results and host call replies are allocated when
	 * a driver first opens the device, once host calls are up and their
	 * payload size known.  Without them a result is refused (EMSGSIZE)
	 * and a host call fails (ENOMEM); a status alone still goes through.
	 */
	if (!hl_result_buf) {
		hl_result_cap = hl_hcall_max_payload();
		hl_result_buf = hl_result_cap ?
			uk_malloc(uk_alloc_get_default(), hl_result_cap) : NULL;
		if (unlikely(!hl_result_buf)) {
			uk_pr_err("hyperlight: no memory for a %llu-byte call result\n",
				  (unsigned long long)hl_result_cap);
			hl_result_cap = 0;
		}
	}
	if (!hl_reply_buf && hl_transport_payload_cap()) {
		hl_reply_cap = hl_transport_payload_cap();
		hl_reply_buf = uk_malloc(uk_alloc_get_default(), hl_reply_cap);
		if (unlikely(!hl_reply_buf))
			uk_pr_err("hyperlight: no memory for a %llu-byte host call reply\n",
				  (unsigned long long)hl_reply_cap);
	}
	if (!hl_args_buf && hl_hcall_max_payload()) {
		hl_args_buf = uk_malloc(uk_alloc_get_default(),
					hl_hcall_max_payload());
		if (unlikely(!hl_args_buf))
			uk_pr_err("hyperlight: no memory for a %llu-byte host call\n",
				  (unsigned long long)hl_hcall_max_payload());
	}
	hl_call_opened = 1;
	hl_emit("DriverReady");
	return 0;
}

/* Block until a named call is queued, then hand its FunctionCall bytes
 * to the caller.  Coming back for the next call means the previous one
 * completed; the pump reports that on its next return.
 */
static int hlcall_read(struct device *dev __unused, struct uio *uio,
		       int flags __unused)
{
	__u8 *buf;
	__u64 cap, n;

	if (unlikely(!uio->uio_iov || uio->uio_iovcnt < 1))
		return EINVAL;
	buf = uio->uio_iov->iov_base;
	cap = uio->uio_iov->iov_len;

	/* Reported with the entry's Yield (hl_emit_yield()). */
	if (hl_call_in_flight) {
		hl_call_in_flight = 0;
		hl_done_pending = 1;
	}

	while (!hl_call_len) {
		hl_call_reader = uk_thread_current();
		uk_thread_block(hl_call_reader);
		uk_sched_yield();
	}
	hl_call_reader = NULL;

	n = MIN(hl_call_len, cap);
	memcpy(buf, hl_call_buf, n);
	hl_call_len = 0;
	hl_call_in_flight = 1;
	hl_start_pending = 1;
	uio->uio_resid -= (ssize_t)n;

	return 0;
}

/* The driver reports how the call it is serving went: a 32-bit status,
 * 0 for success, optionally followed by what the call returned.  Written
 * before the next read(), which reports the call done with the status
 * and the result, one host call (CallDone).  The kernel
 * interprets neither.  A result travels as a host call's parameter, so it
 * is at most hl_hcall_max_payload() bytes; a larger one is refused
 * (EMSGSIZE) rather than lost on the way.
 */
static int hlcall_write(struct device *dev __unused, struct uio *uio,
			int flags __unused)
{
	__u8 *st;
	__u64 total = 0, pos = 0;
	__s32 status;
	int i;

	if (unlikely(!uio->uio_iov || uio->uio_iovcnt < 1))
		return EINVAL;
	if (!hl_call_in_flight)
		return EPERM;
	for (i = 0; i < uio->uio_iovcnt; i++)
		total += uio->uio_iov[i].iov_len;
	if (unlikely(total < sizeof(status)))
		return EINVAL;
	if (total - sizeof(status) > hl_result_cap)
		return EMSGSIZE;

	/* The status, then the result, gathered from however many iovecs
	 * the driver wrote them with.
	 */
	st = (__u8 *)&status;
	for (i = 0; i < uio->uio_iovcnt; i++) {
		const __u8 *b = uio->uio_iov[i].iov_base;
		__u64 n = uio->uio_iov[i].iov_len;

		while (n) {
			__u64 k;

			if (pos < sizeof(status)) {
				k = MIN(n, sizeof(status) - pos);
				memcpy(st + pos, b, k);
			} else {
				k = n;
				memcpy(hl_result_buf + (pos - sizeof(status)), b, k);
			}
			pos += k;
			b += k;
			n -= k;
		}
	}
	hl_call_fail_status = status;
	hl_result_len = total - sizeof(status);
	uio->uio_resid -= (ssize_t)total;
	return 0;
}

struct hl_async_wait {
	struct hl_async_wait *next;
	struct uk_thread *thread;
	__u64 id;
	__u8 *out;
	__u8 *destination;
	__u64 cap, len;
	int done;
	int error;
	__u32 queued_len;
	int strip_tag;
	int must_submit;
	int uninterruptible;
#if HL_ENDING
	int pid;	/* the waiting thread's process; < 0: none */
#endif
};

static struct hl_async_wait *hl_async_waiters;
static unsigned int hl_async_waiter_count;
#define HL_ASYNC_BATCH_COUNT 64
static struct hl_async_wait *hl_batch_waiters[HL_ASYNC_BATCH_COUNT];
static __u8 *hl_batch_buf;
static __u8 *hl_halt_report;
static __sz hl_halt_len;
static __u64 hl_guest_request_id = 1ULL << 63;
static __u64 hl_batch_cap, hl_batch_len = 12;
static __u64 hl_batch_cancellations[HL_ASYNC_BATCH_COUNT];
static unsigned int hl_cancel_count;
static unsigned int hl_batch_count;

static void hl_async_unqueue(struct hl_async_wait *wait)
{
	__u64 pos = 12;
	unsigned int i;

	for (i = 0; i < hl_batch_count; i++) {
		if (hl_batch_waiters[i] == wait) {
			memmove(hl_batch_buf + pos,
				hl_batch_buf + pos + wait->queued_len,
				hl_batch_len - pos - wait->queued_len);
			hl_batch_len -= wait->queued_len;
			memmove(&hl_batch_waiters[i], &hl_batch_waiters[i + 1],
				(--hl_batch_count - i) * sizeof(wait));
			wait->queued_len = 0;
			return;
		}
		pos += hl_batch_waiters[i]->queued_len;
	}
}

#if HL_ENDING
/* A process that is ending its other threads: one of its threads called
 * exit_group(), or execve() and the new image is loaded.
 *
 * Those threads are ended where they stand (pprocess_exit(),
 * pprocess_cleanup()), and one parked on the host stands inside a call
 * that generic code made holding a lock: a socket's file lock around
 * hostsock, a vnode's around hostfs, a stream's around a console read.
 * Ended there, it keeps the lock for good, for every process that shares
 * the object. So before the owner goes on to end them, its siblings leave
 * the host: the waits that can be are completed with EINTR, the owner
 * waits until none is parked, and until it is done none of them parks
 * again (hl_ending_refuse()). A sibling that was found parked, or made to
 * fail this way, does not go back to the program, which could only call
 * again: it stops on its way out of the system call, where it holds
 * nothing.
 *
 * A fatal signal needs none of this: it interrupts the threads and waits
 * for them itself (uk_sigact_term()).
 */
struct hl_ending {
	struct hl_ending *next;
	struct uk_thread *owner;
	int pid;
	/* exit_group(): the process ends, whatever happens.  Not so
	 * execve(): a handler of its event may yet fail it, and every
	 * thread goes on.
	 */
	int exits;
};

static struct hl_ending *hl_endings;
/* Woken when a wait is gone, and when an ending is. */
static DEFINE_WAIT_QUEUE(hl_ending_wq);
/* This thread was caught by an ending: it stops at its syscall exit. */
static __thread int hl_ending_stop;
/* This thread is in a system call that waits on a file (hl_ending_waits()):
 * its process's pid + 1, or 0.
 */
static __thread int hl_ending_call;

/* The calling thread's process, or < 0 for none. A thread of the kernel's
 * may have no TLS, where uk_sys_getpid() looks.
 */
static int hl_ending_pid(void)
{
	if (!(uk_thread_current()->flags & UK_THREADF_UKTLS))
		return -1;
	return uk_sys_getpid();
}

/* The ending of @pid that @self is on the wrong side of. */
static struct hl_ending *hl_ending_find(int pid, struct uk_thread *self)
{
	struct hl_ending *e;

	if (pid < 0)
		return NULL;
	for (e = hl_endings; e; e = e->next)
		if (e->pid == pid && e->owner != self)
			return e;
	return NULL;
}

/* Whether the calling thread must not park: its process is ending it. */
static int hl_ending_refuse(void)
{
	return unlikely(hl_endings) &&
	       hl_ending_find(hl_ending_pid(), uk_thread_current());
}

/* @owner is done ending its process, one way or the other. */
static void hl_ending_drop(struct uk_thread *owner)
{
	struct hl_ending **link = &hl_endings, *e;
	int dropped = 0;

	while ((e = *link)) {
		if (e->owner != owner) {
			link = &e->next;
			continue;
		}
		*link = e->next;
		uk_free(uk_alloc_get_default(), e);
		dropped = 1;
	}
	if (dropped)
		uk_waitq_wake_up(&hl_ending_wq);
}
#endif /* HL_ENDING */

static void hl_async_remove(struct hl_async_wait *wait)
{
	struct hl_async_wait **link = &hl_async_waiters;

	if (wait->queued_len)
		hl_async_unqueue(wait);
	while (*link && *link != wait)
		link = &(*link)->next;
	if (*link)
		*link = wait->next;
	hl_async_waiter_count--;
	uk_free(uk_alloc_get_default(), wait);
#if HL_ENDING
	if (unlikely(hl_endings))
		uk_waitq_wake_up(&hl_ending_wq);
#endif /* HL_ENDING */
}

static void hl_async_cancel(__u64 id)
{
	unsigned int i;

	if (!id)
		return;
	for (i = 0; i < hl_cancel_count; i++)
		if (hl_batch_cancellations[i] == id)
			return;
	if (hl_cancel_count == HL_ASYNC_BATCH_COUNT ||
	    hl_batch_len + (hl_cancel_count + 1) * 8 > hl_batch_cap)
		hl_async_flush();
	hl_batch_cancellations[hl_cancel_count++] = id;
}

/* A killed thread must never receive a reply into its released stack. */
static void hl_async_thread_term(struct uk_thread *thread)
{
	struct hl_async_wait *w = hl_async_waiters, *next;

	while (w) {
		next = w->next;
		if (w->thread == thread) {
			if (w->must_submit && w->queued_len)
				hl_async_flush();
			if (!w->done || w->destination)
				hl_async_cancel(w->id);
			hl_async_remove(w);
		}
		w = next;
	}
#if HL_ENDING
	if (unlikely(hl_endings))
		hl_ending_drop(thread);
#endif /* HL_ENDING */
}

UK_THREAD_INIT_PRIO_FLAGS(0, hl_async_thread_term, 0, 0);

static __u32 hl_async_u32(const __u8 *p)
{
	return (__u32)p[0] | ((__u32)p[1] << 8) |
	       ((__u32)p[2] << 16) | ((__u32)p[3] << 24);
}

static __u64 hl_async_u64(const __u8 *p)
{
	return (__u64)hl_async_u32(p) | ((__u64)hl_async_u32(p + 4) << 32);
}

static void hl_async_put_u32(__u8 *p, __u32 value)
{
	p[0] = value;
	p[1] = value >> 8;
	p[2] = value >> 16;
	p[3] = value >> 24;
}

static void hl_async_batch_init(void)
{
	if (!hl_batch_buf) {
		hl_batch_cap = hl_hcall_max_payload();
		hl_batch_buf = uk_malloc(uk_alloc_get_default(), hl_batch_cap);
		hl_halt_report = uk_malloc(uk_alloc_get_default(), hl_batch_cap);
		if (!hl_batch_buf || !hl_halt_report)
			UK_CRASH("cannot allocate async submission buffers\n");
	}
}

static int hl_async_can_yield(void)
{
	/* Report header and guest-assigned IDs share the return payload. */
	return hyperlight_dispatch_active() &&
		32 + hl_batch_count * 8 + hl_batch_len + hl_cancel_count * 8 +
		(hl_done_pending ? hl_result_len : 0) <= hl_batch_cap;
}

static void hl_async_pack_batch(void)
{
	unsigned int i;

	hl_async_put_u32(hl_batch_buf, 2);
	hl_async_put_u32(hl_batch_buf + 4, hl_batch_count);
	hl_async_put_u32(hl_batch_buf + 8, hl_cancel_count);
	for (i = 0; i < hl_cancel_count; i++) {
		hl_async_put_u32(hl_batch_buf + hl_batch_len + i * 8,
				 hl_batch_cancellations[i]);
		hl_async_put_u32(hl_batch_buf + hl_batch_len + i * 8 + 4,
				 hl_batch_cancellations[i] >> 32);
	}
}

static int hl_async_flush(void)
{
	__u8 ids[HL_ASYNC_BATCH_COUNT * 12];
	struct hl_param p = { .type = HL_PV_HLVECBYTES };
	__sz len;
	unsigned int i, j;
	__u64 id;
	int woke = 0;
	struct hl_async_wait *wait;

	if (!hl_batch_count && !hl_cancel_count)
		return 0;
	hl_async_pack_batch();
	p.vec.ptr = hl_batch_buf;
	p.vec.len = hl_batch_len + hl_cancel_count * 8;
	if (hl_hcall_vecbytes("AsyncHostCallBatch", &p, 1,
			     ids, sizeof(ids), &len) < 0 ||
	    len != hl_batch_count * 12)
		UK_CRASH("async submission batch failed\n");
	for (i = 0; i < hl_batch_count; i++) {
		id = hl_async_u64(ids + i * 12);
		wait = hl_batch_waiters[i];
		wait->id = id;
		wait->queued_len = 0;
		if (id) {
			for (j = 0; j < i; j++)
				if (hl_batch_waiters[j]->id == id)
					UK_CRASH("duplicate async submission ID\n");
		} else {
			if (wait->cap < 5)
				UK_CRASH("invalid immediate batch result\n");
			wait->out[0] = 0;
			memcpy(wait->out + 1, ids + i * 12 + 8, 4);
			wait->len = 5;
			wait->done = 1;
			uk_thread_wake(wait->thread);
			woke = 1;
		}
	}
	hl_batch_count = 0;
	hl_cancel_count = 0;
	hl_batch_len = 12;
	return woke;
}

static void hl_async_return_yield(__u64 ns)
{
	__u64 result_len = hl_done_pending ? hl_result_len : 0;
	__u64 batch_len, pos;
	unsigned int i;
	__s32 flags = hl_done_pending ? HL_YIELD_DONE :
		      hl_start_pending ? HL_YIELD_STARTED : 0;
	__s32 status = hl_done_pending ? hl_call_fail_status : 0;

	/* Preserve the full application-result limit even when it leaves no
	 * room for the report header. This rare boundary uses the control call.
	 */
	if (result_len > hl_batch_cap - 32) {
		hl_emit_done(status, hl_result_buf, result_len);
		flags = status = 0;
		result_len = 0;
	}
	if (!hl_async_can_yield())
		hl_async_flush();
	batch_len = hl_batch_count || hl_cancel_count ?
		    hl_batch_len + hl_cancel_count * 8 : 0;
	hl_async_put_u32(hl_halt_report, 1);
	hl_async_put_u32(hl_halt_report + 4, ns);
	hl_async_put_u32(hl_halt_report + 8, ns >> 32);
	hl_async_put_u32(hl_halt_report + 12, flags);
	hl_async_put_u32(hl_halt_report + 16, status);
	hl_async_put_u32(hl_halt_report + 20, result_len);
	hl_async_put_u32(hl_halt_report + 24, batch_len);
	hl_async_put_u32(hl_halt_report + 28, hl_batch_count);
	pos = 32;
	if (result_len) {
		memcpy(hl_halt_report + pos, hl_result_buf, result_len);
		pos += result_len;
	}
	if (batch_len) {
		hl_async_pack_batch();
		memcpy(hl_halt_report + pos, hl_batch_buf, batch_len);
		pos += batch_len;
	}
	for (i = 0; i < hl_batch_count; i++) {
		struct hl_async_wait *wait = hl_batch_waiters[i];

		if (hl_guest_request_id == ~0ULL)
			UK_CRASH("guest request IDs exhausted\n");
		wait->id = ++hl_guest_request_id;
		wait->queued_len = 0;
		hl_async_put_u32(hl_halt_report + pos, wait->id);
		hl_async_put_u32(hl_halt_report + pos + 4, wait->id >> 32);
		pos += 8;
	}
	hl_halt_len = pos;
	hl_batch_count = hl_cancel_count = 0;
	hl_batch_len = 12;
}

static int hl_async_await(struct hl_async_wait *wait, __u64 *len)
{
	int error;

	while (!wait->done) {
		/* Only a thread that must leave: one asked out of its call
		 * for a signal handler stays for the host's answer, as a
		 * call on Linux that has begun its work is not interrupted.
		 * The call may be done on the host already, and a program
		 * told EINTR would make it twice; calls that never fail
		 * with EINTR (getsockname()) come here too.
		 */
		if (!wait->uninterruptible &&
		    uk_thread_is_interrupted_hard(wait->thread)) {
			if (wait->must_submit && wait->queued_len)
				hl_async_flush();
			hl_async_cancel(wait->id);
			hl_async_remove(wait);
			return EINTR;
		}
		uk_thread_block(wait->thread);
		uk_sched_yield();
	}
	*len = wait->len;
	error = wait->error ? wait->error : (wait->len > wait->cap ? ENOBUFS : 0);
	if (error)
		hl_async_cancel(wait->id);
	else if (wait->destination)
		memcpy(wait->destination, wait->out, wait->len);
	hl_async_remove(wait);
	return error;
}

/* EAGAIN means an oversized record needs the immediate path.
 * No guest pointers survive here except this thread's reply buffer.
 */
static int hl_async_enqueue(const char *name, const struct hl_param *params,
			    int nparams, __u8 *out, __u64 cap, __u64 *len,
			    int strip_tag)
{
	struct hl_async_wait *wait;
	__u64 bytes, control;
	__u8 *record;

	hl_hcall_prepare(params, nparams, out, cap);
#if HL_ENDING
	/* Not parked, it is asked at once, as before there was parking; what
	 * is queued goes first, to keep the order the host sees.
	 */
	if (hl_ending_refuse()) {
		hl_async_flush();
		return EAGAIN;
	}
#endif /* HL_ENDING */
	if (hl_async_waiter_count >= 1024)
		return ENOBUFS;
	if (hl_batch_count == HL_ASYNC_BATCH_COUNT ||
	    hl_batch_cap - hl_batch_len - hl_cancel_count * 8 < 8)
		hl_async_flush();
	record = hl_batch_buf + hl_batch_len;
	bytes = hl_pc_encode_call(record + 8,
				 hl_batch_cap - hl_batch_len - hl_cancel_count * 8 - 8,
				 name, HL_RT_VECBYTES, params, nparams, &control);
	if (!bytes && (hl_batch_count || hl_cancel_count)) {
		hl_async_flush();
		record = hl_batch_buf + hl_batch_len;
		bytes = hl_pc_encode_call(record + 8, hl_batch_cap - hl_batch_len - 8,
					 name, HL_RT_VECBYTES, params, nparams, &control);
	}
	if (!bytes)
		return EAGAIN;
	/* Socket replies own storage until the caller resumes. In particular,
	 * multiple receives must not publish into the shared gather buffer.
	 */
	if (strip_tag == 2 && cap > hl_hcall_max_payload())
		return ENOBUFS;
	wait = uk_malloc(uk_alloc_get_default(),
			 sizeof(*wait) + (strip_tag == 2 ? cap : 0));
	if (!wait)
		return ENOMEM;
	*wait = (struct hl_async_wait) {
		.next = hl_async_waiters, .thread = uk_thread_current(),
		.out = strip_tag == 2 ? (__u8 *)(wait + 1) : out,
		.destination = strip_tag == 2 ? out : NULL,
		.cap = cap, .queued_len = bytes + 8,
		.strip_tag = strip_tag,
		.must_submit = !strcmp(name, "net_close"),
		.uninterruptible = !strcmp(name, "HostWrite") ||
				   !strcmp(name, "HostWriteErr"),
#if HL_ENDING
		.pid = hl_ending_pid(),
#endif /* HL_ENDING */
	};
	hl_async_put_u32(record, bytes);
	hl_async_put_u32(record + 4, control);
	hl_async_waiters = wait;
	hl_async_waiter_count++;
	hl_batch_waiters[hl_batch_count++] = wait;
	hl_batch_len += bytes + 8;
	return hl_async_await(wait, len);
}

static int hl_async_wait_for(__u64 id, __u8 *out, __u64 cap, __u64 *len,
			     int strip_tag)
{
	struct hl_async_wait *wait;

	if (!id)
		return EPROTO;
#if HL_ENDING
	/* The host has the call and its answer is not ready: this cannot
	 * wait for it, and there is no asking at once.
	 */
	if (hl_ending_refuse()) {
		hl_async_cancel(id);
		hl_ending_stop = 1;
		return EINTR;
	}
#endif /* HL_ENDING */
	wait = uk_malloc(uk_alloc_get_default(), sizeof(*wait));
	if (!wait) {
		hl_async_cancel(id);
		return ENOMEM;
	}
	*wait = (struct hl_async_wait) {
		.next = hl_async_waiters,
		.thread = uk_thread_current(),
		.id = id,
		.out = out,
		.cap = cap,
		.strip_tag = strip_tag,
#if HL_ENDING
		.pid = hl_ending_pid(),
#endif /* HL_ENDING */
	};
	hl_async_waiters = wait;
	hl_async_waiter_count++;
	return hl_async_await(wait, len);
}

int hl_hcall_async_int(const char *name, const struct hl_param *params,
		      int nparams, __s32 *result)
{
	__u8 reply[9];
	__sz len;
	__u64 completed;
	int error;

	error = hl_async_enqueue(name, params, nparams, reply, sizeof(reply), &completed, 0);
	if (error != EAGAIN) {
		if (error)
			return -error;
		len = completed;
		goto decode;
	}
	if (hl_hcall_vecbytes(name, params, nparams, reply, sizeof(reply),
			      &len) < 0)
		return -EIO;
	if (len && reply[0] == 2) {
		if (len != 9)
			return -EPROTO;
		error = hl_async_wait_for(hl_async_u64(reply + 1), reply,
					 sizeof(reply), &completed, 0);
		if (error)
			return -error;
		len = completed;
	}
decode:
	if (len != 5 || reply[0] != 0)
		return -EPROTO;
	*result = (__s32)hl_async_u32(reply + 1);
	return 0;
}

static void hl_async_finish(struct hl_async_wait *wait, const __u8 *reply,
			    __u64 len)
{
	if (wait->strip_tag) {
		if (!len || reply[0] != 0) {
			wait->error = EPROTO;
			len = 0;
		} else {
			reply++;
			len--;
		}
	}
	wait->len = len;
	if (len <= wait->cap)
		memcpy(wait->out, reply, len);
	wait->done = 1;
	uk_thread_wake(wait->thread);
}

/* Complete @wait, which is not done, with EINTR: its thread leaves the call. */
static void hl_async_interrupt(struct hl_async_wait *wait)
{
	if (wait->queued_len)
		hl_async_unqueue(wait);
	hl_async_cancel(wait->id);
	wait->id = 0;
	wait->error = EINTR;
	wait->len = 0;
	wait->done = 1;
	uk_thread_wake(wait->thread);
}

#if HL_ENDING
/* Get the owner's siblings out of the host. Returns whether one is still
 * in a wait: interrupted, it has yet to run and drop it; or its wait is
 * one that cannot be interrupted, and completes on its own.
 */
static int hl_ending_quiesce(struct hl_ending *e)
{
	struct hl_async_wait *w;
	int parked = 0, queued = 0;

	for (w = hl_async_waiters; w; w = w->next) {
		/* A wait of a thread that is exiting (it left its scheduler
		 * and cannot be woken) is not one to wait for: its thread
		 * ends by itself, where it stands or not.
		 */
		if (w->pid != e->pid || w->thread == e->owner ||
		    !w->thread->sched)
			continue;
		parked = 1;
		if (w->queued_len && (w->must_submit || w->uninterruptible))
			queued = 1;
	}
	if (!parked)
		return 0;
	/* As when a thread is ended (hl_async_thread_term()): a close must
	 * reach the host, and so must a call that cannot be interrupted,
	 * which is waited for. Any other call not yet submitted is dropped
	 * with its wait below, and the host never hears of it.
	 */
	if (queued)
		hl_async_flush();
	for (w = hl_async_waiters; w; w = w->next) {
		if (w->pid != e->pid || w->thread == e->owner ||
		    !w->thread->sched)
			continue;
		/* Also one whose call completes on its own: back in the
		 * program it could call again and again, each call now
		 * answered at once, and never let the owner run.
		 */
		uk_thread_uktls_var(w->thread, hl_ending_stop) = 1;
		if (!w->done && !w->uninterruptible)
			hl_async_interrupt(w);
	}
	return 1;
}

/* Whether system call @nr holds its file open while it waits for it in
 * generic code, off the host: an accept() with no connection pending, a
 * read with nothing to read, a write with no room. Each of these waits
 * ends when its thread is asked to leave (uk_thread_is_interrupted()),
 * as a fatal signal asks, and survives being woken for nothing.
 */
static int hl_ending_waits(long nr)
{
	switch (nr) {
	case SYS_accept:
	case SYS_accept4:
	case SYS_recvfrom:
	case SYS_recvmsg:
	case SYS_sendto:
	case SYS_sendmsg:
	case SYS_read:
	case SYS_readv:
	case SYS_write:
	case SYS_writev:
		return 1;
	default:
		return 0;
	}
}

/* Get the owner's siblings out of the calls that wait on a file. Ended
 * where it waits, a thread keeps its reference to the file, which then is
 * never closed: the host keeps a listening socket and its port, or a
 * connection whose peer never sees it end. Asked to leave instead, the
 * call unwinds and gives the reference back, and the thread stops on its
 * way out (hl_ending_leave()). Only the calls of hl_ending_waits(): what
 * else a thread may be blocked in is not known here, and a thread that
 * lent its stack to a vfork() child must not be woken at all.
 *
 * Returns whether such a thread is still on its way out: it can run. One
 * that blocks again where the request does not reach is ended where it
 * is, as before.
 */
static int hl_ending_unwind(struct hl_ending *e)
{
	struct uk_thread *t;
	int unwinding = 0;

	uk_sched_foreach_thread(e->owner->sched, t) {
		if (t == e->owner || uk_thread_is_exited(t) ||
		    !(t->flags & UK_THREADF_UKTLS) ||
		    uk_thread_uktls_var(t, hl_ending_call) != e->pid + 1)
			continue;
		/* A request made for a signal handler becomes one to leave */
		if (!uk_thread_is_interrupted_hard(t)) {
			uk_thread_uktls_var(t, hl_ending_stop) = 1;
			uk_thread_set_interrupted(t);
			if (!uk_thread_is_runnable(t))
				uk_thread_wake(t);
		}
		if (uk_thread_is_runnable(t))
			unwinding = 1;
	}
	return unwinding;
}

/* The calling thread is about to end its siblings (see struct
 * hl_ending): it is on its scheduler, so it can wait for them to leave
 * the host. From here until it is done (hl_ending_drop()) none parks.
 */
static void hl_ending_begin(int exits)
{
	struct hl_ending *e;
	int pid = hl_ending_pid();

	if (pid < 0)
		return;
	e = uk_malloc(uk_alloc_get_default(), sizeof(*e));
	/* Without memory the threads are ended where they stand. */
	if (unlikely(!e))
		return;
	*e = (struct hl_ending) {
		.next = hl_endings,
		.owner = uk_thread_current(),
		.pid = pid,
		.exits = exits,
	};
	hl_endings = e;
	/* Blocked, not yielding: a wait that cannot be interrupted needs
	 * the guest to go idle for the host to complete it.
	 */
	uk_waitq_wait_event(&hl_ending_wq, !hl_ending_quiesce(e));
	/* Yielding: these threads are runnable, and need no answer from the
	 * host to leave (it is asked at once, hl_ending_refuse()).
	 */
	while (hl_ending_unwind(e))
		uk_sched_yield();
}

/* exit_group() ends the caller's siblings and has no step that says so
 * before it does: caught on the way into the call, where the caller
 * holds nothing. Only a call from the program counts: the registers of
 * one made by the kernel do not say which it is.
 */
static void hl_ending_enter(struct uk_syscall_enter_ctx *ctx)
{
	long nr;

	if (!(ctx->flags & UK_SYSCALL_ENTER_CTX_BINARY_SYSCALL))
		return;
	/* An execve() that succeeds does not return: the next call the
	 * thread makes is the new program's.
	 */
	if (unlikely(hl_endings)) {
		struct uk_thread *self = uk_thread_current();
		int pid = hl_ending_pid();
		struct hl_ending *e;

		hl_ending_drop(self);
		/* A sibling of an ending process starts no new system call
		 * while the owner waits: execve() has already seen that no
		 * thread lends its stack to a vfork() child, and a vfork()
		 * begun now would have the lender ended under its child.
		 * Nothing is held here, so this is a safe place to stop.
		 */
		while ((e = hl_ending_find(pid, self))) {
			if (e->exits)
				uk_sched_thread_exit();
			uk_waitq_wait_event(&hl_ending_wq,
					    !hl_ending_find(pid, self));
		}
	}
	nr = _UK_EXECENV_REGS_GET(ctx->execenv, __syscall_rsyscall);
	hl_ending_call = hl_ending_waits(nr) ? hl_ending_pid() + 1 : 0;
	if (nr == SYS_exit_group)
		hl_ending_begin(1);
}

uk_syscall_entertab_prio(hl_ending_enter, UK_PRIO_LATEST);

/* The thread that owes the others a turn: see hl_hcall_yield_at_exit(). */
static struct uk_thread *hl_yield_due;

void hl_hcall_yield_at_exit(void)
{
	hl_yield_due = uk_thread_current();
}

/* The thread that owes the host one: see hl_hcall_host_turn_at_exit(). */
static struct uk_thread *hl_host_turn_due;
#define HL_HOST_TURN_NS 50000

void hl_hcall_host_turn_at_exit(void)
{
	hl_host_turn_due = uk_thread_current();
}

/* On the way out of a system call a thread holds nothing: where one that
 * was caught by an ending stops. Before signals are delivered
 * (uk_signal_deliver()): it must not run a handler either.
 */
static void hl_ending_leave(struct uk_syscall_exit_ctx *ctx)
{
	struct uk_thread *self = uk_thread_current();
	struct hl_ending *e;
	int pid;

	/* First: a thread of the kernel's may have no TLS to look in. */
	if (!(ctx->flags & UK_SYSCALL_EXIT_CTX_BINARY_SYSCALL))
		return;
	hl_ending_call = 0;
	if (unlikely(hl_yield_due)) {
		struct uk_thread *due = hl_yield_due;

		hl_yield_due = NULL;
		if (due == self && self->sched && !uk_lcpu_irqs_disabled())
			uk_sched_yield();
	}
	if (unlikely(hl_host_turn_due)) {
		struct uk_thread *due = hl_host_turn_due;

		hl_host_turn_due = NULL;
		/* Asleep, this thread leaves the guest with nothing to run
		 * (or the others soon do): it halts, and the entry ends.
		 * For long enough that the idle loop finds it still asleep,
		 * and no longer: the host comes back when the time is up.
		 */
		if (due == self && self->sched && !uk_lcpu_irqs_disabled())
			uk_sched_thread_sleep(HL_HOST_TURN_NS);
	}
	if (likely(!hl_endings && !hl_ending_stop))
		return;
	/* Its execve() failed after all: the others go on. */
	hl_ending_drop(self);
	if (!hl_ending_stop)
		return;
	pid = hl_ending_pid();
	while ((e = hl_ending_find(pid, self))) {
		/* As if it had called exit(): that also gives back a stack
		 * it runs on as a vfork child, which the owner waits for
		 * (pprocess_wait_vfork()).
		 */
		if (e->exits)
			uk_sched_thread_exit();
		uk_waitq_wait_event(&hl_ending_wq,
				    !hl_ending_find(pid, self));
	}
	hl_ending_stop = 0;
}

uk_syscall_exittab_prio(hl_ending_leave, UK_PRIO_EARLIEST);

#if CONFIG_LIBPOSIX_PROCESS_EXECVE
/* execve() ends the caller's siblings once the new image is loaded, right
 * after this event: an execve() that fails before, as each try of a
 * search along PATH does, disturbs nobody. The event is also raised for
 * the first thread of a new process, by its creator: that ends nothing.
 */
static int hl_ending_execve(void *arg)
{
	struct posix_process_execve_event_data *data = arg;

	if (data->thread == uk_thread_current())
		hl_ending_begin(0);
	return UK_EVENT_HANDLED_CONT;
}

POSIX_PROCESS_EXECVE_HANDLER(hl_ending_execve);
#endif /* CONFIG_LIBPOSIX_PROCESS_EXECVE */
#else /* !HL_ENDING */
void hl_hcall_yield_at_exit(void)
{
}

void hl_hcall_host_turn_at_exit(void)
{
}
#endif /* HL_ENDING */

/* Wake only after socket/mount/clock restoration and never cancel an old ID
 * against the new host's request namespace.
 */
static void hl_async_restore(void)
{
	struct hl_async_wait *wait;

	hl_cancel_count = 0;
	for (wait = hl_async_waiters; wait; wait = wait->next) {
		if (wait->queued_len)
			hl_async_unqueue(wait);
		/* Even a delivered waiter must leave the old ID namespace. */
		wait->id = 0;
		if (wait->done)
			continue;
		wait->error = EINTR;
		wait->len = 0;
		wait->done = 1;
		uk_thread_wake(wait->thread);
	}
}

/* Validate everything before publishing any completion. */
static int hl_async_deliver(const __u8 *buf, __u64 len)
{
	struct hl_async_wait *waiters[64], *w;
	const __u8 *replies[64];
	__u32 lengths[64], count, i, j, n;
	__u64 id, pos = 8;

	if (len < 8 || len > hyperlight_dispatch_max_call() ||
	    hl_async_u32(buf) != 1)
		return -1;
	count = hl_async_u32(buf + 4);
	if (!count || count > 64)
		return -1;
	for (i = 0; i < count; i++) {
		if (len - pos < 12)
			return -1;
		id = hl_async_u64(buf + pos);
		n = hl_async_u32(buf + pos + 8);
		pos += 12;
		if (!n || n > hl_hcall_max_payload() || n > len - pos ||
		    buf[pos] > 1)
			return -1;
		for (w = hl_async_waiters; w && w->id != id; w = w->next)
			;
		if (!w || w->done)
			return -1;
		for (j = 0; j < i; j++)
			if (waiters[j] == w)
				return -1;
		waiters[i] = w;
		replies[i] = buf + pos;
		lengths[i] = n;
		pos += n;
	}
	if (pos != len)
		return -1;
	for (i = 0; i < count; i++) {
		w = waiters[i];
		hl_async_finish(w, replies[i], lengths[i]);
	}
	return 0;
}

/* The decoded Postcard call carries one contiguous completion batch. */
static int hl_async_step(const struct hl_pc_call *call)
{
	if (call->np != 1 || call->params[0].type != HL_PV_HLVECBYTES)
		return -1;
	return hl_async_deliver(call->params[0].vec.ptr,
				call->params[0].vec.len);
}

/* HLCALL_IOC_HOSTCALL: HostCall(name, args) on the host, the reply into
 * the driver's buffer.  See step.h.
 */
static int hl_host_call(struct hlcall_hostcall *arg)
{
	/* Read once: what is checked is what is used, whatever the driver's
	 * struct holds by the time the copies below are made.
	 */
	struct hlcall_hostcall hc = *arg;
	struct hl_param p[2];
	__u64 max = hl_hcall_max_payload();
	__sz len = 0;

	/* An empty name is the host's to interpret (the library lists its
	 * functions for it); a missing one is not.
	 */
	if (unlikely(!hc.name || !hc.out || (hc.args_len && !hc.args)))
		return EINVAL;
	if (!hl_call_in_flight)
		return EPERM;
	/* Both travel in one host call: together at most its payload.  The
	 * encoder sizes them in 32 bits, so this also keeps it from
	 * wrapping.
	 */
	if (hc.name_len > max || hc.args_len > max ||
	    hc.name_len + hc.args_len > max)
		return E2BIG;
	if (unlikely(!hl_reply_buf || !hl_args_buf))
		return ENOMEM;
	/* The name and args are copied in first, as the reply is copied out
	 * last: the name is checked on the copy, so a name that is not UTF-8
	 * fails with EILSEQ (hl_hcall_vecbytes() would refuse it too, but
	 * as EIO), and the reply arrives whole before the driver's buffer,
	 * which may be too small for it (ENOBUFS, with its length), is
	 * written. This single-vCPU path does not schedule until after the
	 * reply is copied out of these shared buffers.
	 */
	memcpy(hl_args_buf, hc.name, hc.name_len);
	if (!hl_utf8_valid(hl_args_buf, hc.name_len))
		return EILSEQ;
	if (hc.args_len)
		memcpy(hl_args_buf + hc.name_len, hc.args, hc.args_len);
	p[0].type = HL_PV_HLSTRING;
	p[0].str.ptr = (const char *)hl_args_buf;
	p[0].str.len = (__u32)hc.name_len;
	p[1].type = HL_PV_HLVECBYTES;
	p[1].vec.ptr = hl_args_buf + hc.name_len;
	p[1].vec.len = (__u32)hc.args_len;
	{
		int error = hl_async_enqueue("HostCall", p, 2, hc.out,
					    hc.out_cap, &arg->out_len, 0);

		if (error != EAGAIN)
			return error;
	}
	/* Into a kernel buffer as large as any reply (a G2H reply half), so
	 * the reply arrives whole, and only then into the driver's, which
	 * may be too small for it (ENOBUFS, with its length, below).
	 */
	if (hl_hcall_vecbytes("HostCall", p, 2, hl_reply_buf, hl_reply_cap,
			      &len) < 0)
		return EIO;
	if (len && hl_reply_buf[0] == 2) {
		if (len != 9)
			return EPROTO;
		return hl_async_wait_for(hl_async_u64(hl_reply_buf + 1),
					 hc.out, hc.out_cap, &arg->out_len, 0);
	}
	arg->out_len = len;
	if (len > hc.out_cap)
		return ENOBUFS;
	memcpy(hc.out, hl_reply_buf, len);
	return 0;
}

/* HLCALL_IOC_MAXLEN: tell the driver how big a call can get, so it sizes
 * its buffers from the host's number rather than a guess of its own.
 * HLCALL_IOC_GETENV: hand it the host's environment (see step.h).
 * HLCALL_IOC_RESTORES: how many times the guest was restored (step.h).
 */
static int hlcall_ioctl(struct device *dev __unused, unsigned long cmd,
			void *arg)
{
	if (unlikely(!arg))
		return EINVAL;

	switch (cmd) {
	case HLCALL_IOC_MAXLEN:
		*(__u64 *)arg = hl_call_cap;
		return 0;
	case HLCALL_IOC_HOSTCALL:
		return hl_host_call(arg);
	case HLCALL_IOC_RESTORES:
		*(__u64 *)arg = hl_restores;
		return 0;
	case HLCALL_IOC_GETENV: {
		struct hlcall_env *env = arg;
		const char *buf;
		__sz len;

		if (unlikely(!env->buf))
			return EINVAL;
		if (hyperlight_step_env(hl_call_env_version, &buf, &len) < 0)
			return EIO;
		if (len >= env->cap)
			return ENOBUFS;
		memcpy(env->buf, buf, len + 1);
		env->len = len;
		return 0;
	}
	default:
		return ENOTTY;
	}
}

static struct devops hlcall_devops = {
	.open  = hlcall_open,
	.close = dev_noop_close,
	.read  = hlcall_read,
	.write = hlcall_write,
	.ioctl = hlcall_ioctl,
};

static struct driver hlcall_driver = {
	.name   = "hlcall",
	.devops = &hlcall_devops,
	.devsz  = 0,
};

static int hlcall_register(struct uk_init_ctx *ictx __unused)
{
	int rc;

	rc = device_create(&hlcall_driver, "hlcall",
			   D_CHR | D_IOCTL_UNLOCKED, NULL);
	if (unlikely(rc)) {
		uk_pr_err("hyperlight: failed to register /dev/hlcall: %d\n",
			  rc);
		return -rc;
	}
	return 0;
}

devfs_initcall(hlcall_register);
#else /* !CONFIG_LIBDEVFS */
void hl_hcall_yield_at_exit(void)
{
}

void hl_hcall_host_turn_at_exit(void)
{
}
#endif /* CONFIG_LIBDEVFS */

void hl_hcall_interrupt_thread(struct uk_thread *thread)
{
#if CONFIG_LIBDEVFS
	struct hl_async_wait *wait;

	for (wait = hl_async_waiters; wait; wait = wait->next) {
		if (wait->thread != thread || wait->done)
			continue;
		hl_async_interrupt(wait);
	}
#else
	(void)thread;
#endif
}

#if CONFIG_LIBDEVFS
/* Whether the calling thread can wait for a future. Boot, restore, and
 * interrupt-disabled paths cannot, and neither can a thread that is
 * exiting (see below). In particular, do not turn a nested
 * memory-management read into a yield.
 */
static int hl_io_can_wait(void)
{
	if (hl_pump_active &&
	    uk_thread_current() != hl_yield_thread &&
	    uk_thread_current() != hl_pump_idle &&
	    !uk_lcpu_irqs_disabled()) {
		if (uk_thread_current()->sched)
			return 1;
		/* An exiting thread runs its termination hooks after it has
		 * left the scheduler (uk_sched_thread_terminate()), and the
		 * last thread of a process closes its files there: a socket
		 * still open sends net_close. Such a thread can never be
		 * woken, so it cannot wait for a future. What is queued goes
		 * first: closing a socket has just queued the cancellation
		 * of the readiness wait that names it, and on the batched
		 * path the host sees that before the close.
		 */
		hl_async_flush();
	}
	return 0;
}
#endif /* CONFIG_LIBDEVFS */

/* Queue the call for the next batch and wait for its reply. EAGAIN: make
 * the call immediately instead.
 */
static int hl_io_try_batch(const char *name, const struct hl_param *params,
			   int nparams, __u8 *out, __u64 cap, __u64 *len,
			   int socket)
{
#if CONFIG_LIBDEVFS
	if (hl_io_can_wait())
		return hl_async_enqueue(name, params, nparams, out, cap, len,
					socket ? 2 : 1);
#else
	(void)name; (void)params; (void)nparams;
	(void)out; (void)cap; (void)len;
	(void)socket;
#endif
	return EAGAIN;
}

/* Ask the host at once, and wait only if its answer is not ready.
 *
 * A filesystem call is answered by the embedder's code, which may be
 * ready at once (memory, a local file) or take its time (a network). Only
 * the host can tell, call by call, so it is asked through the function's
 * "_try" twin: the result comes back in the same VM exit when it is ready,
 * and otherwise the host keeps the operation running and names the request
 * to wait for. A caller that is never made to wait pays no halt and holds
 * no lock across a yield. EAGAIN: the caller cannot wait, and makes the
 * plain call.
 */
static int hl_io_try_host(const char *name, const struct hl_param *params,
			  int nparams, __u8 *out, __u64 cap, __u64 *len)
{
#if CONFIG_LIBDEVFS
	char try_name[48];
	__u64 id;
	__sz got, n;

	if (!hl_io_can_wait())
		return EAGAIN;
	/* As a wait would end before anything was sent */
	if (uk_thread_is_interrupted_hard(uk_thread_current()))
		return EINTR;
	if (hl_async_waiter_count >= 1024)
		return ENOBUFS;
	n = strlen(name);
	if (n + sizeof("_try") > sizeof(try_name))
		return EAGAIN;
	memcpy(try_name, name, n);
	memcpy(try_name + n, "_try", sizeof("_try"));
	/* A cancellation this thread queued (its last wait was interrupted)
	 * reaches the host before the call that follows it, as it would in
	 * one batch.
	 */
	if (hl_cancel_count)
		hl_async_flush();
	if (hl_hcall_try(try_name, params, nparams, out, cap, &got, &id) < 0)
		return EIO;
	if (!id) {
		*len = got;
		hl_hcall_yield_at_exit();
		return 0;
	}
	return hl_async_wait_for(id, out, cap, len, 1);
#else
	(void)name; (void)params; (void)nparams;
	(void)out; (void)cap; (void)len;
	return EAGAIN;
#endif
}

static int hl_io_int(const char *name, const struct hl_param *params,
		    int nparams, __s32 *out, int socket)
{
	__u8 bytes[4];
	__u64 len;
	int error = socket ?
		hl_io_try_batch(name, params, nparams, bytes, sizeof(bytes), &len, socket) :
		hl_io_try_host(name, params, nparams, bytes, sizeof(bytes), &len);

	if (error == EAGAIN)
		return hl_hcall_int(name, params, nparams, out) < 0 ? -EIO : 0;
	if (error)
		return -error;
	if (len != sizeof(bytes))
		return -EPROTO;
	*out = (__s32)((__u32)bytes[0] | ((__u32)bytes[1] << 8) |
		       ((__u32)bytes[2] << 16) | ((__u32)bytes[3] << 24));
	return 0;
}

static int hl_io_vecbytes(const char *name, const struct hl_param *params,
			 int nparams, void *out, __sz cap, __sz *len, int socket)
{
	__u64 completed;
	int error = socket ?
		hl_io_try_batch(name, params, nparams, out, cap, &completed, socket) :
		hl_io_try_host(name, params, nparams, out, cap, &completed);

	if (error == EAGAIN)
		return hl_hcall_vecbytes(name, params, nparams, out, cap, len) < 0 ? -EIO : 0;
	if (error)
		return -error;
	*len = completed;
	return 0;
}

int hl_hcall_fs_int(const char *name, const struct hl_param *params,
		    int nparams, __s32 *out)
{
	return hl_io_int(name, params, nparams, out, 0);
}

int hl_hcall_fs_vecbytes(const char *name, const struct hl_param *params,
			 int nparams, void *out, __sz cap, __sz *len)
{
	return hl_io_vecbytes(name, params, nparams, out, cap, len, 0);
}

int hl_hcall_net_int(const char *name, const struct hl_param *params,
		     int nparams, __s32 *out)
{
	return hl_io_int(name, params, nparams, out, 1);
}

int hl_hcall_net_vecbytes(const char *name, const struct hl_param *params,
			  int nparams, void *out, __sz cap, __sz *len)
{
	return hl_io_vecbytes(name, params, nparams, out, cap, len, 1);
}

int hl_hcall_console_try(const char *name, const struct hl_param *params,
			 int nparams, void *out, __sz cap, __sz *len)
{
	__u64 completed;
	int error;

#if HL_ENDING
	/* Asked at once, a read of the console would hold the whole guest
	 * until there is input.
	 */
	if (hl_ending_refuse()) {
		hl_ending_stop = 1;
		return EINTR;
	}
#endif /* HL_ENDING */
	error = hl_io_try_batch(name, params, nparams, out, cap, &completed, 2);
	if (!error)
		*len = completed;
	return error;
}

int hl_hcall_platform_int(const char *name, const struct hl_param *params,
			 int nparams, __s32 *out)
{
	return hl_io_int(name, params, nparams, out, 3);
}

int hl_hcall_platform_vecbytes(const char *name, const struct hl_param *params,
			      int nparams, void *out, __sz cap, __sz *len)
{
	return hl_io_vecbytes(name, params, nparams, out, cap, len, 3);
}

/* What a Yield reports for a monotonic deadline: the time left until it
 * (HL_STEP_DUE_NS once it has passed), or 0 for none.
 */
static __u64 hl_ns_until(__nsec wakeup)
{
	__nsec now;

	if (!wakeup)
		return 0;
	now = ukplat_monotonic_clock();
	return (wakeup > now) ? (__u64)(wakeup - now) : HL_STEP_DUE_NS;
}

/* ── Yield thread ────────────────────────────────────────────────── */

static __noreturn void hl_yield_thread_fn(void)
{
	/* Park until the scheduler first goes idle (boot complete). */
	uk_thread_block(uk_thread_current());
	uk_sched_yield();

	/* Tell the host this guest runs the step model, then hand the VM
	 * over.  (A driver that opened /dev/hlcall has already said so.)
	 * Every later entry comes back through hyperlight_dispatch_function
	 * on this thread and reaches the pump.
	 */
	hl_emit_yield(hl_ns_until(hl_boot_wakeup));
	hyperlight_halt_boot_done();
}

static int hl_yield_thread_create(struct uk_init_ctx *ictx __unused)
{
	struct uk_sched *s = uk_sched_current();

	if (!s) {
		uk_pr_debug("hyperlight: no scheduler, step model disabled\n");
		return 0;
	}

	/* The named-call queue holds one call of the largest size the host
	 * can send.  Without it every named call is rejected; the step
	 * model itself still works, so this is not fatal.
	 */
	hl_call_cap = hyperlight_dispatch_max_call();
	hl_call_buf = hl_call_cap ?
		uk_malloc(uk_alloc_get_default(), hl_call_cap) : NULL;
	if (unlikely(!hl_call_buf)) {
		uk_pr_err("hyperlight: no memory for the %llu-byte call queue\n",
			  (unsigned long long)hl_call_cap);
		hl_call_cap = 0;
	}

	/* Default stack: it only ever runs the park above; once the VM has
	 * halted on it, every entry runs on the dispatch stack instead.
	 */
	hl_yield_thread = uk_sched_thread_create_fn0(s, hl_yield_thread_fn,
						    0, 0, false, false,
						    "hl-yield", NULL, NULL);
	if (unlikely(!hl_yield_thread)) {
		uk_pr_err("hyperlight: failed to create the yield thread; "
			  "the step model is unavailable\n");
		return 0;
	}
	/* A driverless entry can wait on networking before the first idle. */
	hl_async_init();
	return 0;
}

uk_late_initcall(hl_yield_thread_create, 0x0);

/* ── Pump ────────────────────────────────────────────────────────── */

/* Read a little-endian field of @n bytes from the resume state. */
static int hl_state_take(const __u8 **p, const __u8 *end, void *out, __sz n)
{
	if ((__sz)(end - *p) < n)
		return -1;
	memcpy(out, *p, n);
	*p += n;
	return 0;
}

/* What a restored guest needs from its new host, in one host call
 * rather than one each: GetResumeState's reply is the wall clock (u64
 * ns), then the mount table and the resolver configuration, each a u32
 * length and its bytes, as GetMounts and GetResolvConf would answer.
 * -1 if the host has no GetResumeState, or the reply is malformed.
 */
static int hl_resume_state(void)
{
	__sz cap = hl_hcall_max_payload(), len = 0;
	const __u8 *p, *end, *mounts, *resolv;
	__u32 mounts_len, resolv_len;
	__u64 wall_ns;
	__u8 *buf;
	int rc = -1;

	buf = cap ? uk_malloc(uk_alloc_get_default(), cap) : NULL;
	if (unlikely(!buf))
		return -1;
	if (hl_hcall_vecbytes("GetResumeState", NULL, 0, buf, cap, &len) < 0)
		goto out;
	p = buf;
	end = buf + len;
	if (hl_state_take(&p, end, &wall_ns, sizeof(wall_ns)) < 0 ||
	    hl_state_take(&p, end, &mounts_len, sizeof(mounts_len)) < 0 ||
	    (__sz)(end - p) < mounts_len)
		goto out;
	mounts = p;
	p += mounts_len;
	if (hl_state_take(&p, end, &resolv_len, sizeof(resolv_len)) < 0 ||
	    (__sz)(end - p) < resolv_len)
		goto out;
	resolv = p;

#ifdef CONFIG_LIBHOSTFS
	hostfs_resume_list((const char *)mounts, mounts_len);
#else /* !CONFIG_LIBHOSTFS */
	(void)mounts;
#endif /* !CONFIG_LIBHOSTFS */
#ifdef CONFIG_LIBHOSTSOCK
	hostsock_resume();
#endif /* CONFIG_LIBHOSTSOCK */
	/* The wall clock stopped with the snapshot; the host's did not. */
	hyperlight_time_resync_to(wall_ns);
	/* The snapshot carries the resolver configuration of the machine
	 * that took it; this host may have another for the guest.
	 */
	hyperlight_resolv_apply_text((const char *)resolv, resolv_len);
	rc = 0;
out:
	uk_free(uk_alloc_get_default(), buf);
	return rc;
}

/* The host has just restored this guest from a snapshot.  These are put
 * right here, before anything else runs:
 *
 *   the restore count goes up, which drivers read (HLCALL_IOC_RESTORES)
 *   to reseed what their runtimes seeded before the snapshot;
 *
 *   the CSPRNG is reseeded: its state lives in guest memory, so without
 *   this every clone of one snapshot would draw the same "random" bytes
 *   (the same UUIDs, tokens and TLS nonces) until the periodic reseed
 *   happened to fire;
 *
 *   the hostfs mounts are made to match the host's: the mount table is
 *   guest memory and describes the snapshot's mounts, not the ones this
 *   host serves, which may be more, fewer or others (see
 *   hostfs_resume());
 *
 *   the host sockets are re-established: they belonged to the process
 *   that took the snapshot, so listeners are opened and bound again and
 *   connections are declared dead (see hostsock_resume());
 *
 *   the wall clock is re-anchored on the host's: the guest's kept
 *   counting from the snapshot, not through the time spent on disk;
 *
 *   the resolver configuration is fetched again: the snapshot carries
 *   the file of the machine that took it (see resolv.c).
 */
static void hl_resume(void)
{
#if CONFIG_LIBUKRANDOM
	int rc;
#endif /* CONFIG_LIBUKRANDOM */

	hl_async_init();
	hl_restores++;
#ifdef CONFIG_LIBHOSTFS
	/* Before the mounts are reconciled: a mount that comes off closes
	 * its files, which would give their mappings back to a host that
	 * never made them.
	 */
	hostfs_map_reset();
#endif /* CONFIG_LIBHOSTFS */
#if CONFIG_LIBUKRANDOM
	rc = uk_random_reseed();
	if (unlikely(rc))
		uk_pr_err("hyperlight: CSPRNG reseed after restore failed: %d\n",
			  rc);
#endif /* CONFIG_LIBUKRANDOM */
	/* One host call for the mounts, the clock and the resolver; a host
	 * without it answers each on its own.
	 */
	if (hl_resume_state() < 0) {
#ifdef CONFIG_LIBHOSTFS
		hostfs_resume();
#endif /* CONFIG_LIBHOSTFS */
#ifdef CONFIG_LIBHOSTSOCK
		hostsock_resume();
#endif /* CONFIG_LIBHOSTSOCK */
		hyperlight_time_resync();
		hyperlight_resolv_apply();
	}
#if CONFIG_LIBDEVFS
	hl_async_restore();
#endif
	/* The new host has not heard these yet. */
	if (hl_call_opened)
		hl_emit("DriverReady");
	if (hl_call_in_flight)
		hl_emit("CallStarted");
}

int hyperlight_step_halt(__nsec wakeup_time)
{
	struct uk_thread *cur = uk_thread_current();

#if CONFIG_LIBDEVFS
	/* Immediate network replies make threads runnable again. Let the
	 * existing idle loop schedule them before declaring the VM blocked.
	 */
	if (!hl_async_can_yield() && hl_async_flush())
		return 1;
#endif
	/* A pump is driving the scheduler and its idle thread reached a
	 * halt: the run queue has drained.  Record the deadline and hand
	 * the vCPU back; the next pump switches into us again right here.
	 */
	if (hl_pump_active && cur == hl_pump_idle) {
		hl_pump_wakeup = wakeup_time;
		uk_sched_thread_switch(hl_yield_thread);
		return 1;
	}

	/* Boot: the first idle means the workload has started and has
	 * nothing more to do until the host drives it.  Wake the parked
	 * yield thread; the idle loop yields to it and it halts the VM.
	 * (uk_thread_is_blocked() is not used: upstream's macro is
	 * mis-parenthesised and always false.)
	 */
	if (!hyperlight_booted() && hl_yield_thread &&
	    !uk_thread_is_runnable(hl_yield_thread)) {
		hl_boot_wakeup = wakeup_time;
		uk_thread_wake(hl_yield_thread);
		return 1;
	}

	return 0;
}

void hyperlight_step_pump(const __u8 *fc, __u64 fc_len,
			  const struct hl_pc_call *call)
{
	struct uk_sched *s = uk_sched_current();
	struct uk_thread *idle;
	unsigned long flags;
	__nsec wakeup;

#if CONFIG_LIBDEVFS
	hl_halt_len = 0;
#endif
	/* The const is dropped because uk_sched_thread_switch() needs a
	 * mutable handle; the idle thread object is legitimately mutable.
	 */
	idle = s ? (struct uk_thread *)uk_sched_idle_thread(s, 0) : NULL;
	if (unlikely(!idle || !hl_yield_thread ||
		     uk_thread_current() != hl_yield_thread)) {
		/* Nothing left to drive: no scheduler, or the VM last halted
		 * on some other thread -- the shutdown path after the workload
		 * exited during boot, before the yield thread ever ran.  Say
		 * nothing: a step that ends without a report is how the host
		 * learns the guest is gone, and reporting "idle" here would
		 * have it wait on a dead guest forever.
		 */
		uk_pr_warn("hyperlight: step pump entered without a "
			   "schedulable guest\n");
		return;
	}

	if (hl_pc_name_is(call, hl_async_step_fn_name)) {
#if CONFIG_LIBDEVFS
		if (hl_async_step(call) < 0) {
			uk_pr_err("hyperlight: malformed async completion batch\n");
			return;
		}
#else
		uk_pr_err("hyperlight: async host calls require devfs\n");
		return;
#endif
	} else if (hl_pc_name_is(call, hl_resume_fn_name))
		hl_resume();
	else if (!hl_pc_name_is(call, hl_step_fn_name))
		hl_route_call(fc, fc_len, call);

	hl_pump_active = 1;
	hl_pump_idle = idle;
	hl_pump_wakeup = 0;

	/* The cooperative scheduler requires IRQs enabled (schedcoop asserts
	 * it), and the dispatch entry runs with them disabled: enable them
	 * for the scheduler run and put the caller's state back after idle
	 * hands control back.
	 */
	flags = uk_lcpu_save_irqf();
	uk_lcpu_enable_irq();

#ifdef CONFIG_LIBHOSTSOCK
	/* A re-entry is the chance to observe socket I/O that arrived while
	 * the vCPU was yielded: refresh readiness on every tracked socket so
	 * a thread parked on one is woken and run below.
	 */
	hostsock_rescan_events();
#endif /* CONFIG_LIBHOSTSOCK */

	/* Switch straight into the idle thread.  It runs every runnable
	 * thread and, once the run queue drains, reaches its platform halt,
	 * which switches control back here.  Entering via idle rather than
	 * yielding guarantees the scheduler reaches idle even though this
	 * thread stays "current": it is never offered to the run queue.
	 */
	uk_sched_thread_switch(idle);

	uk_lcpu_restore_irqf(flags);

	wakeup = hl_pump_wakeup;
	hl_pump_active = 0;
	hl_pump_idle = NULL;
	hl_pump_wakeup = 0;

	hl_emit_yield(hl_ns_until(wakeup));
}

__sz hyperlight_step_result(const __u8 **report)
{
#if CONFIG_LIBDEVFS
	*report = hl_halt_report;
	return hl_halt_len;
#else
	*report = NULL;
	return 0;
#endif
}

/* Report the call's start or return on its own: for a path that ends the
 * entry without a Yield (the process exiting).
 */
void hyperlight_step_flush(void)
{
	if (hl_done_pending)
		hl_emit_done(hl_call_fail_status, hl_result_buf, hl_result_len);
	else if (hl_start_pending)
		hl_emit("CallStarted");
	hl_step_forget_pending();
}
