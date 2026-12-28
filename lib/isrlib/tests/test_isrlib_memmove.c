/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>

#include <uk/isr/string.h>
#include <uk/test.h>

/* Every test compares the whole buffer, so that bytes next to the destination
 * are checked as well.
 */

/* dst > src: must copy backwards */
UK_TESTCASE(isrlib_memmove, overlap_dst_after_src)
{
	char buf[] = "0123456789";
	void *ret;

	ret = memmove_isr(&buf[3], &buf[1], 5);
	UK_TEST_EXPECT_PTR_EQ(ret, &buf[3]);
	UK_TEST_EXPECT_BYTES_EQ(buf, "0121234589", sizeof(buf));
}

/* dst < src: must copy forwards */
UK_TESTCASE(isrlib_memmove, overlap_dst_before_src)
{
	char buf[] = "0123456789";
	void *ret;

	ret = memmove_isr(&buf[1], &buf[3], 5);
	UK_TEST_EXPECT_PTR_EQ(ret, &buf[1]);
	UK_TEST_EXPECT_BYTES_EQ(buf, "0345676789", sizeof(buf));
}

UK_TESTCASE(isrlib_memmove, no_overlap)
{
	char fwd[] = "0123456789";
	char bwd[] = "0123456789";

	memmove_isr(&fwd[1], &fwd[6], 3);
	UK_TEST_EXPECT_BYTES_EQ(fwd, "0678456789", sizeof(fwd));

	memmove_isr(&bwd[6], &bwd[1], 3);
	UK_TEST_EXPECT_BYTES_EQ(bwd, "0123451239", sizeof(bwd));
}

UK_TESTCASE(isrlib_memmove, nothing_to_move)
{
	char buf[] = "0123456789";

	/* zero length */
	memmove_isr(&buf[3], &buf[1], 0);
	UK_TEST_EXPECT_BYTES_EQ(buf, "0123456789", sizeof(buf));
	memmove_isr(&buf[1], &buf[3], 0);
	UK_TEST_EXPECT_BYTES_EQ(buf, "0123456789", sizeof(buf));

	/* same source and destination */
	memmove_isr(&buf[2], &buf[2], 5);
	UK_TEST_EXPECT_BYTES_EQ(buf, "0123456789", sizeof(buf));
}

uk_testsuite_register(isrlib_memmove, NULL);
