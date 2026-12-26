/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Jonas Borchelt. */

#include <errno.h>
#include <uk/alloc.h>
#include <uk/errptr.h>
#include <uk/store.h>
#include <uk/test.h>

#define TEST_OBJ_ID		7
#define TEST_ENTRY_U8		1
#define TEST_ENTRY_CHARP	2
#define TEST_MISSING_ID		99

/* Two allocations for the object and two for each entry */
#define TEST_ALLOCATIONS	6

static unsigned int allocated;
static unsigned int remaining;

/* Fails once `remaining` allocations succeeded and counts what is in use */
static void *test_malloc(struct uk_alloc *a __unused, __sz size)
{
	void *ptr;

	if (!remaining)
		return __NULL;

	ptr = uk_malloc(uk_alloc_get_default(), size);
	if (ptr) {
		remaining--;
		allocated++;
	}

	return ptr;
}

static void test_free(struct uk_alloc *a __unused, void *ptr)
{
	if (ptr)
		allocated--;

	uk_free(uk_alloc_get_default(), ptr);
}

static struct uk_alloc test_alloc = {
	.malloc = test_malloc,
	.free = test_free,
};

static int get_u8(void *cookie, __u8 *out)
{
	*out = *(__u8 *)cookie;
	return 0;
}

static int get_charp(void *cookie __unused, char **out __unused)
{
	return -ENOTSUP;
}

static struct uk_store_object *alloc_object(unsigned int allocations)
{
	static __u8 value = 42;
	const struct uk_store_entry *entries[] = {
		UK_STORE_ENTRY(TEST_ENTRY_U8, number, u8, get_u8, NULL),
		UK_STORE_ENTRY(TEST_ENTRY_CHARP, text, charp, get_charp, NULL),
		NULL
	};

	allocated = 0;
	remaining = allocations;

	return uk_store_obj_alloc(&test_alloc, TEST_OBJ_ID, "test", entries,
				  &value);
}

UK_TESTCASE(ukstore, test_missing_object)
{
	struct uk_store_object *obj;

	/* The library has no objects yet */
	UK_TEST_EXPECT_NULL(uk_store_obj_acquire(uk_libid_self(),
						 TEST_OBJ_ID));

	obj = alloc_object(TEST_ALLOCATIONS);
	UK_TEST_ASSERT(!PTRISERR(obj));
	if (PTRISERR(obj))
		return;

	UK_TEST_EXPECT_ZERO(uk_store_obj_add(obj));
	UK_TEST_EXPECT_PTR_EQ(uk_store_obj_acquire(uk_libid_self(),
						   TEST_OBJ_ID), obj);
	UK_TEST_EXPECT_NULL(uk_store_obj_acquire(uk_libid_self(),
						 TEST_MISSING_ID));

	uk_store_obj_release(obj);
	uk_store_obj_release(obj);

	/* The list is empty again */
	UK_TEST_EXPECT_NULL(uk_store_obj_acquire(uk_libid_self(),
						 TEST_OBJ_ID));
}

UK_TESTCASE(ukstore, test_missing_entry)
{
	const struct uk_store_entry *entry;
	struct uk_store_object *obj;
	__u8 value = 0;

	obj = alloc_object(TEST_ALLOCATIONS);
	UK_TEST_ASSERT(!PTRISERR(obj));
	if (PTRISERR(obj))
		return;

	UK_TEST_EXPECT_ZERO(uk_store_obj_add(obj));

	entry = uk_store_obj_entry_get(obj, TEST_ENTRY_U8);
	UK_TEST_EXPECT_NOT_NULL(entry);
	if (entry) {
		UK_TEST_EXPECT_ZERO(uk_store_get_value(entry, u8, &value));
		UK_TEST_EXPECT_SNUM_EQ(value, 42);
	}
	UK_TEST_EXPECT_NULL(uk_store_obj_entry_get(obj, TEST_MISSING_ID));

	uk_store_obj_release(obj);
}

UK_TESTCASE(ukstore, test_release_object)
{
	struct uk_store_object *obj;

	obj = alloc_object(TEST_ALLOCATIONS);
	UK_TEST_ASSERT(!PTRISERR(obj));
	if (PTRISERR(obj))
		return;

	UK_TEST_EXPECT_SNUM_EQ(allocated, TEST_ALLOCATIONS);
	UK_TEST_EXPECT_ZERO(uk_store_obj_add(obj));
	UK_TEST_EXPECT_PTR_EQ(uk_store_obj_acquire(uk_libid_self(),
						   TEST_OBJ_ID), obj);

	/* A consumer still holds a reference */
	uk_store_obj_release(obj);
	UK_TEST_EXPECT_SNUM_EQ(allocated, TEST_ALLOCATIONS);

	uk_store_obj_release(obj);
	UK_TEST_EXPECT_ZERO(allocated);
}

UK_TESTCASE(ukstore, test_out_of_memory)
{
	struct uk_store_object *obj;

	for (unsigned int i = 0; i < TEST_ALLOCATIONS; i++) {
		obj = alloc_object(i);
		UK_TEST_EXPECT_SNUM_EQ(PTR2ERR(obj), -ENOMEM);
		UK_TEST_EXPECT_ZERO(allocated);
	}
}

UK_TESTCASE(ukstore, test_unknown_entry_type)
{
	const struct uk_store_entry unknown = {
		.id = TEST_MISSING_ID,
		.name = "unknown",
		.type = UK_STORE_ENTRY_TYPE(undef),
	};
	const struct uk_store_entry *entries[] = {
		UK_STORE_ENTRY(TEST_ENTRY_U8, number, u8, get_u8, NULL),
		&unknown,
		NULL
	};
	struct uk_store_object *obj;

	allocated = 0;
	remaining = TEST_ALLOCATIONS;
	obj = uk_store_obj_alloc(&test_alloc, TEST_OBJ_ID, "test", entries,
				 NULL);
	UK_TEST_EXPECT_SNUM_EQ(PTR2ERR(obj), -EINVAL);
	UK_TEST_EXPECT_ZERO(allocated);
}

uk_testsuite_register(ukstore, NULL);
