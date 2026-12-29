/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, The Unikraft Authors. All rights reserved. */

#ifndef __UK_PROCESS_SIGOWNER_H__
#define __UK_PROCESS_SIGOWNER_H__

#include <sys/types.h>

/* The recipient of the signals of an open file */
struct uk_sigowner {
	/* PID, TID or process group ID; zero if there is no recipient */
	pid_t id;
	/* F_OWNER_PID, F_OWNER_TID or F_OWNER_PGRP */
	int type;
};

/**
 * Keep the ID of the owner from being used for a new thread or process.
 *
 * @return
 *   0 on success, -EINVAL if the type is unknown, -ESRCH if there is no such
 *   process, thread or group
 */
int uk_sigowner_acquire(struct uk_sigowner owner);

/**
 * Release the ID of an owner that was acquired with uk_sigowner_acquire().
 */
void uk_sigowner_release(struct uk_sigowner owner);

/**
 * Return the ID of an acquired owner, or zero if the owner has ended.
 */
pid_t uk_sigowner_getid(struct uk_sigowner owner);

/**
 * Send a signal of the kernel to an acquired owner. This has no effect if
 * the owner has ended.
 */
void uk_sigowner_signal(struct uk_sigowner owner, int signum);

#endif /* __UK_PROCESS_SIGOWNER_H__ */
