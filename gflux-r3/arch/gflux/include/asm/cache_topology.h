/* SPDX-License-Identifier: GPL-2.0 */
/* Pure CPUID decoding; also compiled by the host-side unit test. */
#ifndef _ASM_GFLUX_CACHE_TOPOLOGY_H
#define _ASM_GFLUX_CACHE_TOPOLOGY_H

struct gflux_cpuid_result {
	unsigned int eax, ebx, ecx, edx;
};

typedef void (*gflux_cpuid_reader)(unsigned int leaf, unsigned int subleaf,
				   struct gflux_cpuid_result *result);

struct gflux_cache_id {
	unsigned int id, shift, level;
	struct gflux_cpuid_result parameters;
};

/* Intel topology enumeration 1.4.1: matching APIC-ID ranges alone are not
 * sufficient on asymmetric CPUs; the complete cache parameters must agree.
 */
static inline int gflux_cache_same(struct gflux_cache_id a, struct gflux_cache_id b)
{
	return a.level && a.level == b.level && a.shift == b.shift && a.id == b.id &&
		a.parameters.eax == b.parameters.eax &&
		a.parameters.ebx == b.parameters.ebx &&
		a.parameters.ecx == b.parameters.ecx &&
		a.parameters.edx == b.parameters.edx;
}

static inline int gflux_cache_discover(gflux_cpuid_reader read,
				     struct gflux_cache_id *result)
{
	struct gflux_cpuid_result r;
	struct gflux_cache_id cache = { 0 };
	unsigned int max_leaf, apic_id, index;

	*result = cache;
	read(0, 0, &r);
	max_leaf = r.eax;
	/* GenuineIntel. Other vendors need their own cache/APIC rules, not
	 * accidental interpretation of Intel's leaf on an AMD or Hygon CPU.
	 */
	if (r.ebx != 0x756e6547 || r.edx != 0x49656e69 || r.ecx != 0x6c65746e ||
	    max_leaf < 4)
		return 0;
	read(1, 0, &r);
	apic_id = r.ebx >> 24;
	if (max_leaf >= 0xb) {
		read(0xb, 0, &r);
		if (r.ebx & 0xffff)
			apic_id = r.edx;
	}
	if (max_leaf >= 0x1f) {
		read(0x1f, 0, &r);
		if (r.ebx & 0xffff)
			apic_id = r.edx;
	}
	/* Intel SDM CPUID.4 and Linux x86 cacheinfo: ceil(log2(sharing))
	 * low APIC-ID bits identify sharers. This is not modulo sharing.
	 * Bound enumeration so a malformed VMM cannot hang CPU startup.
	 */
	for (index = 0; index < 32; index++) {
		unsigned int type, level, sharing_minus_one, shift = 0;

		read(4, index, &r);
		type = r.eax & 31;
		if (!type) {
			*result = cache;
			return cache.level != 0;
		}
		if (type != 1 && type != 3)
			continue;
		level = (r.eax >> 5) & 7;
		if (!level)
			return 0;
		sharing_minus_one = (r.eax >> 14) & 0xfff;
		while (sharing_minus_one) {
			shift++;
			sharing_minus_one >>= 1;
		}
		if (level == cache.level && shift != cache.shift)
			return 0;
		if (level > cache.level) {
			cache.id = apic_id >> shift;
			cache.shift = shift;
			cache.level = level;
			cache.parameters = r;
		}
	}
	return 0;
}
#endif
