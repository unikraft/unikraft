/* SPDX-License-Identifier: BSD-3-Clause */

#include <stdbool.h>

#include <uk/crash.h>
#include <uk/mutex.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/semaphore.h>
#include <uk/test.h>

#define OWNER_TEST_TIMEOUT 2000000000ULL

struct owner_probe {
	struct uk_mutex mutex;
	struct uk_semaphore acquired;
	struct uk_semaphore release;
	struct uk_semaphore reaped;
};

static void owner_reaped(struct uk_thread *thread __unused, void *arg)
{
	struct owner_probe *probe = arg;

	uk_semaphore_up(&probe->reaped);
}

static __noreturn void owner_worker(void *arg)
{
	struct owner_probe *probe = arg;

	uk_mutex_lock(&probe->mutex);
	uk_semaphore_up(&probe->acquired);
	uk_semaphore_down(&probe->release);
	uk_mutex_unlock(&probe->mutex);
	uk_sched_thread_exit2(owner_reaped, probe);
}

UK_TESTCASE(mutex_owner, snapshots_contended_owner_and_handoff)
{
	struct uk_thread *current = uk_thread_current(), *worker;
	struct owner_probe probe;
	__nsec deadline;
	bool contested;
	bool acquired;

	uk_mutex_init(&probe.mutex);
	uk_semaphore_init(&probe.acquired, 0);
	uk_semaphore_init(&probe.release, 0);
	uk_semaphore_init(&probe.reaped, 0);

	UK_TEST_EXPECT_PTR_EQ(uk_mutex_owner_snapshot(&probe.mutex), NULL);
	uk_mutex_lock(&probe.mutex);
	UK_TEST_EXPECT_PTR_EQ(uk_mutex_owner_snapshot(&probe.mutex), current);

	worker = uk_sched_thread_create(uk_sched_current(), owner_worker,
					&probe, "mutex-owner");
	UK_TEST_EXPECT_NOT_NULL(worker);
	if (!worker) {
		uk_mutex_unlock(&probe.mutex);
		return;
	}

	deadline = ukplat_monotonic_clock() + OWNER_TEST_TIMEOUT;
	do {
		uk_sched_yield();
		contested = __atomic_load_n(&probe.mutex.lock,
					    __ATOMIC_RELAXED) &
			    _UK_MUTEX_CONTESTED;
	} while (!contested && ukplat_monotonic_clock() < deadline);
	UK_TEST_EXPECT(contested);
	UK_TEST_EXPECT_PTR_EQ(uk_mutex_owner_snapshot(&probe.mutex), current);
	uk_mutex_unlock(&probe.mutex);

	acquired = uk_semaphore_down_to(&probe.acquired, OWNER_TEST_TIMEOUT) !=
		   __NSEC_MAX;
	UK_TEST_EXPECT(acquired);
	UK_TEST_EXPECT_PTR_EQ(uk_mutex_owner_snapshot(&probe.mutex), worker);
	UK_TEST_EXPECT(!uk_mutex_is_locked(&probe.mutex));
	uk_semaphore_up(&probe.release);

	if (uk_semaphore_down_to(&probe.reaped, OWNER_TEST_TIMEOUT) ==
	    __NSEC_MAX)
		UK_CRASH("Mutex owner test worker did not exit\n");
	UK_TEST_EXPECT_PTR_EQ(uk_mutex_owner_snapshot(&probe.mutex), NULL);
}

uk_testsuite_register(mutex_owner, NULL);
