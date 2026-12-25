/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/arch/time.h>
#include <uk/essentials.h>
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

uk_testsuite_register(uksched, NULL);
