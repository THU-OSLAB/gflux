// SPDX-License-Identifier: GPL-2.0
/* Stable boot identity; independent of r0cpu diagnostic snapshots. */
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <asm/platform.h>

static int instance_id_show(struct seq_file *seq, void *unused)
{
	seq_printf(seq, "%lu\n", gflux_instance_id);
	return 0;
}

static int __init instance_id_init(void)
{
	return proc_create_single("gflux_instance_id", 0444, NULL,
				  instance_id_show) ? 0 : -ENOMEM;
}
device_initcall(instance_id_init);
