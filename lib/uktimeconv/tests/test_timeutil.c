/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/test.h>
#include <uk/timeutil.h>

UK_TESTCASE(uktimeconv_limits, timespec_caps_seconds_and_fraction)
{
	struct timespec t = uk_time_spec_from_nsec(__SNSEC_MAX - 1);

	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_to_nsec_sat(&t), __SNSEC_MAX - 1);
	t.tv_nsec += 2;
	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_to_nsec_sat(&t), __SNSEC_MAX);
	t.tv_sec = __SNSEC_MAX;
	t.tv_nsec = 0;
	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_to_nsec_sat(&t), __SNSEC_MAX);
	/* This many seconds would wrap the nanosecond product to zero. */
	t.tv_sec = 1ULL << 55;
	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_to_nsec_sat(&t), __SNSEC_MAX);
}

UK_TESTCASE(uktimeconv_limits, timeval_caps_seconds_and_microseconds)
{
	struct timeval t = { .tv_sec = 2, .tv_usec = 3 };

	UK_TEST_EXPECT_SNUM_EQ(uk_time_val_to_nsec_sat(&t), 2000003000L);
	t.tv_usec = 1ULL << 61;
	UK_TEST_EXPECT_SNUM_EQ(uk_time_val_to_nsec_sat(&t), __SNSEC_MAX);
	t.tv_sec = __SNSEC_MAX;
	t.tv_usec = 0;
	UK_TEST_EXPECT_SNUM_EQ(uk_time_val_to_nsec_sat(&t), __SNSEC_MAX);
}

UK_TESTCASE(uktimeconv_limits, deadline_addition_caps_at_signed_limit)
{
	UK_TEST_EXPECT_SNUM_EQ(ukarch_time_nsec_add_sat(3, 5), 8);
	UK_TEST_EXPECT_SNUM_EQ(ukarch_time_nsec_add_sat(__SNSEC_MAX - 3, 8),
			       __SNSEC_MAX);
	UK_TEST_EXPECT_SNUM_EQ(ukarch_time_nsec_add_sat(__NSEC_MAX, 8),
			       __SNSEC_MAX);
}

UK_TESTCASE(uktimeconv_limits, timespec_difference_caps_after_subtraction)
{
	const struct timespec a = { .tv_sec = __SNSEC_MAX, .tv_nsec = 21 };
	const struct timespec near = { .tv_sec = __SNSEC_MAX, .tv_nsec = 50 };
	const struct timespec zero = { 0 };

	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_nsecdiff_sat(&a, &near), 29);
	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_nsecdiff_sat(&zero, &a),
			       __SNSEC_MAX);
	UK_TEST_EXPECT_SNUM_EQ(uk_time_spec_nsecdiff_sat(&a, &zero),
			       -__SNSEC_MAX);
}

uk_testsuite_register(uktimeconv_limits, NULL);
