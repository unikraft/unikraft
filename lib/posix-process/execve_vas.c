/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <errno.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/arch/ctx.h>
#include <uk/binfmt.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/nofault.h>
#include <uk/plat/config.h>
#include <uk/print.h>
#include <uk/process.h>
#include <uk/thread.h>
#include <uk/vmem/process.h>

#include "process.h"

/* Linux also limits the arguments to a part of the stack */
#define EXEC_ARGS_LEN	(STACK_SIZE / 2)

/* Strings are copied in pieces of this size to find their end */
#define EXEC_COPY_LEN	64UL

static int exec_copy_list(char **pos, char *end, char *const *list,
			  const char ***out)
{
	const char **copy = (const char **)*pos;
	int n = 0;

	/* Linux treats NULL like an empty list */
	do {
		if (unlikely((char *)&copy[n + 1] > end))
			return -E2BIG;
		copy[n] = NULL;
		if (list && unlikely(!uk_nofault_try_read(copy[n], &list[n])))
			return -EFAULT;
	} while (copy[n++]);

	*pos = (char *)&copy[n];
	*out = copy;
	return n - 1;
}

static int exec_copy_string(char **pos, char *end, const char **str)
{
	const char *src = *str;
	char *dst = *pos;
	__sz len, copied;
	char *nul;

	while (dst < end) {
		/* The page after the end of the string may not be accessible */
		len = UK_PAGING_PAGE_SIZE - (__uptr)src % UK_PAGING_PAGE_SIZE;
		len = MIN(len, MIN(EXEC_COPY_LEN, (__sz)(end - dst)));
		copied = uk_nofault_memcpy(dst, src, len, 0);
		nul = memchr(dst, '\0', copied);
		if (nul) {
			*str = *pos;
			*pos = nul + 1;
			return 0;
		}
		if (unlikely(copied != len))
			return -EFAULT;
		src += len;
		dst += len;
	}
	return -E2BIG;
}

/* The arguments are in the memory of the caller, which the loader and the new
 * program do not see. The pointers come from the program and may be invalid.
 */
static int exec_copy_args(struct uk_binfmt_loader_args *args, char *mem,
			  const char *pathname, char *const *argv,
			  char *const *envp)
{
	char *end = mem + EXEC_ARGS_LEN;
	int i, rc;

	args->argc = exec_copy_list(&mem, end, argv, &args->argv);
	if (unlikely(args->argc < 0))
		return args->argc;
	args->envc = exec_copy_list(&mem, end, envp, &args->envp);
	if (unlikely(args->envc < 0))
		return args->envc;

	args->pathname = pathname;
	rc = exec_copy_string(&mem, end, &args->pathname);
	for (i = 0; !rc && i < args->argc; i++)
		rc = exec_copy_string(&mem, end, &args->argv[i]);
	for (i = 0; !rc && i < args->envc; i++)
		rc = exec_copy_string(&mem, end, &args->envp[i]);

	args->progname = args->argc ? (char *)args->argv[0] : "<null>";
	return rc;
}

/* Create the address space with everything but the program */
static int exec_vas_create(struct uk_alloc *a, struct uk_vas **out, void **brk)
{
	struct uk_vas *vas;
	__vaddr_t vaddr;
	int rc;

	rc = uk_vas_create_process(a, &vas);
	if (unlikely(rc))
		return rc;

	vaddr = vas->range_end - STACK_SIZE;
	rc = uk_vma_map(vas, &vaddr, STACK_SIZE, UK_PAGING_PAGE_ATTR_PROT_RW,
			0, "stack", &uk_vma_cow_anon_ops, NULL);
	if (unlikely(rc))
		goto err_put_vas;

	/* Keep other mappings away from the end of the stack */
	vaddr -= UK_PAGING_PAGE_SIZE;
	rc = uk_vma_map(vas, &vaddr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_NONE, 0, "stack guard",
			&uk_vma_cow_anon_ops, NULL);
	if (unlikely(rc))
		goto err_put_vas;

#if CONFIG_LIBPOSIX_PROCESS_BRK
	rc = pprocess_brk_map_zone(vas, brk);
	if (unlikely(rc))
		goto err_put_vas;
#else /* !CONFIG_LIBPOSIX_PROCESS_BRK */
	*brk = NULL;
#endif /* !CONFIG_LIBPOSIX_PROCESS_BRK */

	*out = vas;
	return 0;

err_put_vas:
	uk_vas_put(vas);
	return rc;
}

/* For switches that cannot be given up anymore */
static void exec_vas_enter(struct uk_vas *vas)
{
	int rc;

	rc = uk_thread_set_vas(uk_thread_current(), vas);
	if (unlikely(rc))
		UK_CRASH("Failed to switch to address space %p (%d)\n",
			 vas, rc);
}

static void exec_unload(struct uk_binfmt_loader_args *args)
{
	int rc;

	/* An interpreter that handles the file itself is not remembered */
	if (!args->loader)
		return;
	rc = uk_binfmt_unload(args);
	if (unlikely(rc))
		uk_pr_err("%s: Unable to unload (%d)\n", args->pathname, rc);
}

/* The loader maps the program into the active address space. Meanwhile, the
 * process keeps the one of the caller.
 */
static int exec_load(struct uk_vas *vas, struct uk_binfmt_loader_args *args)
{
	struct uk_thread *self = uk_thread_current();
	struct uk_vas *caller = self->vas;
	int rc;

	rc = uk_thread_set_vas(self, vas);
	if (unlikely(rc))
		return rc;

	rc = uk_binfmt_load(args);
	if (unlikely(rc))
		uk_pr_err("%s: Unable to load (%d)\n", args->pathname, rc);

	exec_vas_enter(caller);
	return rc;
}

int pprocess_exec_vas(struct ukarch_execenv *execenv, const char *pathname,
		      char *const *argv, char *const *envp)
{
	struct posix_process_execve_event_data event_data;
	struct posix_thread *pthread = uk_pthread_current();
	struct uk_alloc *a = uk_vas_get_kernel()->a;
	struct uk_thread *self = uk_thread_current();
	struct uk_binfmt_loader_args args = {0};
	struct ukarch_execenv *execenv_new;
	struct posix_process *process;
	struct uk_vas *caller, *vas;
	void *brk;
	char *mem;
	int rc;

	UK_ASSERT(execenv);
	UK_ASSERT(pthread);
	process = pthread->process;

	mem = uk_malloc(a, EXEC_ARGS_LEN);
	if (unlikely(!mem))
		return -ENOMEM;
	rc = exec_copy_args(&args, mem, pathname, argv, envp);
	if (unlikely(rc))
		goto err_free_args;

	execenv_new = uk_malloc(a, sizeof(*execenv_new));
	if (unlikely(!execenv_new)) {
		rc = -ENOMEM;
		goto err_free_args;
	}

	rc = exec_vas_create(a, &vas, &brk);
	if (unlikely(rc))
		goto err_free_execenv;

	args.alloc = uk_alloc_get_default();
	args.stack_size = STACK_SIZE;
	args.ctx.sp = vas->range_end;
	rc = exec_load(vas, &args);
	if (unlikely(rc))
		goto err_put_vas;

	execve_arch_execenv_init(execenv_new, execenv, args.ctx.ip,
				 args.ctx.sp);
	/* The program sets up its TLS itself */
	uk_lcpu_sysctx_set(execenv_new->sysctx, TLSP, 0);

	event_data = (struct posix_process_execve_event_data) {
		.thread = self,
		.tid = pthread->tid,
		.pid = process->pid,
	};
	rc = pprocess_raise_execve_event(&event_data);
	if (unlikely(rc < 0)) {
		uk_pr_err("execve event error (%d)\n", rc);
		goto err_unload;
	}

	/* From here on, there is no caller to return to */
	pprocess_terminate_threads(process, self, POSIX_THREAD_EXITED);
#if CONFIG_LIBPOSIX_PROCESS_BRK
	pprocess_brk_replace_zone(process, brk);
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */
	exec_vas_enter(vas);
	pprocess_set_vas(process, vas);
	uk_vas_put(vas);
	uk_free(a, mem);

	/* The parent of a vfork() child gets its memory back */
	if (pthread->vfork)
		pprocess_exec_wake_parent(pthread);

	/* The stack that the thread was created with is freed with the thread.
	 * This function may still run on it.
	 */
	memcpy(execenv, execenv_new, sizeof(*execenv));
	uk_free(a, execenv_new);
#if CONFIG_HAVE_SMP
	pprocess_exec_end(process);
#endif
	ukarch_execenv_load((long)execenv);
	UK_BUG(); /* noreturn */

err_unload:
	caller = self->vas;
	exec_vas_enter(vas);
	exec_unload(&args);
	exec_vas_enter(caller);
err_put_vas:
	uk_vas_put(vas);
err_free_execenv:
	uk_free(a, execenv_new);
err_free_args:
	uk_free(a, mem);
	return rc;
}
