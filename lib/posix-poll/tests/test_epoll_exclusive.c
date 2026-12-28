/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <sys/eventfd.h>
#include <uk/crash.h>
#include <uk/plat/time.h>
#include <uk/posix-eventfd.h>
#include <uk/posix-fdio.h>
#include <uk/posix-fdtab.h>
#include <uk/posix-poll.h>
#include <uk/sched.h>
#include <uk/semaphore.h>
#include <uk/test.h>

#define EPOLL_TEST_TIMEOUT 2000000000ULL

struct wait_probe {
	struct uk_file *ep;
	struct epoll_event event;
	struct uk_semaphore done;
	int result;
};

static void waiter_reaped(struct uk_thread *thread __unused, void *arg)
{
	struct wait_probe *probe = arg;

	uk_semaphore_up(&probe->done);
}

static __noreturn void exclusive_wait(void *arg)
{
	struct wait_probe *probe = arg;

	probe->result = uk_sys_epoll_pwait(probe->ep, &probe->event,
					   1, 1000, NULL, 0);
	uk_sched_thread_exit2(waiter_reaped, probe);
}

static struct uk_file *new_epoll(void)
{
	struct uk_file *ep = uk_epollfile_create();

	if (!ep)
		UK_CRASH("Cannot allocate epoll test instance\n");
	return ep;
}

static int new_eventfd(void)
{
	int fd = uk_sys_eventfd(0, EFD_NONBLOCK);

	if (fd < 0)
		UK_CRASH("Cannot allocate epoll test eventfd\n");
	return fd;
}

static ssize_t eventfd_transfer(int fd, bool write)
{
	struct uk_ofile *of = uk_fdtab_get(fd);
	__u64 value = 1;
	ssize_t ret;

	if (!of)
		UK_CRASH("Cannot get epoll test eventfd\n");
	ret = write ? uk_sys_write(of, &value, sizeof(value)) :
		      uk_sys_read(of, &value, sizeof(value));
	uk_ofile_release(of);
	return ret;
}

static bool wait_registered(struct uk_pollq *q)
{
	unsigned long flags;
	bool registered;

	ukplat_spin_lock_irqsave(&q->waitq.lock, flags);
	registered = !uk_waitq_empty(&q->waitq);
	ukplat_spin_unlock_irqrestore(&q->waitq.lock, flags);
	return registered;
}

static bool start_wait(struct wait_probe *probe)
{
	__nsec deadline = ukplat_monotonic_clock() + EPOLL_TEST_TIMEOUT;
	struct uk_pollq *q = &probe->ep->state->pollq;

	uk_semaphore_init(&probe->done, 0);
	if (!uk_sched_thread_create(uk_sched_current(), exclusive_wait,
				    probe, "epoll-exclusive"))
		UK_CRASH("Cannot create epoll test waiter\n");

	while (!wait_registered(q) && ukplat_monotonic_clock() < deadline)
		uk_sched_yield();
	return wait_registered(q);
}

static void finish_wait(struct wait_probe *probe)
{
	if (uk_semaphore_down_to(&probe->done, EPOLL_TEST_TIMEOUT) ==
	    __NSEC_MAX)
		UK_CRASH("Epoll test waiter did not exit\n");
}

UK_TESTCASE(epoll_exclusive, ignores_a_timed_out_wait_ticket)
{
	struct uk_file *idle = new_epoll(), *active = new_epoll();
	struct wait_probe probe = { .ep = active };
	struct epoll_event event = { .events = EPOLLIN | EPOLLEXCLUSIVE |
					       EPOLLET };
	int fd = new_eventfd();

	event.data.u64 = 10;
	UK_TEST_EXPECT_ZERO(uk_sys_epoll_ctl(idle, EPOLL_CTL_ADD, fd, &event));
	event.data.u64 = 20;
	UK_TEST_EXPECT_ZERO(uk_sys_epoll_ctl(active, EPOLL_CTL_ADD, fd,
					     &event));
	UK_TEST_EXPECT_ZERO(uk_sys_epoll_pwait(idle, &event, 1, 10, NULL, 0));

	UK_TEST_EXPECT(start_wait(&probe));
	UK_TEST_EXPECT_SNUM_EQ(eventfd_transfer(fd, true), sizeof(__u64));
	finish_wait(&probe);
	UK_TEST_EXPECT_SNUM_EQ(probe.result, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.event.data.u64, 20);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_epoll_pwait(idle, &event, 1, 0, NULL, 0),
			       1);
	UK_TEST_EXPECT_SNUM_EQ(event.data.u64, 10);
	uk_file_release(active);
	uk_file_release(idle);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

UK_TESTCASE(epoll_exclusive, wakes_one_exclusive_and_all_normal_waiters)
{
	struct epoll_event event = { .events = EPOLLIN | EPOLLET |
					       EPOLLEXCLUSIVE };
	struct wait_probe probes[3] = { 0 };
	int fd = new_eventfd();

	for (unsigned int i = 0; i < ARRAY_SIZE(probes); i++) {
		int rc;

		probes[i].ep = new_epoll();
		if (i == 2)
			event.events &= ~EPOLLEXCLUSIVE;
		rc = uk_sys_epoll_ctl(probes[i].ep, EPOLL_CTL_ADD, fd, &event);
		UK_TEST_EXPECT_ZERO(rc);
	}
	for (unsigned int round = 0; round < 2; round++) {
		for (unsigned int i = 0; i < ARRAY_SIZE(probes); i++)
			UK_TEST_EXPECT(start_wait(&probes[i]));
		UK_TEST_EXPECT_SNUM_EQ(eventfd_transfer(fd, true),
				       sizeof(__u64));
		for (unsigned int i = 0; i < ARRAY_SIZE(probes); i++)
			finish_wait(&probes[i]);
		UK_TEST_EXPECT_SNUM_EQ(probes[round].result, 1);
		UK_TEST_EXPECT_ZERO(probes[1 - round].result);
		UK_TEST_EXPECT_SNUM_EQ(probes[2].result, 1);
		UK_TEST_EXPECT_SNUM_EQ(eventfd_transfer(fd, false),
				       sizeof(__u64));
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(probes); i++)
		uk_file_release(probes[i].ep);
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
}

UK_TESTCASE(epoll_exclusive, validates_add_mod_and_del)
{
	struct uk_file *ep = new_epoll();
	struct epoll_event event = { .events = EPOLLIN | EPOLLEXCLUSIVE |
					       EPOLLONESHOT };
	int fd = new_eventfd();
	int nested = uk_sys_epoll_create(0);

	if (nested < 0)
		UK_CRASH("Cannot allocate nested epoll test instance\n");
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event),
			       -EINVAL);
	event.events = EPOLLIN | EPOLLEXCLUSIVE;
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_epoll_ctl(ep, EPOLL_CTL_ADD, nested,
						&event), -EINVAL);
	UK_TEST_EXPECT_ZERO(uk_sys_epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event));
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_epoll_ctl(ep, EPOLL_CTL_MOD, fd, &event),
			       -EINVAL);
	event.events = EPOLLIN;
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_epoll_ctl(ep, EPOLL_CTL_MOD, fd, &event),
			       -EINVAL);
	UK_TEST_EXPECT_ZERO(uk_sys_epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL));
	UK_TEST_EXPECT_ZERO(uk_sys_close(nested));
	UK_TEST_EXPECT_ZERO(uk_sys_close(fd));
	uk_file_release(ep);
}

uk_testsuite_register(epoll_exclusive, NULL);
