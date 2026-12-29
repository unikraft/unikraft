/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <stdbool.h>

#include <uk/arch.h>
#include <uk/arch/time.h>
#include <uk/atomic.h>
#include <uk/essentials.h>
#include <uk/plat/config.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/thread.h>

#define TEST_BLOCK_TIME		ukarch_time_msec_to_nsec(1)
#define TEST_MAX_ROUNDS		100

/* Thread for which test_thread_term() blocks */
static struct uk_thread *test_thread;

static unsigned int term_started;
static unsigned int term_finished;
static unsigned int gc_calls;
static unsigned int loop_rounds;

static void test_thread_term(struct uk_thread *thread)
{
	if (thread != test_thread)
		return;

	term_started++;
	uk_sched_thread_sleep(TEST_BLOCK_TIME);
	term_finished++;
}

UK_THREAD_INIT_PRIO(0x0, test_thread_term, UK_PRIO_LATEST);

static void test_thread_gc(struct uk_thread *thread __unused,
			   void *argp __unused)
{
	gc_calls++;
}

static __noreturn void test_exit_fn(void *argp __unused)
{
	uk_sched_thread_exit2(test_thread_gc, NULL);
}

static __noreturn void test_loop_fn(void *argp __unused)
{
	for (;;) {
		loop_rounds++;
		uk_sched_yield();
	}
}

static struct uk_thread *test_thread_start(uk_thread_fn1_t fn)
{
	term_started = 0;
	term_finished = 0;
	gc_calls = 0;
	loop_rounds = 0;

	test_thread = uk_sched_thread_create(uk_sched_current(), fn, NULL,
					     "uksched-test");
	return test_thread;
}

/* A terminated thread must not run while its termination functions block */
UK_TESTCASE(uksched, test_terminate_blocking)
{
	struct uk_thread *thread = test_thread_start(test_loop_fn);
	unsigned int rounds;

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;

	uk_sched_yield();
	rounds = loop_rounds;
	UK_TEST_EXPECT_SNUM_GT(rounds, 0);

	uk_sched_thread_terminate(thread);
	test_thread = NULL;
	UK_TEST_EXPECT_SNUM_EQ(term_started, 1);
	UK_TEST_EXPECT_SNUM_EQ(term_finished, 1);
	UK_TEST_EXPECT_SNUM_EQ(loop_rounds, rounds);
}

/* A thread that exits can block in its termination functions */
UK_TESTCASE(uksched, test_exit_blocking)
{
	struct uk_thread *thread = test_thread_start(test_exit_fn);

	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;

	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(term_started, 1);
	UK_TEST_EXPECT_SNUM_EQ(term_finished, 0);

	for (int i = 0; !gc_calls && i < TEST_MAX_ROUNDS; i++)
		uk_sched_thread_sleep(TEST_BLOCK_TIME);
	test_thread = NULL;
	UK_TEST_EXPECT_SNUM_EQ(term_started, 1);
	UK_TEST_EXPECT_SNUM_EQ(term_finished, 1);
	UK_TEST_EXPECT_SNUM_EQ(gc_calls, 1);
}

#if CONFIG_HAVE_SMP
static unsigned int check_calls;

static bool check_deny(struct uk_thread *thread __unused)
{
	check_calls++;
	return false;
}

static bool check_allow(struct uk_thread *thread __unused)
{
	check_calls++;
	return true;
}

struct spin_test {
	bool spinning;
	bool stop;
};

/* Runs without a scheduling point until it is told to sleep */
static __noreturn void test_spin_fn(void *argp)
{
	struct spin_test *test = argp;

	uk_store_n(&test->spinning, true);
	while (!uk_load_n(&test->stop))
		uk_arch_spinwait();
	for (;;)
		uk_sched_thread_sleep(TEST_BLOCK_TIME);
}

/* Only a thread that is not running can be terminated on a condition */
UK_TESTCASE(uksched, test_terminate_if)
{
	struct uk_thread *thread;
	unsigned int rounds;

	check_calls = 0;
	UK_TEST_EXPECT_SNUM_EQ(uk_sched_thread_terminate_if(uk_thread_current(),
							    check_allow),
			       -EBUSY);
	UK_TEST_EXPECT_SNUM_EQ(check_calls, 0);

	thread = test_thread_start(test_loop_fn);
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;

	UK_TEST_EXPECT_SNUM_EQ(uk_sched_thread_terminate_if(thread, check_deny),
			       -EPERM);
	UK_TEST_EXPECT_SNUM_EQ(check_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(term_started, 0);
	uk_sched_yield();
	rounds = loop_rounds;
	UK_TEST_EXPECT_SNUM_GT(rounds, 0);

	UK_TEST_EXPECT_SNUM_EQ(uk_sched_thread_terminate_if(thread,
							    check_allow), 0);
	test_thread = NULL;
	UK_TEST_EXPECT_SNUM_EQ(check_calls, 2);
	UK_TEST_EXPECT_SNUM_EQ(term_finished, 1);
	uk_sched_yield();
	UK_TEST_EXPECT_SNUM_EQ(loop_rounds, rounds);
}

UK_TESTCASE(uksched, test_terminate_if_remote)
{
	struct uk_sched *sched = NULL;
	struct spin_test test = { 0 };
	struct uk_thread *thread;
	int rc, i;

	for (__u64 cpu = 0; cpu < CONFIG_UKPLAT_CPU_MAXCOUNT; cpu++) {
		sched = uk_sched_get_cpu(cpu);
		if (sched && sched != uk_sched_current())
			break;
		sched = NULL;
	}
	if (!sched) {
		UK_TEST_EXPECT_SNUM_EQ(uk_sched_started_count(), 1);
		return;
	}

	term_started = 0;
	term_finished = 0;
	check_calls = 0;
	thread = uk_sched_thread_create(sched, test_spin_fn, &test,
					"uksched-test");
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		return;
	test_thread = thread;

	while (!uk_load_n(&test.spinning))
		uk_sched_thread_sleep(TEST_BLOCK_TIME);
	rc = uk_sched_thread_terminate_if(thread, check_allow);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EBUSY);
	UK_TEST_EXPECT_SNUM_EQ(check_calls, 0);

	uk_store_n(&test.stop, true);
	for (i = 0; rc == -EBUSY && i < TEST_MAX_ROUNDS; i++) {
		uk_sched_thread_sleep(TEST_BLOCK_TIME);
		rc = uk_sched_thread_terminate_if(thread, check_allow);
	}
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	UK_TEST_EXPECT_SNUM_EQ(check_calls, 1);
	for (i = 0; !uk_load_n(&term_finished) && i < TEST_MAX_ROUNDS; i++)
		uk_sched_thread_sleep(TEST_BLOCK_TIME);
	test_thread = NULL;
	UK_TEST_EXPECT_SNUM_EQ(term_finished, 1);
}
#endif /* CONFIG_HAVE_SMP */

uk_testsuite_register(uksched, NULL);
