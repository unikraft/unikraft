/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/asm.h>

/* Where a signal handler installed without SA_RESTORER returns to: makes
 * rt_sigreturn() with the stack pointer the handler's return left on its
 * frame, as the C libraries' own restorers do.
 */
ENTRY(pprocess_signal_restorer)
	movq	$15, %rax	/* __NR_rt_sigreturn */
	syscall
	ud2
END(pprocess_signal_restorer)
