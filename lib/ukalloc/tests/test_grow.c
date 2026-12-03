/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/* Tests the grow callback of ukalloc (uk_alloc_set_grow()) with a minimal
 * allocator that hands out memory from a static buffer and can only use as
 * much of it as it has been given ("budget").
 */

#include <string.h>
#include <errno.h>

#include <uk/alloc.h>
#include <uk/alloc_impl.h>
#include <uk/test.h>

#define TEST_POOL_SIZE	4096
#define TEST_GROW_SLACK	64

struct test_alloc {
	struct uk_alloc a;
	char pool[TEST_POOL_SIZE] __align(64);
	__sz used;
	__sz budget;		/* bytes of pool the allocator may use */

	/* grow callback behavior and observations */
	int grow_calls;
	__sz grow_min_len;
	int grow_fail;		/* return an error */
	int grow_noop;		/* claim success without adding memory */
	int grow_alloc;		/* allocate from the allocator while growing */
};

static struct test_alloc ta;

static void *ta_take(__sz size, __sz align)
{
	__sz start = ALIGN_UP(ta.used, align ? align : 1);

	if (!size)	/* like ukalloc's page-based malloc() */
		return __NULL;
	if (size > ta.budget || start > ta.budget - size) {
		errno = ENOMEM;
		return __NULL;
	}
	ta.used = start + size;
	return ta.pool + start;
}

static void *ta_malloc(struct uk_alloc *a __unused, __sz size)
{
	return ta_take(size, 8);
}

static int ta_posix_memalign(struct uk_alloc *a __unused, void **memptr,
			     __sz align, __sz size)
{
	void *p;

	/* Same checks as ukalloc's posix_memalign() implementations */
	if ((align & (align - 1)) || align < sizeof(void *) || !size)
		return EINVAL;

	p = ta_take(size, align);

	if (!p)
		return ENOMEM;	/* posix_memalign() returns positive errno */
	*memptr = p;
	return 0;
}

static void *ta_realloc(struct uk_alloc *a __unused, void *ptr, __sz size)
{
	void *p;

	if (!size)
		return __NULL;	/* acts as free() */
	p = ta_take(size, 8);
	if (p && ptr)
		memcpy(p, ptr, 1);
	return p;
}

static void ta_free(struct uk_alloc *a __unused, void *ptr __unused)
{
}

static int ta_grow(struct uk_alloc *a, __sz min_len, void *ctx)
{
	struct test_alloc *t = (struct test_alloc *)ctx;

	UK_ASSERT(a == &t->a);

	t->grow_calls++;
	t->grow_min_len = min_len;

	/* This allocation fails, but must not recurse into ta_grow() */
	if (t->grow_alloc)
		(void)uk_malloc(a, TEST_POOL_SIZE * 2);
	if (t->grow_fail)
		return -ENOMEM;
	if (t->grow_noop)
		return 0;

	/* Only grow if the request can fit. Like a real grow callback, add
	 * some slack for the allocator's alignment and metadata.
	 */
	if (min_len > TEST_POOL_SIZE - TEST_GROW_SLACK - t->used)
		return -ENOMEM;
	t->budget = MAX(t->budget, t->used + min_len + TEST_GROW_SLACK);
	return 0;
}

/* Resets the allocator: nothing usable until it is grown */
static struct uk_alloc *ta_reset(void)
{
	memset(&ta, 0, sizeof(ta));

	ta.a.malloc         = ta_malloc;
	ta.a.calloc         = uk_calloc_compat;	/* nested uk_malloc() */
	ta.a.realloc        = ta_realloc;
	ta.a.posix_memalign = ta_posix_memalign;
	ta.a.memalign       = uk_memalign_compat; /* nested posix_memalign */
	ta.a.free           = ta_free;
	/* Not registered: must not become the default allocator */

	uk_alloc_set_grow(&ta.a, ta_grow, &ta);
	return &ta.a;
}

UK_TESTCASE(ukalloc_grow, test_grow_retry)
{
	struct uk_alloc *a = ta_reset();
	void *p;

	p = uk_malloc(a, 100);
	UK_TEST_EXPECT_NOT_NULL(p);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_min_len, 100);

	/* Fits into what has been added: no further growth */
	ta.budget = TEST_POOL_SIZE;
	p = uk_malloc(a, 100);
	UK_TEST_EXPECT_NOT_NULL(p);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
}

UK_TESTCASE(ukalloc_grow, test_grow_no_callback)
{
	struct uk_alloc *a = ta_reset();

	uk_alloc_set_grow(a, __NULL, __NULL);
	UK_TEST_EXPECT_NULL(uk_malloc(a, 100));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 0);
}

UK_TESTCASE(ukalloc_grow, test_grow_fails)
{
	struct uk_alloc *a = ta_reset();
	void *p;
	int rc;

	ta.grow_fail = 1;
	UK_TEST_EXPECT_NULL(uk_malloc(a, 100));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);

	rc = uk_posix_memalign(a, &p, 64, 100);
	UK_TEST_EXPECT_SNUM_EQ(rc, ENOMEM);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 2);
}

/* A callback that claims success without adding enough memory must not
 * cause a retry loop.
 */
UK_TESTCASE(ukalloc_grow, test_grow_retry_once)
{
	struct uk_alloc *a = ta_reset();

	ta.grow_noop = 1;
	UK_TEST_EXPECT_NULL(uk_malloc(a, 100));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
}

/* calloc() and memalign() are implemented on top of malloc() and
 * posix_memalign() here. A failing request must grow only once, with the
 * size of the outermost request.
 */
UK_TESTCASE(ukalloc_grow, test_grow_nested)
{
	struct uk_alloc *a = ta_reset();
	void *p;

	p = uk_calloc(a, 10, 10);
	UK_TEST_EXPECT_NOT_NULL(p);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_min_len, 100);

	a = ta_reset();
	ta.grow_fail = 1;
	UK_TEST_EXPECT_NULL(uk_calloc(a, 10, 10));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);

	a = ta_reset();
	ta.grow_fail = 1;
	UK_TEST_EXPECT_NULL(uk_memalign(a, 64, 100));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_min_len, 100 + 64);
}

/* Allocating from within the callback must not recurse into it */
UK_TESTCASE(ukalloc_grow, test_grow_no_recursion)
{
	struct uk_alloc *a = ta_reset();

	ta.grow_alloc = 1;
	UK_TEST_EXPECT_NOT_NULL(uk_malloc(a, 100));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
}

/* realloc() with size 0 frees the block and returns NULL: never grow */
UK_TESTCASE(ukalloc_grow, test_grow_realloc_zero)
{
	struct uk_alloc *a = ta_reset();
	void *p;

	ta.budget = TEST_POOL_SIZE;
	p = uk_malloc(a, 100);
	UK_TEST_EXPECT_NOT_NULL(p);

	UK_TEST_EXPECT_NULL(uk_realloc(a, p, 0));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 0);

	/* ...but a failing realloc() to a larger size does */
	p = uk_malloc(a, 100);
	UK_TEST_EXPECT_NOT_NULL(p);
	ta.budget = ta.used;		/* nothing left */
	UK_TEST_EXPECT_NOT_NULL(uk_realloc(a, p, 200));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);
}

/* Requests that fail for other reasons than missing memory never grow */
UK_TESTCASE(ukalloc_grow, test_grow_not_for_invalid)
{
	struct uk_alloc *a = ta_reset();
	void *p = __NULL;
	int rc;

	UK_TEST_EXPECT_NULL(uk_malloc(a, 0));
	UK_TEST_EXPECT_NULL(uk_calloc(a, 0, 10));
	UK_TEST_EXPECT_NULL(uk_calloc(a, 10, 0));
	UK_TEST_EXPECT_NULL(uk_memalign(a, 64, 0));
	UK_TEST_EXPECT_NULL(uk_memalign(a, 48, 100));	/* not a power of 2 */

	rc = uk_posix_memalign(a, &p, 64, 0);
	UK_TEST_EXPECT_SNUM_EQ(rc, EINVAL);
	rc = uk_posix_memalign(a, &p, 48, 100);
	UK_TEST_EXPECT_SNUM_EQ(rc, EINVAL);

	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 0);
}

UK_TESTCASE(ukalloc_grow, test_grow_huge_request)
{
	struct uk_alloc *a = ta_reset();

	UK_TEST_EXPECT_NULL(uk_malloc(a, __SZ_MAX));
	UK_TEST_EXPECT_SNUM_EQ(ta.grow_calls, 1);

	/* Overflowing calloc(): the size passed to the callback saturates */
	UK_TEST_EXPECT_NULL(uk_calloc(a, __SZ_MAX / 2, 4));
	UK_TEST_EXPECT(ta.grow_calls <= 2);
}

uk_testsuite_register(ukalloc_grow, NULL);
