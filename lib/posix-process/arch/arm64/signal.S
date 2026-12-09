/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/asm.h>

/* Where a signal handler installed without SA_RESTORER returns to (the
 * C libraries on arm64 leave it to the vDSO's): makes rt_sigreturn() with
 * the stack pointer on the handler's frame, as Linux's vDSO does.
 */
ENTRY(pprocess_signal_restorer)
	mov	x8, #139	/* __NR_rt_sigreturn */
	svc	#0
	brk	#0
END(pprocess_signal_restorer)
