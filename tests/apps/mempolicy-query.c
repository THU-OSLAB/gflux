/* SPDX-License-Identifier: GPL-2.0 */
/* Policy queries must distinguish application VMAs from runtime reservations. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/mempolicy.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { \
	fprintf(stderr, "MEMPOLICY_QUERY line=%d errno=%d: %s\n", __LINE__, errno, #c); \
	exit(2); } } while (0)

static void reject(uintptr_t address, unsigned long flags,
		   unsigned long maxnode, int expected_errno)
{
	int policy = 0x4321;
	unsigned long nodes = 0x1234;

	errno = 0;
	CHECK(syscall(SYS_get_mempolicy, &policy, &nodes, maxnode,
		      address, flags) == -1 && errno == expected_errno);
	CHECK(policy == 0x4321 && nodes == 0x1234);
}

int main(void)
{
	long page_size = sysconf(_SC_PAGESIZE);
	int policy;
	void *page;

	CHECK(page_size > 0);
	page = mmap(NULL, page_size, PROT_NONE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(page != MAP_FAILED);
	/* Querying policy does not require readable data or a populated page. */
	CHECK(!syscall(SYS_get_mempolicy, &policy, NULL, 0,
		       (uintptr_t)page, MPOL_F_ADDR) && policy == MPOL_DEFAULT);
	CHECK(!syscall(SYS_get_mempolicy, NULL, NULL, 0,
		       (uintptr_t)page, MPOL_F_ADDR));
	reject(0, MPOL_F_ADDR, 64, EFAULT);
	reject(page_size - 1, MPOL_F_ADDR | MPOL_F_NODE, 64, EFAULT);
	/* gFlux's ABI header is also runtime-owned; stock Linux has no VMA here. */
	reject(0x100000, MPOL_F_ADDR, 64, EFAULT);
	reject(0, MPOL_F_ADDR | (1UL << 31), 64, EINVAL);
	reject(0, MPOL_F_ADDR | MPOL_F_MEMS_ALLOWED, 64, EINVAL);
	reject(0, MPOL_F_ADDR, 0, EINVAL);
	CHECK(!munmap(page, page_size));
	puts("MEMPOLICY_QUERY passed: app_vma=1 prot_none=1 reserved=1 error_order=1 unchanged_outputs=1");
	return 0;
}
