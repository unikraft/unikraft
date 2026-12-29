/* SPDX-License-Identifier: BSD-3-Clause */

#include <string.h>
#include <uk/arch.h>
#include <uk/blkdev.h>
#include <uk/crash.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/test.h>
#include <uk/thread.h>
#include <uk/vmem/process.h>

struct virtio_vas_irq_probe {
	struct uk_vas *observed;
	struct uk_blkreq request;
	bool finished;
	int drain_result;
};

static void virtio_vas_irq(struct uk_blkdev *dev, uint16_t queue, void *arg)
{
	struct virtio_vas_irq_probe *probe = arg;

	probe->observed = uk_vas_get_active();
	probe->drain_result = uk_blkdev_queue_finish_reqs(dev, queue);
	__atomic_store_n(&probe->finished, true, __ATOMIC_RELEASE);
}

static void virtio_wait_for_irq(struct virtio_vas_irq_probe *probe)
{
	__nsec stop = ukplat_monotonic_clock() + 5000000000ULL;

	/* Yielding could let the IRQ run in another VAS. */
	while (!__atomic_load_n(&probe->finished, __ATOMIC_ACQUIRE)) {
		if (unlikely(ukplat_monotonic_clock() >= stop))
			UK_CRASH("Virtio address-space test timed out\n");
		uk_arch_spinwait();
	}
}

UK_TESTCASE(virtio_vas, interrupt_in_another_vas)
{
	struct virtio_vas_irq_probe probe = { 0 };
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_thread *thread = uk_thread_current();
	struct uk_vas *saved = thread->vas;
	struct uk_blkdev *dev = uk_blkdev_get(0);
	const struct uk_blkdev_conf conf = { .nb_queues = 1 };
	struct uk_blkdev_queue_conf queue = {
		.a = uk_alloc_get_default(),
		.callback = virtio_vas_irq,
		.callback_cookie = &probe,
	};
	struct uk_blkdev_queue_info info;
	struct uk_vas *creator, *receiver;
	const char *name = dev ? uk_blkdev_drv_name_get(dev) : NULL;
	unsigned long irqf;
	void *buffer = NULL;
	__sz sector_size;
	int rc;

	/* The fixture supplies an unused virtio-blk device in slot zero. */
	if (!name || strcmp(name, "virtio-blk") ||
	    uk_blkdev_state_get(dev) != UK_BLKDEV_UNCONFIGURED)
		return;
	UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
	if (!kernel || uk_vas_get_active() != kernel)
		return;
	rc = uk_vas_create_process(kernel->a, &creator);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vas_create_process(kernel->a, &receiver);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_creator;
	rc = uk_thread_set_vas(thread, creator);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_receiver;

	rc = uk_blkdev_configure(dev, &conf);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto restore;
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
	rc = uk_blkdev_queue_intr_enable(dev, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto stop;

	sector_size = uk_blkdev_ssize(dev);
	buffer = uk_memalign(queue.a, UK_PAGING_PAGE_SIZE, sector_size);
	UK_TEST_EXPECT_NOT_NULL(buffer);
	if (!buffer)
		goto stop;
	memset(buffer, 0, sector_size);
	uk_blkreq_init(&probe.request, UK_BLKREQ_READ, 0, 1,
		       buffer, NULL, NULL);

	/* Keep the IRQ pending until the receiver is active on this CPU. */
	irqf = uk_lcpu_save_irqf();
	rc = uk_blkdev_queue_submit_one(dev, 0, &probe.request);
	if (uk_blkdev_status_successful(rc) &&
	    unlikely(uk_vas_set_active(receiver)))
		UK_CRASH("Cannot activate virtio IRQ receiver\n");
	uk_lcpu_restore_irqf(irqf);
	UK_TEST_EXPECT(uk_blkdev_status_successful(rc));
	if (uk_blkdev_status_successful(rc)) {
		virtio_wait_for_irq(&probe);
		UK_TEST_EXPECT_PTR_EQ(probe.observed, receiver);
		UK_TEST_EXPECT_ZERO(probe.drain_result);
		UK_TEST_EXPECT(uk_blkreq_is_done(&probe.request));
		UK_TEST_EXPECT_ZERO(probe.request.result);
	}
	uk_free(queue.a, buffer);
stop:
	uk_blkdev_queue_intr_disable(dev, 0);
	if (uk_blkdev_stop(dev))
		UK_CRASH("Cannot stop virtio IRQ test device\n");
unconfigure_queue:
	if (uk_blkdev_queue_unconfigure(dev, 0))
		UK_CRASH("Cannot remove virtio IRQ test queue\n");
unconfigure:
	UK_TEST_EXPECT_ZERO(uk_blkdev_unconfigure(dev));
restore:
	if (uk_thread_set_vas(thread, saved))
		UK_CRASH("Cannot restore VAS after virtio IRQ test\n");
put_receiver:
	uk_vas_put(receiver);
put_creator:
	uk_vas_put(creator);
}

/* Run before the legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(virtio_vas, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
