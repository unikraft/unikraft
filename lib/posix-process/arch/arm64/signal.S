/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <uk/asm.h>
#include <uk/bits/syscall_nrs.h>
#include <uk/config.h>

ENTRY(pprocess_signal_restorer)
#if CONFIG_LIBSYSCALL_SHIM_HANDLER
	mov	x8, #SYS_rt_sigreturn
	svc	#0
#else /* !CONFIG_LIBSYSCALL_SHIM_HANDLER */
	mov	x0, sp
	bl	pprocess_signal_restore_native
#endif /* !CONFIG_LIBSYSCALL_SHIM_HANDLER */
	brk	#0
