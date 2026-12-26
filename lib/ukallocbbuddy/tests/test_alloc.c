/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>

#include <uk/allocbbuddy.h>
#include <uk/allocpool.h>
#include <uk/allocregion.h>
#include <uk/arch/ctx.h>
#include <uk/arch/tls.h>
#include <uk/arch/util.h>
#include <uk/fallocbuddy.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/test.h>

#define CELL_SIZE	64
#define TEST_CPUS	4
#define ROUNDS		256
#define WAIT_NS		((__nsec)5000000000ULL)
#define STACK_SIZE	(64 * 1024)
#define TLS_SIZE	(16 * 1024)
#define TLS_ALIGN	64
#define FRAME_COUNT	64
#define FRAME_BASE	((__paddr_t)0x1000000)
#define PAGE_SIZE	UK_PAGING_PAGE_SIZE

static unsigned char buddy_arena[64 * PAGE_SIZE] __align(PAGE_SIZE);
static unsigned char pool_arena[128 * CELL_SIZE] __align(CELL_SIZE);
static unsigned char region_arena[2 * TEST_CPUS * ROUNDS * CELL_SIZE]
	__align(CELL_SIZE);
static unsigned char frame_arena[FRAME_COUNT * PAGE_SIZE] __align(PAGE_SIZE);
static unsigned char frame_metadata[64 * 1024] __align(PAGE_SIZE);
static unsigned char frame_allocator[PAGE_SIZE] __align(PAGE_SIZE);
static unsigned char stacks[TEST_CPUS - 1][STACK_SIZE]
	__align(UKARCH_SP_ALIGN);
static unsigned char auxstacks[TEST_CPUS - 1][STACK_SIZE]
	__align(UKARCH_AUXSP_ALIGN);
static unsigned char tls[TEST_CPUS - 1][TLS_SIZE] __align(TLS_ALIGN);

static struct uk_alloc *buddy;
static struct uk_allocpool *pool;
static struct uk_allocregion *region;
static struct uk_falloc *frames;
static unsigned char buddy_live[sizeof(buddy_arena) / PAGE_SIZE];
static unsigned char pool_live[sizeof(pool_arena) / CELL_SIZE];
static unsigned char region_live[sizeof(region_arena) / CELL_SIZE];
static unsigned char frame_live[FRAME_COUNT];
static unsigned int workers_ready;
static unsigned int start_workers;
static int results[TEST_CPUS];

static int slot_claim(unsigned char *live, size_t count, uintptr_t base,
		      uintptr_t addr, size_t alignment)
{
	uintptr_t offset = addr - base;
	size_t index = offset / alignment;

	if (offset % alignment || index >= count)
		return -EINVAL;
	if (__atomic_exchange_n(&live[index], 1, __ATOMIC_RELAXED))
		return -EBUSY;
	return index;
}

static int exercise_shared_allocators(void)
{
	struct uk_alloc *heap = uk_alloc_get_default();
	void *objects[2], *page, *cell, *chunk;
	__paddr_t frame;
	int buddy_slot, pool_slot[2], frame_slot, i;

	for (i = 0; i < ROUNDS; i++) {
		page = uk_palloc(buddy, 1);
		buddy_slot = slot_claim(buddy_live, ARRAY_SIZE(buddy_live),
					(uintptr_t)buddy_arena, (uintptr_t)page,
					PAGE_SIZE);
		if (buddy_slot < 0)
			return buddy_slot;

		if (i % 2) {
			if (uk_allocpool_take_batch(pool, objects, 2) != 2)
				return -ENOMEM;
		} else {
			objects[0] = uk_allocpool_take(pool);
			objects[1] = uk_allocpool_take(pool);
		}
		pool_slot[0] = slot_claim(pool_live, ARRAY_SIZE(pool_live),
					  (uintptr_t)pool_arena,
					  (uintptr_t)objects[0], CELL_SIZE);
		pool_slot[1] = slot_claim(pool_live, ARRAY_SIZE(pool_live),
					  (uintptr_t)pool_arena,
					  (uintptr_t)objects[1], CELL_SIZE);
		if (pool_slot[0] < 0 || pool_slot[1] < 0)
			return -EIO;

		cell = uk_allocregion_bump(region, CELL_SIZE);
		if (slot_claim(region_live, ARRAY_SIZE(region_live),
			       (uintptr_t)region_arena, (uintptr_t)cell,
			       CELL_SIZE) < 0)
			return -EIO;

		frame = uk_falloc(frames, 1);
		frame_slot = slot_claim(frame_live, ARRAY_SIZE(frame_live),
					FRAME_BASE, frame, PAGE_SIZE);
		if (frame_slot < 0)
			return frame_slot;

		chunk = uk_malloc(heap, CELL_SIZE);
		if (!chunk)
			return -ENOMEM;
		uk_free(heap, chunk);

		__atomic_store_n(&frame_live[frame_slot], 0, __ATOMIC_RELAXED);
		uk_ffree(frames, frame, 1);
		__atomic_store_n(&pool_live[pool_slot[0]], 0, __ATOMIC_RELAXED);
		__atomic_store_n(&pool_live[pool_slot[1]], 0, __ATOMIC_RELAXED);
		if (i % 2) {
			uk_allocpool_return_batch(pool, objects, 2);
		} else {
			uk_allocpool_return(pool, objects[0]);
			uk_allocpool_return(pool, objects[1]);
		}
		__atomic_store_n(&buddy_live[buddy_slot], 0, __ATOMIC_RELAXED);
		uk_pfree(buddy, page, 1);
	}
	return 0;
}

static void __noreturn secondary_entry(struct uk_lcpu *lcpu)
{
	unsigned int index;
	__uptr tlsp, auxsp;

	if (uk_lcpu_init(lcpu))
		UK_CRASH("Could not initialize allocator test CPU\n");

	index = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx) - 1;
	tlsp = ukarch_tls_tlsp(tls[index]);
	auxsp = ukarch_gen_sp(auxstacks[index], STACK_SIZE);
	uk_lcpu_tlsp_set(tlsp);
	uk_lcpu_init_auxsp(auxsp, tlsp);
	uk_lcpu_idle();
}

static void run_secondary(struct uk_lcpu_regs *regs __unused, void *arg)
{
	int *result = arg;
	unsigned int index = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	int rc;

	__atomic_add_fetch(&workers_ready, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&start_workers, __ATOMIC_ACQUIRE))
		uk_arch_spinwait();

	rc = (&results[index] == result) ? exercise_shared_allocators()
					 : -EINVAL;
	__atomic_store_n(result, rc, __ATOMIC_RELEASE);
}

static int start_secondary(const __u64 *targets)
{
	__uptr sp[TEST_CPUS - 1], entry[TEST_CPUS - 1];
	unsigned int count = TEST_CPUS - 1, i;
	int rc;

	if (ukarch_tls_area_align() > TLS_ALIGN ||
	    ukarch_tls_area_size() > TLS_SIZE)
		return -EINVAL;

	for (i = 0; i < count; i++) {
		ukarch_tls_area_init(tls[i]);
		sp[i] = ukarch_gen_sp(stacks[i], STACK_SIZE);
		entry[i] = (__uptr)secondary_entry;
	}
	rc = uk_lcpu_start(targets, &count, sp, entry, 0);
	if (rc || count != TEST_CPUS - 1)
		return rc ? rc : -EIO;
	return uk_lcpu_wait(targets, &count, WAIT_NS);
}

static int run_workers(const __u64 *targets)
{
	unsigned int queued = 0, count, i;
	__nsec deadline;
	int rc = 0, wait_rc;

	for (i = 1; i < TEST_CPUS; i++) {
		struct uk_lcpu_func call = {
			.fn = run_secondary,
			.user = &results[i],
		};

		count = 1;
		rc = uk_lcpu_run(&targets[i - 1], &count, &call,
				 UK_LCPU_RFLG_DONOTBLOCK);
		if (rc || count != 1) {
			rc = rc ? rc : -EIO;
			break;
		}
		queued++;
	}

	deadline = ukplat_monotonic_clock() + WAIT_NS;
	while (__atomic_load_n(&workers_ready, __ATOMIC_ACQUIRE) != queued) {
		if (ukplat_monotonic_clock() >= deadline) {
			rc = -ETIMEDOUT;
			break;
		}
		uk_arch_spinwait();
	}

	__atomic_store_n(&start_workers, 1, __ATOMIC_RELEASE);
	if (!rc)
		results[0] = exercise_shared_allocators();
	wait_rc = uk_lcpu_wait(targets, &queued, WAIT_NS);
	return rc ? rc : wait_rc;
}

UK_TESTCASE(ukalloc, shared_instances)
{
	const __u64 targets[] = { 1, 2, 3 };
	unsigned int i, pool_before;
	long pages_before;
	size_t region_before;
	int rc;
#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
	struct uk_alloc_stats before, after;
	struct uk_alloc *heap = uk_alloc_get_default();
#endif

	UK_TEST_EXPECT_SNUM_EQ(uk_lcpu_discovered_count(), TEST_CPUS);
	if (uk_lcpu_discovered_count() != TEST_CPUS)
		return;

	buddy = uk_allocbbuddy_init(buddy_arena, sizeof(buddy_arena));
	pool = uk_allocpool_init(pool_arena, sizeof(pool_arena),
				 CELL_SIZE, CELL_SIZE);
	region = uk_allocregion_init(region_arena, sizeof(region_arena));
	UK_TEST_EXPECT_NOT_NULL(buddy);
	UK_TEST_EXPECT_NOT_NULL(pool);
	UK_TEST_EXPECT_NOT_NULL(region);
	if (!buddy || !pool || !region)
		return;

	UK_TEST_EXPECT_SNUM_LE(uk_fallocbuddy_size(), sizeof(frame_allocator));
	UK_TEST_EXPECT_SNUM_LE(uk_fallocbuddy_metadata_size(FRAME_COUNT),
			       sizeof(frame_metadata));
	if (uk_fallocbuddy_size() > sizeof(frame_allocator) ||
	    uk_fallocbuddy_metadata_size(FRAME_COUNT) > sizeof(frame_metadata))
		return;

	frames = (struct uk_falloc *)frame_allocator;
	rc = uk_fallocbuddy_init(frames);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;

	/* The frame allocator can store its free lists in the mapped span. */
	rc = frames->addmem(frames, frame_metadata, FRAME_BASE, FRAME_COUNT,
			    (__vaddr_t)frame_arena);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;

	pages_before = uk_alloc_pavailmem(buddy);
	pool_before = uk_allocpool_availcount(pool);
	region_before = uk_allocregion_availmem(region);
	rc = start_secondary(targets);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;

#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
	uk_alloc_stats_get(heap, &before);
#endif
	rc = run_workers(targets);
#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
	uk_alloc_stats_get(heap, &after);
#endif
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	for (i = 0; i < TEST_CPUS; i++) {
		rc = __atomic_load_n(&results[i], __ATOMIC_ACQUIRE);
		UK_TEST_EXPECT_ZERO(rc);
	}

	UK_TEST_EXPECT_SNUM_EQ(uk_alloc_pavailmem(buddy), pages_before);
	UK_TEST_EXPECT_SNUM_EQ(uk_allocpool_availcount(pool), pool_before);
	UK_TEST_EXPECT_SNUM_EQ(uk_allocregion_availmem(region),
			       region_before - TEST_CPUS * ROUNDS * CELL_SIZE);
	UK_TEST_EXPECT_SNUM_EQ(frames->free_memory, FRAME_COUNT * PAGE_SIZE);
#if CONFIG_LIBUKALLOC_IFSTATS_PERLIB
	UK_TEST_EXPECT_SNUM_EQ(after.tot_nb_allocs - before.tot_nb_allocs,
			       TEST_CPUS * ROUNDS);
	UK_TEST_EXPECT_SNUM_EQ(after.tot_nb_frees - before.tot_nb_frees,
			       TEST_CPUS * ROUNDS);
	UK_TEST_EXPECT_SNUM_EQ(after.cur_mem_use, before.cur_mem_use);
#endif
}

uk_testsuite_late_prio(ukalloc, NULL, 8);
