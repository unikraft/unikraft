/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <string.h>
#include <uk/alloc.h>
#include <uk/arch.h>
#include <uk/blkdev.h>
#include <uk/plat/time.h>
#include <uk/test.h>
#include <uk/vmem/process.h>
#include <uk/vmem/vma_types.h>

static void test_vas_select(struct uk_vas *vas)
{
	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot switch DMA test address space\n");
}

static int read_sector(struct uk_blkdev *dev, void *buffer)
{
	const __nsec stop = ukplat_monotonic_clock() + 5000000000ULL;
	struct uk_blkreq req;
	int rc;

	uk_blkreq_init(&req, UK_BLKREQ_READ, 0, 1, buffer, NULL, NULL);
	rc = uk_blkdev_queue_submit_one(dev, 0, &req);
	if (!uk_blkdev_status_successful(rc))
		return rc < 0 ? rc : -EIO;
	while (!uk_blkreq_is_done(&req)) {
		uk_blkdev_queue_finish_reqs(dev, 0);
		if (unlikely(ukplat_monotonic_clock() >= stop))
			UK_CRASH("COW virtio-blk read timed out\n");
		uk_arch_spinwait();
	}
	return req.result;
}

UK_TESTCASE(cow_virtio, dma_read_into_private_clone)
{
	const struct uk_blkdev_conf conf = { .nb_queues = 1 };
	struct uk_blkdev_queue_conf queue = { .a = uk_alloc_get_default() };
	struct uk_vas *kernel = uk_vas_get_kernel(), *src, *dst;
	struct uk_blkdev *dev = uk_blkdev_get(0);
	struct uk_blkdev_queue_info info;
	const char *name = dev ? uk_blkdev_drv_name_get(dev) : NULL;
	__vaddr_t addr = UK_PAGING_VADDR_ANY;
	unsigned char *buffer, *reference, original;
	__sz sector_size;
	int rc;

	/* The fixture supplies an unused virtio-blk device in slot zero. */
	if (!name || strcmp(name, "virtio-blk") ||
	    uk_blkdev_state_get(dev) != UK_BLKDEV_UNCONFIGURED)
		return;
	rc = uk_blkdev_configure(dev, &conf);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_blkdev_queue_get_info(dev, 0, &info);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto unconfigure;
	rc = uk_blkdev_queue_configure(dev, 0, info.nb_max, &queue);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto unconfigure;
	rc = uk_blkdev_start(dev);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto unconfigure_queue;
	sector_size = uk_blkdev_ssize(dev);
	UK_TEST_EXPECT(sector_size && sector_size <= UK_PAGING_PAGE_SIZE);
	if (!sector_size || sector_size > UK_PAGING_PAGE_SIZE)
		goto stop;
	reference = uk_memalign(queue.a, UK_PAGING_PAGE_SIZE, sector_size);
	UK_TEST_EXPECT_NOT_NULL(reference);
	if (!reference)
		goto stop;
	rc = read_sector(dev, reference);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_reference;
	rc = uk_vas_create_process(kernel->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_reference;
	rc = uk_vma_map(src, &addr, UK_PAGING_PAGE_SIZE,
			UK_PAGING_PAGE_ATTR_PROT_RW, UK_VMA_MAP_POPULATE,
			NULL, &uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	buffer = (unsigned char *)addr;
	original = reference[0] ^ 0xff;
	test_vas_select(src);
	memset(buffer, original, sector_size);
	test_vas_select(kernel);
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	test_vas_select(dst);
	rc = read_sector(dev, buffer);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_ZERO(memcmp(buffer, reference, sector_size));
	test_vas_select(src);
	UK_TEST_EXPECT_SNUM_EQ(buffer[0], original);
	test_vas_select(kernel);
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
free_reference:
	uk_free(queue.a, reference);
stop:
	if (uk_blkdev_stop(dev))
		UK_CRASH("Cannot stop COW test device\n");
unconfigure_queue:
	if (uk_blkdev_queue_unconfigure(dev, 0))
		UK_CRASH("Cannot remove COW test queue\n");
unconfigure:
	UK_TEST_EXPECT_ZERO(uk_blkdev_unconfigure(dev));
}

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(cow_virtio, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
