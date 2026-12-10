/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors. */

/*
 * hostfs — reads served from host file pages mapped into the guest.
 *
 * A read on a hostfs mount is a host call: a VM exit, the host's read, and
 * a copy of the bytes into the guest.  On a mount the host marked "map",
 * a file that is read again and again is instead mapped: the host puts the
 * file's pages (its page cache, read-only) at guest-physical addresses of
 * a window it set aside, the kernel maps those addresses, and a read is a
 * memcpy.  No data is cached in guest memory, so there is nothing to keep
 * coherent but the file's size.
 *
 * The window (the host's hostfs_map.rs describes its side):
 *
 *   window_gpa                  the control area: one record per slot,
 *                               written by the host, read-only here
 *   window_gpa + off .. +reserve  a slot: the file from its offset 0, and
 *                               room past its end for it to grow into
 *
 * The window is mapped at virtual addresses set aside for it when a mount
 * that maps is made (hostfs_map_mount()), at the same offsets: not where
 * its guest-physical addresses are, which the heap's range may cover.
 *
 * What a read may touch is bounded by the size in the slot's record, which
 * the host keeps: it lowers it before it runs a truncate for this guest,
 * and brings it up to date after a write or a truncate.  A page the file
 * had and lost must never be touched: the host has no memory to back it,
 * and the VM ends.  Bytes at or past that size are not served from the
 * mapping at all but asked of the host, as before, so a file something
 * else appended to reads right, and the record is then refreshed.  The
 * host also sets a record to 0 when this guest replaces or removes the
 * file (a rename over it, an unlink): the next read then goes to the
 * host, and the refresh that follows finds whether the node's path still
 * names the mapped file.
 *
 * A mapping belongs to a vnode, under the vnode's lock like the rest of
 * its node.  The exception is hostfs_map_reset(), which runs at a
 * boundary (every thread parked or blocked, none inside a copy): before
 * the host takes a snapshot, and after it restored one.  A snapshot keeps
 * a copy of every page the guest has mapped, so mappings left in place
 * would freeze the files' contents into it, and into this guest.
 */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <uk/essentials.h>
#include <uk/list.h>
#include <uk/arch/limits.h>
#include <uk/paging.h>
#include <uk/print.h>
#include <uk/vmem.h>
#include <vfscore/uio.h>
#include <vfscore/vnode.h>

#include <hyperlight/hcall.h>

#include "hostfs.h"

/* Page table entries are made a chunk at a time, as reads reach it. */
#define HOSTFS_MAP_CHUNK_SHIFT	21
#define HOSTFS_MAP_CHUNK	(1UL << HOSTFS_MAP_CHUNK_SHIFT)

/* A slot's record in the control area: the file's size, then a word the
 * host keeps for itself.
 */
#define HOSTFS_MAP_RECORD	16

/* An fs_map reply: status, slot, then the window's address, the control
 * area's length, the slot's offset in the window and its length.
 */
#define HOSTFS_MAP_REPLY	40

/* The nodes that hold a mapping, for hostfs_map_reset(). */
static UK_LIST_HEAD(hostfs_maps);

/* The host put a mapping off (EAGAIN) during this entry: it has the window
 * of addresses to map files in, but the sandbox does not have it yet, and
 * can only be given it between two entries (the first time, once the guest
 * has booted, which for a program started at boot is at its first idle
 * moment).  Until the next entry there is no point in asking again.
 */
extern __u64 hyperlight_dispatch_entries;
static __u64 hostfs_map_put_off;
static int hostfs_map_is_put_off;

/* Virtual addresses for the window: more than any host's window is long
 * (addresses cost nothing), reserved once, so that nothing else is ever
 * mapped there, and kept across snapshots.
 */
#define HOSTFS_MAP_VA_LEN	(64UL << 30)
static __vaddr_t hostfs_map_va;
static int hostfs_map_va_failed;

/* The window's guest-physical address and the control area's length, once
 * a file was mapped (the control area is then mapped too, at
 * hostfs_map_va).
 */
static __paddr_t hostfs_map_window;
static __sz hostfs_map_ctl_len;

static __u64 le64(const __u8 *b)
{
	__u64 v = 0;

	for (int i = 7; i >= 0; i--)
		v = v << 8 | b[i];
	return v;
}

int hostfs_map_mount(void)
{
	__vaddr_t vaddr = UK_PAGING_VADDR_ANY;
	int rc;

	if (hostfs_map_va)
		return 1;
	if (hostfs_map_va_failed)
		return 0;
	/* A chunk more, to start on a chunk boundary: a chunk's entries
	 * then fill one page table, as its guest-physical pages do.
	 */
	rc = uk_vma_reserve_ex(uk_vas_get_active(), &vaddr,
			       HOSTFS_MAP_VA_LEN + HOSTFS_MAP_CHUNK, 0, 0,
			       "hostfs");
	if (unlikely(rc)) {
		uk_pr_warn("hostfs: no addresses to map files at: %d\n", rc);
		hostfs_map_va_failed = 1;
		return 0;
	}
	hostfs_map_va = ALIGN_UP(vaddr, HOSTFS_MAP_CHUNK);
	return 1;
}

static int hostfs_map_pages(__vaddr_t vaddr, __paddr_t paddr, __sz len)
{
	/* 4 KiB pages only: Hyperlight's page table walks take a large page
	 * for a page table (see ukplat_mem_init()).
	 */
	return uk_paging_page_map(uk_paging_pt_get_active(), vaddr, paddr,
				  len >> __PAGE_SHIFT,
				  UK_PAGING_PAGE_ATTR_PROT_READ,
				  UK_PAGING_PAGE_FLAG_FORCE_SIZE |
				  UK_PAGING_PAGE_FLAG_SIZE(UK_PAGING_PAGE_LEVEL));
}

static void hostfs_unmap_pages(__vaddr_t vaddr, __sz len)
{
	/* The frames are the host's, and the tables are kept: the window's
	 * addresses are mapped again and again.
	 */
	int rc = uk_paging_page_unmap(uk_paging_pt_get_active(), vaddr,
				      len >> __PAGE_SHIFT,
				      UK_PAGING_PAGE_FLAG_KEEP_FRAMES |
				      UK_PAGING_PAGE_FLAG_KEEP_PTES);

	if (unlikely(rc))
		uk_pr_err("hostfs: cannot unmap %lu bytes at %lx: %d\n",
			  (unsigned long)len, (unsigned long)vaddr, rc);
}

void hostfs_map_node_init(struct hostfs_node *np)
{
	np->hf_map_slot = -1;
	np->hf_map_denied = 0;
	np->hf_reads = 0;
	np->hf_map_wait = 0;
	np->hf_map_idle = 0;
	np->hf_map_base = 0;
	np->hf_map_phys = 0;
	np->hf_map_reserve = 0;
	np->hf_map_chunks = NULL;
	UK_INIT_LIST_HEAD(&np->hf_map_link);
}

/* Forget np's mapping here: its page table entries and its bookkeeping. */
static void hostfs_map_forget(struct hostfs_node *np)
{
	__sz chunks = np->hf_map_reserve >> HOSTFS_MAP_CHUNK_SHIFT;

	for (__sz i = 0; i < chunks; i++) {
		if (np->hf_map_chunks[i / 8] & (1 << (i % 8)))
			hostfs_unmap_pages(np->hf_map_base +
					   (i << HOSTFS_MAP_CHUNK_SHIFT),
					   HOSTFS_MAP_CHUNK);
	}
	free(np->hf_map_chunks);
	np->hf_map_chunks = NULL;
	np->hf_map_slot = -1;
	np->hf_map_reserve = 0;
	uk_list_del_init(&np->hf_map_link);
}

void hostfs_map_drop(struct hostfs_node *np)
{
	struct hl_param p;
	__s32 ret;
	int slot = np->hf_map_slot;

	if (slot < 0)
		return;
	/* The entries first: the host may hand the slot's addresses to
	 * another file as soon as it hears.
	 */
	hostfs_map_forget(np);
	p.type = HL_PV_HLINT;
	p.i32_val = slot;
	if (hl_hcall_int("fs_unmap", &p, 1, &ret) < 0 || ret < 0)
		uk_pr_warn("hostfs: the host did not release mapping %d\n",
			   slot);
}

void hostfs_map_reset(void)
{
	struct hostfs_node *np, *next;

	uk_list_for_each_entry_safe(np, next, &hostfs_maps, hf_map_link)
		hostfs_map_forget(np);
	if (hostfs_map_ctl_len) {
		hostfs_unmap_pages(hostfs_map_va, hostfs_map_ctl_len);
		hostfs_map_window = 0;
		hostfs_map_ctl_len = 0;
	}
	/* What the host put off, it put off for the guest this was. */
	hostfs_map_is_put_off = 0;
}

/* Ask the host to map np's file.  0, or an errno: EAGAIN for a host that
 * can once the sandbox has its window, ENOSYS for a mount it maps no file
 * of.
 */
static int hostfs_map_make(struct hostfs_node *np)
{
	struct hl_param p[2];
	__u8 reply[HOSTFS_MAP_REPLY];
	__sz len = 0;
	__u64 window, ctl_len, off, reserve;
	__u32 slot;
	__s32 status;
	__sz chunks;
	int rc;

	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);
	if (hl_hcall_vecbytes("fs_map", p, 2, reply, sizeof(reply), &len) < 0)
		return ENOSYS;
	if (len < 4)
		return EIO;
	status = (__s32)(reply[0] | reply[1] << 8 | reply[2] << 16 |
			 (__u32)reply[3] << 24);
	if (status < 0)
		return -status;
	if (len < HOSTFS_MAP_REPLY)
		return EIO;
	slot = reply[4] | reply[5] << 8 | reply[6] << 16 |
	       (__u32)reply[7] << 24;
	window = le64(&reply[8]);
	ctl_len = le64(&reply[16]);
	off = le64(&reply[24]);
	reserve = le64(&reply[32]);

	rc = EIO;
	/* Whole chunks, past the control area, whose record is in it, and
	 * within the addresses set aside.
	 */
	if (!hostfs_map_va || !window || !reserve || !ctl_len ||
	    (window | ctl_len | off | reserve) & (HOSTFS_MAP_CHUNK - 1) ||
	    off < ctl_len || off > HOSTFS_MAP_VA_LEN ||
	    reserve > HOSTFS_MAP_VA_LEN - off ||
	    window + off + reserve < window ||
	    slot > 0x7fffffff ||
	    ((__u64)slot + 1) * HOSTFS_MAP_RECORD > ctl_len)
		goto release;
	if (hostfs_map_ctl_len && (hostfs_map_window != window ||
				   hostfs_map_ctl_len != ctl_len))
		goto release;
	if (!hostfs_map_ctl_len) {
		rc = hostfs_map_pages(hostfs_map_va, window, ctl_len);
		if (rc) {
			rc = -rc;
			goto release;
		}
		hostfs_map_window = window;
		hostfs_map_ctl_len = ctl_len;
	}

	chunks = reserve >> HOSTFS_MAP_CHUNK_SHIFT;
	np->hf_map_chunks = calloc(1, (chunks + 7) / 8);
	if (!np->hf_map_chunks) {
		rc = ENOMEM;
		goto release;
	}
	np->hf_map_slot = (int)slot;
	np->hf_map_base = hostfs_map_va + off;
	np->hf_map_phys = window + off;
	np->hf_map_reserve = reserve;
	uk_list_add_tail(&np->hf_map_link, &hostfs_maps);
	return 0;

release:
	p[0].type = HL_PV_HLINT;
	p[0].i32_val = (__s32)slot;
	(void)hl_hcall_int("fs_unmap", p, 1, &status);
	return rc;
}

void hostfs_map_consider(struct hostfs_node *np)
{
	int err;

	if (np->hf_map_slot >= 0 || np->hf_map_denied || !np->hf_mnt ||
	    !np->hf_mnt->map || np->hf_type != VREG)
		return;
	if (np->hf_reads < HOSTFS_MAP_AFTER && ++np->hf_reads < HOSTFS_MAP_AFTER)
		return;
	if (np->hf_map_wait) {
		np->hf_map_wait--;
		return;
	}
	if (hostfs_map_is_put_off &&
	    hostfs_map_put_off == hyperlight_dispatch_entries)
		return;
	hostfs_map_is_put_off = 0;
	err = hostfs_map_make(np);
	switch (err) {
	case 0:
		break;
	case EAGAIN:
		hostfs_map_is_put_off = 1;
		hostfs_map_put_off = hyperlight_dispatch_entries;
		/* A program started at boot runs in the guest's first entry
		 * and may never leave it of itself: have this entry end, for
		 * the host to hand the window over.
		 */
		hl_hcall_host_turn_at_exit();
		break;
	case ENOSYS:
		/* Not on this mount, whatever its options said. */
		np->hf_mnt->map = 0;
		break;
	case ENOSPC:
	case ENOMEM:
	case EMFILE:
	case ENFILE:
		/* No room now: files are closed, and room comes back. */
		np->hf_map_wait = HOSTFS_MAP_RETRY;
		break;
	default:
		np->hf_map_denied = 1;
		break;
	}
}

/* The file's size, as the host last recorded it. */
static __u64 hostfs_map_size(const struct hostfs_node *np)
{
	return *(volatile const __u64 *)(hostfs_map_va +
			(__sz)np->hf_map_slot * HOSTFS_MAP_RECORD);
}

/* Have page table entries for [start, end) of np's slot. */
static int hostfs_map_cover(struct hostfs_node *np, __u64 start, __u64 end)
{
	for (__sz i = start >> HOSTFS_MAP_CHUNK_SHIFT;
	     i <= (end - 1) >> HOSTFS_MAP_CHUNK_SHIFT; i++) {
		int rc;

		if (np->hf_map_chunks[i / 8] & (1 << (i % 8)))
			continue;
		rc = hostfs_map_pages(np->hf_map_base +
				      (i << HOSTFS_MAP_CHUNK_SHIFT),
				      np->hf_map_phys +
				      (i << HOSTFS_MAP_CHUNK_SHIFT),
				      HOSTFS_MAP_CHUNK);
		if (unlikely(rc))
			return rc;
		np->hf_map_chunks[i / 8] |= 1 << (i % 8);
	}
	return 0;
}

void hostfs_map_read(struct hostfs_node *np, struct uio *uio)
{
	__u64 size, off;

	if (np->hf_map_slot < 0 || uio->uio_offset < 0)
		return;
	size = hostfs_map_size(np);
	/* A file that outgrew its slot is served up to the slot's end. */
	if (size > np->hf_map_reserve)
		size = np->hf_map_reserve;
	off = (__u64)uio->uio_offset;

	while (uio->uio_resid > 0 && uio->uio_iovcnt > 0 && off < size) {
		struct iovec *iov = uio->uio_iov;
		__u64 n = size - off;

		if (n > iov->iov_len)
			n = iov->iov_len;
		if (n > (__u64)uio->uio_resid)
			n = (__u64)uio->uio_resid;
		if (n) {
			if (unlikely(hostfs_map_cover(np, off, off + n)))
				return;
			memcpy(iov->iov_base,
			       (const void *)(np->hf_map_base + off), n);
			iov->iov_base = (char *)iov->iov_base + n;
			iov->iov_len -= n;
			uio->uio_resid -= n;
			uio->uio_offset += n;
			off += n;
		}
		if (iov->iov_len == 0) {
			uio->uio_iov++;
			uio->uio_iovcnt--;
		}
	}
}

int hostfs_map_refresh(struct hostfs_node *np, __u64 upto)
{
	struct hl_param p[3];
	__s32 ret = 0;

	if (np->hf_map_slot < 0)
		return 0;
	p[0].type = HL_PV_HLINT;
	p[0].i32_val = np->hf_mount_idx;
	p[1].type = HL_PV_HLSTRING;
	p[1].str.ptr = np->hf_path;
	p[1].str.len = strlen(np->hf_path);
	p[2].type = HL_PV_HLINT;
	p[2].i32_val = np->hf_map_slot;
	if (hl_hcall_int("fs_map_refresh", p, 3, &ret) < 0)
		ret = -EIO;
	/* Mapped again, where it now fits or to the file its path now
	 * names, by the reads that follow.
	 */
	if (ret < 0 || hostfs_map_size(np) > np->hf_map_reserve) {
		hostfs_map_drop(np);
		np->hf_reads = ret < 0 ? 0 : HOSTFS_MAP_AFTER - 1;
		np->hf_map_idle = 0;
	} else if (upto && hostfs_map_size(np) < upto) {
		if (++np->hf_map_idle >= HOSTFS_MAP_IDLE_MAX) {
			hostfs_map_drop(np);
			np->hf_map_idle = 0;
			np->hf_map_wait = HOSTFS_MAP_RETRY;
		}
	} else if (upto) {
		/* Not an open's refresh (upto 0), which says nothing of
		 * whether the reads get anywhere: a program that opens the
		 * file between reads would never be let off.
		 */
		np->hf_map_idle = 0;
	}
	return ret < 0 ? -ret : 0;
}
