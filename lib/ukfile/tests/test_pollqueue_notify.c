/* SPDX-License-Identifier: BSD-3-Clause */

#include <poll.h>
#include <uk/atomic.h>
#include <uk/crash.h>
#include <uk/file.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/semaphore.h>
#include <uk/test.h>

#define NOTIFY_TEST_TIMEOUT 2000000000ULL

struct notify_probe {
	struct uk_file file;
	struct uk_semaphore reaped;
	uk_pollevent levels;
	uk_pollevent result;
	uk_pollevent chained;
	unsigned int calls;
};

static uk_pollevent sample(const struct uk_file *f, uk_pollevent mask)
{
	const struct notify_probe *probe = f->node;

	return uk_load_n(&probe->levels) & mask;
}

static void record_edge(uk_pollevent events, enum uk_poll_chain_op op,
			struct uk_poll_chain *chain)
{
	struct notify_probe *probe = chain->arg;

	if (op == UK_POLL_CHAINOP_SET) {
		probe->chained |= events;
		probe->calls++;
	}
}

static void waiter_reaped(struct uk_thread *thread __unused, void *arg)
{
	struct notify_probe *probe = arg;

	uk_semaphore_up(&probe->reaped);
}

static __noreturn void direct_waiter(void *arg)
{
	struct notify_probe *probe = arg;
	__nsec deadline = ukplat_monotonic_clock() + NOTIFY_TEST_TIMEOUT;

	probe->result = uk_file_poll_until(&probe->file, POLLIN, deadline);
	uk_sched_thread_exit2(waiter_reaped, probe);
}

UK_TESTCASE(pollqueue_notify, levels_wake_waiters_and_edges_reach_chain)
{
	struct uk_file_state state =
		UK_FILE_POLLED_STATE_INIT_VALUE(state, sample);
	struct uk_pollq *q = &state.pollq;
	struct notify_probe probe = {
		.file = { .node = &probe, .state = &state },
	};
	struct uk_poll_chain chain =
		UK_POLL_CHAIN_CALLBACK(POLLIN | POLLOUT, record_edge, &probe);
	struct uk_thread *waiter;
	__nsec deadline;

	uk_semaphore_init(&probe.reaped, 0);
	uk_pollq_register(q, &chain);
	waiter = uk_sched_thread_create(uk_sched_current(), direct_waiter,
					&probe, "polled-notify");
	UK_TEST_EXPECT_NOT_NULL(waiter);
	if (!waiter)
		goto unregister;

	deadline = ukplat_monotonic_clock() + NOTIFY_TEST_TIMEOUT;
	while (!(uk_load_n(&q->waitmask) & POLLIN) &&
	       ukplat_monotonic_clock() < deadline)
		uk_sched_yield();
	UK_TEST_EXPECT(uk_load_n(&q->waitmask) & POLLIN);

	uk_store_n(&probe.levels, POLLIN);
	uk_pollq_notify_polled(q, POLLIN, 0);
	UK_TEST_EXPECT_ZERO(probe.calls);
	if (uk_semaphore_down_to(&probe.reaped, NOTIFY_TEST_TIMEOUT) ==
	    __NSEC_MAX)
		UK_CRASH("Polled notify test waiter did not exit\n");
	UK_TEST_EXPECT_SNUM_EQ(probe.result, POLLIN);

	uk_store_n(&probe.levels, POLLIN | POLLOUT);
	uk_pollq_notify_polled(q, POLLIN | POLLOUT, POLLOUT);
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 1);
	UK_TEST_EXPECT_SNUM_EQ(probe.chained, POLLOUT);

unregister:
	uk_pollq_unregister(q, &chain);
}

uk_testsuite_register(pollqueue_notify, NULL);
