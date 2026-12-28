/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors. */

#include <errno.h>
#include <limits.h>
#include <string.h>

#include <uk/alloc.h>
#include <uk/arch/time.h>
#include <uk/assert.h>
#include <uk/config.h>
#include <uk/errptr.h>
#include <uk/essentials.h>
#include <uk/list.h>
#include <uk/nofault.h>
#include <uk/plat/time.h>
#include <uk/process.h>
#include <uk/spinlock.h>
#include <uk/syscall.h>
#include <uk/vmem.h>

#define SYSV_IPC_PRIVATE	0
#define SYSV_IPC_CREAT		01000
#define SYSV_IPC_EXCL		02000
#define SYSV_IPC_RMID		0
#define SYSV_IPC_STAT		2
#define SYSV_IPC_64		0x100

#define SYSV_SHM_RDONLY		010000
#define SYSV_SHM_RND		020000
#define SYSV_SHM_REMAP		040000
#define SYSV_SHM_NORESERVE	010000
#define SYSV_SHM_EXEC		0100000
#define SYSV_SHM_DEST		01000
#define SYSV_SHMMNI		4096

#define SHM_READ		4
#define SHM_WRITE		2
#define SHM_EXECUTE		1

/* Layout of the native Linux LP64 shmctl IPC_STAT result. */
struct shm_status {
	struct {
		__s32 key;
		__u32 uid, gid, cuid, cgid;
		__u32 mode;
		__u16 seq, pad;
		__u64 reserved[2];
	} perm;
	__u64 segsz;
	__s64 atime, dtime, ctime;
	__s32 cpid, lpid;
	__u64 nattch;
	__u64 reserved[2];
};

UK_CTASSERT(sizeof(struct shm_status) == 112);
UK_CTASSERT(__offsetof(struct shm_status, segsz) == 48);

struct shm_segment {
	struct uk_list_head entry;
	struct uk_alloc *alloc;
	struct uk_vma_shared_anon *backing;
	struct shm_status status;
	unsigned int pending;
	int id;
};

/* VMA callbacks may hold a VAS lock when they take this lock. Drop it
 * before calling into ukvmem or releasing a segment's backing.
 */
static struct uk_spinlock shm_lock = UK_SPINLOCK_INITIALIZER();
static UK_LIST_HEAD(shm_segments);
static unsigned int shm_count;
/* Identifiers are not reused, so a stale one never names another segment. */
static unsigned int shm_next_id;

static __s64 shm_now(void)
{
	return ukarch_time_nsec_to_sec(ukplat_wall_clock());
}

/* Called with shm_lock held. The attachments of a process that has exited are
 * removed by a thread without a process, which leaves the last PID in place.
 */
static void shm_set_lpid(struct shm_segment *segment)
{
	const int pid = uk_sys_getpid();

	if (pid > 0)
		segment->status.lpid = pid;
}

static void shm_release(struct shm_segment *segment)
{
	uk_vma_shared_anon_release(segment->backing);
	uk_free(segment->alloc, segment);
}

/* Called with shm_lock held. Only the caller that unlinks the segment
 * can release it. New lookups cannot find the segment after that point.
 */
static bool shm_retire(struct shm_segment *segment)
{
	if (!(segment->status.perm.mode & SYSV_SHM_DEST) ||
	    segment->status.nattch || segment->pending)
		return false;

	uk_list_del(&segment->entry);
	shm_count--;
	return true;
}

static struct shm_segment *shm_find_id(int id)
{
	struct shm_segment *segment;

	uk_list_for_each_entry(segment, &shm_segments, entry) {
		if (segment->id == id)
			return segment;
	}
	return NULL;
}

static bool shm_permitted(const struct shm_segment *segment, int rights)
{
	/* posix-user exposes one effective UID, which owns every segment. */
	return CONFIG_LIBPOSIX_USER_UID == 0 ||
	       !(rights & ~(segment->status.perm.mode >> 6));
}

static int shm_find_key(int key, size_t size, int flags)
{
	struct shm_segment *segment;
	const int rights = (flags | (flags >> 3) | (flags >> 6)) & 7;

	if (key == SYSV_IPC_PRIVATE)
		return -ENOENT;

	uk_list_for_each_entry(segment, &shm_segments, entry) {
		if (segment->status.perm.key != key)
			continue;
		if ((flags & (SYSV_IPC_CREAT | SYSV_IPC_EXCL)) ==
		    (SYSV_IPC_CREAT | SYSV_IPC_EXCL))
			return -EEXIST;
		if (size > segment->status.segsz)
			return -EINVAL;
		if (!shm_permitted(segment, rights))
			return -EACCES;
		return segment->id;
	}
	return -ENOENT;
}

UK_SYSCALL_R_DEFINE(int, shmget, int, key, size_t, size, int, flags)
{
	struct shm_segment *segment;
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_alloc *a = uk_alloc_get_default();
	unsigned long irqf;
	const bool can_create = key == SYSV_IPC_PRIVATE ||
				(flags & SYSV_IPC_CREAT);
	bool published = false;
	int ret;

	/* The backing is demand-zero with no up-front reservation. */
	if (flags & ~(0777 | SYSV_IPC_CREAT | SYSV_IPC_EXCL |
		      SYSV_SHM_NORESERVE))
		return -EINVAL;

	uk_spin_lock_irqsave(&shm_lock, irqf);
	ret = shm_find_key(key, size, flags);
	uk_spin_unlock_irqrestore(&shm_lock, irqf);
	if (ret != -ENOENT || !can_create)
		return ret;
	if (!size || size > __SZ_MAX - (UK_PAGING_PAGE_SIZE - 1))
		return -EINVAL;
	if (!vas)
		return -ENOTSUP;

	segment = uk_calloc(a, 1, sizeof(*segment));
	if (!segment)
		return -ENOMEM;
	segment->alloc = a;
	ret = uk_vma_shared_anon_create(vas, UK_PAGING_PAGE_ALIGN_UP(size),
					&segment->backing);
	if (ret) {
		uk_free(a, segment);
		return ret;
	}
	segment->status.perm.key = key;
	segment->status.perm.uid = CONFIG_LIBPOSIX_USER_UID;
	segment->status.perm.gid = CONFIG_LIBPOSIX_USER_GID;
	segment->status.perm.cuid = CONFIG_LIBPOSIX_USER_UID;
	segment->status.perm.cgid = CONFIG_LIBPOSIX_USER_GID;
	segment->status.perm.mode = flags & 0777;
	segment->status.segsz = size;
	segment->status.ctime = shm_now();
	segment->status.cpid = uk_sys_getpid();

	/* Another caller can publish the key while backing is allocated. */
	uk_spin_lock_irqsave(&shm_lock, irqf);
	ret = shm_find_key(key, size, flags);
	if (ret == -ENOENT) {
		if (shm_count == SYSV_SHMMNI || shm_next_id > INT_MAX) {
			ret = -ENOSPC;
		} else {
			segment->id = shm_next_id++;
			uk_list_add(&segment->entry, &shm_segments);
			shm_count++;
			ret = segment->id;
			published = true;
		}
	}
	uk_spin_unlock_irqrestore(&shm_lock, irqf);
	if (!published)
		shm_release(segment);
	return ret;
}

static void shm_attach(void *arg)
{
	struct shm_segment *segment = arg;
	unsigned long irqf;

	uk_spin_lock_irqsave(&shm_lock, irqf);
	segment->status.nattch++;
	segment->status.atime = shm_now();
	shm_set_lpid(segment);
	uk_spin_unlock_irqrestore(&shm_lock, irqf);
}

static void shm_detach(void *arg)
{
	struct shm_segment *segment = arg;
	unsigned long irqf;
	bool retired;

	uk_spin_lock_irqsave(&shm_lock, irqf);
	UK_ASSERT(segment->status.nattch);
	segment->status.nattch--;
	segment->status.dtime = shm_now();
	shm_set_lpid(segment);
	retired = shm_retire(segment);
	uk_spin_unlock_irqrestore(&shm_lock, irqf);
	if (retired)
		shm_release(segment);
}

static int shm_map(int id, __vaddr_t *addr, int flags)
{
	const bool readonly = flags & SYSV_SHM_RDONLY;
	unsigned long attr = UK_PAGING_PAGE_ATTR_PROT_READ;
	int rights = SHM_READ;
	unsigned long map_flags = 0;
	unsigned long irqf;
	struct uk_vas *vas = uk_vas_get_active();
	struct uk_vma_shared_anon_attachment attachment;
	struct shm_segment *segment;
	bool retired;
	size_t len;
	int ret;

	if (!vas)
		return -ENOTSUP;
	if (flags & ~(SYSV_SHM_RDONLY | SYSV_SHM_RND |
		      SYSV_SHM_REMAP | SYSV_SHM_EXEC))
		return -EINVAL;
	if (*addr) {
		if (flags & SYSV_SHM_RND)
			*addr = ALIGN_DOWN(*addr, UK_PAGING_PAGE_SIZE);
		if (!*addr || !UK_PAGING_PAGE_ALIGNED(*addr))
			return -EINVAL;
		if (flags & SYSV_SHM_REMAP)
			map_flags = UK_VMA_MAP_REPLACE;
	} else {
		if (flags & SYSV_SHM_REMAP)
			return -EINVAL;
		*addr = UK_PAGING_VADDR_ANY;
	}
	if (!readonly) {
		rights |= SHM_WRITE;
		attr |= UK_PAGING_PAGE_ATTR_PROT_WRITE;
	}
	if (flags & SYSV_SHM_EXEC) {
		rights |= SHM_EXECUTE;
		attr |= UK_PAGING_PAGE_ATTR_PROT_EXEC;
	}

	uk_spin_lock_irqsave(&shm_lock, irqf);
	segment = shm_find_id(id);
	if (!segment || !shm_permitted(segment, rights)) {
		ret = segment ? -EACCES : -EINVAL;
		uk_spin_unlock_irqrestore(&shm_lock, irqf);
		return ret;
	}
	segment->pending++;
	len = UK_PAGING_PAGE_ALIGN_UP(segment->status.segsz);
	attachment = (struct uk_vma_shared_anon_attachment){
		.backing = segment->backing,
		.attach = shm_attach,
		.detach = shm_detach,
		.arg = segment,
		.readonly = readonly,
	};
	uk_spin_unlock_irqrestore(&shm_lock, irqf);

	ret = uk_vma_map(vas, addr, len, attr, map_flags, NULL,
			 &uk_vma_shared_anon_attachment_ops, &attachment);

	uk_spin_lock_irqsave(&shm_lock, irqf);
	segment->pending--;
	retired = shm_retire(segment);
	uk_spin_unlock_irqrestore(&shm_lock, irqf);
	if (retired)
		shm_release(segment);
	return ret == -EEXIST ? -EINVAL : ret;
}

UK_SYSCALL_R_DEFINE(void *, shmat, int, id, const void *, addr, int, flags)
{
	__vaddr_t vaddr = (__vaddr_t)addr;
	int ret = shm_map(id, &vaddr, flags);

	return ret ? ERR2PTR(ret) : (void *)vaddr;
}

UK_SYSCALL_R_DEFINE(int, shmdt, const void *, addr)
{
	struct uk_vas *vas = uk_vas_get_active();
	int ret;

	if (!addr || !UK_PAGING_PAGE_ALIGNED((__vaddr_t)addr))
		return -EINVAL;
	if (!vas)
		return -ENOTSUP;
	ret = uk_vma_unmap_at_exact(vas, (__vaddr_t)addr,
				    &uk_vma_shared_anon_attachment_ops);
	return ret == -ENOENT ? -EINVAL : ret;
}

static int shm_copy_status(void *out, const struct shm_status *status)
{
	struct uk_vas *vas = uk_vas_get_active();
	const __vaddr_t addr = (__vaddr_t)out;

	if (!vas || !addr)
		return -EFAULT;
	if (vas->range_end &&
	    (addr < vas->range_start || addr >= vas->range_end ||
	     sizeof(*status) > vas->range_end - addr))
		return -EFAULT;

	return uk_nofault_memcpy(out, (const char *)status, sizeof(*status), 0)
	       == sizeof(*status) ? 0 : -EFAULT;
}

struct shmid_ds;

UK_SYSCALL_R_DEFINE(int, shmctl, int, id, int, cmd, struct shmid_ds *, buf)
{
	struct shm_status snapshot;
	struct shm_segment *segment;
	unsigned long irqf;
	bool retired = false;
	int ret = 0;

	cmd &= ~SYSV_IPC_64;
	if (cmd != SYSV_IPC_STAT && cmd != SYSV_IPC_RMID)
		return -EINVAL;

	uk_spin_lock_irqsave(&shm_lock, irqf);
	segment = shm_find_id(id);
	if (!segment) {
		ret = -EINVAL;
	} else if (cmd == SYSV_IPC_RMID) {
		/* All processes run as the owner in the posix-user model. */
		segment->status.perm.key = SYSV_IPC_PRIVATE;
		segment->status.perm.mode |= SYSV_SHM_DEST;
		retired = shm_retire(segment);
	} else if (!shm_permitted(segment, SHM_READ)) {
		ret = -EACCES;
	} else {
		memcpy(&snapshot, &segment->status, sizeof(snapshot));
	}
	uk_spin_unlock_irqrestore(&shm_lock, irqf);

	if (retired)
		shm_release(segment);
	if (!ret && cmd == SYSV_IPC_STAT)
		ret = shm_copy_status(buf, &snapshot);
	return ret;
}
