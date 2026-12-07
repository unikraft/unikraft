/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostfs — VFS operations for host filesystem pass-through.
 *
 * Mounts are backed by Hyperlight host functions (fs_stat, fs_read_bytes,
 * fs_write_bytes, fs_mkdir, fs_unlink, fs_truncate, fs_list).  Each VFS
 * operation makes a synchronous host call via hl_hcall_*.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/essentials.h>
#include <uk/thread.h>
#include <vfscore/vnode.h>
#include <vfscore/mount.h>

#include <hyperlight/hcall.h>

#include "hostfs.h"

extern struct vnops hostfs_vnops;

struct hostfs_io hostfs_io;

struct hostfs_buffer {
	struct uk_list_head link;
	struct uk_thread *owner;
	__u8 data[];
};

static UK_LIST_HEAD(hostfs_buffers);

__u8 *hostfs_io_acquire(void)
{
	struct hostfs_buffer *buf = malloc(sizeof(*buf) + hostfs_io.result_max);

	if (!buf)
		return NULL;
	buf->owner = uk_thread_current();
	uk_list_add_tail(&buf->link, &hostfs_buffers);
	return buf->data;
}

void hostfs_io_release(__u8 **data)
{
	struct hostfs_buffer *buf;

	if (!*data)
		return;
	buf = __containerof(*data, struct hostfs_buffer, data);
	uk_list_del(&buf->link);
	free(buf);
	*data = NULL;
}

static void hostfs_thread_term(struct uk_thread *thread)
{
	struct hostfs_buffer *buf, *next;

	uk_list_for_each_entry_safe(buf, next, &hostfs_buffers, link) {
		if (buf->owner == thread) {
			uk_list_del(&buf->link);
			free(buf);
		}
	}
}

UK_THREAD_INIT_PRIO_FLAGS(0, hostfs_thread_term, 0, 0);

int hostfs_io_init(void)
{
	__u64 max = hl_hcall_max_payload();
	__u64 chunk, preferred;

	if (hostfs_io.result_max)
		return 0;
	if (unlikely(max <= HOSTFS_STATUS_LEN))
		return EIO;

	/* As much as a call carries, unless the host prefers less. */
	chunk = max - HOSTFS_STATUS_LEN;
	if (hl_hcall_ulong("GetHostFsChunkSize", NULL, 0, &preferred) == 0 &&
	    preferred > 0 && preferred < chunk)
		chunk = preferred;

	hostfs_io.result_max = max;
	hostfs_io.chunk = chunk;
	return 0;
}

/* Whether a mount's options (comma-separated, or none) hold "immediate". */
int hostfs_opt_immediate(const char *opts)
{
	const __sz len = sizeof(HOSTFS_OPT_IMMEDIATE) - 1;

	while (opts && *opts) {
		const char *end = strchr(opts, ',');
		__sz n = end ? (__sz)(end - opts) : strlen(opts);

		if (n == len && !strncmp(opts, HOSTFS_OPT_IMMEDIATE, len))
			return 1;
		opts = end ? end + 1 : NULL;
	}
	return 0;
}

static int hostfs_mount(struct mount *mp, const char *dev,
			int flags __unused, const void *data)
{
	struct hostfs_node *root;
	int mount_idx = 0;
	int err;

	if (dev && dev[0] != '\0') {
		char *endp;
		long val = strtol(dev, &endp, 10);
		if (endp != dev && *endp == '\0')
			mount_idx = (int)val;
	}

	err = hostfs_io_init();
	if (err)
		return err;

	root = malloc(sizeof(*root));
	if (!root)
		return ENOMEM;

	memset(root, 0, sizeof(*root));
	root->hf_path[0] = '\0'; /* root is "" (relative to host mount) */
	root->hf_type = VDIR;
	root->hf_mount_idx = mount_idx;
	root->hf_mnt = hostfs_mnt_add(mp, mount_idx, hostfs_opt_immediate(data));

	mp->m_root->d_vnode->v_data = root;
	mp->m_root->d_vnode->v_type = VDIR;
	mp->m_root->d_vnode->v_mode = S_IFDIR | 0755;

	return 0;
}

static int hostfs_unmount(struct mount *mp, int flags)
{
	/* Every dentry under the root, an open file's or a cwd's, holds a
	 * reference on it, and vfscore would free the mount from under
	 * them: refuse, unless forced.
	 */
	if (mp->m_root->d_refcnt > 1 && !(flags & MNT_FORCE))
		return EBUSY;

	hostfs_mnt_del(mp);
	/* Releases the root, whose inactive frees its hostfs_node. */
	vfscore_release_mp_dentries(mp);
	return 0;
}

#define hostfs_sync    ((vfsop_sync_t)vfscore_nullop)
#define hostfs_vget    ((vfsop_vget_t)vfscore_nullop)
#define hostfs_statfs  ((vfsop_statfs_t)vfscore_nullop)

struct vfsops hostfs_vfsops = {
	hostfs_mount,
	hostfs_unmount,
	hostfs_sync,
	hostfs_vget,
	hostfs_statfs,
	&hostfs_vnops,
};

static struct vfscore_fs_type fs_hostfs = {
	.vs_name = "hostfs",
	.vs_init = NULL,
	.vs_op = &hostfs_vfsops,
};

UK_FS_REGISTER(fs_hostfs);
