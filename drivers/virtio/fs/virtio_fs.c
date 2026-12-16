/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>
#include <errno.h>
#include <stdbool.h>

#include <uk/paging.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/isr/wait.h>
#include <uk/wait_types.h>
#include <uk/virtio_fs.h>

#include <virtio/virtio_bus.h>
#include <virtio/virtio_fs.h>

static struct uk_alloc *virtiofs_alloc;

static int virtio_fs_init(struct uk_alloc *al)
{
	virtiofs_alloc = al;
	return 0;
}

struct virtiofs_thread_cookie {
	__spinlock lock;
	struct uk_thread *waiter;
	__snsec deadline;
	__u32 rlen;
	int done;
};

/* INIT, root GETATTR and mount rollback DESTROY fit these limits. */
#define VIRTIOFS_MOUNT_BUFSZ 256
#define VIRTIOFS_MOUNT_IOVCNT 5

struct virtiofs_mount_req {
	struct virtiofs_thread_cookie cookie;
	char data[VIRTIOFS_MOUNT_BUFSZ];
};

struct uk_virtiofs_dev {
	struct uk_virtiofs_dev *next;
	/* Filled in at device discovery */
	struct virtio_dev *vdev;
	char tag[36];
	/* Filled in once configured */
	__u16 vq_len[2];
	struct virtqueue *vq_prio;
	struct virtqueue *vq_req;
	struct uk_waitq space_waitq;
	struct virtiofs_mount_req mount_req;
	bool mount_timed_out;
};

static struct uk_virtiofs_dev *devlist;

static struct virtio_driver virtio_fs_drv;

static
int virtiofs_dev_negotiate(struct virtio_dev *vdev)
{
	__u64 dev_features;
	__u64 drv_features = 0;
	__u8 dev_status;
	int r;

	dev_features = virtio_feature_get(vdev);
	uk_pr_debug("Dev %p supports features %lx\n", vdev, dev_features);

	if (VIRTIO_FEATURE_HAS(dev_features, VIRTIO_F_VERSION_1))
		VIRTIO_FEATURE_SET(drv_features, VIRTIO_F_VERSION_1);
	else if (VIRTIO_FEATURE_HAS(dev_features, VIRTIO_F_ANY_LAYOUT))
		VIRTIO_FEATURE_SET(drv_features, VIRTIO_F_ANY_LAYOUT);
	if (VIRTIO_FEATURE_HAS(dev_features, VIRTIO_F_EVENT_IDX))
		VIRTIO_FEATURE_SET(drv_features, VIRTIO_F_EVENT_IDX);

	uk_pr_debug("Dev %p requesting features %lx\n", vdev, drv_features);
	vdev->features = drv_features;
	virtio_feature_set(vdev);
	r = virtio_dev_status_update(vdev,
				     (VIRTIO_CONFIG_STATUS_ACK |
				      VIRTIO_CONFIG_STATUS_DRIVER |
				      VIRTIO_CONFIG_STATUS_FEATURES_OK));
	/* Check device is OK with our features */
	if (unlikely(r))
		return r;

	dev_status = virtio_dev_status_get(vdev);
	if (unlikely(!(dev_status & VIRTIO_CONFIG_STATUS_FEATURES_OK)))
		return -EINVAL;
	return 0;
}

static int virtio_fs_add_dev(struct virtio_dev *dev)
{
	struct uk_virtiofs_dev *vfsdev;
	int r;

	r = virtiofs_dev_negotiate(dev);
	UK_ASSERT(r <= 0);
	if (unlikely(r))
		return r;

	vfsdev = uk_calloc(virtiofs_alloc, 1, sizeof(*vfsdev));
	if (unlikely(!vfsdev))
		return -ENOMEM;

	vfsdev->vdev = dev;
	uk_waitq_init(&vfsdev->space_waitq);
	ukarch_spin_init(&vfsdev->mount_req.cookie.lock);
	/* Read in filesystem tag from device config space */
	r = virtio_config_get(dev, __offsetof(struct virtio_fs_config, tag),
			      vfsdev->tag, sizeof(vfsdev->tag), 1);
	UK_ASSERT(r <= 0);
	if (unlikely(r)) {
		uk_free(virtiofs_alloc, vfsdev);
		return r;
	}
	/* Add to device list */
	vfsdev->next = devlist;
	/* Devices are discovered sequentially, no synchronization needed */
	devlist = vfsdev;

	uk_pr_debug("Dev %p discovered with tag \"%.36s\"\n",
		    dev, vfsdev->tag);
	return 0;
}

static const struct virtio_dev_id virtio_fs_dev_ids[] = {
	{VIRTIO_ID_FS},
	{VIRTIO_ID_INVALID} /* Terminator */
};

static struct virtio_driver virtio_fs_drv = {
	.dev_ids = virtio_fs_dev_ids,
	.init = virtio_fs_init,
	.add_dev = virtio_fs_add_dev
};

VIRTIO_BUS_REGISTER_DRIVER(&virtio_fs_drv);

struct uk_virtiofs_dev *uk_virtiofs_dev_lookup(const char *tag)
{
	struct uk_virtiofs_dev *p = devlist;

	while (p && strncmp(tag, p->tag, 36))
		p = p->next;
	return p;
}

/* Pair blocking with completion and waiter removal under the cookie lock. */
static __ssz virtiofs_wait_reply(struct virtiofs_thread_cookie *cookie)
{
	unsigned long flags;
	__u32 len;

	ukplat_spin_lock_irqsave(&cookie->lock, flags);
	while (!cookie->done) {
		if (cookie->deadline &&
		    ukplat_monotonic_clock() >= (__nsec)cookie->deadline) {
			cookie->waiter = NULL;
			ukplat_spin_unlock_irqrestore(&cookie->lock, flags);
			return -ETIMEDOUT;
		}
		cookie->waiter = uk_thread_current();
		uk_thread_block_until(cookie->waiter, cookie->deadline);
		ukplat_spin_unlock_irqrestore(&cookie->lock, flags);
		uk_sched_yield();
		ukplat_spin_lock_irqsave(&cookie->lock, flags);
	}
	len = cookie->rlen;
	ukplat_spin_unlock_irqrestore(&cookie->lock, flags);
	return len;
}

/* Drain replies and notify waiters for newly available descriptors. */
static
int virtiofs_recv(struct virtqueue *vq, void *priv)
{
	struct uk_virtiofs_dev *dev = priv;
	struct virtiofs_thread_cookie *cookie;
	__u32 len;
	int dequeued = 0;

	do {
		while (virtqueue_buffer_dequeue(vq, (void **)&cookie,
						&len) >= 0) {
			unsigned long flags;

			ukplat_spin_lock_irqsave(&cookie->lock, flags);
			cookie->rlen = len;
			cookie->done = 1;
			if (cookie->waiter)
				uk_thread_wake_isr(cookie->waiter);
			ukplat_spin_unlock_irqrestore(&cookie->lock, flags);
			dequeued = 1;
		}
		/* Rearm used_event and drain any reply that raced with it. */
	} while (virtqueue_intr_enable(vq));
	if (dequeued && dev)
		uk_waitq_wake_up_isr(&dev->space_waitq);
	return 1;
}

static
int virtiofs_dev_vqalloc(struct uk_virtiofs_dev *dev, unsigned int num_req)
{
	int vq_avail;

	if (unlikely(num_req < 1))
		return -EINVAL;
	if (num_req > 1)
		uk_pr_info("Multiqueue device driven through a single queue\n");

	/* We only support using 1 request queue, ignore others */
	/* Virtio FS devices use 2 VQs per request queue */
	vq_avail = virtio_find_vqs(dev->vdev, 2, dev->vq_len);

	uk_pr_debug("Dev %p found %d virtqueues\n", dev, vq_avail);
	if (unlikely(vq_avail != 2))
		return -ENOMEM;

	/* Set up normal request queue (index 1) */
	dev->vq_req = virtio_vqueue_setup(dev->vdev, 1, dev->vq_len[1],
					  virtiofs_recv, virtiofs_alloc);
	if (unlikely(PTRISERR(dev->vq_req)))
		return PTR2ERR(dev->vq_req);
	dev->vq_req->priv = dev;

	/* Set up priority request queue (index 0) */
	dev->vq_prio = virtio_vqueue_setup(dev->vdev, 0, dev->vq_len[0],
					   virtiofs_recv, virtiofs_alloc);
	if (unlikely(PTRISERR(dev->vq_prio))) {
		virtio_vqueue_release(dev->vdev, dev->vq_req, virtiofs_alloc);
		return PTR2ERR(dev->vq_prio);
	}
	dev->vq_prio->priv = dev;

	return 0;
}

static
int virtiofs_dev_vqsetup(struct uk_virtiofs_dev *dev)
{
	__virtio_le32 nq_req = 0;
	int r;

	r = virtio_config_get(dev->vdev,
			      __offsetof(struct virtio_fs_config,
					 num_request_queues),
			      &nq_req, sizeof(nq_req), sizeof(nq_req));
	UK_ASSERT(r <= 0);
	if (unlikely(r))
		return r;

	return virtiofs_dev_vqalloc(dev, nq_req);
}

int uk_virtiofs_dev_configure(struct uk_virtiofs_dev *dev)
{
	int r;

	if (dev->mount_timed_out)
		return -ETIMEDOUT;

	r = virtiofs_dev_vqsetup(dev);
	if (unlikely(r))
		return r;
	/* Driver up */
	virtio_dev_drv_up(dev->vdev);
	/* Enable vq interrupts */
	virtqueue_intr_enable(dev->vq_req);
	virtqueue_intr_enable(dev->vq_prio);
	return 0;
}

void uk_virtiofs_dev_shutdown(struct uk_virtiofs_dev *dev)
{
	/* Keep rings and request memory available to a stalled device. A
	 * subsequent mount requires a fresh device and FUSE session.
	 */
	if (dev->mount_timed_out)
		return;

	UK_ASSERT(dev->vq_prio);
	UK_ASSERT(dev->vq_req);
	/* TODO: Cleanup pending requests ? */
	virtqueue_intr_disable(dev->vq_prio);
	virtqueue_intr_disable(dev->vq_req);
	virtio_vqueue_release(dev->vdev, dev->vq_prio, virtiofs_alloc);
	virtio_vqueue_release(dev->vdev, dev->vq_req, virtiofs_alloc);
}

/**
 * Compute the maximum amount of physical segments needed to cover iov[iovlen].
 *
 * Assumes the worst-case scenario where no two pages are physically contiguous.
 * If the result would be greater than `max`, return `max` instead.
 */
static
__u16 virtiofs_maxsegs(const struct uk_virtiofs_iovec *iov,
		       __u16 iovlen, __u16 max)
{
	__sz segs = 0;

	for (int i = 0; i < iovlen; i++) {
		const __sz len = iov[i].iov_len;
		const __sz offset = (__uptr)iov[i].iov_base &
				    (UK_PAGING_PAGE_SIZE - 1);
		__sz pages;

		if (!len)
			continue;
		/* Count every page touched, including an unaligned first and
		 * last page. Divide before adding to avoid len+offset overflow.
		 */
		pages = len / UK_PAGING_PAGE_SIZE;
		pages += (offset + len % UK_PAGING_PAGE_SIZE +
			  UK_PAGING_PAGE_SIZE - 1) / UK_PAGING_PAGE_SIZE;
		if (pages >= (__sz)max - segs)
			return max;
		segs += pages;
	}
	return (__u16)segs;
}

/**
 * Make every page of a request buffer resident before its physical address
 * is taken. Buffers may lie in demand-paged memory that the CPU has not
 * touched yet, and buffers the device writes to may still be shared
 * copy-on-write after fork. A read access maps buffers the device reads; a
 * write access gives buffers the device writes a private page.
 */
static
void virtiofs_touch_buf(void *base, __sz len, int device_writes)
{
	const __vaddr_t end = (__vaddr_t)base + len;
	__vaddr_t va;

	for (va = (__vaddr_t)base; va < end;
	     va = UK_PAGING_PAGE_ALIGN_DOWN(va) + UK_PAGING_PAGE_SIZE) {
		volatile char *p = (volatile char *)va;

		if (device_writes)
			*p = *p;
		else
			(void)*p;
	}
}

/**
 * Prepare a sglist to point to the contents of iov[iovlen].
 */
static
int virtiofs_prep_sglist(struct uk_sglist *sg,
			 const struct uk_virtiofs_iovec *iov, __u16 iovlen,
			 int device_writes)
{
	for (int i = 0; i < iovlen; i++) {
		int r;

		virtiofs_touch_buf(iov[i].iov_base, iov[i].iov_len,
				   device_writes);
		r = uk_sglist_append(sg, iov[i].iov_base, iov[i].iov_len);
		if (unlikely(r))
			return r;
	}
	return 0;
}

static
__ssz virtiofs_submit_and_wait(struct uk_virtiofs_dev *dev,
			       struct virtqueue *vq, struct uk_sglist *sg,
			       __u16 in_segs, __u16 out_segs,
			       struct virtiofs_thread_cookie *cookie)
{
	const unsigned int total_segs = (unsigned int)in_segs + out_segs;
	int r;

	for (;;) {
		r = virtqueue_buffer_enqueue(vq, cookie, sg,
					     in_segs, out_segs);
		if (likely(r >= 0))
			break;
		/* Mount requests run alone and never wait for queue space. */
		if (r != -ENOSPC || cookie->deadline)
			return r;
		virtqueue_host_notify(vq);
		uk_waitq_wait_event(&dev->space_waitq,
				    virtqueue_desc_avail(vq) >= total_segs);
	}
	virtqueue_host_notify(vq);
	return virtiofs_wait_reply(cookie);
}

/**
 * Perform a synchronous request on `vq`, as described by iovecs[num_iovec].
 */
static
__ssz virtiofs_do_request_vec(struct uk_virtiofs_dev *dev,
			      struct virtqueue *vq, __u16 vqlen,
			      const struct uk_virtiofs_iovecs *iovecs,
			      __sz num_iovec, __sz in_iovcnt, __sz out_iovcnt)
{
	struct virtiofs_thread_cookie cookie = {
		.lock = UKARCH_SPINLOCK_INITIALIZER(),
	};
	struct uk_sglist sg;
	struct uk_sglist sg_out;
	__u16 nseg;
	__u16 in_segs;
	__u16 out_segs;
	__sz maxsegs = 0;
	__sz ivec = 0;
	__sz pos = 0;
	__sz rem;
	int r;

	for (__sz i = 0; i < num_iovec; i++) {
		maxsegs += virtiofs_maxsegs(iovecs[i].iov, iovecs[i].iovcnt,
					    vqlen);
		if (maxsegs > vqlen) {
			maxsegs = vqlen;
			break;
		}
	}
	nseg = (__u16)maxsegs;
	/* We must declare this here, as its size is runtime-computed */
	struct uk_sglist_seg sgsegs[nseg];

	/* Prepare input iovs/segments */
	uk_sglist_init(&sg, nseg, sgsegs);
	while (in_iovcnt) {
		UK_ASSERT(ivec < num_iovec);
		while (pos >= iovecs[ivec].iovcnt) {
			ivec++;
			pos = 0;
			UK_ASSERT(ivec < num_iovec);
		}
		/* ivec & pos valid */
		rem = MIN(in_iovcnt, iovecs[ivec].iovcnt - pos);
		UK_ASSERT(rem);

		r = virtiofs_prep_sglist(&sg, &iovecs[ivec].iov[pos], rem, 0);
		if (unlikely(r))
			return r;

		pos += rem;
		in_iovcnt -= rem;
	}
	in_segs = sg.sg_nseg;
	/* Prepare output iovs/segments */
	uk_sglist_init(&sg_out, nseg - in_segs, &sgsegs[in_segs]);
	while (out_iovcnt) {
		UK_ASSERT(ivec < num_iovec);
		while (pos >= iovecs[ivec].iovcnt) {
			ivec++;
			pos = 0;
			UK_ASSERT(ivec < num_iovec);
		}
		/* ivec & pos valid */
		rem = MIN(out_iovcnt, iovecs[ivec].iovcnt - pos);
		UK_ASSERT(rem);

		r = virtiofs_prep_sglist(&sg_out, &iovecs[ivec].iov[pos], rem, 1);
		if (unlikely(r))
			return r;

		pos += rem;
		out_iovcnt -= rem;
	}
	out_segs = sg_out.sg_nseg;

	sg.sg_nseg += out_segs;

	return virtiofs_submit_and_wait(dev, vq, &sg, in_segs, out_segs,
					&cookie);
}

/**
 * Perform a synchronous request on `vq`, as described by iov[].
 */
static
__ssz virtiofs_do_request(struct uk_virtiofs_dev *dev,
			  struct virtqueue *vq, __u16 vqlen,
			  const struct uk_virtiofs_iovec *iov,
			  __u16 in_iovlen, __u16 out_iovlen,
			  struct virtiofs_thread_cookie *cookie)
{
	const __u16 iovlen = in_iovlen + out_iovlen;
	const __u16 nseg = virtiofs_maxsegs(iov, iovlen, vqlen);
	struct uk_sglist sg;
	struct uk_sglist sg_out;
	struct uk_sglist_seg sgsegs[nseg];
	__u16 in_segs;
	__u16 out_segs;
	int r;

	/* Prepare input iovs/segments */
	uk_sglist_init(&sg, nseg, sgsegs);
	r = virtiofs_prep_sglist(&sg, iov, in_iovlen, 0);
	if (unlikely(r))
		return r;
	in_segs = sg.sg_nseg;

	/* Prepare output iovs/segments */
	uk_sglist_init(&sg_out, nseg - in_segs, &sgsegs[in_segs]);
	r = virtiofs_prep_sglist(&sg_out, &iov[in_iovlen], out_iovlen, 1);
	if (unlikely(r))
		return r;
	out_segs = sg_out.sg_nseg;

	sg.sg_nseg += out_segs;

	return virtiofs_submit_and_wait(dev, vq, &sg, in_segs, out_segs,
					cookie);
}

/* Minimal stub for a fuse header, enough to check length & opcode */
struct virtiofs_fuse_hdr_stub {
	__u32 len;
	__u32 opcode;
};

/* Minimal valid FUSE header size, according to our stub */
#define VIRTIOFS_MIN_HDRSZ						\
	(__offsetof(struct virtiofs_fuse_hdr_stub, opcode) +		\
	 sizeof(((struct virtiofs_fuse_hdr_stub *)0)->opcode))

/* We declare priority opcodes here, as they need to be sent on the prio VQ */
#define FUSE_FORGET 2
#define FUSE_INTERRUPT 36
#define FUSE_BATCH_FORGET 42

/* Convenience return type; complete description of a VQ with its capacity */
struct vqret {
	struct virtqueue *vq;
	__u16 vqlen;
};

/* Pick the appropriate VQs for a FUSE request; muxes by opcode */
static inline
struct vqret virtiofs_getvq(struct uk_virtiofs_dev *dev, const void *hdrbuf)
{
	switch (((struct virtiofs_fuse_hdr_stub *)hdrbuf)->opcode) {
	case FUSE_FORGET:
	case FUSE_INTERRUPT:
	case FUSE_BATCH_FORGET:
		/* Priority request queue */
		return (struct vqret){
			.vq = dev->vq_prio,
			.vqlen = dev->vq_len[0]
		};
	default:
		/* Normal request queue */
		return (struct vqret){
			.vq = dev->vq_req,
			.vqlen = dev->vq_len[1]
		};
	}
}

__ssz uk_virtiofs_request_vec(struct uk_virtiofs_dev *dev,
			      const struct uk_virtiofs_iovecs *iovecs,
			      __sz num_iovec, __sz in_iovcnt, __sz out_iovcnt)
{
	struct vqret vq;

	if (unlikely(num_iovec < 1 || in_iovcnt < 1 ||
		     iovecs[0].iov[0].iov_len < VIRTIOFS_MIN_HDRSZ))
		return -EINVAL;

	vq = virtiofs_getvq(dev, iovecs[0].iov[0].iov_base);
	return virtiofs_do_request_vec(dev, vq.vq, vq.vqlen, iovecs,
				       num_iovec, in_iovcnt, out_iovcnt);
}

__ssz uk_virtiofs_request(struct uk_virtiofs_dev *dev,
			  const struct uk_virtiofs_iovec *iov,
			  __sz in_iovcnt, __sz out_iovcnt)
{
	struct virtiofs_thread_cookie cookie = {
		.lock = UKARCH_SPINLOCK_INITIALIZER(),
	};
	struct vqret vq;

	if (unlikely(in_iovcnt < 1 || iov[0].iov_len < VIRTIOFS_MIN_HDRSZ))
		return -EINVAL;

	vq = virtiofs_getvq(dev, iov[0].iov_base);
	return virtiofs_do_request(dev, vq.vq, vq.vqlen, iov,
				   in_iovcnt, out_iovcnt, &cookie);
}

__ssz uk_virtiofs_mount_request(struct uk_virtiofs_dev *dev,
				const struct uk_virtiofs_iovec *iov,
				__sz in_iovcnt, __sz out_iovcnt,
				__snsec deadline)
{
	struct uk_virtiofs_iovec bounce[VIRTIOFS_MOUNT_IOVCNT];
	struct virtiofs_mount_req *req = &dev->mount_req;
	__sz size = 0;
	struct vqret vq;
	__ssz rlen;
	__sz iovcnt;
	char *data;

	if (unlikely(!in_iovcnt || in_iovcnt > ARRAY_SIZE(bounce) ||
		     out_iovcnt > ARRAY_SIZE(bounce) - in_iovcnt ||
		     iov[0].iov_len < VIRTIOFS_MIN_HDRSZ || deadline <= 0))
		return -EINVAL;
	if (dev->mount_timed_out ||
	    ukplat_monotonic_clock() >= (__nsec)deadline)
		return -ETIMEDOUT;

	iovcnt = in_iovcnt + out_iovcnt;
	for (__sz i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len > sizeof(req->data) - size)
			return -EMSGSIZE;
		size += iov[i].iov_len;
	}
	req->cookie.deadline = deadline;
	req->cookie.waiter = NULL;
	req->cookie.done = 0;
	data = req->data;
	for (__sz i = 0; i < iovcnt; i++) {
		bounce[i] = (struct uk_virtiofs_iovec){ data, iov[i].iov_len };
		if (i < in_iovcnt)
			memcpy(data, iov[i].iov_base, iov[i].iov_len);
		data += iov[i].iov_len;
	}

	vq = virtiofs_getvq(dev, iov[0].iov_base);
	rlen = virtiofs_do_request(dev, (vq).vq, vq.vqlen, bounce, in_iovcnt,
				   out_iovcnt, &req->cookie);
	if (rlen == -ETIMEDOUT) {
		/* The device can still write into these buffers. */
		dev->mount_timed_out = true;
		return rlen;
	}

	if (rlen > 0) {
		__sz remaining = rlen;

		for (__sz i = in_iovcnt; i < iovcnt && remaining; i++) {
			__sz len = MIN(remaining, iov[i].iov_len);

			memcpy(iov[i].iov_base, bounce[i].iov_base, len);
			remaining -= len;
		}
		if (unlikely(remaining))
			rlen = -EIO;
	}
	return rlen;
}

#if CONFIG_LIBVIRTIO_FS_TEST
#include <uk/test.h>

UK_TESTCASE(virtiofs_transport, scatter_gather_page_budget)
{
	struct uk_virtiofs_iovec iov[2] = {
		{ .iov_base = (void *)0x1000, .iov_len = 16 },
		{ .iov_base = (void *)0x1ce0, .iov_len = 8191 }
	};

	/* Regression: header plus an unaligned buffer crossing three pages. */
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 2, 128), 4);
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 2, 3), 3);
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 2, 0), 0);
	iov[0].iov_len = 0;
	iov[1].iov_len = 0;
	UK_TEST_EXPECT_ZERO(virtiofs_maxsegs(iov, 2, 128));
	iov[0].iov_base = (void *)0x1fff;
	iov[0].iov_len = 2;
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 1, 128), 2);
	iov[0].iov_base = (void *)0x1000;
	iov[0].iov_len = UK_PAGING_PAGE_SIZE;
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 1, 128), 1);
	iov[0].iov_len = ~(__sz)0;
	UK_TEST_EXPECT_SNUM_EQ(virtiofs_maxsegs(iov, 1, 256), 256);
}

/* Run before the global statistics initcall at late priority nine. */
uk_testsuite_late_prio(virtiofs_transport, NULL, 8);
#endif /* CONFIG_LIBVIRTIO_FS_TEST */
