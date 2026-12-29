/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <fcntl.h>

#include <uk/atomic.h>
#include <uk/essentials.h>
#include <uk/file/nops.h>
#include <uk/plat/time.h>
#include <uk/posix-poll.h>
#include <uk/sched.h>
#include <uk/test.h>

static struct uk_file_state test_state;
static uk_file_refcnt test_ref;
static struct uk_file test_file;

static void test_file_release(const struct uk_file *f __unused,
			      int what __unused)
{
}

static int test_open(uk_pollevent ev)
{
	test_state = UK_FILE_STATE_EVENTS_INIT_VALUE(test_state, ev);
	test_ref = UK_FILE_REFCNT_INIT_VALUE(test_ref);
	test_file = (struct uk_file){
		.refcnt = &test_ref,
		.state = &test_state,
		.ops = &uk_file_nops,
		._release = test_file_release,
	};
	return uk_fdtab_open(&test_file, O_RDWR);
}

/* Wait for input of `fd`, without a timeout if `ts` is NULL */
static int test_epoll(int fd, const struct timespec *ts)
{
	struct epoll_event ev = { .events = EPOLLIN };
	struct uk_file *epf = uk_epollfile_create();
	int rc;

	if (!epf)
		return -ENOMEM;
	rc = uk_sys_epoll_ctl(epf, EPOLL_CTL_ADD, fd, &ev);
	if (!rc)
		rc = uk_sys_epoll_pwait2(epf, &ev, 1, ts, NULL, 0);
	uk_file_release(epf);
	return rc;
}

struct test_interrupter {
	struct uk_thread *target;
	unsigned int done;
};

/* Interrupt the target as soon as it waits */
static void __noreturn test_interrupter_main(void *arg)
{
	struct test_interrupter *i = arg;
	__nsec deadline = ukplat_monotonic_clock() + UKARCH_NSEC_PER_SEC;

	while (!uk_thread_is_interruptible(i->target) &&
	       ukplat_monotonic_clock() < deadline)
		uk_sched_yield();
	uk_thread_interrupt(i->target);
	uk_store_n(&i->done, 1);
	uk_sched_thread_exit();
}

UK_TESTCASE(posix_poll_interrupt, interrupt_ends_wait)
{
	struct test_interrupter i = { .target = uk_thread_current() };
	int fd = test_open(0);

	UK_TEST_ASSERT(uk_sched_thread_create(uk_sched_current(),
					      test_interrupter_main, &i,
					      "poll-test") != NULL);
	UK_TEST_EXPECT_SNUM_EQ(test_epoll(fd, NULL), -EINTR);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(uk_thread_current()));
	while (!uk_load_n(&i.done))
		uk_sched_yield();

	uk_sys_close(fd);
}

UK_TESTCASE(posix_poll_interrupt, pending_interrupt_prevents_wait)
{
	struct uk_thread *self = uk_thread_current();
	int fd = test_open(0);
	struct pollfd p = { .fd = fd, .events = POLLIN };

	uk_thread_interrupt(self);
	UK_TEST_EXPECT_SNUM_EQ(test_epoll(fd, NULL), -EINTR);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(self));

	uk_thread_interrupt(self);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_ppoll(&p, 1, NULL, NULL, 0), -EINTR);
	uk_thread_interrupt(self);
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_pselect(0, NULL, NULL, NULL, NULL, NULL),
			       -EINTR);
	UK_TEST_EXPECT(!uk_thread_is_interrupted(self));

	uk_sys_close(fd);
}

UK_TESTCASE(posix_poll_interrupt, event_goes_before_interrupt)
{
	struct uk_thread *self = uk_thread_current();
	int fd = test_open(EPOLLIN);

	uk_thread_interrupt(self);
	UK_TEST_EXPECT_SNUM_EQ(test_epoll(fd, NULL), 1);
	/* The interruption is still there for the next call */
	UK_TEST_EXPECT(uk_thread_is_interrupted(self));
	uk_thread_clear_interrupted(self);

	uk_sys_close(fd);
}

UK_TESTCASE(posix_poll_interrupt, call_without_wait_is_not_interrupted)
{
	struct uk_thread *self = uk_thread_current();
	struct timespec ts = { 0 };
	int fd = test_open(0);

	uk_thread_interrupt(self);
	UK_TEST_EXPECT_ZERO(test_epoll(fd, &ts));
	UK_TEST_EXPECT(uk_thread_is_interrupted(self));
	uk_thread_clear_interrupted(self);

	uk_sys_close(fd);
}

UK_TESTCASE(posix_poll_interrupt, poll_without_files)
{
	struct timespec ts = { .tv_nsec = 1000000 };

	UK_TEST_EXPECT_ZERO(uk_sys_ppoll(NULL, 0, &ts, NULL, 0));
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_ppoll(NULL, 1, &ts, NULL, 0), -EFAULT);
	uk_thread_interrupt(uk_thread_current());
	UK_TEST_EXPECT_SNUM_EQ(uk_sys_ppoll(NULL, 0, NULL, NULL, 0), -EINTR);
}

uk_testsuite_register(posix_poll_interrupt, NULL);
