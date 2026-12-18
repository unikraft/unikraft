/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <string.h>
#include <uk/alloc.h>
#include <uk/arch/tls.h>
#include <uk/essentials.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>

#include "../process.h"
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
#include "../signal/sigset.h"
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#if !CONFIG_LIBSYSCALL_SHIM && CONFIG_LIBPOSIX_PROCESS_SIGNAL
UK_SYSCALL_R_PROTO(4, rt_sigprocmask);
UK_SYSCALL_R_PROTO(4, rt_sigaction);
#endif /* !CONFIG_LIBSYSCALL_SHIM && CONFIG_LIBPOSIX_PROCESS_SIGNAL */

#define CLONE_TEST_STACK_SIZE	16384
#define CLONE_TEST_THREAD_FLAGS	(CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | \
				 CLONE_SETTLS | CLONE_PARENT_SETTID | \
				 CLONE_CHILD_SETTID)

struct clone_child_ctx {
	pid_t pid;
	pid_t tid;
	int done;
};

struct clone_thread_res {
	bool had_pthread;
	int ret;
	pid_t ptid;
	pid_t ctid;
	pid_t child_pid;
	pid_t child_tid;
	bool tid_released;
	bool init_running;
};

static const unsigned long rejected_non_posix_flags[] = {
	CLONE_VM | CLONE_SIGHAND,
	CLONE_VM | CLONE_SIGHAND | CLONE_THREAD | CLONE_VFORK,
};

struct raw_worker_ctx {
	struct clone_thread_res clone_res;
	int rejected_rc[ARRAY_SIZE(rejected_non_posix_flags)];
#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	long sigprocmask_rc;
	bool oldset_zeroed;
	long sigaction_rc;
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
};

static int clone_child_fn(void *arg)
{
	struct clone_child_ctx *ctx = arg;

	ctx->pid = uk_sys_getpid();
	ctx->tid = uk_sys_gettid();
	__atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
	return 0;
}

static void run_clone_thread_check(struct clone_thread_res *res)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct clone_child_ctx ctx = { 0 };
	struct posix_process *pinit;
	struct posix_thread *pt;
	struct uk_thread *child;
	void *stack;
	void *stack_top;
	void *tls_area;
	__uptr tlsp;
	pid_t ptid = 0;
	pid_t ctid = 0;
	int rc;

	memset(res, 0, sizeof(*res));
	res->had_pthread = !!uk_pthread_current();

	stack = uk_memalign(a, 16, CLONE_TEST_STACK_SIZE);
	tls_area = uk_memalign(a, ukarch_tls_area_align(),
			       ukarch_tls_area_size());
	if (!stack || !tls_area) {
		res->ret = -ENOMEM;
		goto out_free;
	}

	ukarch_tls_area_init(tls_area);
	tlsp = ukarch_tls_tlsp(tls_area);
	stack_top = (void *)ALIGN_DOWN((__uptr)stack + CLONE_TEST_STACK_SIZE,
				       16);

	rc = clone(clone_child_fn, stack_top, CLONE_TEST_THREAD_FLAGS,
		   &ctx, &ptid, (void *)tlsp, &ctid);
	res->ret = rc;
	if (rc <= 0)
		goto out_free;

	/* Under CLONE_PREFER_CHILD the child may already have exited. */
	pt = tid2pthread(rc);
	child = pt ? pt->thread : NULL;

	while (!__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE))
		uk_sched_yield();

	/* Wait for exit before freeing the caller-owned stack and TLS. */
	if (child) {
		while (!uk_thread_is_exited(child))
			uk_sched_yield();
	}

	pinit = pid2pprocess(UK_PID_INIT);
	res->ptid = ptid;
	res->ctid = ctid;
	res->child_pid = ctx.pid;
	res->child_tid = ctx.tid;
	res->tid_released = !tid2pthread(rc);
	res->init_running = (pinit && pinit->state == POSIX_PROCESS_RUNNING);

out_free:
	if (tls_area)
		uk_free(a, tls_area);
	if (stack)
		uk_free(a, stack);
}

static void run_rejected_clone_checks(int *rcs)
{
	static struct ukarch_execenv execenv;
	struct clone_args cl_args;
	__sz i;

	for (i = 0; i < ARRAY_SIZE(rejected_non_posix_flags); i++) {
		cl_args = (struct clone_args){
			.flags = rejected_non_posix_flags[i],
		};
		rcs[i] = uk_clone(&cl_args, sizeof(cl_args), &execenv);
	}
}

static __noreturn void raw_thread_worker(void *arg)
{
	struct raw_worker_ctx *wctx = arg;

	run_rejected_clone_checks(wctx->rejected_rc);
	run_clone_thread_check(&wctx->clone_res);

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	{
		uk_sigset_t oldset;
		uk_sigset_t empty;
		long rc;

		memset(&oldset, 0xff, sizeof(oldset));
		uk_sigemptyset(&empty);
		rc = uk_syscall_r_rt_sigprocmask(SIG_BLOCK, 0, (long)&oldset,
						 sizeof(oldset));
		wctx->sigprocmask_rc = rc;
		wctx->oldset_zeroed = (memcmp(&oldset, &empty,
					      sizeof(oldset)) == 0);
		wctx->sigaction_rc = uk_syscall_r_rt_sigaction(SIGUSR1, 0, 0,
							       sizeof(oldset));
	}
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */

	uk_sched_thread_exit();
}

UK_TESTCASE(posix_process_clone, clone_from_raw_thread)
{
	struct raw_worker_ctx wctx = { 0 };
	struct uk_thread *t;
	__sz i;

	t = uk_sched_thread_create(uk_sched_current(), raw_thread_worker,
				   &wctx, "clone-test-raw");
	UK_TEST_EXPECT_NOT_NULL(t);
	if (!t)
		return;

	while (!uk_thread_is_exited(t))
		uk_sched_yield();

	UK_TEST_EXPECT(!wctx.clone_res.had_pthread);
	for (i = 0; i < ARRAY_SIZE(rejected_non_posix_flags); i++)
		UK_TEST_EXPECT_SNUM_EQ(wctx.rejected_rc[i], -ENOTSUP);

	UK_TEST_EXPECT_SNUM_GT(wctx.clone_res.ret, UK_PID_INIT);
	UK_TEST_EXPECT_SNUM_EQ(wctx.clone_res.ptid, wctx.clone_res.ret);
	UK_TEST_EXPECT_SNUM_EQ(wctx.clone_res.ctid, wctx.clone_res.ret);
	UK_TEST_EXPECT_SNUM_EQ(wctx.clone_res.child_pid, UK_PID_INIT);
	UK_TEST_EXPECT_SNUM_EQ(wctx.clone_res.child_tid, wctx.clone_res.ret);
	UK_TEST_EXPECT(wctx.clone_res.tid_released);
	UK_TEST_EXPECT(wctx.clone_res.init_running);

#if CONFIG_LIBPOSIX_PROCESS_SIGNAL
	UK_TEST_EXPECT_SNUM_EQ(wctx.sigprocmask_rc, -ENOTSUP);
	UK_TEST_EXPECT(wctx.oldset_zeroed);
	UK_TEST_EXPECT_SNUM_EQ(wctx.sigaction_rc, -ENOTSUP);
#endif /* CONFIG_LIBPOSIX_PROCESS_SIGNAL */
}

UK_TESTCASE(posix_process_clone, clone_from_init_thread)
{
	struct clone_thread_res res;

	run_clone_thread_check(&res);

#if CONFIG_LIBUKBOOT_MAINTHREAD
	{
		int rcs[ARRAY_SIZE(rejected_non_posix_flags)];
		__sz i;

		UK_TEST_EXPECT(!res.had_pthread);
		run_rejected_clone_checks(rcs);
		for (i = 0; i < ARRAY_SIZE(rejected_non_posix_flags); i++)
			UK_TEST_EXPECT_SNUM_EQ(rcs[i], -ENOTSUP);
	}
#else /* !CONFIG_LIBUKBOOT_MAINTHREAD */
	UK_TEST_EXPECT(res.had_pthread);
#endif /* !CONFIG_LIBUKBOOT_MAINTHREAD */

	UK_TEST_EXPECT_SNUM_GT(res.ret, UK_PID_INIT);
	UK_TEST_EXPECT_SNUM_EQ(res.ptid, res.ret);
	UK_TEST_EXPECT_SNUM_EQ(res.ctid, res.ret);
	UK_TEST_EXPECT_SNUM_EQ(res.child_pid, UK_PID_INIT);
	UK_TEST_EXPECT_SNUM_EQ(res.child_tid, res.ret);
	UK_TEST_EXPECT(res.tid_released);
	UK_TEST_EXPECT(res.init_running);
}

uk_testsuite_register(posix_process_clone, NULL);
