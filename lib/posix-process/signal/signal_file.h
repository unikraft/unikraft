/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_PROCESS_SIGNAL_H__
#error Do not include this header directly
#endif

#include <stdbool.h>
#include <uk/arch/types.h>
#include <uk/file.h>
#include <uk/posix-fd.h>

struct uk_signal_files_ctx;

/* Signal file structure combining file operations with signal handling */
struct uk_signal_file {
	/* Allocator used to create this signal file */
	struct uk_alloc *a;
	/* Signal file refcount */
	uk_file_refcnt frefcnt;
	/* Signal file state */
	struct uk_file_state fstate;
	/* Base file structure */
	struct uk_file f;
	/* Signal mask for this file */
	uk_sigset_t mask;
	/* List head for tracking in signal context */
	struct uk_list_head sigf_head;
	struct uk_signal_files_ctx *ctx;
	__u64 sequence;
};

/* Context for managing multiple signal files */
struct uk_signal_files_ctx {
	/* Combined signal mask of all tracked files */
	uk_sigset_t allmask;
	/* List head for tracking signal files */
	struct uk_list_head sigfiles;
	__u64 sequence;
};

/*
 * Initialize signal files context
 *
 * param ctx
 *   Context structure to initialize
 */
static inline
void uk_signal_files_ctx_init(struct uk_signal_files_ctx *ctx)
{
	UK_INIT_LIST_HEAD(&ctx->sigfiles);
	uk_sigemptyset(&ctx->allmask);
	ctx->sequence = 0;
}

void uk_signal_files_ctx_add(struct uk_signal_files_ctx *ctx,
			     struct uk_signal_file *sigf);
void uk_signal_files_ctx_detach(struct uk_signal_files_ctx *ctx);
void uk_signal_files_ctx_notify(struct uk_signal_files_ctx *ctx, int signum);

static inline bool
uk_signal_files_ctx_is_set(struct uk_signal_files_ctx *ctx, int signum)
{
	uk_sigset_t mask = __atomic_load_n(&ctx->allmask, __ATOMIC_ACQUIRE);

	return uk_sigismember(&mask, signum);
}

/*
 * Create a signal file with a given mask
 *
 * param a
 *   Allocator to use for signal file creation
 * param mask
 *   Signal mask to be monitored by the signal file
 *
 * @return
 *   Pointer to the created signal file or ERR2PTR on creation failure
 */
const struct uk_file *signal_file_create(struct uk_alloc *a,
					 const uk_sigset_t *mask);
