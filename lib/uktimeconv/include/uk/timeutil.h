/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2023, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_TIMEUTIL_H__
#define __UK_TIMEUTIL_H__

#include <stdbool.h>
#include <sys/time.h>
#include <time.h>

#include <uk/arch/time.h>


#define uk_time_spec_to_nsec(t) \
	(ukarch_time_sec_to_nsec((t)->tv_sec) + (t)->tv_nsec)

#define uk_time_val_to_nsec(tv) ( \
	ukarch_time_sec_to_nsec((tv)->tv_sec) + \
	ukarch_time_usec_to_nsec((tv)->tv_usec) \
)

#define uk_time_spec_from_nsec(ns) ((struct timespec){ \
	.tv_sec = ukarch_time_nsec_to_sec((ns)), \
	.tv_nsec = ukarch_time_subsec((ns)) \
})

#define uk_time_spec_from_msec(ms) \
	uk_time_spec_from_nsec(ukarch_time_msec_to_nsec((ms)))

#define uk_time_spec_from_val(tv) ((struct timespec){ \
	.tv_sec = (tv)->tv_sec, \
	.tv_nsec = ukarch_time_usec_to_nsec((tv)->tv_usec) \
})

#define uk_time_val_from_spec(ts) ((struct timeval){ \
	.tv_sec = (ts)->tv_sec, \
	.tv_usec = ukarch_time_nsec_to_usec((ts)->tv_nsec) \
})

/* Convert nonnegative fields to a nanosecond value usable by the scheduler. */
static inline __nsec uk_time_spec_to_nsec_sat(const struct timespec *t)
{
	__nsec sec = t->tv_sec;

	if (sec > (__nsec)__SNSEC_MAX / UKARCH_NSEC_PER_SEC)
		return __SNSEC_MAX;
	return ukarch_time_nsec_add_sat(ukarch_time_sec_to_nsec(sec),
				       t->tv_nsec);
}

static inline __nsec uk_time_spec_deadline_sat(const struct timespec *t,
					       __nsec now)
{
	return ukarch_time_nsec_add_sat(now, uk_time_spec_to_nsec_sat(t));
}

static inline __nsec uk_time_val_to_nsec_sat(const struct timeval *t)
{
	__nsec usec = t->tv_usec;
	const struct timespec whole = { .tv_sec = t->tv_sec };

	if (usec > (__nsec)__SNSEC_MAX / 1000)
		return __SNSEC_MAX;
	return ukarch_time_nsec_add_sat(uk_time_spec_to_nsec_sat(&whole),
				       ukarch_time_usec_to_nsec(usec));
}

/**
 * Return non-zero if `t` is canonical (nanoseconds in [0, 999999999] range).
 */
static inline
int uk_time_spec_canonical(const struct timespec *t)
{
	return t->tv_nsec >= 0 && t->tv_nsec < 1000000000;
}

/**
 * Return non-zero if canonical `t` represents zero or positive time.
 */
static inline
int uk_time_spec_positive(const struct timespec *t)
{
	return t->tv_sec >= 0;
}

static inline
__snsec uk_time_spec_nsecdiff(const struct timespec *t1,
			      const struct timespec *t2)
{
	return (t2->tv_sec - t1->tv_sec) * UKARCH_NSEC_PER_SEC +
	       t2->tv_nsec - t1->tv_nsec;
}

/* Difference between canonical, nonnegative times, with symmetric limits. */
static inline
__snsec uk_time_spec_nsecdiff_sat(const struct timespec *from,
				  const struct timespec *to)
{
	bool before = to->tv_sec < from->tv_sec ||
		      (to->tv_sec == from->tv_sec &&
		       to->tv_nsec < from->tv_nsec);
	const struct timespec *start = before ? to : from;
	const struct timespec *end = before ? from : to;
	struct timespec delta = {
		.tv_sec = end->tv_sec - start->tv_sec,
		.tv_nsec = end->tv_nsec - start->tv_nsec,
	};
	__snsec duration;

	if (delta.tv_nsec < 0) {
		delta.tv_sec--;
		delta.tv_nsec += UKARCH_NSEC_PER_SEC;
	}
	duration = uk_time_spec_to_nsec_sat(&delta);
	return before ? -duration : duration;
}

static inline
struct timespec uk_time_spec_sum(const struct timespec *t1,
				 const struct timespec *t2)
{
	struct timespec ret;

	ret.tv_sec = t1->tv_sec + t2->tv_sec;
	ret.tv_nsec = t1->tv_nsec + t2->tv_nsec;
	if (ret.tv_nsec > (long)UKARCH_NSEC_PER_SEC) {
		ret.tv_sec += 1;
		ret.tv_nsec -= UKARCH_NSEC_PER_SEC;
	}
	return ret;
}

#endif /*__UK_TIMEUTIL_H__ */
