/* SPDX-License-Identifier: BSD-3-Clause */

#include <errno.h>

#include <uk/arch/ctx.h>
#include <uk/arch/tls.h>
#include <uk/arch/util.h>
#include <uk/lcpu.h>
#if CONFIG_LIBUKPAGING
#include <uk/paging.h>
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKPLAT_NATIVE_PAGING
#include <uk/plat/pal/pt.h>
#endif
#include <uk/plat/time.h>
#include <uk/test.h>
#if CONFIG_LIBUKVMEM
#include <uk/vmem.h>
#endif /* CONFIG_LIBUKVMEM */

#define AP_STACK_SIZE	(64 * 1024)
#define AP_TLS_SIZE	(16 * 1024)
#define AP_TLS_ALIGN	64
#define WAIT_NS		((__nsec)5000000000ULL)

struct startup_probe {
	unsigned int idx;
	unsigned int ready;
	unsigned int ran;
	int result;
	__uptr tlsp;
	__uptr auxsp;
	__u64 idt_base;
#if CONFIG_LIBUKPAGING
	struct uk_pagetable *active_pt;
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKVMEM
	struct uk_vas *active_vas;
#endif /* CONFIG_LIBUKVMEM */
#if CONFIG_LIBUKPLAT_NATIVE_PAGING
	__u64 efer;
	__u64 pat;
	__paddr_t pt_root;
#endif
};

static struct startup_probe probes[CONFIG_UKPLAT_CPU_MAXCOUNT];
static unsigned char stacks[CONFIG_UKPLAT_CPU_MAXCOUNT][AP_STACK_SIZE]
	__align(UKARCH_SP_ALIGN);
static unsigned char auxstacks[CONFIG_UKPLAT_CPU_MAXCOUNT][AP_STACK_SIZE]
	__align(UKARCH_AUXSP_ALIGN);
static unsigned char tls[CONFIG_UKPLAT_CPU_MAXCOUNT][AP_TLS_SIZE]
	__align(AP_TLS_ALIGN);
static __thread unsigned int tls_marker;
static unsigned int leave_startup, leave_callback;
static __u64 syscall_star, syscall_lstar, syscall_mask;

static __u64 read_idt_base(void)
{
	struct uk_arch_x86_64_desc_table_ptr64 idtr;

	__asm__ volatile ("sidt %0" : "=m" (idtr));
	return idtr.base;
}

/* Reads the ID from the APIC itself, not from the CPU variables */
static int check_cpu_id(void)
{
	if (uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_APIC_MSR_ID) !=
	    uk_pcpuvar_current_get(uk_pcpuvar_cpu_id))
		return -EIO;
	return 0;
}

static __noinline int check_context(const struct startup_probe *probe)
{
	struct ukarch_auxspcb *cb = ukarch_auxsp_get_cb(probe->auxsp);

	tls_marker = probe->idx;
	if (uk_lcpu_tlsp_get() != probe->tlsp ||
	    tls_marker != probe->idx ||
	    ukarch_auxspcb_get_uktlsp(cb) != probe->tlsp)
		return -EIO;
	if (check_cpu_id())
		return -EIO;
	if (!(uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_EFER) &
	      UK_ARCH_X86_64_EFER_SCE) ||
	    uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_STAR) != syscall_star ||
	    uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_LSTAR) != syscall_lstar ||
	    uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_SYSCALL_MASK) !=
		    syscall_mask)
		return -EIO;
	return 0;
}

static void __noreturn secondary_entry(struct uk_lcpu *lcpu)
{
	const __u64 idx = uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx);
	struct startup_probe *probe = &probes[idx];

	UK_ASSERT(uk_lcpu_get_current() == lcpu);
	probe->result = uk_lcpu_init(lcpu);
	uk_lcpu_tlsp_set(probe->tlsp);
	uk_lcpu_init_auxsp(probe->auxsp, probe->tlsp);
	probe->idt_base = read_idt_base();
#if CONFIG_LIBUKPAGING
	probe->active_pt = uk_paging_pt_get_active();
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKVMEM
	probe->active_vas = uk_vas_get_active();
#endif /* CONFIG_LIBUKVMEM */
#if CONFIG_LIBUKPLAT_NATIVE_PAGING
	probe->efer = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_EFER);
	probe->pat = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_PAT);
	probe->pt_root = uk_pal_pt_read_base();
#endif
	if (!probe->result)
		probe->result = check_context(probe);
	__atomic_store_n(&probe->ready, 1, __ATOMIC_RELEASE);

	while (!__atomic_load_n(&leave_startup, __ATOMIC_ACQUIRE))
		uk_arch_spinwait();

	/* Idle entry also completes startup. Only the first call counts. */
	uk_lcpu_startup_complete();
	uk_lcpu_idle();
}

static void startup_run(struct uk_lcpu_regs *regs __unused, void *arg)
{
	struct startup_probe *probe = arg;

	if (uk_pcpuvar_current_get(uk_pcpuvar_cpu_idx) != probe->idx ||
	    tls_marker != probe->idx)
		probe->result = -EIO;
	__atomic_add_fetch(&probe->ran, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&leave_callback, __ATOMIC_ACQUIRE))
		uk_arch_spinwait();
}

static int wait_flag(const unsigned int *flag, __nsec deadline)
{
	while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
		if (ukplat_monotonic_clock() >= deadline)
			return -ETIMEDOUT;
		uk_arch_spinwait();
	}
	return 0;
}

UK_TESTCASE(uklcpu_startup, queued_run_before_idle)
{
	const unsigned int cpus = uk_lcpu_discovered_count();
	__u64 targets[CONFIG_UKPLAT_CPU_MAXCOUNT];
	__u64 stack_ptrs[CONFIG_UKPLAT_CPU_MAXCOUNT];
	__uptr entries[CONFIG_UKPLAT_CPU_MAXCOUNT];
	unsigned int i, j, count, queued = 0;
	__nsec deadline;
	int rc, wait_rc;

	UK_TEST_EXPECT_SNUM_GT(cpus, 1);
	UK_TEST_EXPECT_SNUM_LE(cpus, CONFIG_UKPLAT_CPU_MAXCOUNT);
	if (cpus <= 1 || cpus > CONFIG_UKPLAT_CPU_MAXCOUNT)
		return;

	UK_TEST_EXPECT_SNUM_LE(ukarch_tls_area_align(), AP_TLS_ALIGN);
	UK_TEST_EXPECT_SNUM_LE(ukarch_tls_area_size(), AP_TLS_SIZE);
	if (ukarch_tls_area_align() > AP_TLS_ALIGN ||
	    ukarch_tls_area_size() > AP_TLS_SIZE)
		return;

	UK_TEST_EXPECT_ZERO(check_cpu_id());
	probes[0].idt_base = read_idt_base();
#if CONFIG_LIBUKPAGING
	UK_TEST_EXPECT_NOT_NULL(uk_paging_pt_get_active());
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKVMEM
	UK_TEST_EXPECT_NOT_NULL(uk_vas_get_active());
#endif /* CONFIG_LIBUKVMEM */
#if CONFIG_LIBUKPLAT_NATIVE_PAGING
	probes[0].pat = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_PAT);
	probes[0].pt_root = uk_pal_pt_read_base();
#endif
	syscall_star = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_STAR);
	syscall_lstar = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_LSTAR);
	syscall_mask = uk_arch_x86_64_rdmsrl(UK_ARCH_X86_64_MSR_SYSCALL_MASK);
	for (i = 1; i < cpus; i++) {
		struct startup_probe *probe = &probes[i];

		probe->idx = i;
		ukarch_tls_area_init(tls[i]);
		probe->tlsp = ukarch_tls_tlsp(tls[i]);
		probe->auxsp = ukarch_gen_sp(auxstacks[i], AP_STACK_SIZE);
		targets[i - 1] = i;
		stack_ptrs[i - 1] = ukarch_gen_sp(stacks[i], AP_STACK_SIZE);
		entries[i - 1] = (__uptr)secondary_entry;
	}

	count = cpus - 1;
	rc = uk_lcpu_start(targets, &count, stack_ptrs, entries, 0);
	if (rc || count != cpus - 1)
		goto finish;

	deadline = ukplat_monotonic_clock() + WAIT_NS;
	for (i = 1; i < cpus; i++) {
		struct uk_lcpu_func call = {
			.fn = startup_run,
			.user = &probes[i],
		};

		rc = wait_flag(&probes[i].ready, deadline);
		if (rc)
			goto finish;
		for (j = 0; j < i; j++)
			UK_TEST_EXPECT_SNUM_NQ(probes[j].idt_base,
					       probes[i].idt_base);
#if CONFIG_LIBUKPAGING
		UK_TEST_EXPECT_NULL(probes[i].active_pt);
#endif /* CONFIG_LIBUKPAGING */
#if CONFIG_LIBUKVMEM
		UK_TEST_EXPECT_NULL(probes[i].active_vas);
#endif /* CONFIG_LIBUKVMEM */
#if CONFIG_LIBUKPLAT_NATIVE_PAGING
		UK_TEST_EXPECT(probes[i].efer & UK_ARCH_X86_64_EFER_NXE);
		UK_TEST_EXPECT_SNUM_EQ(probes[i].pat, probes[0].pat);
		UK_TEST_EXPECT_SNUM_EQ(probes[i].pt_root, probes[0].pt_root);
#endif
		count = 1;
		rc = uk_lcpu_run(&targets[i - 1], &count, &call,
				 UK_LCPU_RFLG_DONOTBLOCK);
		if (rc || count != 1)
			goto finish;
		queued++;
	}

	__atomic_store_n(&leave_startup, 1, __ATOMIC_RELEASE);
	deadline = ukplat_monotonic_clock() + WAIT_NS;
	for (i = 1; i < cpus; i++) {
		rc = wait_flag(&probes[i].ran, deadline);
		if (rc)
			break;
	}

finish:
	__atomic_store_n(&leave_startup, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&leave_callback, 1, __ATOMIC_RELEASE);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(queued, cpus - 1);
	if (!queued)
		return;

	count = queued;
	wait_rc = uk_lcpu_wait(targets, &count, WAIT_NS);
	UK_TEST_EXPECT_ZERO(wait_rc);
	UK_TEST_EXPECT_SNUM_EQ(count, queued);
	for (i = 1; i <= count; i++) {
		UK_TEST_EXPECT_ZERO(probes[i].result);
		UK_TEST_EXPECT_SNUM_EQ(probes[i].ran, 1);
	}
}

uk_testsuite_late_prio(uklcpu_startup, NULL, 8);
