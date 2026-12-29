/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __POSIX_PROCESS_TESTS_VAS_PROCESS_H__
#define __POSIX_PROCESS_TESTS_VAS_PROCESS_H__

#include <sys/types.h>

#include <uk/arch/ctx.h>
#include <uk/essentials.h>
#include <uk/thread.h>
#include <uk/vmem.h>

/**
 * Start a child process that runs a function in the given address space
 *
 * @param vas address space of the process, which takes its own reference
 * @param fn  function to run on a kernel stack
 * @return PID or negative value on error
 */
pid_t vas_process_start(struct uk_vas *vas, uk_thread_fn0_t fn);

/**
 * Describe a caller of a system call
 *
 * @param env  receives the context
 * @param pc   address the system call returns to
 * @param sp   aligned stack pointer
 * @param tlsp TLS pointer
 */
void vas_process_env_init(struct ukarch_execenv *env, void (*pc)(void),
			  __uptr sp, __uptr tlsp);

/**
 * Leave the private stack and TLS of a test process
 *
 * An exit leaves the address space, a real system call would have switched to
 * the auxiliary stack before.
 *
 * @param fn function to continue with on the auxiliary stack
 */
void __noreturn vas_process_enter_kernel(ukarch_ctx_entry1 fn);

/**
 * Get the stack size that getrlimit() reports to the current process
 *
 * @return size in bytes, or 0 if the soft and the hard limit differ
 */
__sz vas_process_stack_limit(void);

#endif /* __POSIX_PROCESS_TESTS_VAS_PROCESS_H__ */
