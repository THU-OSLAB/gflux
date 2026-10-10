// SPDX-License-Identifier: GPL-2.0
/* Shared image/control pages sit outside Linux's ordinary page allocator. */
static void gflux_test_seed_addresses(const struct gflux_boot_info *boot)
{
	const struct gflux_shared_segment *segments = (void *)boot->shared_segments;
	unsigned int i;

	for (i = 0; i < boot->shared_count; i++) {
		const struct gflux_shared_segment *s = &segments[i];
		unsigned long first = GFLUX_DIRECT_BASE + s->offset;
		unsigned long last = first + s->bytes - 1;

		BUG_ON(!s->bytes || !IS_ALIGNED(s->offset | s->physical | s->bytes, PAGE_SIZE));
		BUG_ON(__pa(first) != s->physical || (unsigned long)__va(s->physical) != first);
		BUG_ON(__pa(last) != s->physical + s->bytes - 1 ||
		       (unsigned long)__va(s->physical + s->bytes - 1) != last);
	}
	BUG_ON(__pa(__va(boot->memory_start)) != boot->memory_start);
	BUG_ON(__pa(__va(boot->pt_start)) != boot->pt_start);
	platform_debug("[gflux-r3] seed address conversion passed: instance=%llu ranges=%llu private_ram=1 private_pt=1\n",
		       boot->instance_id, boot->shared_count);
}
