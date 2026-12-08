// SPDX-License-Identifier: GPL-2.0
/* CPU identity, capabilities and driver feature matching. */
#include <linux/cache.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include <asm/cpu_device_id.h>
#include <asm/cpufeature.h>
#include <asm/cpuid.h>
#include <asm/fpu.h>
#include <asm/processor.h>

struct cpuinfo_x86 boot_cpu_data __read_mostly;
EXPORT_SYMBOL(boot_cpu_data);

static void get_cpu_cap(struct cpuinfo_x86 *c)
{
	u32 eax, ebx, ecx, edx;

	/* Disabling the serial number may affect the cpuid level */
	c->cpuid_level = cpuid_eax(0);

	/* Intel-defined flags: level 0x00000001 */
	if (c->cpuid_level >= 0x00000001) {
		cpuid(0x00000001, &eax, &ebx, &ecx, &edx);

		c->x86_capability[CPUID_1_ECX] = ecx;
		c->x86_capability[CPUID_1_EDX] = edx;
	}

	/* Thermal and Power Management Leaf: level 0x00000006 (eax) */
	if (c->cpuid_level >= 0x00000006)
		c->x86_capability[CPUID_6_EAX] = cpuid_eax(0x00000006);

	/* Additional Intel-defined flags: level 0x00000007 */
	if (c->cpuid_level >= 0x00000007) {
		cpuid_count(0x00000007, 0, &eax, &ebx, &ecx, &edx);
		c->x86_capability[CPUID_7_0_EBX] = ebx;
		c->x86_capability[CPUID_7_ECX] = ecx;
		c->x86_capability[CPUID_7_EDX] = edx;

		/* Check valid sub-leaf index before accessing it */
		if (eax >= 1) {
			cpuid_count(0x00000007, 1, &eax, &ebx, &ecx, &edx);
			c->x86_capability[CPUID_7_1_EAX] = eax;
		}
	}

	/* Extended state features: level 0x0000000d */
	if (c->cpuid_level >= 0x0000000d) {
		cpuid_count(0x0000000d, 1, &eax, &ebx, &ecx, &edx);

		c->x86_capability[CPUID_D_1_EAX] = eax;
	}

	/* AMD-defined flags: level 0x80000001 */
	eax = cpuid_eax(0x80000000);
	c->extended_cpuid_level = eax;

	if ((eax & 0xffff0000) == 0x80000000) {
		if (eax >= 0x80000001) {
			cpuid(0x80000001, &eax, &ebx, &ecx, &edx);

			c->x86_capability[CPUID_8000_0001_ECX] = ecx;
			c->x86_capability[CPUID_8000_0001_EDX] = edx;
		}
	}

	if (c->extended_cpuid_level >= 0x80000007) {
		cpuid(0x80000007, &eax, &ebx, &ecx, &edx);

		c->x86_capability[CPUID_8000_0007_EBX] = ebx;
		c->x86_power = edx;
	}

	if (c->extended_cpuid_level >= 0x80000008) {
		cpuid(0x80000008, &eax, &ebx, &ecx, &edx);
		c->x86_capability[CPUID_8000_0008_EBX] = ebx;
	}

	if (c->extended_cpuid_level >= 0x8000000a)
		c->x86_capability[CPUID_8000_000A_EDX] = cpuid_edx(0x8000000a);

	if (c->extended_cpuid_level >= 0x8000001f)
		c->x86_capability[CPUID_8000_001F_EAX] = cpuid_eax(0x8000001f);

	if (c->extended_cpuid_level >= 0x80000021)
		c->x86_capability[CPUID_8000_0021_EAX] = cpuid_eax(0x80000021);
}

static void get_cpu_vendor(struct cpuinfo_x86 *c)
{
	unsigned int eax, ebx, ecx, edx;

	/* Get vendor_id */
	cpuid(0, &eax, &ebx, &ecx, &edx);
	memcpy(c->x86_vendor_id + 0, &ebx, 4);
	memcpy(c->x86_vendor_id + 4, &edx, 4);
	memcpy(c->x86_vendor_id + 8, &ecx, 4);
	c->x86_vendor_id[12] = '\0';

	if (strncmp(c->x86_vendor_id, "GenuineIntel", 12) == 0)
		c->x86_vendor = X86_VENDOR_INTEL;
	else if (strncmp(c->x86_vendor_id, "AuthenticAMD", 12) == 0)
		c->x86_vendor = X86_VENDOR_AMD;
	else
		c->x86_vendor = X86_VENDOR_UNKNOWN;
}

static void get_cpu_model(struct cpuinfo_x86 *c)
{
	unsigned int eax, ebx, ecx, edx;

	/* Get family/model/stepping from CPUID.1 */
	cpuid(1, &eax, &ebx, &ecx, &edx);
	int family = (eax >> 8) & 0xf;
	int model = (eax >> 4) & 0xf;
	int ext_model = (eax >> 16) & 0xf;
	if (family == 6 || family == 15)
		model |= (ext_model << 4);
	c->x86 = family;
	c->x86_model = model;
	c->x86_stepping = eax & 0xf;

	/* x86_model_id: from CPUID 0x80000002–4 */
	char *p = c->x86_model_id;
	for (int i = 0; i < 3; i++) {
		cpuid(0x80000002 + i, &eax, &ebx, &ecx, &edx);
		memcpy(p, &eax, 4);
		p += 4;
		memcpy(p, &ebx, 4);
		p += 4;
		memcpy(p, &ecx, 4);
		p += 4;
		memcpy(p, &edx, 4);
		p += 4;
	}
	c->x86_model_id[48] = '\0';
}

/* Intel CPUs that downclock when running AVX-512 code, as in upstream intel.c. */
static bool __init avx512_downclocks(const struct cpuinfo_x86 *c)
{
	switch (c->x86_vfm) {
	case INTEL_SKYLAKE_X:
	case INTEL_ICELAKE_X:
	case INTEL_ICELAKE_D:
	case INTEL_ICELAKE:
	case INTEL_ICELAKE_L:
	case INTEL_ICELAKE_NNPI:
	case INTEL_TIGERLAKE_L:
	case INTEL_TIGERLAKE:
		return true;
	}
	return false;
}

void __init fill_cpuinfo(struct cpuinfo_x86 *c)
{
	get_cpu_vendor(c);
	get_cpu_model(c);
	get_cpu_cap(c);
	gflux_fpu_init_cpu(c);
	if (avx512_downclocks(c))
		set_cpu_cap(c, X86_FEATURE_PREFER_YMM);
}

/**
 * x86_match_cpu - match current CPU again an array of x86_cpu_ids
 * @match: Pointer to array of x86_cpu_ids. Last entry terminated with
 *         {}.
 *
 * Return the entry if the current CPU matches the entries in the
 * passed x86_cpu_id match table. Otherwise NULL.  The match table
 * contains vendor (X86_VENDOR_*), family, model and feature bits or
 * respective wildcard entries.
 *
 * A typical table entry would be to match a specific CPU
 *
 * X86_MATCH_VENDOR_FAM_MODEL_FEATURE(INTEL, 6, VFM_MODEL(INTEL_BROADWELL),
 *				      X86_FEATURE_ANY, NULL);
 *
 * Fields can be wildcarded with %X86_VENDOR_ANY, %X86_FAMILY_ANY,
 * %X86_MODEL_ANY, %X86_FEATURE_ANY (except for vendor)
 *
 * Arrays used to match for this should also be declared using
 * MODULE_DEVICE_TABLE(x86cpu, ...)
 *
 * This always matches against the boot cpu, assuming models and features are
 * consistent over all CPUs.
 */
const struct x86_cpu_id *x86_match_cpu(const struct x86_cpu_id *match)
{
	const struct x86_cpu_id *m;
	struct cpuinfo_x86 *c = &boot_cpu_data;

	for (m = match;
	     m->vendor | m->family | m->model | m->steppings | m->feature;
	     m++) {
		if (m->vendor != X86_VENDOR_ANY && c->x86_vendor != m->vendor)
			continue;
		if (m->family != X86_FAMILY_ANY && c->x86 != m->family)
			continue;
		if (m->model != X86_MODEL_ANY && c->x86_model != m->model)
			continue;
		if (m->steppings != X86_STEPPING_ANY &&
		    !(BIT(c->x86_stepping) & m->steppings))
			continue;
		if (m->feature != X86_FEATURE_ANY && !cpu_has(c, m->feature))
			continue;
		return m;
	}
	return NULL;
}
EXPORT_SYMBOL(x86_match_cpu);
