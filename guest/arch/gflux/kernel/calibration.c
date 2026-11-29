// SPDX-License-Identifier: GPL-2.0
/* Publication is shared only by trusted guest kernels using one exact Seed.
 * The page has the kernel protection key; applications cannot access it.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <asm/cpuid.h>
#include <asm/seed.h>

enum result_state {
	RESULT_EMPTY,
	RESULT_WRITING,
	RESULT_READY,
	RESULT_FAILED,
};

#define SIGNATURE_WORDS 9
#define RESULT_WAIT_MS 1000

struct seed_result {
	u32 state;
	u32 key[SIGNATURE_WORDS];
	u32 first, second;
};

struct gflux_seed_state {
	struct seed_result admission, raid6;
};

static struct {
	struct gflux_seed_state *shared;
	bool admission_writer;
	bool raid_writer;
} calibration;

void __init gflux_seed_init(unsigned long address)
{
	calibration.shared = (void *)address;
}

static void signature(u32 *key)
{
	u32 a, b, c, d, hi, maximum;

	cpuid_count(0, 0, &maximum, &b, &c, &d);
	/* Exclude the logical APIC ID; include ISA and enabled xstate. */
	cpuid_count(1, 0, &a, &b, &c, &d);
	key[0] = a;
	key[1] = c;
	key[2] = d;
	cpuid_count(7, 0, &a, &b, &c, &d);
	key[3] = b;
	key[4] = c;
	key[5] = d;
	asm volatile("xgetbv" : "=a"(a), "=d"(hi) : "c"(0));
	key[6] = a;
	key[7] = hi;
	key[8] = 0;
	if (maximum >= 0x1a) {
		cpuid_count(0x1a, 0, &a, &b, &c, &d);
		key[8] = a; /* Hybrid core type/native model, if advertised. */
	}
}

static bool acquire_result(struct seed_result *r, bool *writer,
			   u32 *first, u32 *second)
{
	u32 key[SIGNATURE_WORDS];
	unsigned int wait;

	signature(key);
	if (cmpxchg(&r->state, RESULT_EMPTY, RESULT_WRITING) == RESULT_EMPTY) {
		memcpy(r->key, key, sizeof(key));
		*writer = true;
		return false;
	}
	/* Sleeping permits the sibling publisher to run on a shared worker.
	 * A failed/stalled publisher falls back to ordinary initialization.
	 */
	for (wait = 0; wait < RESULT_WAIT_MS && smp_load_acquire(&r->state) == RESULT_WRITING; wait++)
		msleep(1);
	if (smp_load_acquire(&r->state) != RESULT_READY || memcmp(r->key, key, sizeof(key)))
		return false;
	*first = r->first;
	*second = r->second;
	return true;
}

static void publish_result(struct seed_result *r, u32 first, u32 second)
{
	r->first = first;
	r->second = second;
	smp_store_release(&r->state, RESULT_READY);
}

bool gflux_seed_admission(int *gates)
{
	u32 first, second;

	if (!calibration.shared || !acquire_result(&calibration.shared->admission, &calibration.admission_writer, &first, &second))
		return false;
	*gates = first;
	return true;
}

void gflux_seed_publish_admission(int gates)
{
	if (calibration.shared && calibration.admission_writer) {
		if (gates >= 0)
			publish_result(&calibration.shared->admission, gates, 0);
		else
			smp_store_release(&calibration.shared->admission.state, RESULT_FAILED);
		calibration.admission_writer = false;
	}
}

bool gflux_seed_raid6(unsigned int *gen, unsigned int *rec)
{
	return calibration.shared && acquire_result(&calibration.shared->raid6, &calibration.raid_writer, gen, rec);
}

void gflux_seed_publish_raid6(unsigned int gen, unsigned int rec)
{
	if (calibration.shared && calibration.raid_writer) {
		if (gen != UINT_MAX && rec != UINT_MAX)
			publish_result(&calibration.shared->raid6, gen, rec);
		else
			smp_store_release(&calibration.shared->raid6.state, RESULT_FAILED);
		calibration.raid_writer = false;
	}
}
EXPORT_SYMBOL_GPL(gflux_seed_raid6);
EXPORT_SYMBOL_GPL(gflux_seed_publish_raid6);
