/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <time.h>
#include <linux/futex.h>
#include <uk/arch/types.h>
#include <uk/atomic.h>
#include <uk/crash.h>
#include <uk/essentials.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/vmem.h>
#include <uk/vmem/process.h>

/* Address of the futexes, which every test address space maps. */
#define FUTEX_VADDR UK_VAS_PROCESS_BASE

struct futex_waiter {
	struct uk_vas *vas;
	struct uk_thread *thread;
	__u32 *uaddr;
	int futex_op;
	int rc;
};

/* Create an address space with a page of zeroed private memory. */
static int futex_vas_create(struct uk_vas **out)
{
	__vaddr_t vaddr = FUTEX_VADDR;
	int rc;

	rc = uk_vas_create_process(uk_vas_get_kernel()->a, out);
	if (rc)
		return rc;
	rc = uk_vma_map_anon(*out, &vaddr, UK_PAGING_PAGE_SIZE,
			     UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL);
	if (rc)
		uk_vas_put(*out);
	return rc;
}

static struct uk_vas *futex_vas_enter(struct uk_vas *vas)
{
	struct uk_vas *prev = uk_vas_get_active();

	if (unlikely(uk_vas_set_active(vas)))
		UK_CRASH("Cannot activate the address space\n");
	return prev;
}

/* Wake all threads that wait for the futex in the given address space. */
static int futex_vas_wake(struct uk_vas *vas, __u32 *uaddr, int futex_op)
{
	struct uk_vas *prev = futex_vas_enter(vas);
	int rc = uk_syscall_r(SYS_futex, uaddr, futex_op, INT_MAX, NULL, NULL,
			      0);

	futex_vas_enter(prev);
	return rc;
}

static void futex_waiter_run(void *arg) __noreturn;
static void futex_waiter_run(void *arg)
{
	/* A lost wake must not block the tests forever. */
	const struct timespec timeout = { .tv_sec = 10 };
	struct futex_waiter *waiter = arg;

	waiter->rc = uk_syscall_r(SYS_futex, waiter->uaddr, waiter->futex_op,
				  0, &timeout, NULL, 0);
	uk_sched_thread_exit();
}

static void futex_waiter_finish(struct uk_thread *thread)
{
	struct futex_waiter *waiter = thread->priv;

	uk_store_n(&waiter->thread, NULL);
}

/* Start a thread in the address space and return when it waits. */
static int futex_waiter_start(struct futex_waiter *waiter, struct uk_vas *vas,
			      __u32 *uaddr, int futex_op)
{
	struct uk_sched *sched = uk_sched_current();
	struct uk_thread *thread;
	int rc;

	*waiter = (struct futex_waiter) {
		.vas = vas,
		.uaddr = uaddr,
		.futex_op = futex_op,
		.rc = -EINPROGRESS,
	};
	thread = uk_thread_create_fn1(sched->a, futex_waiter_run, waiter,
				      sched->a_stack, 0, sched->a_auxstack, 0,
				      sched->a_uktls, false, "futex-waiter",
				      waiter, futex_waiter_finish);
	if (!thread)
		return -ENOMEM;
	waiter->thread = thread;
	rc = uk_thread_set_vas(thread, vas);
	if (!rc)
		rc = uk_sched_thread_add(sched, thread);
	if (rc) {
		uk_thread_release(thread);
		return rc;
	}
	while (uk_load_n(&waiter->thread) && uk_thread_is_runnable(thread))
		uk_sched_yield();
	return uk_load_n(&waiter->thread) ? 0 : -ECANCELED;
}

/* Return true if the thread is still blocked in the system call. */
static bool futex_waiter_waits(struct futex_waiter *waiter)
{
	uk_sched_yield();
	return uk_load_n(&waiter->thread) &&
	       uk_load_n(&waiter->rc) == -EINPROGRESS;
}

/* Wait for the end of the thread and return the result of the system call. */
static int futex_waiter_join(struct futex_waiter *waiter)
{
	while (uk_load_n(&waiter->thread))
		uk_sched_yield();
	return waiter->rc;
}

UK_TESTCASE(posix_futex_vas, same_address_in_two_address_spaces)
{
	__u32 *const uaddr = (__u32 *)FUTEX_VADDR;
	struct uk_vas *kernel = uk_vas_get_kernel();
	struct futex_waiter wa, wb;
	struct uk_vas *a, *b;
	int rc;

	rc = futex_vas_create(&a);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = futex_vas_create(&b);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_a;
	rc = futex_waiter_start(&wa, a, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_b;
	rc = futex_waiter_start(&wb, b, uaddr, FUTEX_WAIT_PRIVATE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto join_a;

	/* The address is not mapped in the kernel address space. */
	UK_TEST_EXPECT_ZERO(futex_vas_wake(kernel, uaddr, FUTEX_WAKE));
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(b, uaddr,
					      FUTEX_WAKE_PRIVATE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wb));
	UK_TEST_EXPECT(futex_waiter_waits(&wa));
join_a:
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(a, uaddr, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wa));
put_b:
	uk_vas_put(b);
put_a:
	uk_vas_put(a);
}

UK_TESTCASE(posix_futex_vas, kernel_memory_in_all_address_spaces)
{
	struct uk_vas *kernel = uk_vas_get_kernel();
	static __u32 word;
	struct futex_waiter wa, wk;
	struct uk_vas *a;
	int rc;

	rc = futex_vas_create(&a);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = futex_waiter_start(&wa, a, &word, FUTEX_WAIT_PRIVATE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_vas;
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(kernel, &word,
					      FUTEX_WAKE_PRIVATE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wa));

	rc = futex_waiter_start(&wk, kernel, &word, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_vas;
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(a, &word, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wk));
put_vas:
	uk_vas_put(a);
}

UK_TESTCASE(posix_futex_vas, requeue_in_one_address_space)
{
	__u32 *const uaddr = (__u32 *)FUTEX_VADDR;
	__u32 *const uaddr2 = uaddr + 1;
	struct futex_waiter wa, wa2, wb;
	struct uk_vas *a, *b;
	struct uk_vas *prev;
	int rc;

	rc = futex_vas_create(&a);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = futex_vas_create(&b);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_a;
	rc = futex_waiter_start(&wb, b, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_b;
	rc = futex_waiter_start(&wa, a, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto join_b;
	rc = futex_waiter_start(&wa2, a, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto join_a;

	/* Wake the first thread of the address space and move the second. */
	prev = futex_vas_enter(a);
	rc = uk_syscall_r(SYS_futex, uaddr, FUTEX_CMP_REQUEUE, 1, INT_MAX,
			  uaddr2, 0);
	futex_vas_enter(prev);
	UK_TEST_EXPECT_SNUM_EQ(rc, 2);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wa));

	UK_TEST_EXPECT_ZERO(futex_vas_wake(b, uaddr2, FUTEX_WAKE));
	UK_TEST_EXPECT_ZERO(futex_vas_wake(a, uaddr, FUTEX_WAKE));
	UK_TEST_EXPECT(futex_waiter_waits(&wa2));
	UK_TEST_EXPECT(futex_waiter_waits(&wb));
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(a, uaddr2, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wa2));
	goto join_b;

join_a:
	futex_vas_wake(a, uaddr, FUTEX_WAKE);
	futex_waiter_join(&wa);
join_b:
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(b, uaddr, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&wb));
put_b:
	uk_vas_put(b);
put_a:
	uk_vas_put(a);
}

#if CONFIG_LIBUKVMEM_ANON_COW
UK_TESTCASE(posix_futex_vas, shared_memory_after_clone)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	__vaddr_t shared = UK_PAGING_VADDR_ANY;
	__vaddr_t private = UK_PAGING_VADDR_ANY;
	struct uk_vas *src, *dst;
	struct futex_waiter w;
	__u32 *uaddr;
	int rc;

	rc = uk_vas_create_process(uk_vas_get_kernel()->a, &src);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_vma_map(src, &shared, UK_PAGING_PAGE_SIZE, rw, 0, NULL,
			&uk_vma_shared_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = uk_vma_map(src, &private, UK_PAGING_PAGE_SIZE, rw, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;
	rc = uk_vas_clone_process(src, &dst);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_src;

	uaddr = (__u32 *)shared;
	rc = futex_waiter_start(&w, src, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_dst;
	UK_TEST_EXPECT_ZERO(futex_vas_wake(dst, uaddr, FUTEX_WAKE_PRIVATE));
	UK_TEST_EXPECT_ZERO(futex_vas_wake(dst, uaddr + 1, FUTEX_WAKE));
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(dst, uaddr, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&w));

	/* The flag restricts the futex to one address space. */
	rc = futex_waiter_start(&w, src, uaddr, FUTEX_WAIT_PRIVATE);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_dst;
	UK_TEST_EXPECT_ZERO(futex_vas_wake(dst, uaddr, FUTEX_WAKE));
	UK_TEST_EXPECT_ZERO(futex_vas_wake(dst, uaddr, FUTEX_WAKE_PRIVATE));
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(src, uaddr, FUTEX_WAKE_PRIVATE),
			       1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&w));

	/* Both address spaces still use the same frame. */
	uaddr = (__u32 *)private;
	rc = futex_waiter_start(&w, src, uaddr, FUTEX_WAIT);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto put_dst;
	UK_TEST_EXPECT_ZERO(futex_vas_wake(dst, uaddr, FUTEX_WAKE));
	UK_TEST_EXPECT_SNUM_EQ(futex_vas_wake(src, uaddr, FUTEX_WAKE), 1);
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&w));
put_dst:
	uk_vas_put(dst);
put_src:
	uk_vas_put(src);
}

/* New shared memory can reuse the allocations of memory that was unmapped. */
UK_TESTCASE(posix_futex_vas, waiter_in_unmapped_memory)
{
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	__vaddr_t vaddr[2] = {
		FUTEX_VADDR, FUTEX_VADDR + UK_PAGING_PAGE_SIZE
	};
	struct futex_waiter w[2];
	struct uk_vas *vas, *prev;
	int i, rc;

	rc = uk_vas_create_process(uk_vas_get_kernel()->a, &vas);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	for (i = 0; i < 2; i++) {
		rc = uk_vma_map(vas, &vaddr[i], UK_PAGING_PAGE_SIZE, rw, 0,
				NULL, &uk_vma_shared_anon_ops, NULL);
		if (!rc)
			rc = futex_waiter_start(&w[i], vas, (__u32 *)vaddr[i],
						FUTEX_WAIT);
		UK_TEST_EXPECT_ZERO(rc);
		if (rc)
			goto wake;
		if (i == 0)
			UK_TEST_EXPECT_ZERO(uk_vma_unmap(vas, vaddr[0],
							 UK_PAGING_PAGE_SIZE,
							 0));
	}

	prev = futex_vas_enter(vas);
	rc = uk_syscall_r(SYS_futex, vaddr[1], FUTEX_WAKE, 1, NULL, NULL, 0);
	futex_vas_enter(prev);
	UK_TEST_EXPECT_SNUM_EQ(rc, 1);
	UK_TEST_EXPECT(futex_waiter_waits(&w[0]));
	UK_TEST_EXPECT_ZERO(futex_waiter_join(&w[1]));
wake:
	/* No futex operation can reach the first thread anymore. */
	if (i > 0) {
		if (futex_waiter_waits(&w[0]))
			uk_thread_wake(w[0].thread);
		UK_TEST_EXPECT_SNUM_EQ(futex_waiter_join(&w[0]), -ETIMEDOUT);
	}
	uk_vas_put(vas);
}
#endif /* CONFIG_LIBUKVMEM_ANON_COW */

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(posix_futex_vas, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
