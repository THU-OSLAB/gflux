// SPDX-License-Identifier: GPL-2.0
/* R3 image address translation, independent of platform I/O and boot entry. */
#include <linux/export.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/types.h>
#include <asm/platform.h>
#include <asm/image.h>
#include <asm/page.h>

unsigned long gflux_physical_bias;
/* Initialized before Linux starts; readers never mutate the descriptor. */
static struct {
	const struct gflux_shared_segment *segments;
	unsigned int count;
} image;
unsigned long gflux_image_phys(unsigned long offset)
{
	unsigned int i;
	for (i = 0; i < image.count; i++) {
		const struct gflux_shared_segment *s = &image.segments[i];
		if (offset >= s->offset && offset - s->offset < s->bytes)
			return s->physical + offset - s->offset;
	}
	return offset + gflux_physical_bias;
}
EXPORT_SYMBOL(gflux_image_phys);
unsigned long gflux_seed_virt(unsigned long physical)
{
	unsigned int i;

	for (i = 0; i < image.count; i++) {
		const struct gflux_shared_segment *s = &image.segments[i];
		if (physical >= s->physical && physical - s->physical < s->bytes)
			return GFLUX_DIRECT_BASE + s->offset + physical - s->physical;
	}
	return GFLUX_DIRECT_BASE + physical - gflux_physical_bias;
}
EXPORT_SYMBOL(gflux_seed_virt);

int __init gflux_image_init(const struct gflux_boot_info *boot)
{
	if (boot->shared_count > 33 || (boot->shared_count && !boot->shared_segments))
	    return -EINVAL;
	gflux_physical_bias = boot->physical_bias;
	image.segments = (void *)boot->shared_segments;
	image.count = boot->shared_count;
	return 0;
}
