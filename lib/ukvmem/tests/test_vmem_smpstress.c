/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

/*
 * Multi-core TLB-shootdown and concurrent VMA/frame-reuse stress tests.
 *
 * Each case targets one cross-CPU coherence invariant:
 *
 *   test_0 - verifies that every started scheduler runs a thread queued on
 *            it. Subsequent cases place readers and writers on distinct
 *            schedulers, so this is their precondition.
 *
 *   test_1 - present-bit invalidation: unmapping a live page on one CPU must
 *            make a pinned reader on another CPU fault. Attribute flips are
 *            not used here because on x86_64 ring 0 ignores PTE.R/W for data
 *            reads and PROT_NONE may remain present. Unmap/map clears and
 *            restores PTE present bits, catching broken shootdowns or
 *            premature IPI acknowledgments.
 *
 *   test_2 - REPLACE churn: a writer repeatedly replaces and refills a live
 *            mapping under an odd/even seqlock. A reader observing a stable
 *            even sequence must read that round's pattern, catching stale
 *            translations pointing at freed or reused frames.
 *
 *   test_3 - frame-reuse poisoning: after unmap, an immediate write probe
 *            must fault (3a), and fresh anonymous mappings reusing recycled
 *            frames must come back zero-filled (3b).
 *
 *   test_4 - halted-CPU coherence: repeats test_1 while the reader sleeps
 *            between probes, exercising TLB invalidation across CPU halt and
 *            wakeup transitions.
 *
 *   test_5 - concurrent soak across all started schedulers (4..8 CPUs) for
 *            CONFIG_LIBUKVMEM_SMPSTRESS_SOAK_SECS seconds (0 skips). Even
 *            schedulers run unmap/remap/fill cycles; odd schedulers observe
 *            every region under both the state-window and seqlock protocols.
 *
 * Sampling loops call uk_sched_yield() before each probe so the test works
 * under both eager IPI shootdown and lazy generation/fence shootdown models.
 * Cases skip cleanly when fewer than two schedulers are active.
 */

#include <errno.h>
#include <string.h>
#include <uk/list.h>

#include <uk/test.h>
#include <uk/atomic.h>
#include <uk/essentials.h>
#include <uk/print.h>
#include <uk/sched.h>
#include <uk/sched_impl.h>
#include <uk/thread.h>
#include <uk/plat/config.h>
#include <uk/plat/time.h>
#include <uk/nofault.h>
#include <uk/paging.h>
#if CONFIG_LIBUKPAGING_DIRECTMAP
#include <uk/paging/arch.h>
#endif /* CONFIG_LIBUKPAGING_DIRECTMAP */
#include <uk/vmem.h>

#define SS_PAGE UK_PAGING_PAGE_SIZE
#define SS_MS(x) ((__nsec)(x) * 1000000LL)
#define SS_ROUNDS 64
#define SS_PROBE_LEN 64
#define SS_PAT(r) (((r) % 251UL) + 1) /* distinct byte per round */
#define SS_MAX_CPUS 8

/* One witness block per churn region; cache-line aligned to avoid false
 * sharing between sampling loops.
 */
struct ss_pair {
	unsigned long seq;	  /* odd = update in flight */
	unsigned long state;	  /* SS_RW / SS_NONE / SS_FLIP */
#define SS_RW 0UL
#define SS_NONE 1UL
#define SS_FLIP 2UL
	unsigned long faults;	  /* suppressed faults */
	unsigned long ok_reads;	  /* successful samples */
	unsigned long rounds;	  /* churner cycles completed */
	unsigned long epoch;	  /* bumped before every state store */
	unsigned long v_none;	  /* judged readable in NONE */
	unsigned long v_spur;	  /* judged faulted in RW */
	unsigned long v_pat;	  /* judged stale content */
	unsigned long d_flip;	  /* discard: b == FLIP */
	unsigned long d_epoch;	  /* discard: e1 != e2 */
	unsigned long d_pte;	  /* ground-truth PTE != published */
	unsigned long d_state;	  /* discard: a != b */
	unsigned long d_seq;	  /* discard: seq1 != seq2 */
	unsigned long samples;	  /* total guard windows opened */
	unsigned long violations; /* invariant breaches */
	int quit;
	int done;
};

static struct ss_pair ss_pairs[SS_MAX_CPUS] __align(64);
static struct uk_sched *ss_scheds[SS_MAX_CPUS];
static unsigned long ss_ncpu;

static int ss_dm_byte(unsigned long pa)
{
#if CONFIG_LIBUKPAGING_DIRECTMAP
	if (pa == ~0UL || (pa & 1UL))
		return -1;
	return uk_load_n((const unsigned char *)(uintptr_t)
			 pgarch_directmap_paddr_to_vaddr(pa));
#else
	(void)pa;
	return -1;
#endif /* CONFIG_LIBUKPAGING_DIRECTMAP */
}

/* Resolve the leaf physical address for va via uk_paging_pt_walk().
 * Returns the frame paddr (+1 if huge leaf), or ~0UL if not present.
 */
static unsigned long ss_walk_abs(struct uk_pagetable *pt, __vaddr_t va)
{
	unsigned int lvl = UK_PAGING_PAGE_LEVEL;
	__pte_t pte;
	int rc;

	rc = uk_paging_pt_walk(pt, va, &lvl, NULL, &pte);
	if (rc || !UK_PAGING_PT_Lx_PTE_PRESENT(pte, lvl))
		return ~0UL;

	return (unsigned long)UK_PAGING_PT_Lx_PTE_PADDR(pte, lvl) +
	       ((lvl > UK_PAGING_PAGE_LEVEL) ? 1UL : 0UL);
}

/* Yield first so other runnable threads on the current scheduler get a turn
 * before sleeping for ns nanoseconds.
 */
static void ss_poll_pause(__nsec ns)
{
	uk_sched_yield();
	uk_sched_thread_sleep(ns);
}

static void ss_scan_cpus(void)
{
	struct uk_sched *cur = uk_sched_current();
	struct uk_sched *x;

	ss_ncpu = 0;
	if (cur && cur->is_started)
		ss_scheds[ss_ncpu++] = cur;

	for (x = uk_sched_head; x && ss_ncpu < SS_MAX_CPUS; x = x->next) {
		if (!x->is_started || x == cur)
			continue;
		ss_scheds[ss_ncpu++] = x;
	}
}

static struct uk_sched *ss_sched_cpu(unsigned int idx)
{
	return (idx < ss_ncpu) ? ss_scheds[idx] : NULL;
}

/* Guarded one-byte read so a race against a concurrent unmap returns 0
 * instead of triggering a fatal kernel page fault.
 */
static int ss_read_byte(__vaddr_t vaddr, unsigned char *out)
{
	return uk_nofault_memcpy((char *)out, (const char *)(uintptr_t)vaddr,
				 1, 0) == 1;
}

static int ss_readable(__vaddr_t vaddr, __sz len)
{
	return uk_nofault_probe_r(vaddr, len, 0) == len;
}

static void __maybe_unused ss_dump_vas(struct uk_vas *vas, const char *why)
{
	struct uk_vma *vma;

	uk_pr_err("ukvmem_smpstress: VMA layout (%s):\n", why);
	uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
		uk_pr_err("  [0x%016lx-0x%016lx] %s\n",
			  (unsigned long)vma->start,
			  (unsigned long)vma->end,
			  vma->name ? vma->name : "(anon)");
	}
}

/* Place test mappings well above default stack allocations while remaining
 * within 39-bit virtual address spaces, and keep a one-page guard hole
 * around every region so adjacent VMAs cannot merge.
 */
#define SS_TEST_BASE (CONFIG_LIBUKVMEM_DEFAULT_BASE + 0x40000000UL)

static __vaddr_t ss_find_slot(struct uk_vas *vas, __sz len)
{
	struct uk_vma *vma;
	__vaddr_t va = SS_TEST_BASE;
	int collision;

	do {
		collision = 0;
		uk_list_for_each_entry(vma, &vas->vma_list, vma_list) {
			if (va + len + SS_PAGE > vma->start &&
			    va < vma->end + SS_PAGE) {
				va = UK_PAGING_PAGE_ALIGN_UP(vma->end) +
				     SS_PAGE;
				collision = 1;
				break;
			}
		}
	} while (collision);

	return va;
}

/* Fill the page with the round pattern, writing word 0 last so an even seq
 * publication implies byte 0 already matches SS_PAT(r).
 */
static void ss_fill(__vaddr_t va, unsigned long r)
{
	unsigned char *b = (unsigned char *)(uintptr_t)va;
	unsigned char pat = (unsigned char)SS_PAT(r);
	unsigned int i;

	for (i = sizeof(unsigned long); i < SS_PAGE; i++)
		uk_store_n(&b[i], pat);
	for (i = 0; i < sizeof(unsigned long); i++)
		uk_store_n(&b[i], pat);
}

static unsigned char ss_expect_pat(unsigned long seq)
{
	return (unsigned char)SS_PAT(seq / 2);
}

static void ss_wait_done(int *done_flag)
{
	__u64 dl = ukplat_monotonic_clock() + SS_MS(2000);

	while (!uk_load_n(done_flag) && ukplat_monotonic_clock() < dl)
		ss_poll_pause(SS_MS(1));
}

/* --- unmap-cross witness (test_1, test_4) ----------------------------------
 */
struct ss_mpr {
	struct uk_vas *vas;
	__vaddr_t va;
	struct ss_pair *p;
	unsigned int reader_cpu;
	unsigned int halt_ms; /* reader sleep per sample (0: hot spin) */
	int ready;
};

static void __noreturn ss_mpr_reader(void *arg)
{
	struct ss_mpr *w = arg;
	struct ss_pair *p = w->p;
	unsigned long a, b, sa, sb;
	int rc;

	uk_store_n(&w->ready, 1);
	while (!uk_load_n(&p->quit)) {
		if (w->halt_ms)
			ss_poll_pause(SS_MS(w->halt_ms));
		b = uk_load_n(&p->state);
		sb = uk_load_n(&p->seq);
		uk_sched_yield();
		rc = ss_readable(w->va, SS_PROBE_LEN);
		a = uk_load_n(&p->state);
		sa = uk_load_n(&p->seq);
		if (a != b || sa != sb || a == SS_FLIP)
			continue;
		if (a == SS_NONE && rc)
			uk_inc(&p->violations);
		else if (a == SS_NONE)
			uk_inc(&p->faults);
		else if (!rc)
			uk_inc(&p->violations);
		else
			uk_inc(&p->ok_reads);
	}
	uk_store_n(&p->done, 1);
	uk_sched_thread_exit();
}

static int ss_mpr_run(struct ss_mpr *w, unsigned int rounds,
		      unsigned int halt_ms)
{
	struct uk_thread *rt;
	struct ss_pair *p = w->p;
	int rc, ret = 0;
	unsigned int r;
	unsigned long faults_before;
	__vaddr_t va2;
	__u64 t0;

	p->seq = 0;
	p->state = SS_RW;
	p->faults = 0;
	p->ok_reads = 0;
	p->violations = 0;
	p->quit = 0;
	p->done = 0;
	w->ready = 0;
	w->halt_ms = halt_ms;

	/* Pre-fault so the reader starts from a present mapping. */
	memset((void *)(uintptr_t)w->va, 0x5A, SS_PAGE);

	rt = uk_sched_thread_create(ss_sched_cpu(w->reader_cpu), ss_mpr_reader,
				    w, "ss-mpr-r");
	if (unlikely(!rt))
		return -ENOMEM;

	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&w->ready) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(2000))
		ss_poll_pause(SS_MS(1));
	if (!uk_load_n(&w->ready)) {
		uk_store_n(&p->quit, 1);
		ss_wait_done(&p->done);
		return -EAGAIN;
	}

	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&p->ok_reads) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(5000))
		ss_poll_pause(SS_MS(1));
	if (!uk_load_n(&p->ok_reads)) {
		uk_store_n(&p->quit, 1);
		ss_wait_done(&p->done);
		return -ETIMEDOUT;
	}

	for (r = 1; r <= rounds && !ret; r++) {
		__u64 dl;

		ss_poll_pause(SS_MS(1));
		faults_before = uk_load_n(&p->faults);
		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 4 * r + 1);
		rc = uk_vma_unmap(w->vas, w->va, SS_PAGE, 0);
		if (rc) {
			ret = rc;
			break;
		}
		uk_store_n(&p->state, SS_NONE);

		dl = ukplat_monotonic_clock() + SS_MS(2000);
		while (uk_load_n(&p->faults) <= faults_before &&
		       ukplat_monotonic_clock() < dl)
			ss_poll_pause(SS_MS(1));
		if (uk_load_n(&p->faults) <= faults_before) {
			uk_pr_err("ukvmem_smpstress: cpu%u kept a live mapping through unmap (round %u)\n",
				  w->reader_cpu, r);
			ret = -EIO;
		}

		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 4 * r + 3);
		va2 = w->va;
		rc = uk_vma_map(w->vas, &va2, SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"ss-mpr", &uk_vma_anon_ops, NULL);
		if (rc) {
			ret = rc;
			break;
		}
		if (va2 != w->va) {
			ret = -EADDRINUSE;
			break;
		}
		memset((void *)(uintptr_t)va2, 0x5A, SS_PAGE);
		uk_store_n(&p->state, SS_RW);
	}
	uk_store_n(&p->quit, 1);
	ss_wait_done(&p->done);

	if (!ret && uk_load_n(&p->violations)) {
		uk_pr_err("ukvmem_smpstress: %lu stale samples on cpu%u\n",
			  uk_load_n(&p->violations), w->reader_cpu);
		ret = -EIO;
	}
	if (!ret && !uk_load_n(&p->faults))
		ret = -ENODATA;
	uk_pr_err("ukvmem_smpstress: mpr cpu%u r=%u faults=%lu ok=%lu viol=%lu\n",
		  w->reader_cpu, rounds, uk_load_n(&p->faults),
		  uk_load_n(&p->ok_reads), uk_load_n(&p->violations));
	return ret;
}

/* --- remap-visibility witness (test_2) -------------------------------------
 */
struct ss_rm {
	__vaddr_t va;
	struct ss_pair *p;
};

static void __noreturn ss_rm_reader(void *arg)
{
	struct ss_rm *r = arg;
	struct ss_pair *p = r->p;
	unsigned long b, s;
	unsigned char c;

	while (!uk_load_n(&p->quit)) {
		b = uk_load_n(&p->seq);
		if (b && !(b & 1)) {
			uk_sched_yield();
			if (!ss_read_byte(r->va, &c))
				continue;
			s = uk_load_n(&p->seq);
			if (s == b) {
				if (c != ss_expect_pat(b))
					uk_inc(&p->violations);
				uk_inc(&p->ok_reads);
			}
		}
	}
	uk_store_n(&p->done, 1);
	uk_sched_thread_exit();
}

static void __noreturn ss_place_thread(void *arg)
{
	struct ss_pair *p = arg;

	uk_store_n(&p->seq, 1);
	uk_store_n(&p->done, 1);
	uk_sched_thread_exit();
}

UK_TESTCASE(ukvmem_smpstress, test_0_thread_cpu_placement)
{
	unsigned int cpu, failed = 0;
	struct uk_sched *x;
	struct uk_thread *t;

	ss_scan_cpus();
	if (ss_ncpu < 2) {
		uk_pr_err("ukvmem_smpstress: single scheduler, skipping\n");
		return;
	}
	uk_pr_err("ukvmem_smpstress: active schedulers=%lu main=%p\n",
		  ss_ncpu, (void *)uk_sched_current());
	for (x = uk_sched_head; x; x = x->next)
		uk_pr_err("ukvmem_smpstress: sched %p started=%d\n",
			  (void *)x, x->is_started);

	for (cpu = 0; cpu < ss_ncpu && cpu < SS_MAX_CPUS; cpu++) {
		struct ss_pair *p = &ss_pairs[cpu];
		__u64 dl;

		p->seq = 0;
		p->done = 0;
		t = uk_sched_thread_create(ss_sched_cpu(cpu), ss_place_thread,
					   p, "ss-place");
		if (!t) {
			uk_pr_err("ukvmem_smpstress: place create cpu%u NULL\n",
				  cpu);
			failed++;
			continue;
		}
		dl = ukplat_monotonic_clock() + SS_MS(2000);
		while (!uk_load_n(&p->seq) && ukplat_monotonic_clock() < dl)
			ss_poll_pause(SS_MS(1));
		if (!uk_load_n(&p->seq)) {
			uk_pr_err("ukvmem_smpstress: cpu%u never ran thread\n",
				  cpu);
			failed++;
		}
		ss_wait_done(&p->done);
	}
	UK_TEST_EXPECT_SNUM_EQ(failed, 0);
}

UK_TESTCASE(ukvmem_smpstress, test_1_unmap_must_cross_fault)
{
	static struct ss_mpr w;
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t va;
	int rc;

	ss_scan_cpus();
	if (ss_ncpu < 2)
		return;
	w.vas = vas;
	w.reader_cpu = 1;
	w.p = &ss_pairs[0];
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"sst1", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	w.va = va;
	UK_TEST_EXPECT_SNUM_EQ(ss_mpr_run(&w, SS_ROUNDS, 0), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
}

UK_TESTCASE(ukvmem_smpstress, test_2_remap_visibility)
{
	static struct ss_rm rm;
	struct uk_vas *vas = uk_vas_get_active();
	struct ss_pair *p = &ss_pairs[1];
	struct uk_thread *rt;
	__vaddr_t va, va2;
	unsigned long r;
	int rc;
	__u64 t0;

	ss_scan_cpus();
	if (ss_ncpu < 2)
		return;
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"sst2", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	ss_fill(va, 1);
	p->seq = 2;
	p->violations = 0;
	p->ok_reads = 0;
	p->quit = 0;
	p->done = 0;
	rm.va = va;
	rm.p = p;
	rt = uk_sched_thread_create(ss_sched_cpu(1), ss_rm_reader, &rm,
				    "sst2-r");
	UK_TEST_EXPECT_NOT_NULL(rt);
	t0 = ukplat_monotonic_clock();
	while (!uk_load_n(&p->ok_reads) &&
	       ukplat_monotonic_clock() - t0 < SS_MS(2000))
		ss_poll_pause(SS_MS(1));

	for (r = 1; r <= SS_ROUNDS; r++) {
		uk_store_n(&p->seq, 2 * r - 1);
		va2 = va;
		rc = uk_vma_map(vas, &va2, SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"sst2", &uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		UK_TEST_EXPECT_SNUM_EQ(va2, va);
		ss_fill(va, r);
		uk_store_n(&p->seq, 2 * r);
		ss_poll_pause(SS_MS(1));
	}
	uk_store_n(&p->quit, 1);
	ss_wait_done(&p->done);
	uk_pr_err("ukvmem_smpstress: remap r=%lu ok=%lu viol=%lu\n", r,
		  uk_load_n(&p->ok_reads), uk_load_n(&p->violations));
	UK_TEST_EXPECT_SNUM_EQ(uk_load_n(&p->violations), 0);
	UK_TEST_EXPECT(uk_load_n(&p->ok_reads) > 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
}

UK_TESTCASE(ukvmem_smpstress, test_3_frame_reuse_poison)
{
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t owner_va, fresh_va;
	const unsigned char *z;
	unsigned int r, i, nz;
	int rc;

	ss_scan_cpus();
	if (ss_ncpu < 2)
		return;
	owner_va = ss_find_slot(vas, 8 * SS_PAGE);
	rc = uk_vma_map(vas, &owner_va, 8 * SS_PAGE,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, "sst3o",
			&uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);

	for (r = 0; r < SS_ROUNDS; r++) {
		memset((void *)(uintptr_t)owner_va, 0xA5 + (r & 0xF),
		       8 * SS_PAGE);
		rc = uk_vma_unmap(vas, owner_va, 8 * SS_PAGE, 0);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		/* 3a: mapping gone -> must fault. */
		UK_TEST_EXPECT(!ss_readable(owner_va, SS_PROBE_LEN));
		/* 3b: fresh anon mapping over recycled frames must be zero. */
		fresh_va = ss_find_slot(vas, 8 * SS_PAGE);
		rc = uk_vma_map(vas, &fresh_va, 8 * SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0, "sst3f",
				&uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		z = (const unsigned char *)(uintptr_t)fresh_va;
		nz = 0;
		for (i = 0; i < 8 * SS_PAGE; i++)
			nz += (uk_load_n(&z[i]) != 0);
		UK_TEST_EXPECT_SNUM_EQ(nz, 0);
		rc = uk_vma_unmap(vas, fresh_va, 8 * SS_PAGE, 0);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		rc = uk_vma_map(vas, &owner_va, 8 * SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0, "sst3o",
				&uk_vma_anon_ops, NULL);
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	}
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, owner_va, 8 * SS_PAGE, 0), 0);
}

UK_TESTCASE(ukvmem_smpstress, test_4_halted_cpu_epoch)
{
	static struct ss_mpr w;
	struct uk_vas *vas = uk_vas_get_active();
	__vaddr_t va;
	int rc;

	ss_scan_cpus();
	if (ss_ncpu < 2)
		return;
	w.vas = vas;
	w.reader_cpu = 1;
	w.p = &ss_pairs[2];
	va = ss_find_slot(vas, SS_PAGE);
	rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW, 0,
			"sst4", &uk_vma_anon_ops, NULL);
	UK_TEST_EXPECT_SNUM_EQ(rc, 0);
	w.va = va;
	UK_TEST_EXPECT_SNUM_EQ(ss_mpr_run(&w, SS_ROUNDS / 4, 1), 0);
	UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, va, SS_PAGE, 0), 0);
}

/* --- soak (test_5): all witnesses concurrently across CPUs -----------------
 */
struct ss_ctx {
	unsigned int ridx;
	unsigned long pa; /* leaf paddr after publish */
	struct uk_vas *vas;
	struct ss_ctx *regions; /* churner ctx array base for observers */
	__vaddr_t va;
	struct ss_pair *p;
	unsigned long nregions;
	__u64 deadline;
	int done;
};

static void __maybe_unused __noreturn ss_churner(void *arg)
{
	struct ss_ctx *c = arg;
	struct ss_pair *p = c->p;
	unsigned long r = 1;
	unsigned long ec = uk_load_n(&p->epoch);
	unsigned int i2;
	int rc;

	while (ukplat_monotonic_clock() < c->deadline) {
		__vaddr_t va2;
		unsigned char vb = 0;

		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_FLIP);
		uk_store_n(&p->seq, 2 * r - 1);
		rc = uk_vma_unmap(c->vas, c->va, SS_PAGE, 0);
		if (rc) {
			uk_pr_err("ukvmem_smpstress: churn unmap rc=%d\n", rc);
			uk_inc(&p->violations);
			break;
		}
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_NONE);
		ss_poll_pause(SS_MS(1));
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_FLIP);
		va2 = c->va;
		rc = uk_vma_map(c->vas, &va2, SS_PAGE,
				UK_PAGING_PAGE_ATTR_PROT_RW,
				UK_VMA_MAP_REPLACE | UK_VMA_MAP_POPULATE,
				"ss-soak", &uk_vma_anon_ops, NULL);
		if (rc || va2 != c->va) {
			uk_pr_err("ukvmem_smpstress: churn map rc=%d va=0x%016lx\n",
				  rc, (unsigned long)va2);
			uk_inc(&p->violations);
			break;
		}
		ss_fill(c->va, r);
		uk_store_n(&p->epoch, ++ec);
		uk_store_n(&p->state, SS_RW);
		uk_store_n(&p->seq, 2 * r);
		if (ss_read_byte(c->va, &vb) &&
		    vb != (unsigned char)SS_PAT(r)) {
			uk_pr_err("ukvmem_smpstress: r%u FILL-ERASED round=%lu\n",
				  c->ridx, r);
			uk_inc(&p->violations);
			uk_inc(&p->v_pat);
		}
		c->pa = ss_walk_abs(c->vas->pt, c->va);
		if (ss_dm_byte(c->pa) >= 0 &&
		    ss_dm_byte(c->pa) != (int)SS_PAT(r)) {
			uk_pr_err("ukvmem_smpstress: r%u FILL-DM-ZERO round=%lu pa=0x%lx\n",
				  c->ridx, r, c->pa);
			uk_inc(&p->violations);
			uk_inc(&p->v_spur);
		}
		uk_inc(&p->rounds);
		r++;
		for (i2 = 0; i2 < 2000; i2++) {
			int db = ss_dm_byte(c->pa);

			if (!ss_read_byte(c->va, &vb) ||
			    vb != (unsigned char)SS_PAT(r - 1) ||
			    (db >= 0 && db != (int)SS_PAT(r - 1))) {
				unsigned long nw =
					ss_walk_abs(c->vas->pt, c->va);
				const struct uk_vma *v =
					uk_vma_find(c->vas, c->va);

				uk_pr_err("ukvmem_smpstress: r%u RW-ZEROED round=%lu pub=0x%lx pubdm=%d va=0x%02x now=0x%lx nowdm=%d vma=%p(%s)\n",
					  c->ridx, r - 1, c->pa, db, vb, nw,
					  ss_dm_byte(nw), (void *)v,
					  v && v->name ? v->name : "?");
				uk_inc(&p->violations);
				uk_inc(&p->v_spur);
				break;
			}
		}
		ss_poll_pause(SS_MS(1));
	}
	uk_store_n(&p->quit, 1);
	uk_store_n(&c->done, 1);
	uk_sched_thread_exit();
}

static void __maybe_unused __noreturn ss_observer(void *arg)
{
	struct ss_ctx *self = arg;
	struct ss_ctx *regions = self->regions;
	struct ss_pair *pairs = self->p;
	unsigned long n = self->nregions, j;
	unsigned int pass = 0;

	while (ukplat_monotonic_clock() < self->deadline) {
		if (!(pass++ % 8))
			ss_poll_pause(SS_MS(1));
		for (j = 0; j < n; j++) {
			struct ss_ctx *c = &regions[j];
			struct ss_pair *p = &pairs[j];
			unsigned long a, b, seq1, seq2, e1, e2, ppk, pub;
			unsigned char got = 0;
			int rc;

			if (uk_load_n(&p->quit))
				continue;
			b = uk_load_n(&p->state);
			e1 = uk_load_n(&p->epoch);
			ppk = ss_walk_abs(c->vas->pt, c->va);
			pub = uk_load_n(&c->pa);
			if (ppk != ~0UL && pub && ppk != pub)
				uk_inc(&p->d_pte);
			uk_sched_yield();
			rc = ss_readable(c->va, SS_PROBE_LEN);
			seq1 = uk_load_n(&p->seq);
			if (rc && !ss_read_byte(c->va, &got)) {
				uk_inc(&p->d_state);
				continue;
			}
			a = uk_load_n(&p->state);
			e2 = uk_load_n(&p->epoch);
			seq2 = uk_load_n(&p->seq);
			uk_inc(&p->samples);
			if (a == SS_FLIP) {
				uk_inc(&p->d_flip);
				continue;
			}
			if (a != b) {
				uk_inc(&p->d_state);
				continue;
			}
			if (e1 != e2) {
				uk_inc(&p->d_epoch);
				continue;
			}
			if (seq1 != seq2) {
				uk_inc(&p->d_seq);
				continue;
			}
			if (a == SS_NONE) {
				if (rc) {
					uk_inc(&p->violations);
					uk_inc(&p->v_none);
				} else {
					uk_inc(&p->faults);
				}
			} else if (!rc) {
				uk_inc(&p->violations);
				uk_inc(&p->v_spur);
				if (uk_load_n(&p->v_spur) < 6)
					uk_pr_err("ukvmem_smpstress: r%lu spur state=%lu seq=%lu pa_pub=0x%lx pre=0x%lx post=0x%lx\n",
						  j, a, seq2, c->pa, ppk,
						  ss_walk_abs(c->vas->pt,
							      c->va));
			} else if (!(seq2 & 1) && got != ss_expect_pat(seq2)) {
				unsigned long k = uk_load_n(&p->v_pat);

				uk_inc(&p->violations);
				uk_inc(&p->v_pat);
				if (k < 6) {
					unsigned char agb = 0xEE;
					int dmb = ss_dm_byte(ppk);
					int pb = ss_dm_byte(c->pa);

					if (ss_readable(c->va, SS_PAGE))
						(void)ss_read_byte(c->va, &agb);
					uk_pr_err("ukvmem_smpstress: r%lu pat viol seq=%lu got=0x%02x exp=0x%02x pubdm=%d again=0x%02x dm=%d pa_pub=0x%lx pre=0x%lx\n",
						  j, seq2, got,
						  ss_expect_pat(seq2), pb, agb,
						  dmb, c->pa, ppk);
				}
			} else {
				uk_inc(&p->ok_reads);
			}
		}
	}
	uk_store_n(&self->done, 1);
	uk_sched_thread_exit();
}

UK_TESTCASE(ukvmem_smpstress, test_5_soak)
{
#if !defined(CONFIG_LIBUKVMEM_SMPSTRESS_SOAK_SECS) || \
	CONFIG_LIBUKVMEM_SMPSTRESS_SOAK_SECS <= 0
	return;
#else
	static struct ss_ctx rctx[4], octx[4];
	struct uk_vas *vas = uk_vas_get_active();
	unsigned int nc, nchurn, i;
	unsigned long viol = 0;
	__u64 deadline;
	int rc;

	ss_scan_cpus();
	nc = (unsigned int)ss_ncpu;
	if (nc < 4 || nc > SS_MAX_CPUS)
		return;
	nchurn = nc / 2;
	uk_pr_err("ukvmem_smpstress: soak start nc=%u secs=%d\n", nc,
		  CONFIG_LIBUKVMEM_SMPSTRESS_SOAK_SECS);
	deadline = ukplat_monotonic_clock() +
		   SS_MS(1000LL * CONFIG_LIBUKVMEM_SMPSTRESS_SOAK_SECS);

	/* Map all regions before starting churners to avoid placement races. */
	for (i = 0; i < nchurn; i++) {
		__vaddr_t va = ss_find_slot(vas, SS_PAGE);
		struct ss_pair *p = &ss_pairs[i];

		rc = uk_vma_map(vas, &va, SS_PAGE, UK_PAGING_PAGE_ATTR_PROT_RW,
				0, "ss-soak", &uk_vma_anon_ops, NULL);
		if (rc)
			ss_dump_vas(vas, "soak region map");
		UK_TEST_EXPECT_SNUM_EQ(rc, 0);
		if (rc)
			return;
		ss_fill(va, 1);
		memset(p, 0, sizeof(*p));
		p->seq = 2;
		p->state = SS_RW;
		rctx[i].ridx = i;
		rctx[i].pa = 0;
		rctx[i].vas = vas;
		rctx[i].regions = NULL;
		rctx[i].va = va;
		rctx[i].p = p;
		rctx[i].nregions = 0;
		rctx[i].deadline = deadline;
		rctx[i].done = 0;
	}
	for (i = 0; i < nchurn; i++) {
		struct uk_thread *t;

		t = uk_sched_thread_create(ss_sched_cpu(2 * i), ss_churner,
					   &rctx[i], "ss-churn");
		UK_TEST_EXPECT_NOT_NULL(t);
	}
	for (i = 0; i < nchurn; i++) {
		struct uk_thread *t;

		octx[i].ridx = i;
		octx[i].pa = 0;
		octx[i].vas = vas;
		octx[i].regions = rctx;
		octx[i].va = 0;
		octx[i].p = ss_pairs;
		octx[i].nregions = nchurn;
		octx[i].deadline = deadline;
		octx[i].done = 0;
		t = uk_sched_thread_create(ss_sched_cpu(2 * i + 1), ss_observer,
					   &octx[i], "ss-obs");
		UK_TEST_EXPECT_NOT_NULL(t);
	}
	while (ukplat_monotonic_clock() < deadline + SS_MS(500))
		ss_poll_pause(SS_MS(100));
	for (i = 0; i < nchurn; i++) {
		ss_wait_done(&rctx[i].done);
		ss_wait_done(&octx[i].done);
	}

	for (i = 0; i < nchurn; i++) {
		uk_pr_err("ukvmem_smpstress: soak region%u faults=%lu ok=%lu viol=%lu rounds=%lu samp=%lu\n",
			  i, uk_load_n(&ss_pairs[i].faults),
			  uk_load_n(&ss_pairs[i].ok_reads),
			  uk_load_n(&ss_pairs[i].violations),
			  uk_load_n(&ss_pairs[i].rounds),
			  uk_load_n(&ss_pairs[i].samples));
		uk_pr_err("ukvmem_smpstress: soak region%u discard flip=%lu state=%lu seq=%lu epoch=%lu\n",
			  i, uk_load_n(&ss_pairs[i].d_flip),
			  uk_load_n(&ss_pairs[i].d_state),
			  uk_load_n(&ss_pairs[i].d_seq),
			  uk_load_n(&ss_pairs[i].d_epoch));
		uk_pr_err("ukvmem_smpstress: soak region%u viol none=%lu spur=%lu pat=%lu\n",
			  i, uk_load_n(&ss_pairs[i].v_none),
			  uk_load_n(&ss_pairs[i].v_spur),
			  uk_load_n(&ss_pairs[i].v_pat));
		viol += uk_load_n(&ss_pairs[i].violations);
	}
	for (i = 0; i < nchurn; i++) {
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].rounds) > 0);
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].faults) > 0);
		UK_TEST_EXPECT(uk_load_n(&ss_pairs[i].ok_reads) > 0);
		UK_TEST_EXPECT_SNUM_EQ(uk_vma_unmap(vas, rctx[i].va,
						    SS_PAGE, 0), 0);
	}
	UK_TEST_EXPECT_SNUM_EQ(viol, 0);
#endif
}

_UK_TESTSUITE(ukvmem_smpstress, NULL);

/* Run from .init_array (inside do_main()) so secondary CPUs and schedulers
 * have already been started before the suite scans uk_sched_head.
 */
static void __constructor run_ukvmem_smpstress(void)
{
	uk_testsuite_run(&_UK_TESTSUITE_NAME(ukvmem_smpstress));
}
