/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/alloc.h>
#include <uk/errptr.h>
#include <uk/sched.h>
#include <uk/test.h>

#include "../process.h"

#define TIDS_UNDER_TEST 40U

UK_TESTCASE(posix_tid_capacity, keeps_forty_tids_allocated)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct posix_process process = {
		._a = a,
		.threads = UK_LIST_HEAD_INIT(process.threads),
	};
	struct posix_thread *threads[TIDS_UNDER_TEST];
	struct uk_sched *scheduler = uk_sched_current();
	unsigned int count;

	for (count = 0; count < ARRAY_SIZE(threads); count++) {
		struct uk_thread *thread;

		thread = uk_thread_create_container(a, NULL, 0, a, 0,
						    scheduler->a_uktls, true,
						    "tid-probe", NULL, NULL);
		UK_TEST_EXPECT_NOT_NULL(thread);
		if (!thread)
			break;

		threads[count] = pprocess_create_pthread(&process, thread);
		if (PTRISERR(threads[count])) {
			uk_thread_uktls_var(thread, pthread_self) = NULL;
			uk_thread_release(thread);
			break;
		}
	}
	UK_TEST_EXPECT_SNUM_EQ(count, TIDS_UNDER_TEST);

	for (unsigned int i = 0; i < count; i++) {
		UK_TEST_EXPECT_SNUM_GE(threads[i]->tid, 1);
		UK_TEST_EXPECT_PTR_EQ(tid2pthread(threads[i]->tid), threads[i]);
	}

	for (unsigned int i = 0; i < count; i++) {
		struct uk_thread *thread = threads[i]->thread;
		pid_t tid = threads[i]->tid;

		pprocess_release_pthread(threads[i]);
		UK_TEST_EXPECT_NULL(tid2pthread(tid));
		uk_thread_release(thread);
	}
}

uk_testsuite_register(posix_tid_capacity, NULL);
