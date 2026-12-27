/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <uk/crash.h>
#include <uk/lcpu.h>
#include <uk/nofault.h>
#include <uk/pcpuvar.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/sched.h>
#include <uk/test.h>
#include <uk/vmem.h>

struct thread_vas_probe {
	struct uk_vas vas;
	struct uk_pagetable pt;
	__vaddr_t address;
	__u64 marker;
	bool done;
	bool isolated;
	bool remained_absent;
	__sz without_paging;
	__sz with_paging;
};

static int probe_init(struct thread_vas_probe *probe, struct uk_vas *kernel)
{
	int rc;

	rc = uk_paging_pt_clone_shared(&probe->pt, kernel->pt, 0,
				       UK_VAS_KERNEL_END);
	if (rc)
		return rc;
	rc = uk_vas_init(&probe->vas, &probe->pt, kernel->a);
	if (rc)
		uk_paging_pt_free(&probe->pt, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
	return rc;
}

static int probe_fini(struct thread_vas_probe *probe)
{
	uk_vas_destroy(&probe->vas);
	return uk_paging_pt_free(&probe->pt, UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
}

struct lifetime_probe {
	struct thread_vas_probe mapping;
	struct uk_alloc stack_allocator;
	struct uk_alloc *backing;
	bool reached_worker;
	bool reached_dtor;
	bool stack_freed;
	bool release_after_stack;
	unsigned int releases;
	int free_result;
};

static void *lifetime_stack_alloc(struct uk_alloc *a, __sz align, __sz size)
{
	struct lifetime_probe *probe;

	probe = __containerof(a, struct lifetime_probe, stack_allocator);
	return uk_memalign(probe->backing, align, size);
}

static void lifetime_stack_free(struct uk_alloc *a, void *ptr)
{
	struct lifetime_probe *probe;

	probe = __containerof(a, struct lifetime_probe, stack_allocator);
	uk_free(probe->backing, ptr);
	probe->stack_freed = true;
}

static void lifetime_thread(void *arg) __noreturn;
static void lifetime_thread(void *arg)
{
	struct lifetime_probe *probe = arg;

	probe->reached_worker = uk_vas_get_active() == &probe->mapping.vas &&
				!probe->releases;
	uk_thread_exit();
}

static void lifetime_dtor(struct uk_thread *thread)
{
	struct lifetime_probe *probe = thread->priv;

	probe->reached_dtor = uk_thread_current() != thread &&
			      !probe->stack_freed && !probe->releases &&
			      uk_thread_set_vas(thread, NULL) == -ESRCH;
}

static void lifetime_release(struct uk_vas *vas)
{
	struct thread_vas_probe *mapping;
	struct lifetime_probe *probe;

	mapping = __containerof(vas, struct thread_vas_probe, vas);
	probe = __containerof(mapping, struct lifetime_probe, mapping);
	probe->release_after_stack = probe->stack_freed &&
				     !uk_lcpu_irqs_disabled() &&
				     uk_vas_get_active() != vas;
	probe->free_result = probe_fini(mapping);
	probe->releases++;
	__atomic_store_n(&mapping->done, true, __ATOMIC_RELEASE);
}

static void probe_finish(struct uk_thread *thread __unused, void *arg)
{
	struct thread_vas_probe *probe = arg;

	/* The borrowing thread has left its address space and stack. */
	__atomic_store_n(&probe->done, true, __ATOMIC_RELEASE);
}

static void private_page_probe(void *arg) __noreturn;
static void private_page_probe(void *arg)
{
	struct thread_vas_probe *probe = arg;
	__u64 *word = (__u64 *)probe->address;
	__u64 value = 0;

	probe->isolated = uk_vas_get_active() == &probe->vas &&
			  uk_paging_pt_get_active() == &probe->pt &&
			  uk_nofault_try_read(value, word) && value == 0 &&
			  uk_nofault_try_write(probe->marker, word);
	uk_sched_yield();
	probe->isolated = probe->isolated &&
			  uk_vas_get_active() == &probe->vas &&
			  uk_nofault_try_read(value, word) &&
			  value == probe->marker;
	uk_sched_thread_exit2(probe_finish, probe);
}

static void kernel_fault_probe(void *arg) __noreturn;
static void kernel_fault_probe(void *arg)
{
	struct thread_vas_probe *probe = arg;
	struct uk_vas *kernel = uk_vas_get_kernel();
	__vaddr_t addr = probe->address;
	unsigned int level = UK_PAL_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	probe->isolated = uk_vas_get_active() == &probe->vas;
	probe->without_paging = uk_nofault_probe_r(addr, sizeof(__u64),
						   UK_NOFAULTF_NOPAGING);
	rc = uk_paging_pt_walk(kernel->pt, addr, &level, NULL, &pte);
	probe->remained_absent = !rc && !UK_PAL_PT_Lx_PTE_PRESENT(pte, level);
	probe->with_paging = uk_nofault_probe_r(addr, sizeof(__u64), 0);
	uk_sched_thread_exit2(probe_finish, probe);
}

static int probe_start(struct thread_vas_probe *probe, struct uk_sched *sched,
		       uk_thread_fn1_t run)
{
	struct uk_thread *t;
	int rc;

	t = uk_thread_create_fn1(sched->a, run, probe, sched->a_stack, 0,
				 sched->a_auxstack, 0, sched->a_uktls, false,
				 "thread-vas-test", NULL, NULL);
	if (!t)
		return -ENOMEM;
	rc = uk_thread_set_vas(t, &probe->vas);
	if (!rc)
		rc = uk_sched_thread_add(sched, t);
	if (rc)
		uk_thread_release(t);
	return rc;
}

static void probe_wait(struct thread_vas_probe *probe)
{
	__nsec stop = ukplat_monotonic_clock() + 5000000000ULL;

	while (!__atomic_load_n(&probe->done, __ATOMIC_ACQUIRE)) {
		if (unlikely(ukplat_monotonic_clock() >= stop))
			UK_CRASH("Address-space test did not complete\n");
		/* On UP the legacy collector runs from the idle thread. */
		uk_sched_thread_sleep(1000000ULL);
	}
}

UK_TESTCASE(thread_vas, switch_private_pages)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_sched *sched = uk_sched_current();
	struct thread_vas_probe probes[2] = { 0 };
	unsigned int initialized = 0, started = 0, idx;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
	if (!kernel || uk_vas_get_active() != kernel)
		return;
	for (idx = 0; idx < ARRAY_SIZE(probes); idx++) {
		struct thread_vas_probe *probe = &probes[idx];

		rc = probe_init(probe, kernel);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto finish;
		initialized++;
		probe->address = UK_VAS_KERNEL_END;
		probe->marker = idx + 1;
		rc = uk_vma_map_anon(&probe->vas, &probe->address,
				     UK_PAGING_PAGE_SIZE, rw,
				     UK_VMA_MAP_POPULATE, NULL);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto finish;
	}
	UK_TEST_EXPECT(probes[0].address == probes[1].address);
	for (idx = 0; idx < ARRAY_SIZE(probes); idx++) {
		rc = probe_start(&probes[idx], sched, private_page_probe);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto finish;
		started++;
	}
finish:
	for (idx = 0; idx < started; idx++) {
		probe_wait(&probes[idx]);
		UK_TEST_EXPECT(probes[idx].isolated);
	}
	UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
	for (idx = 0; idx < initialized; idx++)
		UK_TEST_EXPECT_ZERO(probe_fini(&probes[idx]));
}

UK_TESTCASE(thread_vas, nofault_shared_kernel_page)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct thread_vas_probe probe = { .address = UK_PAGING_VADDR_ANY };
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
	if (!kernel || uk_vas_get_active() != kernel)
		return;
	rc = probe_init(&probe, kernel);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map_anon(kernel, &probe.address, UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_vas;
	UK_TEST_EXPECT(probe.address < UK_VAS_KERNEL_END);
	if (probe.address >= UK_VAS_KERNEL_END)
		goto unmap;
	rc = probe_start(&probe, uk_sched_current(), kernel_fault_probe);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc) {
		probe_wait(&probe);
		UK_TEST_EXPECT(probe.isolated);
		UK_TEST_EXPECT_ZERO(probe.without_paging);
		UK_TEST_EXPECT(probe.remained_absent);
		UK_TEST_EXPECT_SNUM_EQ(probe.with_paging, sizeof(__u64));
	}
unmap:
	UK_TEST_EXPECT_ZERO(uk_vma_unmap(kernel, probe.address,
					 UK_PAGING_PAGE_SIZE, 0));
free_vas:
	UK_TEST_EXPECT_ZERO(probe_fini(&probe));
}

UK_TESTCASE(thread_vas, release_owned_vas_after_stack)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_sched *sched = uk_sched_current();
	struct lifetime_probe probe = {
		.stack_allocator = {
			.memalign = lifetime_stack_alloc,
			.free = lifetime_stack_free,
		},
		.backing = sched->a_stack,
	};
	struct uk_vas *vas = &probe.mapping.vas;
	struct uk_thread *thread;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	if (!kernel)
		return;
	rc = uk_paging_pt_clone_shared(&probe.mapping.pt, kernel->pt, 0,
				       UK_VAS_KERNEL_END);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vas_init_owned(vas, &probe.mapping.pt, kernel->a,
			       lifetime_release);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc) {
		rc = uk_paging_pt_free(&probe.mapping.pt,
				       UK_PAGING_PAGE_FLAG_KEEP_FRAMES);
		UK_TEST_EXPECT_ZERO(rc);
		return;
	}

	thread = uk_thread_create_fn1(sched->a, lifetime_thread, &probe,
				      &probe.stack_allocator, STACK_SIZE,
				      sched->a_auxstack, AUXSTACK_SIZE,
				      sched->a_uktls, false, "vas-lifetime",
				      &probe, lifetime_dtor);
	UK_TEST_EXPECT_NOT_NULL(thread);
	if (!thread)
		goto put;
	rc = uk_thread_set_vas(thread, vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (!rc) {
		UK_TEST_EXPECT_ZERO(uk_thread_set_vas(thread, vas));
		rc = uk_sched_thread_add(sched, thread);
		UK_TEST_EXPECT_ZERO(rc);
	}
	if (rc) {
		uk_thread_release(thread);
		goto put;
	}
	UK_TEST_EXPECT_ZERO(uk_thread_set_vas(thread, vas));
	UK_TEST_EXPECT_SNUM_EQ(uk_thread_set_vas(thread, NULL), -EBUSY);
	uk_vas_put(vas);
	UK_TEST_EXPECT_ZERO(probe.releases);
	probe_wait(&probe.mapping);
	UK_TEST_EXPECT(probe.reached_worker);
	UK_TEST_EXPECT(probe.reached_dtor);
	UK_TEST_EXPECT(probe.release_after_stack);
	UK_TEST_EXPECT_SNUM_EQ(probe.releases, 1);
	UK_TEST_EXPECT_ZERO(probe.free_result);
	return;

put:
	uk_vas_put(vas);
}

static void leave_probe(void *arg)
{
	struct thread_vas_probe *probe = arg;
	__u64 *word = (__u64 *)probe->address;
	__u64 value = 0;

	/* The page only exists in the address space of the thread. */
	probe->isolated = uk_vas_get_active() == &probe->vas &&
			  uk_nofault_try_read(value, word) &&
			  value == probe->marker &&
			  uk_nofault_try_write(++probe->marker, word);
	__atomic_store_n(&probe->done, true, __ATOMIC_RELEASE);
}

static void leave_self_exit(void *arg) __noreturn;
static void leave_self_exit(void *arg)
{
	uk_thread_set_leave_fn(uk_thread_current(), leave_probe, arg);
	uk_thread_exit();
}

static void leave_block(void *arg) __noreturn;
static void leave_block(void *arg)
{
	uk_thread_set_leave_fn(uk_thread_current(), leave_probe, arg);
	uk_thread_block(uk_thread_current());
	uk_sched_yield();
	UK_CRASH("Resumed a blocked thread\n");
}

UK_TESTCASE(thread_vas, leave_function_in_thread_vas)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const uk_thread_fn1_t run[] = {
		leave_self_exit,	/* never starts */
		leave_self_exit,	/* exits on its own */
		leave_block,		/* is terminated */
	};
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct uk_sched *sched = uk_sched_current();
	struct thread_vas_probe probe = { .address = UK_VAS_KERNEL_END };
	struct uk_thread *t;
	unsigned int idx;
	int rc;

	UK_TEST_EXPECT_NOT_NULL(kernel);
	if (!kernel)
		return;
	rc = probe_init(&probe, kernel);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map_anon(&probe.vas, &probe.address, UK_PAGING_PAGE_SIZE,
			     rw, UK_VMA_MAP_POPULATE, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_vas;
	for (idx = 0; idx < ARRAY_SIZE(run); idx++) {
		probe.done = false;
		probe.isolated = false;
		t = uk_thread_create_fn1(sched->a, run[idx], &probe,
					 sched->a_stack, 0, sched->a_auxstack,
					 0, sched->a_uktls, false,
					 "leave-fn-test", NULL, NULL);
		UK_TEST_EXPECT_NOT_NULL(t);
		if (!t)
			goto free_vas;
		rc = uk_thread_set_vas(t, &probe.vas);
		UK_TEST_EXPECT_ZERO(rc);
		if (!rc && idx) {
			rc = uk_sched_thread_add(sched, t);
			UK_TEST_EXPECT_ZERO(rc);
		}
		if (rc) {
			uk_thread_release(t);
			goto free_vas;
		}
		if (!idx) {
			uk_thread_set_leave_fn(t, leave_probe, &probe);
			uk_thread_release(t);
		} else if (run[idx] == leave_block) {
			while (uk_thread_is_runnable(t))
				uk_sched_yield();
			UK_TEST_EXPECT(!probe.done);
			uk_sched_thread_terminate(t);
		}
		probe_wait(&probe);
		UK_TEST_EXPECT(probe.isolated);
		UK_TEST_EXPECT_PTR_EQ(uk_vas_get_active(), kernel);
		UK_TEST_EXPECT_SNUM_EQ(probe.marker, idx + 1);
	}
free_vas:
	UK_TEST_EXPECT_ZERO(probe_fini(&probe));
}

/* Run before the legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(thread_vas, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
