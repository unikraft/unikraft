/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2025, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#include <string.h>
#include <errno.h>

#include <uk/isr/thread.h>
#include <uk/isr/wait.h>
#include <uk/paging.h>
#include <uk/plat/spinlock.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/thread.h>
#include <uk/virtio_fs.h>
#include <uk/wait.h>

#include <virtio/virtio_bus.h>
#include <virtio/virtio_fs.h>

static struct uk_alloc *virtiofs_alloc;

static int virtio_fs_init(struct uk_alloc *al)
{
	virtiofs_alloc = al;
	return 0;
}

/* Regular requests keep their cookie on the waiting thread's stack. */
struct virtiofs_thread_cookie {
	struct uk_thread *thread;
	__nsec deadline;
	__ssz result;
	bool done;
};

/* INIT, root GETATTR and rollback DESTROY fit in this window. */
#define VIRTIOFS_MOUNT_BUFSZ 256
#define VIRTIOFS_MOUNT_IOVCNT 5

struct uk_virtiofs_dev {
	struct uk_virtiofs_dev *next;
	/* Filled in at device discovery */
	struct virtio_dev *vdev;
	char tag[36];
	/* Filled in once configured */
	__u16 vq_len[2];
	struct virtqueue *vq_prio;
	struct virtqueue *vq_req;
	/* Protects both queues and the cookies of pending requests */
	__spinlock lock;
	/* Threads that wait for free descriptors */
	struct uk_waitq desc_waitq;
	/* Mount requests can outlive the mounting thread. */
	struct virtiofs_thread_cookie mount_cookie;
	/* Leave room to align the request within one guest page. */
	char mount_storage[2 * VIRTIOFS_MOUNT_BUFSZ - 1];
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

	r = virtio_dev_status_update(vdev, VIRTIO_CONFIG_STATUS_ACK);
	if (unlikely(r))
		return r;
	r = virtio_dev_status_update(vdev, VIRTIO_CONFIG_STATUS_ACK |
				     VIRTIO_CONFIG_STATUS_DRIVER);
	if (unlikely(r))
		return r;

	dev_features = virtio_feature_get(vdev);
	uk_pr_debug("Dev %p supports features %lx\n", vdev, dev_features);

	if (VIRTIO_FEATURE_HAS(dev_features, VIRTIO_F_VERSION_1))
		VIRTIO_FEATURE_SET(drv_features, VIRTIO_F_VERSION_1);
	else if (VIRTIO_FEATURE_HAS(dev_features, VIRTIO_F_ANY_LAYOUT))
		VIRTIO_FEATURE_SET(drv_features, VIRTIO_F_ANY_LAYOUT);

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

	vfsdev = uk_zalloc(virtiofs_alloc, sizeof(*vfsdev));
	if (unlikely(!vfsdev))
		return -ENOMEM;

	vfsdev->vdev = dev;
	ukarch_spin_init(&vfsdev->lock);
	uk_waitq_init(&vfsdev->desc_waitq);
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

static
bool virtiofs_deadline_expired(__nsec deadline)
{
	return deadline && ukplat_monotonic_clock() >= deadline;
}

/* Called when replies are received; dequeue all and wake the target threads */
static
int virtiofs_recv(struct virtqueue *vq, void *priv)
{
	struct uk_virtiofs_dev *dev = priv;
	struct virtiofs_thread_cookie *cookie;
	unsigned long flags;
	__u32 len;

	ukplat_spin_lock_irqsave(&dev->lock, flags);
	/* The device may send one interrupt for several replies */
	while (virtqueue_buffer_dequeue(vq, (void **)&cookie, &len) >= 0) {
		if (!cookie->thread)
			continue;

		cookie->result = virtiofs_deadline_expired(cookie->deadline) ?
				 -ETIMEDOUT : (__ssz)len;
		cookie->done = true;
		uk_thread_wake_isr(cookie->thread);
	}
	ukplat_spin_unlock_irqrestore(&dev->lock, flags);
	/* Every reply returns descriptors to its queue */
	uk_waitq_wake_up_isr(&dev->desc_waitq);
	return 1;
}

static
int virtiofs_dev_vqalloc(struct uk_virtiofs_dev *dev, unsigned int num_req)
{
	struct virtqueue *vq;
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
	vq = virtio_vqueue_setup(dev->vdev, 1, dev->vq_len[1],
				 virtiofs_recv, virtiofs_alloc);
	if (unlikely(PTRISERR(vq)))
		return PTR2ERR(vq);
	vq->priv = dev;
	dev->vq_req = vq;

	/* Set up priority request queue (index 0) */
	vq = virtio_vqueue_setup(dev->vdev, 0, dev->vq_len[0],
				 virtiofs_recv, virtiofs_alloc);
	if (unlikely(PTRISERR(vq)))
		return PTR2ERR(vq);
	vq->priv = dev;
	dev->vq_prio = vq;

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
			      &nq_req, sizeof(nq_req), 1);
	UK_ASSERT(r <= 0);
	if (unlikely(r))
		return r;

	return virtiofs_dev_vqalloc(dev, nq_req);
}

static int virtiofs_dev_reset(struct virtio_dev *vdev)
{
	int r = virtio_dev_reset(vdev);

	if (unlikely(r))
		return r;

	return virtio_dev_status_get(vdev) == VIRTIO_CONFIG_STATUS_RESET ?
	       0 : -EIO;
}

static void virtiofs_dev_release_queues(struct uk_virtiofs_dev *dev)
{
	struct virtio_dev *vdev = dev->vdev;

	if (dev->vq_prio) {
		virtio_vqueue_release(vdev, dev->vq_prio, virtiofs_alloc);
		dev->vq_prio = NULL;
	}
	if (dev->vq_req) {
		virtio_vqueue_release(vdev, dev->vq_req, virtiofs_alloc);
		dev->vq_req = NULL;
	}
}

int uk_virtiofs_dev_configure(struct uk_virtiofs_dev *dev)
{
	int r;

	if (dev->mount_timed_out)
		return -ETIMEDOUT;

	r = virtiofs_dev_reset(dev->vdev);
	if (unlikely(r))
		return r;

	virtiofs_dev_release_queues(dev);
	r = virtiofs_dev_negotiate(dev->vdev);
	if (unlikely(r))
		goto err_shutdown;
	r = virtiofs_dev_vqsetup(dev);
	if (unlikely(r))
		goto err_shutdown;
	/* Driver up */
	virtio_dev_drv_up(dev->vdev);
	/* Enable vq interrupts */
	virtqueue_intr_enable(dev->vq_req);
	virtqueue_intr_enable(dev->vq_prio);
	return 0;

err_shutdown:
	uk_virtiofs_dev_shutdown(dev);
	return r;
}

void uk_virtiofs_dev_shutdown(struct uk_virtiofs_dev *dev)
{
	int r;

	/* A timed-out mount can still have a request in flight. */
	if (dev->mount_timed_out)
		return;

	/* Stop the backend before freeing ring memory. */
	r = virtiofs_dev_reset(dev->vdev);
	if (unlikely(r)) {
		uk_pr_err("Could not reset VirtioFS device: %d\n", r);
		return;
	}

	virtiofs_dev_release_queues(dev);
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

	for (int i = 0; i < iovlen; i++)
		segs += iov[i].iov_len / UK_PAGING_PAGE_SIZE + 1;
	return (segs > max) ? max : (__u16)segs;
}

/**
 * Prepare a sglist to point to the contents of iov[iovlen].
 */
static
int virtiofs_prep_sglist(struct uk_sglist *sg,
			 const struct uk_virtiofs_iovec *iov, __u16 iovlen)
{
	for (int i = 0; i < iovlen; i++) {
		int r = uk_sglist_append(sg, iov[i].iov_base, iov[i].iov_len);

		if (unlikely(r))
			return r;
	}
	return 0;
}

/* Enqueue a request; returns -ENOSPC if the queue has too few descriptors */
static
int virtiofs_enqueue(struct uk_virtiofs_dev *dev, struct virtqueue *vq,
		     struct virtiofs_thread_cookie *cookie,
		     struct uk_sglist *sg, __u16 in_segs, __u16 out_segs)
{
	unsigned long flags;
	int r;

	ukplat_spin_lock_irqsave(&dev->lock, flags);
	if (virtiofs_deadline_expired(cookie->deadline))
		r = -ETIMEDOUT;
	else
		r = virtqueue_buffer_enqueue(vq, cookie, sg, in_segs, out_segs);
	if (likely(r >= 0))
		virtqueue_host_notify(vq);
	ukplat_spin_unlock_irqrestore(&dev->lock, flags);
	return r;
}

/**
 * Send the request in `sg` on `vq` and wait for the reply.
 *
 * @return Length of the reply, or a negative error code
 */
static
__ssz virtiofs_submit(struct uk_virtiofs_dev *dev, struct virtqueue *vq,
		      struct uk_sglist *sg, __u16 in_segs, __u16 out_segs,
		      __nsec deadline)
{
	struct virtiofs_thread_cookie stack_cookie;
	struct virtiofs_thread_cookie *cookie = deadline ? &dev->mount_cookie :
							   &stack_cookie;
	__ssz result = -ETIMEDOUT;
	unsigned long flags;
	int r;

	*cookie = (struct virtiofs_thread_cookie){
		.thread = uk_thread_current(),
		.deadline = deadline
	};

	/* A request never needs more descriptors than the queue has in total */
	if (uk_waitq_wait_event_deadline(&dev->desc_waitq,
					 (r = virtiofs_enqueue(dev, vq, cookie,
							       sg, in_segs,
							       out_segs))
					 != -ENOSPC, deadline))
		r = -ETIMEDOUT;
	if (unlikely(r < 0)) {
		cookie->thread = NULL;
		return r;
	}

	ukplat_spin_lock_irqsave(&dev->lock, flags);
	while (!cookie->done && !virtiofs_deadline_expired(deadline)) {
		uk_thread_block_until(cookie->thread, deadline);
		ukplat_spin_unlock_irqrestore(&dev->lock, flags);
		uk_sched_yield();
		ukplat_spin_lock_irqsave(&dev->lock, flags);
	}
	if (cookie->done)
		result = cookie->result;
	/* Detach from the IRQ handler before the mounting thread can exit. */
	cookie->thread = NULL;
	ukplat_spin_unlock_irqrestore(&dev->lock, flags);

	return result;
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

		r = virtiofs_prep_sglist(&sg, &iovecs[ivec].iov[pos], rem);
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

		r = virtiofs_prep_sglist(&sg_out, &iovecs[ivec].iov[pos], rem);
		if (unlikely(r))
			return r;

		pos += rem;
		out_iovcnt -= rem;
	}
	out_segs = sg_out.sg_nseg;

	sg.sg_nseg += out_segs;

	return virtiofs_submit(dev, vq, &sg, in_segs, out_segs, 0);
}

/**
 * Perform a synchronous request on `vq`, as described by iov[].
 */
static
__ssz virtiofs_do_request(struct uk_virtiofs_dev *dev,
			  struct virtqueue *vq, __u16 vqlen,
			  const struct uk_virtiofs_iovec *iov,
			  __u16 in_iovlen, __u16 out_iovlen, __nsec deadline)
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
	r = virtiofs_prep_sglist(&sg, iov, in_iovlen);
	if (unlikely(r))
		return r;
	in_segs = sg.sg_nseg;

	/* Prepare output iovs/segments */
	uk_sglist_init(&sg_out, nseg - in_segs, &sgsegs[in_segs]);
	r = virtiofs_prep_sglist(&sg_out, &iov[in_iovlen], out_iovlen);
	if (unlikely(r))
		return r;
	out_segs = sg_out.sg_nseg;

	sg.sg_nseg += out_segs;

	return virtiofs_submit(dev, vq, &sg, in_segs, out_segs, deadline);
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
	struct vqret vq;

	if (unlikely(in_iovcnt < 1 || iov[0].iov_len < VIRTIOFS_MIN_HDRSZ))
		return -EINVAL;

	vq = virtiofs_getvq(dev, iov[0].iov_base);
	return virtiofs_do_request(dev, vq.vq, vq.vqlen, iov, in_iovcnt,
				   out_iovcnt, 0);
}

__ssz uk_virtiofs_mount_request(struct uk_virtiofs_dev *dev,
				const struct uk_virtiofs_iovec *iov,
				__sz in_iovcnt, __sz out_iovcnt,
				__nsec deadline)
{
	struct uk_virtiofs_iovec bounce[VIRTIOFS_MOUNT_IOVCNT];
	char *const data = (char *)ALIGN_UP((__uptr)dev->mount_storage,
					   VIRTIOFS_MOUNT_BUFSZ);
	__sz size = 0;
	__sz out_size = 0;
	__sz remaining;
	struct vqret vq;
	__ssz result;
	__sz iovcnt;

	if (unlikely(!in_iovcnt || in_iovcnt > ARRAY_SIZE(bounce) ||
		     out_iovcnt > ARRAY_SIZE(bounce) - in_iovcnt ||
		     iov[0].iov_len < VIRTIOFS_MIN_HDRSZ || !deadline))
		return -EINVAL;
	if (dev->mount_timed_out)
		return -ETIMEDOUT;

	iovcnt = in_iovcnt + out_iovcnt;
	for (__sz i = 0; i < iovcnt; i++) {
		if (iov[i].iov_len > VIRTIOFS_MOUNT_BUFSZ - size)
			return -EMSGSIZE;
		bounce[i].iov_base = data + size;
		bounce[i].iov_len = iov[i].iov_len;
		if (i < in_iovcnt)
			memcpy(bounce[i].iov_base, iov[i].iov_base,
			       iov[i].iov_len);
		else
			out_size += iov[i].iov_len;
		size += iov[i].iov_len;
	}

	vq = virtiofs_getvq(dev, data);
	result = virtiofs_do_request(dev, vq.vq, vq.vqlen, bounce, in_iovcnt,
				     out_iovcnt, deadline);
	if (result == -ETIMEDOUT)
		dev->mount_timed_out = true;
	if (result <= 0)
		return result;

	remaining = result;
	if (unlikely(remaining > out_size))
		return -EIO;
	for (__sz i = in_iovcnt; i < iovcnt && remaining; i++) {
		const __sz len = MIN(remaining, iov[i].iov_len);

		memcpy(iov[i].iov_base, bounce[i].iov_base, len);
		remaining -= len;
	}
	return result;
}
