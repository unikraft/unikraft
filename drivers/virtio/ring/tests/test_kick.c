/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <stdbool.h>
#include <uk/alloc.h>
#include <uk/errptr.h>
#include <uk/paging.h>
#include <uk/test.h>
#include <virtio/virtio_bus.h>
#include <virtio/virtqueue.h>

#define TEST_RING_SIZE 2
#define TEST_RING_ALIGN 16

struct kick_test_device {
	struct virtio_dev vdev;
	unsigned int kicks;
};

static int count_kick(struct virtio_dev *vdev, __u16 queue_id __unused)
{
	struct kick_test_device *device;

	device = __containerof(vdev, struct kick_test_device, vdev);
	device->kicks++;
	return 0;
}

static int submit_buffer(struct virtqueue *vq, struct vring *ring,
			 struct uk_sglist *sg, bool check_kick)
{
	unsigned int slot = ring->used->idx & (ring->num - 1);
	void *cookie;
	int rc;

	rc = virtqueue_buffer_enqueue(vq, sg, sg, 1, 0);
	if (rc < 0)
		return rc;
	if (check_kick)
		virtqueue_host_notify(vq);

	/* Complete the buffer as a polling device would. */
	ring->used->ring[slot].id = ring->avail->ring[slot];
	ring->used->idx++;

	rc = virtqueue_buffer_dequeue(vq, &cookie, NULL);
	if (rc < 0)
		return rc;
	return cookie == sg ? 0 : -EIO;
}

static int count_rearmed_kicks(unsigned int suppressed, bool check_each)
{
	struct uk_alloc *a = uk_alloc_get_default();
	struct uk_pagetable *pt = uk_paging_pt_get_active();
	struct kick_test_device device = { 0 };
	struct uk_sglist_seg seg;
	struct uk_sglist sg;
	struct virtqueue *vq;
	struct vring ring;
	__vaddr_t mapping;
	char buffer = 0;
	int rc;

	uk_sglist_init(&sg, 1, &seg);
	rc = uk_sglist_append(&sg, &buffer, sizeof(buffer));
	if (rc)
		return rc;

	VIRTIO_FEATURE_SET(device.vdev.features, VIRTIO_F_EVENT_IDX);
	vq = virtqueue_create(0, TEST_RING_SIZE, TEST_RING_ALIGN, NULL,
			      count_kick, &device.vdev, a);
	if (PTRISERR(vq))
		return PTR2ERR(vq);

	/* The two-descriptor test ring fits in one page. */
	mapping = uk_paging_page_kmap(pt, virtqueue_physaddr(vq), 1, 0);
	if (mapping == UK_PAL_VADDR_INV) {
		rc = -ENOMEM;
		goto out_destroy;
	}
	vring_init(&ring, TEST_RING_SIZE, (__u8 *)mapping, TEST_RING_ALIGN);

	/* The first request establishes a known last kick at index 1. */
	rc = submit_buffer(vq, &ring, &sg, true);
	if (rc)
		goto out_unmap;
	if (device.kicks != 1) {
		rc = -EIO;
		goto out_unmap;
	}
	device.kicks = 0;

	for (unsigned int i = 0; i < suppressed; i++) {
		/* Postpone the event beyond the buffer about to be added. */
		vring_avail_event(&ring) = ring.avail->idx + 1;
		rc = submit_buffer(vq, &ring, &sg, check_each);
		if (rc)
			goto out_unmap;
	}
	if (device.kicks) {
		rc = -EIO;
		goto out_unmap;
	}

	/* The device now requests a kick for the very next buffer. */
	vring_avail_event(&ring) = ring.avail->idx;
	rc = submit_buffer(vq, &ring, &sg, true);
	if (rc)
		goto out_unmap;
	virtqueue_host_notify(vq);
	rc = device.kicks;

out_unmap:
	uk_paging_page_kunmap(pt, mapping, 1, 0);
out_destroy:
	virtqueue_destroy(TEST_RING_ALIGN, vq, a);
	return rc;
}

UK_TESTCASE(virtio_ring_kick, short_suppression)
{
	UK_TEST_EXPECT_SNUM_EQ(count_rearmed_kicks(8, true), 1);
}

UK_TESTCASE(virtio_ring_kick, suppression_over_wrap)
{
	UK_TEST_EXPECT_SNUM_EQ(count_rearmed_kicks(__U16_MAX, true), 1);
}

UK_TESTCASE(virtio_ring_kick, batch_over_wrap)
{
	UK_TEST_EXPECT_SNUM_EQ(count_rearmed_kicks(__U16_MAX, false), 1);
}

uk_testsuite_register(virtio_ring_kick, NULL);
