/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

#ifndef __HOSTFS_H__
#define __HOSTFS_H__

#include <uk/arch/types.h>
#include <uk/list.h>
#include <vfscore/mount.h>
#include <vfscore/vnode.h>

/*
 * Transfer sizing, set up by the first mount (hostfs_io_init):
 *
 *   chunk       data bytes per fs_read_bytes / fs_write_bytes -- the
 *               host's preference (GetHostFsChunkSize), never more than
 *               one host call carries (hl_hcall_max_payload);
 *   result_max  what any result can be.
 *
 * Every result carries an i32 status ahead of its payload. Operations own
 * their heap buffers so another thread cannot overwrite them during a wait;
 * a released buffer is kept for the next operation (hostfs_vfsops.c).
 */
#define HOSTFS_STATUS_LEN 4

struct hostfs_io {
	size_t chunk;
	size_t result_max;
};

extern struct hostfs_io hostfs_io;

/* Size the transfers; 0 or an errno. */
int hostfs_io_init(void);

__u8 *hostfs_io_acquire(void);
void hostfs_io_release(__u8 **buf);

/* Cleanup also runs on early error returns. The thread termination hook
 * handles killed callers, which never unwind their C stack.
 */
#define HOSTFS_IO_BUFFER(name) \
	__u8 *name __attribute__((cleanup(hostfs_io_release))) = hostfs_io_acquire(); \
	if (!name) return ENOMEM

/*
 * The hostfs mounts, in mount order, as hostfs_vfsops registers them.
 * hostfs_resume() walks them after a snapshot restore to make the table
 * match what the host now serves.
 */
struct hostfs_mnt {
	struct uk_list_head list;
	struct mount *mp;
	int idx;		/* the host's index for this mount */
	int stale_rc;		/* why hostfs_resume() could not drop it */
	int dead;		/* kept past a restore that dropped it */
	int immediate;		/* the host answers its calls at once */
};

/* The mount option by which the host says so (fstab opts, mount() data). */
#define HOSTFS_OPT_IMMEDIATE "immediate"

int hostfs_opt_immediate(const char *opts);

struct hostfs_mnt *hostfs_mnt_add(struct mount *mp, int idx, int immediate);
void hostfs_mnt_del(struct mount *mp);

/*
 * hostfs stores minimal per-node metadata.  Actual data lives on the
 * host; every operation goes through an hl_hcall_* round-trip.
 *
 * The v_data field of every hostfs vnode points to a struct hostfs_node
 * whose hf_path is the host-relative path (relative to the mount root).
 */
struct hostfs_node {
	char	hf_path[1024];	/* host-relative path */
	int	hf_type;	/* VREG or VDIR */
	int	hf_mount_idx;	/* mount index for host calls */
	struct hostfs_mnt *hf_mnt;	/* the mount, for hostfs_stale() */
};

/*
 * A mount a restore could not drop, because a file held it, has no host
 * behind its index any more: the host serves its new mounts there.  Its
 * nodes fail with ESTALE instead of reaching another mount's directory.
 */
static inline int hostfs_stale(const struct hostfs_node *np)
{
	return np->hf_mnt && np->hf_mnt->dead;
}

/* Whether calls for np must not park: see hostfs_call_int(). A mount that
 * could not be registered is taken as any the host did not vouch for.
 */
static inline int hostfs_immediate(const struct hostfs_node *np)
{
	return np->hf_mnt && np->hf_mnt->immediate;
}

/* Make the hostfs mounts match the host's after a snapshot restore. */
void hostfs_resume(void);

#endif /* __HOSTFS_H__ */
