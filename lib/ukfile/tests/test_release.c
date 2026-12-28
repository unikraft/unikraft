/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/config.h>

#if CONFIG_LIBUKFILE_FINALIZERS

#include <uk/essentials.h>
#include <uk/file.h>
#include <uk/file/nops.h>
#include <uk/test.h>

enum test_step {
	STEP_NONE,
	STEP_RELEASE_RES,
	STEP_FINALIZE,
	STEP_RELEASE_OBJ,
	STEP_RELEASE_BOTH,
	STEP_USE_AFTER_FREE,
};

struct test_file {
	struct uk_file f;
	struct uk_file_state st;
	uk_file_refcnt ref;
	struct uk_file_finalize_cb fin;
	struct uk_file_finalize_cb freed;
	enum test_step steps[4];
	int nsteps;
};

static void test_step(struct test_file *tf, enum test_step step)
{
	if (tf->nsteps < (int)ARRAY_SIZE(tf->steps))
		tf->steps[tf->nsteps] = step;
	tf->nsteps++;
}

static void test_use_after_free(void *arg)
{
	test_step(arg, STEP_USE_AFTER_FREE);
}

static void test_release(const struct uk_file *f, int what)
{
	struct test_file *tf = __containerof(f, struct test_file, f);

	if (what == UK_FILE_RELEASE_RES)
		test_step(tf, STEP_RELEASE_RES);
	else if (what == UK_FILE_RELEASE_OBJ)
		test_step(tf, STEP_RELEASE_OBJ);
	else
		test_step(tf, STEP_RELEASE_BOTH);

	/* Drivers free the file here. Overwrite the list of finalizers like a
	 * new user of the memory would do.
	 */
	if (what & UK_FILE_RELEASE_OBJ)
		tf->ref.fins = &tf->freed;
}

static void test_finalize(void *arg)
{
	test_step(arg, STEP_FINALIZE);
}

static void test_finalize_weak(void *arg)
{
	struct test_file *tf = arg;

	test_step(tf, STEP_FINALIZE);
	uk_file_release_weak(&tf->f);
}

static void test_file_init(struct test_file *tf)
{
	*tf = (struct test_file){ 0 };
	tf->st = UK_FILE_STATE_INIT_VALUE(tf->st);
	tf->ref = UK_FILE_REFCNT_INIT_VALUE(tf->ref);
	tf->freed.fin = test_use_after_free;
	tf->freed.arg = tf;
	tf->f = (struct uk_file){
		.refcnt = &tf->ref,
		.state = &tf->st,
		.ops = &uk_file_nops,
		._release = test_release,
	};
}

/* The file must not be accessed after its driver has freed it */
UK_TESTCASE(ukfile_release, no_access_after_free)
{
	struct test_file tf;

	test_file_init(&tf);
	uk_file_release(&tf.f);

	UK_TEST_EXPECT_SNUM_EQ(tf.nsteps, 2);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[0], STEP_RELEASE_RES);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[1], STEP_RELEASE_OBJ);
}

/* Finalizers run while the file is still allocated */
UK_TESTCASE(ukfile_release, finalizer_runs_before_free)
{
	struct test_file tf;

	test_file_init(&tf);
	tf.fin.fin = test_finalize;
	tf.fin.arg = &tf;
	uk_file_finalizer_register(&tf.f, &tf.fin);
	uk_file_release(&tf.f);

	UK_TEST_EXPECT_SNUM_EQ(tf.nsteps, 3);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[0], STEP_RELEASE_RES);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[1], STEP_FINALIZE);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[2], STEP_RELEASE_OBJ);
}

/* A finalizer can release the last weak reference of its owner */
UK_TESTCASE(ukfile_release, finalizer_releases_weak_reference)
{
	struct test_file tf;

	test_file_init(&tf);
	tf.fin.fin = test_finalize_weak;
	tf.fin.arg = &tf;
	uk_file_acquire_weak(&tf.f);
	uk_file_finalizer_register(&tf.f, &tf.fin);
	uk_file_release(&tf.f);

	UK_TEST_EXPECT_SNUM_EQ(tf.nsteps, 3);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[0], STEP_RELEASE_RES);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[1], STEP_FINALIZE);
	UK_TEST_EXPECT_SNUM_EQ(tf.steps[2], STEP_RELEASE_OBJ);
}

/* The file stays usable for as long as there is a strong reference */
UK_TESTCASE(ukfile_release, finalizer_waits_for_last_strong_reference)
{
	struct test_file tf;

	test_file_init(&tf);
	tf.fin.fin = test_finalize;
	tf.fin.arg = &tf;
	uk_file_finalizer_register(&tf.f, &tf.fin);
	uk_file_acquire(&tf.f);
	uk_file_release(&tf.f);
	UK_TEST_EXPECT_SNUM_EQ(tf.nsteps, 0);

	uk_file_release(&tf.f);
	UK_TEST_EXPECT_SNUM_EQ(tf.nsteps, 3);
}

uk_testsuite_register(ukfile_release, NULL);

#endif /* CONFIG_LIBUKFILE_FINALIZERS */
