// SPDX-License-Identifier: GPL-2.0
/* Read-only guest CPUID/topology diagnostic; use as a separate PID1 image. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <unistd.h>

unsigned int gflux_libc_entry_pkru;

static void cpuid(unsigned int leaf, unsigned int subleaf, unsigned int out[4])
{
	asm volatile("cpuid" : "=a"(out[0]), "=b"(out[1]),
		     "=c"(out[2]), "=d"(out[3]) : "0"(leaf), "2"(subleaf));
}

int main(void)
{
	cpu_set_t saved, one;
	unsigned int max_leaf, max_ext, v[4], index;
	int cpu;

	if (sched_getaffinity(0, sizeof(saved), &saved))
		return 1;
	for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
		if (!CPU_ISSET(cpu, &saved))
			continue;
		CPU_ZERO(&one);
		CPU_SET(cpu, &one);
		if (sched_setaffinity(0, sizeof(one), &one) || sched_getcpu() != cpu)
			return 1;
		cpuid(0, 0, v);
		max_leaf = v[0];
		cpuid(0x80000000, 0, v);
		max_ext = v[0];
		cpuid(1, 0, v);
		printf("[cpu-topology] cpu=%d initial_apic=%u max_leaf=%x max_ext=%x\n",
		       cpu, v[1] >> 24, max_leaf, max_ext);
		if (max_leaf >= 0xb) {
			cpuid(0xb, 0, v);
			printf("[cpu-topology] cpu=%d x2apic=%u smt_shift=%u\n",
			       cpu, v[3], v[0] & 31);
		}
		if (max_leaf >= 4) {
			for (index = 0; index < 16; index++) {
				cpuid(4, index, v);
				if (!(v[0] & 31))
					break;
				printf("[cpu-topology] cpu=%d cache=%u type=%u level=%u sharing=%u eax=%x ebx=%x ecx=%x edx=%x\n",
				       cpu, index, v[0] & 31, (v[0] >> 5) & 7,
				       ((v[0] >> 14) & 0xfff) + 1,
				       v[0], v[1], v[2], v[3]);
			}
		}
	}
	if (sched_setaffinity(0, sizeof(saved), &saved))
		return 1;
	puts("[cpu-topology] complete");
	fflush(NULL);
	for (;;)
		pause();
}
