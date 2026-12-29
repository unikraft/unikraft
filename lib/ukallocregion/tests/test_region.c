/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <stddef.h>
#include <stdint.h>

#include <uk/alloc.h>
#include <uk/allocregion.h>
#include <uk/arch/limits.h>
#include <uk/essentials.h>
#include <uk/test.h>

#define ARENA_LEN		(2 * __PAGE_SIZE)

/* An allocator stays registered, so every test needs its own arena */
static __u8 malloc_arena[ARENA_LEN] __align(__PAGE_SIZE);
static __u8 memalign_arena[ARENA_LEN] __align(__PAGE_SIZE);

UK_TESTCASE(ukallocregion, test_malloc)
{
	struct uk_allocregion *region;
	struct uk_alloc *a;
	size_t before;
	__u8 *ptr;

	region = uk_allocregion_init(malloc_arena, sizeof(malloc_arena));
	UK_TEST_EXPECT_NOT_NULL(region);
	if (!region)
		return;
	a = uk_allocregion2ukalloc(region);
	before = uk_allocregion_availmem(region);

	ptr = uk_malloc(a, 64);
	UK_TEST_EXPECT(ptr >= malloc_arena &&
		       ptr + 64 <= malloc_arena + sizeof(malloc_arena));
	UK_TEST_EXPECT_SNUM_EQ(uk_allocregion_availmem(region), before - 64);
}

UK_TESTCASE(ukallocregion, test_memalign_stays_in_region)
{
	struct uk_allocregion *region;
	struct uk_alloc *a;
	size_t before;

	region = uk_allocregion_init(memalign_arena, sizeof(memalign_arena));
	UK_TEST_EXPECT_NOT_NULL(region);
	if (!region)
		return;
	a = uk_allocregion2ukalloc(region);

	UK_TEST_EXPECT_PTR_EQ(uk_memalign(a, __PAGE_SIZE, __PAGE_SIZE),
			      memalign_arena + __PAGE_SIZE);

	/* The region starts with the allocator itself. What is left has enough
	 * bytes for this request, but the next aligned address is the one of
	 * the allocator.
	 */
	before = uk_allocregion_availmem(region);
	UK_TEST_EXPECT_NULL(uk_memalign(a, __PAGE_SIZE, 64));
	UK_TEST_EXPECT_SNUM_EQ(uk_allocregion_availmem(region), before);
}

uk_testsuite_register(ukallocregion, NULL);
