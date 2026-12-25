/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/alloc.h>
#include <uk/arch/types.h>
#include <uk/essentials.h>
#include <uk/paging.h>
#include <uk/sparsebuf.h>
#include <uk/sparsebuf/util.h>
#include <uk/test.h>

#define PG		UK_PAGING_PAGE_SIZE
#define MAX_BLKS	32

/* Blocks for slices are never reused within a test and get zeroed when they
 * are freed. The library does not find its data anymore if it uses a slice
 * after it was freed.
 */
static struct uk_sparsebuf_blk blks[MAX_BLKS];
static unsigned int nblks;

/* Number of pages that are allocated for buffers */
static long npages_used;

static void *test_blk_malloc(struct uk_alloc *a __unused, __sz size)
{
	if (size > sizeof(blks[0]) || nblks == MAX_BLKS)
		return NULL;
	return &blks[nblks++];
}

static void test_blk_free(struct uk_alloc *a __unused, void *ptr)
{
	memset(ptr, 0, sizeof(blks[0]));
}

static void *test_buf_new(__u64 pgoff __unused, __u32 npages,
			  void *arg __unused)
{
	void *buf = uk_memalign(uk_alloc_get_default(), PG, npages * PG);

	if (buf) {
		memset(buf, 0, npages * PG);
		npages_used += npages;
	}
	return buf;
}

static void test_buf_free(void *addr, __u64 pgoff __unused, __u32 npages,
			  void *arg __unused)
{
	/* A slice can be cut, so its buffer may not be the start of an
	 * allocation. Leave the memory allocated.
	 */
	memset(addr, 0, npages * PG);
	npages_used -= npages;
}

static struct uk_alloc test_alloc = {
	.malloc = test_blk_malloc,
	.free = test_blk_free
};

static const struct uk_sparsebuf_alloc_funcs test_funcs = {
	.alloc_new = test_buf_new,
	.alloc_free = test_buf_free,
	.alloc_drop = test_buf_free
};

static const struct uk_sparsebuf_ctx ctx = {
	.funcs = &test_funcs,
	.alloc = &test_alloc
};

static struct uk_sparsebuf_blk *test_start(void)
{
	memset(blks, 0, sizeof(blks));
	nblks = 0;
	npages_used = 0;
	return NULL;
}

/* Allocate `npages` pages at `pgoff` and fill them with `val` */
static int test_fill(struct uk_sparsebuf_blk **headp, __u64 pgoff,
		     __u32 npages, char val)
{
	struct uk_sparsebuf_cur cur;
	char *buf;

	if (uk_sparsebuf_fill(&ctx, headp, pgoff, npages, 0) != npages)
		return -1;
	if (!uk_sparsebuf_lookup(headp, pgoff, &cur))
		return -1;
	if (uk_sparsebuf_memat(pgoff * PG, &cur, &buf) < npages * PG || !buf)
		return -1;
	memset(buf, val, npages * PG);
	return 0;
}

/* Return the byte at `off`; sparse areas read as zero */
static int test_byte(struct uk_sparsebuf_blk **headp, __sz off)
{
	struct uk_sparsebuf_cur cur;
	char *buf = NULL;

	if (!uk_sparsebuf_lookup(headp, uk_sparsebuf_pgoff(off), &cur))
		return 0;
	if (!uk_sparsebuf_memat(off, &cur, &buf) || !buf)
		return 0;
	return *buf;
}

UK_TESTCASE(uksparsebuf, far_offsets)
{
	static const __u64 pgoffs[] = { 0, 3ULL << 30, 1ULL << 32, 5ULL << 31 };
	struct uk_sparsebuf_blk *head = test_start();
	struct uk_sparsebuf_cur cur;
	__u64 pgoff;
	__sz i;

	for (i = 0; i < ARRAY_SIZE(pgoffs); i++)
		UK_TEST_EXPECT_ZERO(test_fill(&head, pgoffs[i], 1, 'a' + i));

	for (i = 0; i < ARRAY_SIZE(pgoffs); i++)
		UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, pgoffs[i] * PG),
				       'a' + i);

	i = 0;
	UK_SPARSEBUF_FOREACH(&head, &cur) {
		pgoff = uk_sparsebuf_slice_at(&cur)->pgoff;
		UK_TEST_EXPECT(i < ARRAY_SIZE(pgoffs) && pgoff == pgoffs[i]);
		i++;
	}
	UK_TEST_EXPECT_SNUM_EQ(i, ARRAY_SIZE(pgoffs));
}

UK_TESTCASE(uksparsebuf, scoop_behind_slice)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 1, 'a'));
	UK_TEST_EXPECT_ZERO(test_fill(&head, 4, 1, 'b'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_scoop(&ctx, &head, 2, 3));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 4 * PG));
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 1);
}

UK_TESTCASE(uksparsebuf, assign_behind_slice)
{
	struct uk_sparsebuf_blk *head = test_start();
	char *buf = uk_memalign(uk_alloc_get_default(), PG, PG);

	UK_TEST_EXPECT_NOT_NULL(buf);
	if (!buf)
		return;
	memset(buf, 'b', PG);

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 1, 'a'));
	UK_TEST_EXPECT_ZERO(uk_sparsebuf_assign(&ctx, &head, 2, 1, buf));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 2 * PG), 'b');
}

UK_TESTCASE(uksparsebuf, clear_releases_all)
{
	struct uk_sparsebuf_blk *head = test_start();
	__u64 i;

	for (i = 0; i < 8; i++)
		UK_TEST_EXPECT_ZERO(test_fill(&head, 2 * i, 1, 'a' + i));
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 8);

	uk_sparsebuf_clear(&ctx, &head);
	UK_TEST_EXPECT_NULL(head);
	UK_TEST_EXPECT_ZERO(npages_used);
}

UK_TESTCASE(uksparsebuf, truncate_behind_slice)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 1, 'a'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_truncate(&ctx, &head, 2 * PG));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_truncate(&ctx, &head, 100));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 99), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 100));
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 1);
}

UK_TESTCASE(uksparsebuf, truncate_to_zero)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 2, 'a'));
	UK_TEST_EXPECT_ZERO(test_fill(&head, 3, 1, 'b'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_truncate(&ctx, &head, 0));
	UK_TEST_EXPECT_ZERO(test_byte(&head, 0));
	UK_TEST_EXPECT_ZERO(test_byte(&head, 3 * PG));
	UK_TEST_EXPECT_ZERO(npages_used);
}

UK_TESTCASE(uksparsebuf, punch_hole_within_page)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 3, 'a'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_punch_hole(&ctx, &head, 100, 50));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 99), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 100));
	UK_TEST_EXPECT_ZERO(test_byte(&head, 149));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 150), 'a');
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, PG), 'a');
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 3 * PG - 1), 'a');
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 3);
}

UK_TESTCASE(uksparsebuf, punch_hole_across_pages)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 4, 'a'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_punch_hole(&ctx, &head, 100, 2 * PG));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 99), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 100));
	UK_TEST_EXPECT_ZERO(test_byte(&head, PG));
	UK_TEST_EXPECT_ZERO(test_byte(&head, 2 * PG + 99));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 2 * PG + 100), 'a');
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 3 * PG), 'a');
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 3);
}

UK_TESTCASE(uksparsebuf, insert_behind_last_slice)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 1, 'a'));

	UK_TEST_EXPECT_ZERO(uk_sparsebuf_insert(&ctx, &head, 2, 1));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 1);
}

UK_TESTCASE(uksparsebuf, collapse)
{
	struct uk_sparsebuf_blk *head = test_start();

	UK_TEST_EXPECT_ZERO(test_fill(&head, 0, 1, 'a'));
	UK_TEST_EXPECT_ZERO(test_fill(&head, 2, 1, 'b'));
	UK_TEST_EXPECT_ZERO(test_fill(&head, 4, 1, 'c'));

	/* Following slices move down */
	UK_TEST_EXPECT_ZERO(uk_sparsebuf_collapse(&ctx, &head, 2, 1));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 2 * PG));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 3 * PG), 'c');
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 2);

	/* No slices follow */
	UK_TEST_EXPECT_ZERO(uk_sparsebuf_collapse(&ctx, &head, 3, 2));
	UK_TEST_EXPECT_SNUM_EQ(test_byte(&head, 0), 'a');
	UK_TEST_EXPECT_ZERO(test_byte(&head, 3 * PG));
	UK_TEST_EXPECT_SNUM_EQ(npages_used, 1);
}

uk_testsuite_register(uksparsebuf, NULL);
