/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_FUTEX_H__
#define __UK_FUTEX_H__

#include <uk/thread.h>

/**
 * Interrupt a FUTEX_WAIT of @thread, like a signal does on Linux.
 * The interrupted futex() call returns -EINTR.
 *
 * @return 1 if @thread was waiting on a futex and was woken, 0 otherwise
 */
int uk_futex_interrupt(struct uk_thread *thread);

#endif /* __UK_FUTEX_H__ */
