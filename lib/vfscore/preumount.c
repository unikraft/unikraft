/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Release filesystem references that outlive the applications before the
 * filesystems are automatically unmounted on shutdown.
 *
 * In a unikernel nobody tears down an exited application's address space or
 * working directory. Both keep files, and thereby vnodes and any backing
 * filesystem handles (e.g., 9P fids), alive:
 *
 *  - File-backed VMAs keep their file open for the lifetime of the mapping.
 *    This includes the segments that an ELF loader maps for every executed
 *    program.
 *  - The working directory set with chdir()/fchdir() is kept open.
 *
 * If the filesystems are unmounted while these references still exist, the
 * backend finds open handles (9pfs: assertion on fid_active_list in
 * uk_9pdev_disconnect()).
 *
 * At this point of the shutdown sequence all processes have already been
 * terminated (late-initcall terminators run before rootfs terminators), so
 * we drop these references right before the automatic unmount runs.
 */

#include <string.h>

#include <uk/config.h>
#include <uk/init.h>
#include <uk/print.h>
#include <vfscore/file.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#include <vfscore/vma.h>
#endif /* CONFIG_LIBUKVMEM */

#include "vfs.h"

extern struct task *main_task;

#if CONFIG_LIBUKVMEM
static void vfscore_release_file_vmas(void)
{
	struct uk_vas *vas = uk_vas_get_active();
	const struct uk_vma *vma;
	unsigned int n = 0;
	int rc;

	if (!vas)
		return;

restart:
	for (vma = uk_vma_first(vas); vma; vma = uk_vma_next(vma)) {
		if (vma->ops != &uk_vma_file_ops)
			continue;

		/* Unmapping modifies the VMA list: restart the walk */
		rc = uk_vma_unmap(vas, vma->start, vma->end - vma->start, 0);
		if (unlikely(rc)) {
			uk_pr_warn("Failed to unmap file VMA 0x%lx-0x%lx: %d\n",
				   (unsigned long)vma->start,
				   (unsigned long)vma->end, rc);
			continue;
		}
		n++;
		goto restart;
	}

	if (n)
		uk_pr_debug("Released %u file mapping(s) before unmount\n", n);
}
#endif /* CONFIG_LIBUKVMEM */

static void vfscore_release_cwd(void)
{
	struct vfscore_file *fp;

	if (!main_task || !main_task->t_cwdfp)
		return;

	fp = main_task->t_cwdfp;
	main_task->t_cwdfp = NULL;
	main_task->t_cwd[0] = '/';
	main_task->t_cwd[1] = '\0';
	fdrop(fp);
}

static void vfscore_preumount(struct uk_term_ctx *tctx __unused)
{
#if CONFIG_LIBUKVMEM
	vfscore_release_file_vmas();
#endif /* CONFIG_LIBUKVMEM */
	vfscore_release_cwd();
}

/* Run right before vfscore_autoumount() (rootfs prio 4) */
uk_rootfs_initcall_prio(0x0, vfscore_preumount, 5);
