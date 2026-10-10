/* SPDX-License-Identifier: GPL-2.0 */
#ifndef GFLUX_GUEST_CAPS_H
#define GFLUX_GUEST_CAPS_H

#include <errno.h>
#include <linux/capability.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Versioned launch order, shared with env's capability normalization. */
enum gflux_cap_set {
	GFLUX_CAP_BOUNDING, GFLUX_CAP_PERMITTED, GFLUX_CAP_EFFECTIVE,
	GFLUX_CAP_INHERITABLE, GFLUX_CAP_AMBIENT, GFLUX_CAP_SET_COUNT,
};
struct gflux_cap_policy {
	uint32_t present;
	uint64_t mask[GFLUX_CAP_SET_COUNT];
};

static int cap_data(int write, struct __user_cap_data_struct data[2])
{
	struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3, .pid = 0 };
	return syscall(write ? SYS_capset : SYS_capget, &header, data);
}

static int caps_valid(const struct gflux_cap_policy *policy)
{
	unsigned int set;
	_Static_assert(CAP_LAST_CAP < 63, "capability wire mask must fit u64");
	if (policy->present & ~((1U << GFLUX_CAP_SET_COUNT) - 1))
		return 0;
	for (set = 0; set < GFLUX_CAP_SET_COUNT; set++) {
		if (policy->mask[set] & ~((1ULL << (CAP_LAST_CAP + 1)) - 1))
			return 0;
		if (!(policy->present & (1U << set)) && policy->mask[set])
			return 0;
	}
	return 1;
}

static int caps_prepare(const struct gflux_cap_policy *policy, uid_t uid)
{
	struct __user_cap_data_struct data[2];
	unsigned int cap;

	if (!policy->present)
		return 0;
	/* Seed only the requested inheritable bits while setup has SETPCAP.
	 * An inheritable bit can legitimately outlive dropping its bounding bit.
	 */
	if (policy->present & (1U << GFLUX_CAP_INHERITABLE)) {
		if (cap_data(0, data)) return -1;
		data[0].inheritable = policy->mask[GFLUX_CAP_INHERITABLE];
		data[1].inheritable = policy->mask[GFLUX_CAP_INHERITABLE] >> 32;
		if (cap_data(1, data)) return -1;
	}
	/* Drop bounding bits before setuid clears effective SETPCAP. This does
	 * not retain bootstrap privileges in the eventual application.
	 */
	if (policy->present & (1U << GFLUX_CAP_BOUNDING)) {
		for (cap = 0; cap <= CAP_LAST_CAP; cap++) {
			if (!(policy->mask[GFLUX_CAP_BOUNDING] & (1ULL << cap)) &&
			    prctl(PR_CAPBSET_DROP, (unsigned long)cap, 0UL, 0UL, 0UL))
				return -1;
		}
	}
	return uid ? prctl(PR_SET_KEEPCAPS, 1UL, 0UL, 0UL, 0UL) : 0;
}

static int caps_apply(const struct gflux_cap_policy *policy, uid_t uid)
{
	struct __user_cap_data_struct data[2];
	uint64_t observed[GFLUX_CAP_SET_COUNT] = {};
	unsigned int cap, set;

	if (!policy->present)
		return 0;
	if (cap_data(0, data)) return -1;
#define APPLY_SET(field, set) do { \
	if (policy->present & (1U << (set))) { \
		data[0].field = policy->mask[set]; \
		data[1].field = policy->mask[set] >> 32; \
	} \
} while (0)
	APPLY_SET(permitted, GFLUX_CAP_PERMITTED);
	APPLY_SET(effective, GFLUX_CAP_EFFECTIVE);
	APPLY_SET(inheritable, GFLUX_CAP_INHERITABLE);
#undef APPLY_SET
	if (cap_data(1, data)) return -1;
	if (uid && prctl(PR_SET_KEEPCAPS, 0UL, 0UL, 0UL, 0UL)) return -1;
	if (policy->present & (1U << GFLUX_CAP_AMBIENT)) {
		if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0UL, 0UL, 0UL)) return -1;
		for (cap = 0; cap <= CAP_LAST_CAP; cap++) {
			if ((policy->mask[GFLUX_CAP_AMBIENT] & (1ULL << cap)) &&
			    prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, (unsigned long)cap, 0UL, 0UL))
				return -1;
		}
	}
	if (cap_data(0, data)) return -1;
	observed[GFLUX_CAP_PERMITTED] = data[0].permitted | (uint64_t)data[1].permitted << 32;
	observed[GFLUX_CAP_EFFECTIVE] = data[0].effective | (uint64_t)data[1].effective << 32;
	observed[GFLUX_CAP_INHERITABLE] = data[0].inheritable | (uint64_t)data[1].inheritable << 32;
	for (cap = 0; cap <= CAP_LAST_CAP; cap++) {
		int bound = prctl(PR_CAPBSET_READ, (unsigned long)cap, 0UL, 0UL, 0UL);
		int ambient = prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, (unsigned long)cap, 0UL, 0UL);
		if (bound < 0 || ambient < 0) return -1;
		if (bound) observed[GFLUX_CAP_BOUNDING] |= 1ULL << cap;
		if (ambient) observed[GFLUX_CAP_AMBIENT] |= 1ULL << cap;
	}
	for (set = 0; set < GFLUX_CAP_SET_COUNT; set++) {
		if ((policy->present & (1U << set)) && observed[set] != policy->mask[set]) {
			errno = EPERM;
			return -1;
		}
	}
	/* These are pre-exec sets. Ordinary Linux file/root/ambient rules still
	 * govern exec; do not fabricate capabilities after loading the program.
	 */
	return 0;
}
#endif
