// SPDX-License-Identifier: GPL-2.0
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <asm/cache_topology.h>

static unsigned int apic, sharing, max_leaf, calls4, offset_b;
static int intel, topology, endless, instruction_only, bad_level, drop_1f;

static void fixture(unsigned int leaf, unsigned int index,
		    struct gflux_cpuid_result *r)
{
	memset(r, 0, sizeof(*r));
	if (!leaf) {
		r->eax = max_leaf;
		if (intel) {
			r->ebx = 0x756e6547;
			r->edx = 0x49656e69;
			r->ecx = 0x6c65746e;
		}
	} else if (leaf == 1) {
		r->ebx = apic << 24;
	} else if (leaf == 0xb || leaf == 0x1f) {
		r->ebx = leaf == 0x1f && drop_1f ? 0 : topology;
		r->edx = apic + (leaf == 0xb ? offset_b : 0);
	} else if (leaf == 4) {
		calls4++;
		if (index >= 3 && !endless)
			return;
		r->eax = (instruction_only ? 2 : 3) |
			 ((bad_level ? 0 : index < 2 ? index + 1 : 3) << 5) |
			 ((sharing - 1) << 14);
	}
}

int main(void)
{
	struct gflux_cache_id a, b;
	unsigned int id;

	intel = topology = 1;
	max_leaf = 0x1f;
	sharing = 32;
	for (id = 1; id <= 16; id++) {
		apic = id;
		assert(gflux_cache_discover(fixture, &a));
		assert(a.id == 0 && a.shift == 5 && a.level == 3);
	}
	apic = 32;
	assert(gflux_cache_discover(fixture, &b));
	assert(!gflux_cache_same(a, b));
	apic = 0x120;
	assert(gflux_cache_discover(fixture, &a) && a.id == 9);
	offset_b = 32;
	assert(gflux_cache_discover(fixture, &a) && a.id == 9);
	drop_1f = 1;
	assert(gflux_cache_discover(fixture, &a) && a.id == 10);
	drop_1f = 0;
	max_leaf = 0xb;
	assert(gflux_cache_discover(fixture, &a) && a.id == 10);
	max_leaf = 0x1f;
	offset_b = 0;
	/* Round up the ID width; a six-thread cache uses three low bits. */
	sharing = 6;
	apic = 7;
	assert(gflux_cache_discover(fixture, &a) && a.id == 0 && a.shift == 3);
	apic = 8;
	assert(gflux_cache_discover(fixture, &b) && b.id == 1);
	assert(!gflux_cache_same(a, b));
	b = a;
	b.shift++;
	assert(!gflux_cache_same(a, b));
	b = a;
	b.level--;
	assert(!gflux_cache_same(a, b));
	/* Matching ID ranges do not prove the same physical cache on asymmetric
	 * CPUs: Intel requires all four deterministic-cache registers to match.
	 */
	b = a;
	b.parameters.eax ^= 1U << 8;
	assert(!gflux_cache_same(a, b));
	b = a;
	b.parameters.ebx++;
	assert(!gflux_cache_same(a, b));
	b = a;
	b.parameters.ecx++;
	assert(!gflux_cache_same(a, b));
	b = a;
	b.parameters.edx++;
	assert(!gflux_cache_same(a, b));
	sharing = 1;
	apic = 9;
	assert(gflux_cache_discover(fixture, &a) && a.id == 9 && !a.shift);
	max_leaf = 4;
	apic = 0xfe;
	assert(gflux_cache_discover(fixture, &a) && a.id == 0xfe);
	max_leaf = 0x1f;
	topology = 0;
	assert(gflux_cache_discover(fixture, &a) && a.id == 0xfe);
	intel = 0;
	calls4 = 0;
	assert(!gflux_cache_discover(fixture, &a) && !a.level && !calls4);
	intel = 1;
	max_leaf = 3;
	assert(!gflux_cache_discover(fixture, &a));
	max_leaf = 4;
	instruction_only = 1;
	assert(!gflux_cache_discover(fixture, &a));
	instruction_only = 0;
	bad_level = 1;
	assert(!gflux_cache_discover(fixture, &a));
	bad_level = 0;
	endless = 1;
	calls4 = 0;
	assert(!gflux_cache_discover(fixture, &a) && calls4 == 32 && !a.level);
	puts("cache topology decoder passed: sparse_ids=1 sharing_width=1 fallback=1 bounded=1");
	return 0;
}
