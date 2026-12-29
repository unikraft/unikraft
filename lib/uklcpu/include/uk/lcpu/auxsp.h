/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_LCPU_AUXSP_H__
#define __UK_LCPU_AUXSP_H__

#include <uk/arch/types.h>
#include <uk/plat/pal/auxsp.h>
#include <uk/pal/auxsp.h>

#define UK_LCPU_AUXSP_SYM						\
	UK_PAL_AUXSP_SYM

#if !__ASSEMBLY__
#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initializes an auxiliary stack and activates it on the current CPU. The
 * caller keeps the stack allocated while it is in use.
 *
 * @param auxsp stack pointer of the new auxiliary stack
 * @param uktlsp Unikraft TLS pointer that belongs to this stack. The current
 *   TLS pointer does not change
 */
void uk_lcpu_init_auxsp(__uptr auxsp, __uptr uktlsp);

static inline void uk_lcpu_set_auxsp(__uptr auxsp)
{
	uk_pal_set_auxsp(auxsp);
}

#ifdef __cplusplus
}
#endif
#endif /* !__ASSEMBLY__ */
#endif /* __UK_LCPU_AUXSP_H__ */
