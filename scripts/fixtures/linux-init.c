/* SPDX-License-Identifier: GPL-2.0 */
/* Freestanding Linux-ABI application regression. No guest service gates or
 * pre-rewritten calls: executable bytes pass through the real guest loader.
 */
typedef unsigned long word;
#define SYS_WRITE 1
#define SYS_MMAP 9
#define SYS_MPROTECT 10
#define SYS_MUNMAP 11
#define SYS_BRK 12
#define SYS_RT_SIGACTION 13
#define SYS_GETPID 39
#define SYS_FORK 57
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define SYS_KILL 62
#define SYS_ARCH_PRCTL 158
#define SYS_EXIT_GROUP 231
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 32
#define PAGE_SIZE 4096
#define SIGUSR1 10
#define SIGSEGV 11
#define ENOEXEC 8
#define WAIT_SIGNAL_MASK 0x7f
#define SA_RESTORER 0x04000000
#define ARCH_SET_FS 0x1002
#define TEST_FSBASE 0x600000006000UL

static inline long syscall6(long nr, word a, word b, word c, word d, word e, word f)
{
	register word r10 __asm__("r10") = d;
	register word r8 __asm__("r8") = e;
	register word r9 __asm__("r9") = f;
	__asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c),
			 "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory", "cc");
	return nr;
}
#define sc0(n) syscall6(n, 0, 0, 0, 0, 0, 0)
#define sc2(n,a,b) syscall6(n, (word)(a), (word)(b), 0, 0, 0, 0)
#define sc3(n,a,b,c) syscall6(n, (word)(a), (word)(b), (word)(c), 0, 0, 0)

static volatile unsigned int signal_seen;
extern void gflux_init_sigreturn(void);
extern long gflux_init_redzone_probe(void);
extern long gflux_init_signal_probe(long pid);

static void signal_handler(int signal)
{
	if (signal == SIGUSR1)
		signal_seen++;
	__asm__ volatile("pxor %%xmm0, %%xmm0" : : : "xmm0");
}

static __attribute__((noreturn)) void fail(void)
{
	static const char message[] = "[gflux-init] application regression FAILED\n";
	sc3(SYS_WRITE, 1, message, sizeof(message) - 1);
	sc2(SYS_EXIT_GROUP, 1, 0);
	for (;;) { }
}

static word fsbase(void)
{
	word value;
	__asm__ volatile("rdfsbase %0" : "=r"(value));
	return value;
}

void gflux_init_tests(void)
{
	struct sigaction {
		void (*handler)(int);
		word flags;
		void (*restorer)(void);
		word mask;
	} action = { signal_handler, SA_RESTORER, gflux_init_sigreturn, 0 };
	static const unsigned char jit_code[] = { 0xb8, SYS_GETPID, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	static const unsigned char return_code[] = { 0xb8, 42, 0, 0, 0, 0xc3 };
	static const char message[] = "[gflux-init] regressions passed: user_fault=1 redzone=1 fs_signal_simd=1 jit_restore=1 fork_cow=1 brk_discard=1 rejection_nx=1\n";
	volatile word *data;
	volatile unsigned char *code;
	long pid = sc0(SYS_GETPID), child;
	unsigned int status = ~0U, i;
	long (*jit)(void);
	word old_brk, heap_page;

	if (pid != 1 || gflux_init_redzone_probe() != pid)
		fail();
	data = (void *)syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	code = (void *)syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	if ((word)data >= -4095UL || (word)code >= -4095UL)
		fail();
	*data = 0x12345678;
	if (*data != 0x12345678)
		fail();
	if (sc2(SYS_ARCH_PRCTL, ARCH_SET_FS, TEST_FSBASE) || fsbase() != TEST_FSBASE)
		fail();
	if (syscall6(SYS_RT_SIGACTION, SIGUSR1, (word)&action, 0, sizeof(word), 0, 0))
		fail();
	if (gflux_init_signal_probe(pid) || signal_seen != 1 || fsbase() != TEST_FSBASE)
		fail();
	if (sc2(SYS_ARCH_PRCTL, ARCH_SET_FS, 0) || fsbase())
		fail();
	for (i = 0; i < sizeof(jit_code); i++)
		code[i] = jit_code[i];
	jit = (void *)code;
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) || jit() != pid)
		fail();
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_WRITE) ||
	    code[5] != 0x0f || code[6] != 0x05)
		fail();
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) || jit() != pid)
		fail();
	child = sc0(SYS_FORK);
	if (child < 0)
		fail();
	if (!child) {
		/* Child metadata restoration must not alter the parent's executable
		 * bytes or its COW data, and must survive a fresh rewrite afterward.
		 */
		*data = 0x87654321;
		if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_WRITE) ||
		    code[5] != 0x0f || code[6] != 0x05 ||
		    sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) || jit() != sc0(SYS_GETPID))
			fail();
		sc2(SYS_EXIT, 0, 0);
		fail();
	}
	if (syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child ||
	    status || *data != 0x12345678 || jit() != pid)
		fail();
	/* A rejected prefixed syscall must never gain execute permission. A
	 * child probes that NX boundary; the parent requires a real SIGSEGV.
	 */
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_WRITE))
		fail();
	code[0] = 0xf3;
	code[1] = 0x0f;
	code[2] = 0x05;
	code[3] = 0xc3;
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) != -ENOEXEC)
		fail();
	child = sc0(SYS_FORK);
	if (child < 0)
		fail();
	if (!child) {
		jit();
		sc2(SYS_EXIT, 42, 0);
		fail();
	}
	if (syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child ||
	    (status & WAIT_SIGNAL_MASK) != SIGSEGV)
		fail();
	if (sc2(SYS_MUNMAP, code, PAGE_SIZE) || sc2(SYS_MUNMAP, data, PAGE_SIZE))
		fail();
	/* brk unmaps internally, without the architecture munmap wrapper. Its
	 * committed unmap must discard records before a fresh mapping reuses VA.
	 */
	old_brk = sc0(SYS_BRK);
	heap_page = (old_brk + PAGE_SIZE - 1) & -PAGE_SIZE;
	if ((word)sc2(SYS_BRK, heap_page + PAGE_SIZE, 0) != heap_page + PAGE_SIZE)
		fail();
	code = (void *)heap_page;
	jit = (void *)code;
	for (i = 0; i < sizeof(jit_code); i++)
		code[i] = jit_code[i];
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) || jit() != pid ||
	    (word)sc2(SYS_BRK, old_brk, 0) != old_brk ||
	    (word)sc2(SYS_BRK, heap_page + PAGE_SIZE, 0) != heap_page + PAGE_SIZE)
		fail();
	for (i = 0; i < sizeof(return_code); i++)
		code[i] = return_code[i];
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC) || jit() != 42 ||
	    (word)sc2(SYS_BRK, old_brk, 0) != old_brk)
		fail();
	if (sc3(SYS_WRITE, 1, message, sizeof(message) - 1) != sizeof(message) - 1)
		fail();
}
