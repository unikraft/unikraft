/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>
#include <stdbool.h>
#include <uk/lcpu.h>
#include <uk/paging.h>
#include <uk/test.h>
#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
#include <uk/paging/batch.h>
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */

struct mapx_probe {
	__pte_t before;
	__pte_t proposed;
	int action;
	unsigned int maps;
	unsigned int results;
	bool correct;
};

static int mapx_prepare(struct uk_pagetable *pt, __vaddr_t addr,
			__vaddr_t table, unsigned int level, __pte_t *pte,
			void *arg)
{
	struct mapx_probe *probe = arg;
	int rc;

	rc = uk_pt_pte_read_at(&pt->pt, table, level,
			       UK_PAL_PT_Lx_IDX(addr, level), &probe->before);
	probe->correct &= !rc && probe->maps == probe->results;
	probe->maps++;
	probe->proposed = *pte;
	return probe->action;
}

static void mapx_result(struct uk_pagetable *pt, __vaddr_t addr,
			__vaddr_t table, unsigned int level, int status,
			void *arg)
{
	struct mapx_probe *probe = arg;
	__pte_t pte;
	int rc;

	probe->results++;
	rc = uk_pt_pte_read_at(&pt->pt, table, level,
			       UK_PAL_PT_Lx_IDX(addr, level), &pte);
	probe->correct &= !rc && probe->maps == probe->results &&
			  status == probe->action &&
			  pte == (status ? probe->before : probe->proposed);
}

UK_TESTCASE(paging_results, mapper_outcome)
{
	const unsigned long flags = UK_PAGING_PAGE_FLAG_FORCE_SIZE;
	const unsigned long rw = UK_PAGING_PAGE_ATTR_PROT_RW;
	const __vaddr_t addr = UK_PAGING_PAGE_SIZE;
	struct uk_pagetable pt;
	struct mapx_probe probe = { .correct = true };
	struct uk_paging_page_mapx mapx = {
		.map = mapx_prepare, .ctx = &probe, .result = mapx_result
	};
	int rc;

	rc = uk_paging_pt_clone(&pt, uk_paging_pt_get_active(),
				UK_PAGING_PAGE_FLAG_CLONE_NEW);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_paging_page_mapx(&pt, addr, UK_PAGING_PADDR_ANY, 2, rw,
				 flags, &mapx);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_pt;
	probe.action = UK_PAGING_PAGE_MAPX_ESKIP;
	rc = uk_paging_page_mapx(&pt, addr, 0, 2, rw, flags, &mapx);
	UK_TEST_EXPECT_ZERO(rc);
	probe.action = -EIO;
	rc = uk_paging_page_mapx(&pt, addr, 0, 1, rw, flags, &mapx);
	UK_TEST_EXPECT_SNUM_EQ(rc, -EIO);
	probe.action = UK_PAGING_PAGE_MAPX_ETOOBIG;
	rc = uk_paging_page_mapx(&pt, addr, 0, 1, rw, flags, &mapx);
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOMEM);
	UK_TEST_EXPECT_SNUM_EQ(probe.maps, 6);
	UK_TEST_EXPECT_SNUM_EQ(probe.results, 6);
	UK_TEST_EXPECT(probe.correct);
free_pt:
	UK_TEST_EXPECT_ZERO(uk_paging_pt_free(&pt, 0));
}

#if CONFIG_LIBUKPAGING_DEFERRED_RELEASE
struct release_probe {
	struct uk_pagetable *pt;
	__vaddr_t addr;
	unsigned int calls;
	bool correct;
};

static void record_release(void *arg)
{
	struct release_probe *probe = arg;
	unsigned int level = UK_PAGING_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	probe->calls++;
	rc = uk_paging_pt_walk(probe->pt, probe->addr, &level, NULL, &pte);
	probe->correct &= !rc && !uk_lcpu_irqs_disabled() &&
			  UK_PAL_PT_Lx_PTE_PRESENT(pte, level) &&
			  !(uk_pal_attr_from_pte(pte, level) &
			    UK_PAGING_PAGE_ATTR_PROT_WRITE);
}

UK_TESTCASE(paging_results, release_after_completion)
{
	struct uk_pagetable pt, *active = uk_paging_pt_get_active();
	struct release_probe probe = {
		.pt = &pt, .addr = UK_PAGING_PAGE_SIZE, .correct = true
	};
	struct uk_paging_batch batch;
	struct uk_paging_deferred_call calls[2];
	struct uk_paging_batch *current, *foreign, *ended;
	unsigned long irqf;
	int rc;

	rc = uk_paging_pt_clone(&pt, active, UK_PAGING_PAGE_FLAG_CLONE_NEW);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		return;
	rc = uk_paging_page_map(&pt, probe.addr, UK_PAGING_PADDR_ANY, 1,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0);
	UK_TEST_EXPECT_ZERO(rc);
	if (rc)
		goto free_pt;

	irqf = uk_lcpu_save_irqf();
	uk_paging_batch_begin(&batch, &pt);
	uk_paging_batch_defer(&batch, &calls[0], record_release, &probe);
	rc = uk_paging_page_set_attr(&pt, probe.addr, 1,
				     UK_PAGING_PAGE_ATTR_PROT_READ, 0);
	current = uk_paging_batch_current(&pt);
	foreign = uk_paging_batch_current(active);
	uk_paging_batch_defer(&batch, &calls[1], record_release, &probe);
	uk_paging_batch_end(&batch);
	ended = uk_paging_batch_current(&pt);
	uk_lcpu_restore_irqf(irqf);

	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_PTR_EQ(current, &batch);
	UK_TEST_EXPECT_NULL(foreign);
	UK_TEST_EXPECT_NULL(ended);
	UK_TEST_EXPECT_ZERO(probe.calls);
	uk_paging_batch_finish(&batch);
	UK_TEST_EXPECT_SNUM_EQ(probe.calls, 2);
	UK_TEST_EXPECT(probe.correct);
free_pt:
	UK_TEST_EXPECT_ZERO(uk_paging_pt_free(&pt, 0));
}
#endif /* CONFIG_LIBUKPAGING_DEFERRED_RELEASE */

/* The legacy VMem suite tears down the idle stacks. */
uk_testsuite_prio(paging_results, NULL, UK_PRIO_BEFORE(UK_PRIO_LATEST));
