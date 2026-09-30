/* SPDX-License-Identifier: GPL-2.0 */
/* Guest-only layout control; never changes the host's randomize_va_space. */
#include <stdio.h>
#include <sys/personality.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int previous;

	if (argc < 2)
		return 2;
	previous = personality(0xffffffffUL);
	if (previous < 0 || personality((unsigned long)previous | ADDR_NO_RANDOMIZE) < 0) {
		perror("personality");
		return 2;
	}
	dprintf(STDOUT_FILENO, "BENCH_EXEC no_aslr=1 guest_only=1\n");
	execv(argv[1], argv + 1);
	perror("execv");
	return 2;
}
