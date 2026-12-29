/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Adina Smeu <adina.smeu@gmail.com>
 *
 *
 * Copyright (c) 2022 Adina Smeu <adina.smeu@gmail.com>
 *                     All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */


#include <uk/test.h>

#include <errno.h>
#include <stdbool.h>
#include <uk/arch/types.h>
#include <time.h>

#include <linux/futex.h>
#include <uk/syscall.h>
#include <uk/sched.h>
#include <uk/plat/time.h>

struct test_args {
	uint32_t num_iterations;
	uint32_t val;
	uint32_t nr_wake;
	uint64_t nr_requeue;

	uint32_t *futex_val;
	uint32_t *requeue_futex_val;
	uint32_t *var_to_change;
	uint32_t *var_to_change_vals;
	struct timespec *timeout;

	int *rets;
};

/**
 * Check that the var is equal to the expected value.
 * Check if the return values are equal to the expected values. The waker return
 * value should be equal to the number of threads that were woken. The waiter
 * return value should be 0.
 *
 * @param rets			The return values of the futex syscall
 * @param var_to_change_vals	The intermediate values of the variable to
 *				change
 * @param num_iterations	The number of iterations
 * @param num_threads		The number of threads (one waker + more waiters)
 * @param var			The variable that is changed by the threads
 * @param ret_waker		The expected return value of the waker thread
 * @param check_waiter_val	If true, check the intermediary values of the
 *				variable changed by the waiter threads.
 */
#define CHECK_ITERATIONS(rets, var_to_change_vals, num_iterations, \
			 num_threads, var, ret_waker, check_waiter_val) \
	do { \
		UK_TEST_EXPECT_SNUM_EQ(var, num_threads * num_iterations); \
		for (i = 0; i < num_threads; ++i) { \
			for (j = 0; j < num_iterations; ++j) { \
				if (i == 0) \
					UK_TEST_EXPECT_SNUM_EQ(rets[i][j], \
							       ret_waker); \
				else \
					UK_TEST_EXPECT_SNUM_EQ(rets[i][j], 0); \
				if (i == 0 || check_waiter_val) \
					UK_TEST_EXPECT_SNUM_EQ( \
						var_to_change_vals[i][j], \
						j * num_threads + i + 1); \
			} \
		} \
	} while (0)

static int futex(uint32_t *uaddr, int futex_op, uint32_t val,
		 const struct timespec *timeout, uint32_t *uaddr2,
		 uint32_t val3)
{
	return uk_syscall(SYS_futex, uaddr, futex_op, val, timeout, uaddr2,
			  val3);
}

/**
 * Wait for the futex value to be equal to the iteration number and then
 * increment a variable.
 */
static __noreturn void waiter_func(void *arg)
{
	uint32_t i;
	struct test_args *args = (struct test_args *)arg;
	int *rets = args->rets;
	uint32_t *var_to_change_vals = args->var_to_change_vals;
	uint32_t num_iterations = args->num_iterations;

	for (i = 0; i < num_iterations; ++i) {
		rets[i] = futex(args->futex_val, FUTEX_WAIT, i, args->timeout,
				NULL, 0);

		if (rets[i])
			break;

		var_to_change_vals[i] = ++(*args->var_to_change);
	}
	uk_sched_thread_exit();
}

/**
 * Increment the variable and wake up the waiter threads.
 */
static __noreturn void waker_func(void *arg)
{
	uint32_t i;
	struct test_args *args = (struct test_args *)arg;
	int *rets = args->rets;
	uint32_t *var_to_change_vals = args->var_to_change_vals;
	uint32_t num_iterations = args->num_iterations;

	for (i = 0; i < num_iterations; ++i) {
		++(*args->futex_val);
		var_to_change_vals[i] = ++(*args->var_to_change);
		rets[i] = futex(args->futex_val, FUTEX_WAKE, args->nr_wake,
				NULL, NULL, 0);
		uk_sched_yield();
	}
	uk_sched_thread_exit();
}

/**
 * Wake up nr_wake threads and requeue nr_requeue threads.
 */
static __noreturn void requeuer_func(void *arg)
{
	uint32_t i;
	struct test_args *args = (struct test_args *)arg;
	int *rets = args->rets;
	uint32_t num_iterations = args->num_iterations;

	for (i = 0; i < num_iterations; ++i) {
		rets[i] = futex(args->futex_val, FUTEX_CMP_REQUEUE,
				args->nr_wake,
				(struct timespec *)args->nr_requeue,
				args->requeue_futex_val, args->val);
		uk_sched_yield();
	}
	uk_sched_thread_exit();
}

/**
 * TODO: replace this with pthread_join
 *
 * this is sufficient for now
 */
static void wait_thread(struct uk_thread *t)
{
	while (!uk_thread_is_exited(t))
		uk_sched_yield();
}

UK_TESTCASE(posix_futex_testsuite, test_wait_different_value)
{
	uint32_t futex_val = 10;
	uint32_t val = 20;

	int ret = futex(&futex_val, FUTEX_WAIT, val, NULL, NULL, 0);

	UK_TEST_EXPECT_SNUM_EQ(ret, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EAGAIN);
}

UK_TESTCASE(posix_futex_testsuite, test_wait_timeout)
{
	uint32_t futex_val = 10;
	uint32_t val = 10;
	struct timespec tm = {.tv_sec = 1};

	int ret = futex(&futex_val, FUTEX_WAIT, val, &tm, NULL, 0);

	UK_TEST_EXPECT_SNUM_EQ(ret, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, ETIMEDOUT);
}

UK_TESTCASE(posix_futex_testsuite, test_wake_no_waiters)
{
	uint32_t futex_val = 10;
	uint32_t nr_wake = 1;

	int ret = futex(&futex_val, FUTEX_WAKE, nr_wake, NULL, NULL, 0);

	UK_TEST_EXPECT_ZERO(ret);
}

UK_TESTCASE(posix_futex_testsuite, test_one_waiter_one_waker)
{
	uint32_t i, j;
	uint32_t futex_val = 0;
	uint32_t var_to_change = 0;
	uint32_t num_threads = 2;
	uint32_t num_iterations = 5;

	struct uk_thread *threads[num_threads];
	struct test_args args[num_threads];
	uint32_t var_to_change_vals[num_threads][num_iterations];
	int rets[num_threads][num_iterations];

	/* Initialize common arguments */
	for (i = 0; i < num_threads; ++i)
		args[i] = (struct test_args){
			.futex_val = &futex_val,
			.var_to_change = &var_to_change,
			.var_to_change_vals = var_to_change_vals[i],
			.rets = rets[i],
			.num_iterations = num_iterations,
			.nr_wake = 1,
			.timeout = NULL,
		};

	/* Create the two threads */
	threads[1] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 1, "Waiter");
	threads[0] = uk_sched_thread_create(uk_sched_current(),
			waker_func, args + 0, "Waker");

	/* Wait for the threads to finish */
	for (i = 0; i < num_threads; ++i)
		wait_thread(threads[i]);

	CHECK_ITERATIONS(rets, var_to_change_vals, num_iterations, num_threads,
			 var_to_change, 1, true);
}

UK_TESTCASE(posix_futex_testsuite, test_two_waiters_one_waker)
{
	uint32_t i, j;
	uint32_t futex_val = 0;
	uint32_t var_to_change = 0;
	uint32_t num_threads = 3;
	uint32_t num_iterations = 5;

	struct uk_thread *threads[num_threads];
	struct test_args args[num_threads];
	uint32_t var_to_change_vals[num_threads][num_iterations];
	int rets[num_threads][num_iterations];

	/* Initialize common arguments */
	for (i = 0; i < num_threads; ++i)
		args[i] = (struct test_args){
			.futex_val = &futex_val,
			.var_to_change = &var_to_change,
			.var_to_change_vals = var_to_change_vals[i],
			.rets = rets[i],
			.num_iterations = num_iterations,
			.nr_wake = 2,
			.timeout = NULL,
		};

	/* Create the two threads */
	threads[1] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 1, "Waiter 1");
	threads[2] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 2, "Waiter 2");
	threads[0] = uk_sched_thread_create(uk_sched_current(),
			waker_func, args + 0, "Waker");

	/* Wait for the threads to finish */
	for (i = 0; i < num_threads; ++i)
		wait_thread(threads[i]);

	CHECK_ITERATIONS(rets, var_to_change_vals, num_iterations, num_threads,
			 var_to_change, 2, false);
}

UK_TESTCASE(posix_futex_testsuite, test_cmp_requeue_different_val)
{
	uint32_t futex_val = 10;
	uint32_t requeue_futex_val = 15;
	uint32_t val = 20;
	uint32_t nr_wake = 1;
	uint64_t nr_requeue = 1;

	int ret = futex(&futex_val, FUTEX_CMP_REQUEUE, nr_wake,
			(struct timespec *)nr_requeue, &requeue_futex_val, val);

	UK_TEST_EXPECT_SNUM_EQ(ret, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EAGAIN);
}

UK_TESTCASE(posix_futex_testsuite, test_cmp_requeue_two_waiters_no_requeue)
{
	uint32_t i;
	uint32_t futex_val = 0;
	uint32_t other_futex_val = 0;
	uint32_t requeue_futex_val = 15;
	uint32_t var_to_change = 0;
	uint32_t val = 0;
	uint32_t nr_wake = 1;
	uint32_t nr_requeue = 1;
	uint32_t num_threads = 3;
	uint32_t num_iterations = 1;

	struct timespec tm = {.tv_sec = 1};

	struct uk_thread *threads[num_threads];
	struct test_args args[num_threads];
	uint32_t var_to_change_vals[num_threads][num_iterations];
	int rets[num_threads][num_iterations];

	/* Initialize common arguments */
	for (i = 0; i < num_threads; ++i)
		args[i] = (struct test_args){
			.futex_val = &futex_val,
			.var_to_change = &var_to_change,
			.var_to_change_vals = var_to_change_vals[i],
			.rets = rets[i],
			.num_iterations = num_iterations,
			.timeout = NULL,
		};

	/* Initialize waiter on the other futex */
	args[1].futex_val = &other_futex_val;
	args[1].timeout = &tm;

	/* Initialize requeuer args */
	args[2].requeue_futex_val = &requeue_futex_val;
	args[2].val = val;
	args[2].nr_requeue = nr_requeue;
	args[2].nr_wake = nr_wake;

	/* Create the two threads */
	threads[0] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 0, "Waiter 1");
	threads[1] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 1, "Waiter 2");
	threads[2] = uk_sched_thread_create(uk_sched_current(),
			requeuer_func, args + 2, "Requeuer");

	/* Wait for the threads to finish */
	for (i = 0; i < num_threads; ++i)
		wait_thread(threads[i]);

	/* Requeuer should have woken up one waiter and requeued no thread */
	UK_TEST_EXPECT_SNUM_EQ(rets[2][0], 1);

	/* Waiter 1 should have been woken */
	UK_TEST_EXPECT_SNUM_EQ(rets[0][0], 0);

	/* Waiter 2 should have timed out */
	UK_TEST_EXPECT_SNUM_EQ(rets[1][0], -1);

	UK_TEST_EXPECT_SNUM_EQ(var_to_change, 1);
}

UK_TESTCASE(posix_futex_testsuite, test_cmp_requeue_two_waiters_one_waker)
{
	uint32_t i;
	uint32_t futex_val = 0;
	uint32_t requeue_futex_val = 15;
	uint32_t var_to_change = 0;
	uint32_t val = 0;
	uint32_t nr_wake = 1;
	uint32_t nr_requeue = 1;
	uint32_t num_threads = 4;
	uint32_t num_iterations = 1;

	struct uk_thread *threads[num_threads];
	struct test_args args[num_threads];
	uint32_t var_to_change_vals[num_threads][num_iterations];
	int rets[num_threads][num_iterations];

	/* Initialize common arguments */
	for (i = 0; i < num_threads; ++i)
		args[i] = (struct test_args){
			.futex_val = &futex_val,
			.var_to_change = &var_to_change,
			.var_to_change_vals = var_to_change_vals[i],
			.rets = rets[i],
			.num_iterations = num_iterations,
			.timeout = NULL,
		};

	/* Initialize requeuer args */
	args[2].requeue_futex_val = &requeue_futex_val;
	args[2].val = val;
	args[2].nr_requeue = nr_requeue;
	args[2].nr_wake = nr_wake;

	/* Initialize waker args */
	args[3].futex_val = &requeue_futex_val;
	args[3].nr_wake = nr_wake;

	threads[0] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 0, "Waiter 1");
	threads[1] = uk_sched_thread_create(uk_sched_current(),
			waiter_func, args + 1, "Waiter 2");
	threads[2] = uk_sched_thread_create(uk_sched_current(),
			requeuer_func, args + 2, "Requeuer");

	wait_thread(threads[2]);

	/* Requeuer should have woken up one waiter and requeued the other */
	UK_TEST_EXPECT_SNUM_EQ(rets[2][0], 2);

	threads[3] = uk_sched_thread_create(uk_sched_current(),
			waker_func, args + 3, "Waker");

	/* Wait for the threads to finish */
	for (i = 0; i < num_threads; ++i)
		if (i != 2)
			wait_thread(threads[i]);

	/* Waiters 1 and 2 should have been woken */
	UK_TEST_EXPECT_SNUM_EQ(rets[0][0], 0);
	UK_TEST_EXPECT_SNUM_EQ(rets[1][0], 0);

	/* Waker should have awoken one waiter */
	UK_TEST_EXPECT_SNUM_EQ(rets[3][0], 1);

	UK_TEST_EXPECT_SNUM_EQ(var_to_change, 3);
}

struct timeout_waiter {
	__u32 *address;
	int result;
	int error;
	bool done;
};

static __noreturn void timeout_waiter_fn(void *arg)
{
	const struct timespec limit = { .tv_nsec = 100000000 };
	struct timeout_waiter *waiter = arg;

	waiter->result = futex(waiter->address, FUTEX_WAIT, 0, &limit, NULL, 0);
	waiter->error = errno;
	waiter->done = true;
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_futex_testsuite, test_requeued_waiter_times_out)
{
	__u32 source = 0, destination = 0;
	struct timeout_waiter first = { .address = &source };
	struct timeout_waiter second = { .address = &source };
	const struct timespec *one = (const struct timespec *)1;
	struct uk_sched *scheduler = uk_sched_current();
	struct uk_thread *thread;

	thread = uk_sched_thread_create(scheduler, timeout_waiter_fn, &first,
					"first-waiter");
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;

	thread = uk_sched_thread_create(scheduler, timeout_waiter_fn, &second,
					"requeued-waiter");
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread) {
		uk_sched_yield();
		futex(&source, FUTEX_WAKE, 1, NULL, NULL, 0);
		uk_sched_yield();
		return;
	}

	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(futex(&source, FUTEX_CMP_REQUEUE, 1, one,
				     &destination, 0), 2);

	uk_sched_thread_sleep(200000000);
	UK_TEST_EXPECT(first.done);
	UK_TEST_EXPECT(second.done);
	UK_TEST_EXPECT_SNUM_EQ(first.result, 0);
	UK_TEST_EXPECT_SNUM_EQ(second.result, -1);
	UK_TEST_EXPECT_SNUM_EQ(second.error, ETIMEDOUT);
}

UK_TESTCASE(posix_futex_testsuite, test_bitset_invalid_arguments)
{
	const struct timespec invalid[] = {
		{ .tv_sec = -1 },
		{ .tv_nsec = -1 },
		{ .tv_nsec = UKARCH_NSEC_PER_SEC },
	};
	__u32 word = 0;
	size_t i;
	int ret;

	ret = futex(&word, FUTEX_WAIT_BITSET, 1, NULL, NULL, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

	ret = futex(&word, FUTEX_WAKE_BITSET, 1, NULL, NULL, 0);
	UK_TEST_EXPECT_SNUM_EQ(ret, -1);
	UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

	for (i = 0; i < ARRAY_SIZE(invalid); ++i) {
		ret = futex(&word, FUTEX_WAIT, 1, &invalid[i], NULL, 0);
		UK_TEST_EXPECT_SNUM_EQ(ret, -1);
		UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);

		ret = futex(&word, FUTEX_WAIT_BITSET, 1, &invalid[i], NULL,
			    FUTEX_BITSET_MATCH_ANY);
		UK_TEST_EXPECT_SNUM_EQ(ret, -1);
		UK_TEST_EXPECT_SNUM_EQ(errno, EINVAL);
	}
}

struct bitset_waiter {
	__u32 *address;
	int op;
	__u32 mask;
	struct timespec timeout;
	int result;
	__nsec completed_at;
	bool started;
	bool done;
};

static __noreturn void bitset_waiter_fn(void *arg)
{
	struct bitset_waiter *waiter = arg;
	int ret;

	waiter->started = true;
	ret = futex(waiter->address, waiter->op, 0, &waiter->timeout, NULL,
		    waiter->mask);
	waiter->result = ret < 0 ? -errno : ret;
	waiter->completed_at = ukplat_monotonic_clock();
	waiter->done = true;
	uk_sched_thread_exit();
}

static void start_bitset_waiters(struct bitset_waiter *waiters, size_t count)
{
	struct uk_thread *thread;
	size_t i;

	for (i = 0; i < count; ++i) {
		thread = uk_sched_thread_create(uk_sched_current(),
						bitset_waiter_fn, &waiters[i],
						"futex-bitset");
		if (!thread) {
			waiters[i].result = -ENOMEM;
			waiters[i].started = true;
			waiters[i].done = true;
		}
	}

	/* Each waiter uses the same cooperative scheduler as this test. */
	for (i = 0; i < count; ++i)
		while (!waiters[i].started)
			uk_sched_yield();
}

static struct timespec bitset_timespec(__nsec ns)
{
	return (struct timespec) {
		.tv_sec = ukarch_time_nsec_to_sec(ns),
		.tv_nsec = ukarch_time_subsec(ns),
	};
}

UK_TESTCASE(posix_futex_testsuite, test_bitset_selective_wake)
{
	__u32 word = 0;
	struct timespec deadline = bitset_timespec(ukplat_monotonic_clock() +
						   ukarch_time_sec_to_nsec(1));
	struct bitset_waiter waiters[] = {
		{ .address = &word, .op = FUTEX_WAIT_BITSET, .mask = 4,
		  .timeout = deadline },
		{ .address = &word, .op = FUTEX_WAIT_BITSET, .mask = 2,
		  .timeout = deadline },
		{ .address = &word, .op = FUTEX_WAIT,
		  .timeout = { .tv_sec = 1 } },
	};
	size_t i;

	start_bitset_waiters(waiters, ARRAY_SIZE(waiters));

	/* Mask 8 matches only the plain waiter. */
	UK_TEST_EXPECT_SNUM_EQ(futex(&word, FUTEX_WAKE_BITSET, 3,
				     NULL, NULL, 8), 1);
	uk_sched_yield();
	UK_TEST_EXPECT(waiters[2].done);
	UK_TEST_EXPECT(!waiters[0].done && !waiters[1].done);

	UK_TEST_EXPECT_SNUM_EQ(futex(&word, FUTEX_WAKE_BITSET, 3,
				     NULL, NULL, 3), 1);
	uk_sched_yield();
	UK_TEST_EXPECT(waiters[1].done);
	UK_TEST_EXPECT(!waiters[0].done);
	UK_TEST_EXPECT_ZERO(futex(&word, FUTEX_WAKE_BITSET, 3, NULL, NULL, 2));
	UK_TEST_EXPECT_SNUM_EQ(futex(&word, FUTEX_WAKE, 3, NULL, NULL, 0), 1);

	for (i = 0; i < ARRAY_SIZE(waiters); ++i) {
		while (!waiters[i].done)
			uk_sched_yield();
		UK_TEST_EXPECT_ZERO(waiters[i].result);
	}
}

UK_TESTCASE(posix_futex_testsuite, test_bitset_absolute_deadlines)
{
	const __nsec delay = ukarch_time_msec_to_nsec(100);
	const __nsec mono_deadline = ukplat_monotonic_clock() + delay;
	const __nsec real_deadline = ukplat_wall_clock() + delay;
	__u32 word = 0;
	struct bitset_waiter waiters[] = {
		{ .address = &word, .op = FUTEX_WAIT_BITSET,
		  .mask = FUTEX_BITSET_MATCH_ANY,
		  .timeout = bitset_timespec(mono_deadline) },
		{ .address = &word,
		  .op = FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME,
		  .mask = FUTEX_BITSET_MATCH_ANY,
		  .timeout = bitset_timespec(real_deadline) },
		{ .address = &word, .op = FUTEX_WAIT_BITSET,
		  .mask = FUTEX_BITSET_MATCH_ANY },
	};
	size_t i;

	start_bitset_waiters(waiters, ARRAY_SIZE(waiters));
	uk_sched_yield();
	UK_TEST_EXPECT(waiters[2].done);
	uk_sched_thread_sleep(ukarch_time_msec_to_nsec(500));
	/* Release any remaining waiter so a broken deadline cannot hang. */
	UK_TEST_EXPECT_ZERO(futex(&word, FUTEX_WAKE, 3, NULL, NULL, 0));

	for (i = 0; i < ARRAY_SIZE(waiters); ++i) {
		while (!waiters[i].done)
			uk_sched_yield();
		UK_TEST_EXPECT_SNUM_EQ(waiters[i].result, -ETIMEDOUT);
	}
	UK_TEST_EXPECT_SNUM_GE(waiters[0].completed_at, mono_deadline);
	UK_TEST_EXPECT_SNUM_GE(waiters[1].completed_at, mono_deadline);
}

UK_TESTCASE(posix_futex_testsuite, test_huge_timeouts)
{
	/* This is a multiple of 2^64 nanoseconds. */
	const struct timespec huge = { .tv_sec = 1L << 55 };
	__u32 word = 0;
	struct bitset_waiter waiters[] = {
		{ .address = &word, .op = FUTEX_WAIT, .timeout = huge },
		{ .address = &word, .op = FUTEX_WAIT_BITSET,
		  .mask = FUTEX_BITSET_MATCH_ANY, .timeout = huge },
		{ .address = &word,
		  .op = FUTEX_WAIT_BITSET | FUTEX_CLOCK_REALTIME,
		  .mask = FUTEX_BITSET_MATCH_ANY, .timeout = huge },
	};
	size_t i;

	start_bitset_waiters(waiters, ARRAY_SIZE(waiters));
	uk_sched_thread_sleep(ukarch_time_msec_to_nsec(50));

	/* None of them may time out before it is woken up. */
	UK_TEST_EXPECT_SNUM_EQ(futex(&word, FUTEX_WAKE, 3, NULL, NULL, 0), 3);

	for (i = 0; i < ARRAY_SIZE(waiters); ++i) {
		while (!waiters[i].done)
			uk_sched_yield();
		UK_TEST_EXPECT_ZERO(waiters[i].result);
	}
}

uk_testsuite_register(posix_futex_testsuite, NULL);
