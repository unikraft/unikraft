/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_HRTIMER_H__
#define __UK_HRTIMER_H__

#ifdef __cplusplus
extern "C" {
#endif
#include <uk/spinlock.h>
#include <uk/list.h>
#include <uk/plat/time.h>
#include <uk/arch/limits.h>

typedef void (*hrtimer_func_t)(void *priv);

enum uk_hrtimer_state {
	UK_HRTIMER_DEQUEUED,
	UK_HRTIMER_QUEUED,
	UK_HRTIMER_IN_CALLBACK
};

struct uk_hrtimer {
	struct uk_list_head node;
	enum uk_hrtimer_state state;
	__nsec expires;
	hrtimer_func_t callback;
	void *priv;
};

/* Initialize the global high resolution timer head */
void uk_hrtimer_queue_init(void);

/* Initialize a high resolution timer with callback function.
 * priv is free to use.
 */
void uk_hrtimer_init(struct uk_hrtimer *hrtimer, hrtimer_func_t cb, void *priv);

/*
 * Starts the high resolution timer to the global head.
 * Returns
 *	0 if the hrtimer is successfully started.
 *	-EINVAL if the hrtimer has been already queued, it has already expired,
 *		or its expiry is not set (__NSEC_MAX)
 *	-EBUSY if the hrtimer callback is already being serviced
 */
int uk_hrtimer_start(struct uk_hrtimer *hrtimer, __nsec expires);

/*
 * Stops the high resolution timer and removes it from the global list.
 * Returns
 *	0 if the hrtimer is successfully stopped.
 *	-EINVAL if the hrtimer has been already dequeued.
 *	-EBUSY if the hrtimer is being serviced.
 */
int uk_hrtimer_stop(struct uk_hrtimer *hrtimer);

/*
 * Reprograms the high resolution timer that has been already started.
 * Returns
 *	0 if the hrtimer is successfully reprogrammed.
 *	-EINVAL if the hrtimer is not queued, it has already expired,
 *		or its expiry is not set (__NSEC_MAX)
 */
int uk_hrtimer_reprogram(struct uk_hrtimer *hrtimer, __nsec expires);

/*
 * Run timer callback functions for the expired high resolution timers.
 */
void uk_hrtimer_run_functions(void);

/*
 * True if there is at least one pending queued timer
 */
__bool uk_hrtimer_is_pending(void);

/*
 * Returns the expiration time of the earliest queued high resolution timer,
 * or __NSEC_MAX if no timer is queued.
 */
__nsec uk_hrtimer_next_expiry(void);

#ifdef __cplusplus
}
#endif
#endif
