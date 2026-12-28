/* SPDX-License-Identifier: BSD-3-Clause */

#include <uk/arch/util.h>
#include <uk/arch/x86_64.h>
#include <uk/print.h>
#include <uk/test.h>

UK_TESTCASE(ukboot_x86_smep, control_register_matches_cpu_feature)
{
	__u32 eax, ebx, ecx, edx;
	unsigned int supported = 0;
	unsigned int enabled;
	__u64 cr4;

	uk_arch_x86_64_cpuid(0, 0, &eax, &ebx, &ecx, &edx);
	if (eax >= 7) {
		uk_arch_x86_64_cpuid(7, 0, &eax, &ebx, &ecx, &edx);
		supported = !!(ebx & UK_ARCH_X86_64_CPUID7_EBX_SMEP);
	}

	asm volatile ("mov %%cr4, %0" : "=r"(cr4));
	enabled = !!(cr4 & UK_ARCH_X86_64_CR4_SMEP);
	uk_pr_info("SMEP boot feature=%u cr4=%u\n", supported, enabled);
	UK_TEST_EXPECT_SNUM_EQ(enabled, supported);
}

uk_testsuite_register(ukboot_x86_smep, NULL);
