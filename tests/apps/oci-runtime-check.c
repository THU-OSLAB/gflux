/* SPDX-License-Identifier: GPL-2.0 */
/* Build as a normal dynamic ELF; the guest must supply the modified Flux libc. */
#define _GNU_SOURCE
#include <gnu/libc-version.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/mpk.h"

static _Thread_local int tls = 17;

static unsigned int pkru(void)
{
	unsigned int value, high;
	__asm__ volatile("rdpkru" : "=a"(value), "=d"(high) : "c"(0));
	return value;
}

static void *worker(void *unused)
{
	if (tls != 17 || pkru() != GFLUX_MPK_APP_PKRU)
		return (void *)1;
	tls = 23;
	return NULL;
}

int main(void)
{
	static const unsigned char gate[] = { 0xff, 0x14, 0x25, 0x00, 0x00, 0x10, 0x00 };
	const unsigned char *code = (const unsigned char *)(uintptr_t)getpid;
	pthread_t thread;
	void *result;
	unsigned int i;
	int found = 0;

	for (i = 0; i + sizeof(gate) <= 64; i++)
		found |= !memcmp(code + i, gate, sizeof(gate));
	if (!found || strcmp(gnu_get_libc_version(), "2.39") || pkru() != GFLUX_MPK_APP_PKRU ||
	    pthread_create(&thread, NULL, worker, NULL) || pthread_join(thread, &result) || result || tls != 17)
		return 2;
	puts("[gflux-oci-runtime] passed: flux_libc=2.39 gate_0x100000=1 mpk=1 dynamic_pthread_tls=1");
	return 0;
}
