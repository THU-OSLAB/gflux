// SPDX-License-Identifier: GPL-2.0
/* Read-only observation, never a request to change a counter or MM policy. */
#include <linux/init.h>
#include <linux/preempt.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <asm/platform.h>
#include <uapi/asm/gflux_path_stats.h>

static int snapshot(struct gflux_path_snapshot *data)
{
	long result = GFLUX_SERVICE_PATH_COUNTERS;

	data->version = GFLUX_PATH_STATS_VERSION;
	data->tsc_hz = gflux_tsc_hz;
	preempt_disable();
	data->cpu = raw_smp_processor_id();
	asm volatile("int %3" : "+a"(result) : "D"(data->counters),
		"S"(sizeof(data->counters)), "i"(GFLUX_SERVICE_VECTOR) : "memory", "cc");
	preempt_enable();
	return result;
}

static long path_stats_ioctl(struct file *file, unsigned int command, unsigned long argument)
{
	struct gflux_path_snapshot data = {};
	size_t size = sizeof(data);
	int error;

	if (command == GFLUX_PATH_STATS_SNAPSHOT_V1)
		size = sizeof(struct gflux_path_snapshot_v1);
	else if (command != GFLUX_PATH_STATS_SNAPSHOT)
		return -ENOTTY;
	error = snapshot(&data);
	if (error) return error;
	if (command == GFLUX_PATH_STATS_SNAPSHOT_V1)
		data.version = 1;
	return copy_to_user((void __user *)argument, &data, size) ? -EFAULT : 0;
}

static int path_stats_show(struct seq_file *seq, void *unused)
{
	struct gflux_path_snapshot data = {};
	unsigned int i;
	int error = snapshot(&data);

	if (error) return error;
	seq_printf(seq, "version %u\ncpu %u\ntsc_hz %llu\nobserver_services 1\n",
		data.version, data.cpu, data.tsc_hz);
	for (i = 0; i < GFLUX_PATH_COUNTER_COUNT; i++)
		seq_printf(seq, "counter_%u %llu\n", i, data.counters[i]);
	return 0;
}

static int path_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, path_stats_show, NULL);
}

static const struct proc_ops path_stats_ops = {
	.proc_open = path_stats_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
	.proc_ioctl = path_stats_ioctl,
};

static int __init path_stats_init(void)
{
	return proc_create("gflux_path_stats", 0444, NULL, &path_stats_ops) ? 0 : -ENOMEM;
}
fs_initcall(path_stats_init);
