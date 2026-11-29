#include "../syscall.h"
#include <linux/fcntl.h>
#include <linux/printk.h>
#include <linux/syscalls.h>
#include <asm/ptrace.h>
#include <asm/host_mm.h>
#include "../mm.h"
#include <asm/unistd.h>
#include <asm/ioctl.h>

int gflux_host_dev_fd = -1;

void gflux_host_mm_init(void)
{
	gflux_host_dev_fd =
		host_syscall(__NR_open, GFLUX_MM_DEV_PATH, O_RDWR | O_CLOEXEC);
	if (gflux_host_dev_fd < 0) {
		pr_err("failed to open " GFLUX_MM_DEV_PATH "\n");
	}
}

void gflux_host_mm_exit(void)
{
	if (gflux_host_dev_fd >= 0) {
		host_syscall(__NR_close, gflux_host_dev_fd);
		gflux_host_dev_fd = -1;
	}
}
