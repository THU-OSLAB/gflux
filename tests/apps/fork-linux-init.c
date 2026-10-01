/* SPDX-License-Identifier: GPL-2.0 */
/* Native Linux/KVM control only. Build with system libc, never Flux glibc. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	char command[4096] = {0};
	struct utsname name;
	int result = -1, console, fd;

	if (getpid() != 1) {
		fputs("fork-linux-init must run as guest PID 1\n", stderr);
		return 2;
	}
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
	console = open("/dev/console", O_RDWR);
	if (console < 0) return 1;
	for (int i = 0; i < 3; i++) dup2(console, i);
	if (console > 2) close(console);
	setvbuf(stdout, NULL, _IONBF, 0);
	if (mount("proc", "/proc", "proc", 0, NULL)) goto out;
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0) goto out;
	if (read(fd, command, sizeof(command) - 1) < 0) goto out;
	close(fd);
	if (uname(&name) || sysconf(_SC_NPROCESSORS_ONLN) != 1) goto out;
	printf("LINUX_CONTROL release=%s online=1\n", name.release);
	fd = open("/sys/devices/system/cpu/possible", O_RDONLY);
	if (fd >= 0) {
		char possible[128] = {0};
		if (read(fd, possible, sizeof(possible) - 1) > 0)
			printf("LINUX_POSSIBLE %s", possible);
		close(fd);
	}
	pid_t child = fork();
	if (child < 0) goto out;
	if (!child) {
		char *env[] = { "PATH=/bin:/usr/bin", "LD_BIND_NOW=1", NULL };
		char *args[] = { "/runtime/ld-linux-x86-64.so.2", "--library-path", "/runtime",
			strstr(command, "fork.diagnostic=1") ? "/bin/fork-diagnostic" :
			"/bin/flux-ae-bench-multiproc", "fork", "1", "2000", NULL };
		if (strstr(command, "cow.mode=copy") || strstr(command, "cow.mode=reuse")) {
			args[3] = "/bin/cow-path";
			args[4] = strstr(command, "cow.mode=copy") ? "copy" : "reuse";
			args[5] = "256";
			args[6] = NULL;
		}
		execve(args[0], args, env);
		perror("exec benchmark");
		_exit(127);
	}
	if (waitpid(child, &result, 0) != child || !WIFEXITED(result)) result = -1;
	else result = WEXITSTATUS(result);
out:
	printf("LINUX_CONTROL exit=%d\n", result);
	sync();
	reboot(RB_POWER_OFF);
	return 1;
}
