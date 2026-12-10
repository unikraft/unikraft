/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2024, Unikraft GmbH and The Unikraft Authors. */

#ifndef __HOSTFS_H__
#define __HOSTFS_H__

#include <uk/arch/types.h>
#include <uk/list.h>
#include <vfscore/mount.h>
#include <vfscore/vnode.h>
#include <vfscore/uio.h>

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
	int map;		/* the host maps this mount's files */
};

/* The mount options by which the host says so (fstab opts, mount() data). */
#define HOSTFS_OPT_IMMEDIATE "immediate"
#define HOSTFS_OPT_MAP "map"

/* Whether a mount's options (comma-separated, or none) hold @opt. */
int hostfs_opt(const char *opts, const char *opt);

struct hostfs_mnt *hostfs_mnt_add(struct mount *mp, int idx, const char *opts);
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

	/* The file's mapping, if the host mapped it (hostfs_map.c). */
	int	hf_map_slot;	/* the host's name for it, or -1 */
	int	hf_map_denied;	/* the host would not map this file */
	unsigned int hf_reads;	/* reads the host served, toward mapping */
	unsigned int hf_map_wait;	/* reads to let pass before asking again */
	unsigned int hf_map_idle;	/* refreshes in a row that changed nothing */
	__vaddr_t hf_map_base;	/* where the file's offset 0 is */
	__paddr_t hf_map_phys;	/* and the guest-physical address behind it */
	__sz	hf_map_reserve;	/* bytes of addresses set aside for it */
	__u8	*hf_map_chunks;	/* which chunks have page table entries */
	struct uk_list_head hf_map_link;	/* among the mapped nodes */
};

/* Reads of a file the host serves before it is asked to map the file: one
 * that is opened, read whole and closed (a script, a module) costs fewer
 * host calls unmapped.
 */
#define HOSTFS_MAP_AFTER 4

/* The largest read served from a mapping.  The first touch of a mapped
 * page is a fault the hypervisor resolves, once per page for as long as the
 * file stays mapped; it costs a few microseconds where the hypervisor is
 * itself nested, a third of a host call.  A large read of pages not touched
 * before is therefore faster as one host call (16 KiB: 4 faults, measured
 * at 29 us against a call's 22), and a program that reads a file front to
 * back in large pieces touches every page once.  A program that reads in
 * pages (a database, a buffered stream, the fault handler of a file mmap())
 * comes back to the same ones, and those reads are the copies this is for:
 * two pages is the most a read can touch and never lose by it.
 */
#define HOSTFS_MAP_READ_MAX 8192

/* Reads to let pass after the host had no room to map a file (every slot
 * taken, no descriptor to spare) before it is asked again.
 */
#define HOSTFS_MAP_RETRY 256

/* Set addresses aside for the files of a mount the host maps; whether the
 * mount's files can be mapped at all.
 */
int hostfs_map_mount(void);
/* A node starts without a mapping. */
void hostfs_map_node_init(struct hostfs_node *np);
/* Count a read the host is about to serve, and map the file if it is time. */
void hostfs_map_consider(struct hostfs_node *np);
/* Serve what of uio the mapping can; the rest is the host's. */
void hostfs_map_read(struct hostfs_node *np, struct uio *uio);
/* Have the host bring the size it recorded up to date, and check the path
 * still names the mapped file.  0 or an errno; the mapping is dropped when
 * it no longer fits.  @upto: the offset a read just reached through the
 * host, past what the mapping held, or 0.  A mapping that still does not
 * hold it after a few tries is given up for a while: the host is keeping
 * its size down (a truncate it cannot see the end of), and each read would
 * cost this call on top of its own.
 */
int hostfs_map_refresh(struct hostfs_node *np, __u64 upto);

/* Refreshes in a row that may leave a mapping short of what was read. */
#define HOSTFS_MAP_IDLE_MAX 3
/* Give the mapping up: on the node's last close. */
void hostfs_map_drop(struct hostfs_node *np);
/* Drop every mapping without telling the host, which starts afresh too:
 * before a snapshot is taken, and after one was restored.
 */
void hostfs_map_reset(void);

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
