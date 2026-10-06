/* SPDX-License-Identifier: GPL-2.0 */
/* Freestanding Linux-ABI application regression. No guest R0 syscall gates or
 * pre-rewritten calls: executable bytes pass through the real guest loader.
 */
typedef unsigned long word;
#define SYS_WRITE 1
#define SYS_CLOSE 3
#define SYS_MMAP 9
#define SYS_MPROTECT 10
#define SYS_MUNMAP 11
#define SYS_BRK 12
#define SYS_RT_SIGACTION 13
#define SYS_PWRITE64 18
#define SYS_GETPID 39
#define SYS_PTRACE 101
#define SYS_FORK 57
#define SYS_EXIT 60
#define SYS_WAIT4 61
#define SYS_KILL 62
#define SYS_FTRUNCATE 77
#define SYS_ARCH_PRCTL 158
#define SYS_PRCTL 157
#define SYS_IOPL 172
#define SYS_IOPERM 173
#define SYS_EXIT_GROUP 231
#define SYS_MEMFD_CREATE 319
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 32
#define MAP_FIXED_NOREPLACE 0x100000
#define MFD_EXEC 0x0010
#define PAGE_SIZE 4096
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGTRAP 5
#define SIGILL 4
#define SIGSEGV 11
#define ENOEXEC 8
#define ENOSYS 38
#define WAIT_SIGNAL_MASK 0x7f
#define SA_RESTORER 0x04000000
#define SA_SIGINFO 4
#define ARCH_SET_FS 0x1002
#define TEST_APP_PKRU 0xffffffe3U
#define TEST_SHARED_HEADER 0x100000UL

static inline long syscall6(long nr, word a, word b, word c, word d, word e, word f)
{
	register word r10 __asm__("r10") = d;
	register word r8 __asm__("r8") = e;
	register word r9 __asm__("r9") = f;
	/* Keep this base fixture usable with MPK-off zpoline: its two-byte
	 * rewrite cannot straddle a page. Dedicated boundary tests remain separate.
	 */
	__asm__ volatile(".balign 2\n\tsyscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c),
			 "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory", "cc");
	return nr;
}
#define sc0(n) syscall6(n, 0, 0, 0, 0, 0, 0)
#define sc2(n,a,b) syscall6(n, (word)(a), (word)(b), 0, 0, 0, 0)
#define sc3(n,a,b,c) syscall6(n, (word)(a), (word)(b), (word)(c), 0, 0, 0)

static volatile unsigned int signal_seen;
volatile unsigned int gflux_init_entry_pkru;
static const char *mpk_stage;
extern void gflux_init_sigreturn(void);
extern long gflux_init_redzone_probe(void);
extern long gflux_init_signal_probe(long pid);
extern long gflux_init_df_probe(void);
extern long gflux_init_step_probe(long pid);
extern const char gflux_init_step_target[], gflux_init_step_after[], gflux_init_step_done[];

/* Linux x86-64 ucontext prefix, not the library kernel's private pt_regs. */
struct test_ucontext {
	word flags, link;
	struct { word sp; unsigned int flags, pad; word size; } stack;
	word gregs[23];
};
_Static_assert(__builtin_offsetof(struct test_ucontext, gregs) == 40, "ucontext ABI");
#define CTX_DI 8
#define CTX_AX 13
#define CTX_SP 15
#define CTX_IP 16
#define CTX_FLAGS 17
static volatile word step_address;
static volatile unsigned int step_seen, step_bad;

static void step_handler(int signal, void *info, void *opaque)
{
	struct test_ucontext *context = opaque;
	(void)info;
	if (signal == SIGUSR2) {
		context->gregs[CTX_IP] = (word)gflux_init_step_target;
		context->gregs[CTX_DI] = step_address;
		context->gregs[CTX_FLAGS] |= 0x501; /* TF, DF, CF */
	} else {
		step_seen++;
		if (signal != SIGTRAP || context->gregs[CTX_IP] != (word)gflux_init_step_after ||
		    (context->gregs[CTX_FLAGS] & 0x501) != 0x501 || context->gregs[CTX_AX])
			step_bad = 1;
		context->gregs[CTX_FLAGS] &= ~0x500UL;
		context->gregs[CTX_IP] = (word)gflux_init_step_done;
	}
}

static void bad_return_handler(int signal, void *info, void *opaque)
{
	struct test_ucontext *context = opaque;
	(void)signal;
	(void)info;
	context->gregs[CTX_IP] = 0x800000000000UL;
}

static void signal_handler(int signal)
{
	if (signal == SIGUSR1)
		signal_seen++;
	__asm__ volatile("pxor %%xmm0, %%xmm0" : : : "xmm0");
}

static __attribute__((noreturn)) void fail(void)
{
	static const char message[] = "[gflux-init] application regression FAILED\n";
	if (mpk_stage) {
		word length = 0;
		while (mpk_stage[length])
			length++;
		sc3(SYS_WRITE, 1, mpk_stage, length);
	}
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

static unsigned int read_pkru(void)
{
	unsigned int eax, edx;
	__asm__ volatile("rdpkru" : "=a"(eax), "=d"(edx) : "c"(0));
	return eax;
}

static void expect_fault(word (*function)(word), int signal)
{
	int status = 0;
	long child = sc0(SYS_FORK);

	if (child < 0)
		fail();
	if (!child) {
		/* Prefault the child's zero-page trampoline and shared gate header.
		 * Otherwise that legitimate #PF can repair GS before the target
		 * reaches the entry guard, masking the condition being exercised.
		 */
		sc0(SYS_GETPID);
		function(0);
		sc2(SYS_EXIT, 42, 0);
		fail();
	}
	if (syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child ||
	    (status & WAIT_SIGNAL_MASK) != (unsigned int)signal) {
		char text[] = "[gflux-init] unexpected child status: 00\n";
		static const char hex[] = "0123456789abcdef";

		text[sizeof(text) - 4] = hex[((unsigned int)status >> 4) & 15];
		text[sizeof(text) - 3] = hex[status & 15];
		sc3(SYS_WRITE, 1, text, sizeof(text) - 1);
		fail();
	}
}

static word bad_signal_return(word unused)
{
	struct {
		void (*handler)(int, void *, void *);
		word flags;
		void (*restorer)(void);
		word mask;
	} action = { bad_return_handler, SA_RESTORER | SA_SIGINFO, gflux_init_sigreturn, 0 };
	(void)unused;
	if (syscall6(SYS_RT_SIGACTION, SIGUSR2, (word)&action, 0, sizeof(word), 0, 0))
		fail();
	return sc2(SYS_KILL, sc0(SYS_GETPID), SIGUSR2);
}

static word write_return_frame(word unused)
{
	(void)unused;
	/* Each fork has its own slot zero. Verify the FLAGS word in the live
	 * POP/JMP operands before testing hardware read-only protection; this
	 * must not pass merely because the return page is absent.
	 */
	if ((*(volatile word *)(0x600000000000UL + 15 * sizeof(word)) & 0x202) != 0x202)
		fail();
	*(volatile word *)(0x600000000000UL + 15 * sizeof(word)) = 0;
	return 0;
}

static void local_return_tests(void)
{
	struct {
		void (*handler)(int, void *, void *);
		word flags;
		void (*restorer)(void);
		word mask;
	} action = { step_handler, SA_RESTORER | SA_SIGINFO, gflux_init_sigreturn, 0 };
	static const char mpk_message[] = "[gflux-init] local return passed: bad_iret_signal=1 tf_after_pf=1 df_cf=1 shared_tail_ro=1\n";
	static const char nompk_message[] = "[gflux-init] local return passed: bad_iret_signal=1 tf_after_pf=1 df_cf=1 shared_tail_ro=skipped_mpk_off\n";
	const char *message = gflux_init_entry_pkru == TEST_APP_PKRU ?
		mpk_message : nompk_message;
	long message_length = gflux_init_entry_pkru == TEST_APP_PKRU ?
		sizeof(mpk_message) - 1 : sizeof(nompk_message) - 1;

	expect_fault(bad_signal_return, SIGSEGV);
	/* Only the MPK build returns through an app-read-only Shared tail. */
	if (gflux_init_entry_pkru == TEST_APP_PKRU)
		expect_fault(write_return_frame, SIGSEGV);
	step_address = syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	if (step_address >= -4095UL ||
	    syscall6(SYS_RT_SIGACTION, SIGUSR2, (word)&action, 0, sizeof(word), 0, 0) ||
	    syscall6(SYS_RT_SIGACTION, SIGTRAP, (word)&action, 0, sizeof(word), 0, 0))
		fail();
	/* The target's first load is both cold and single-stepped. #PF must
	 * return with TF intact; #DB must identify the next App instruction,
	 * never any instruction in a kernel return trampoline.
	 */
	if (gflux_init_step_probe(sc0(SYS_GETPID)) || step_seen != 1 || step_bad ||
	    sc2(SYS_MUNMAP, step_address, PAGE_SIZE))
		fail();
	if (sc3(SYS_WRITE, 1, message, message_length) != message_length)
		fail();
}

static word read_kernel_key(word unused)
{
	word entry = *(volatile word *)TEST_SHARED_HEADER;
	(void)unused;
	/* The public gate pointer names Flux-key text, including UP kernels
	 * where the per-CPU GS offset is legitimately zero.
	 */
	return *(volatile word *)entry;
}

static word write_shared_key(word unused)
{
	(void)unused;
	*(volatile word *)TEST_SHARED_HEADER = 0;
	return 0;
}

static void publish_code(volatile unsigned char *code,
			 const volatile unsigned char *bytes, word count, int protection)
{
	word i;

	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_WRITE))
		fail();
	for (i = 0; i < PAGE_SIZE; i++)
		code[i] = i < count ? bytes[i] : 0x90;
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, protection))
		fail();
}

static void mpk_tests(void)
{
	/* Volatile sources keep deliberate gadget bytes out of compiler-created
	 * instruction immediates; the runtime copies are the admission subjects.
	 */
	static const volatile unsigned char mov[] = { 0xb8, 0x0f, 0x01, 0xef, 0x12, 0xc3 };
	static const volatile unsigned char mov_ext[] = { 0x41, 0xb8, 0x0f, 0x01, 0xef, 0x12, 0x4c, 0x89, 0xc0, 0xc3 };
	static const volatile unsigned char cmp[] = { 0x48, 0x3b, 0x3d, 0x0f, 0x01, 0xef, 0, 0x9c, 0x58, 0xc3 };
	static const volatile unsigned char wrpkru[] = { 0x31, 0xc0, 0x31, 0xc9, 0x31, 0xd2, 0x0f, 0x01, 0xef, 0xc3 };
	static const volatile unsigned char wrgsbase[] = { 0x31, 0xc0, 0xf3, 0x48, 0x0f, 0xae, 0xd8, 0xc3 };
	/* Load the current flat data selector, not a null selector whose hidden
	 * base handling differs between implementations: mov SS,AX; mov AX,GS.
	 */
	static const volatile unsigned char gs_reset[] = { 0x8c, 0xd0, 0x8e, 0xe8, 0x0f, 0x0b, 0xc3 };
	static const volatile unsigned char gs_syscall[] = { 0x8c, 0xd0, 0x8e, 0xe8, 0xb8, SYS_GETPID, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	static const volatile unsigned char result42[] = { 0xb8, 42, 0, 0, 0, 0xc3 };
	static const volatile unsigned char result7[] = { 0xb8, 7, 0, 0, 0, 0xc3 };
	static const volatile unsigned char getpid[] = { 0xb8, SYS_GETPID, 0, 0, 0, 0x0f, 0x05, 0xc3 };
	static volatile word expected_mov = 0x12ef010fUL;
	static unsigned char empty_xstate[576] __attribute__((aligned(64)));
	static const char message[] = "[gflux-init] MPK regressions passed: app_pkru=1 kernel_key=1 shared_ro=1 wrpkru=1 wrgsbase=1 residual_mov=1 residual_cmp=1 cross_page=1 gs_repair=1 xrstor=1 xol=1 file_refault=1\n";
	static const char memfd_name[] = "gflux-exec-refault";
	unsigned int a = 7, b, c = 0, d;
	volatile unsigned char *code;
	word (*jit)(word);
	word data_address, data_page, i, initial_gs;
	long fd;
	void *file_code;

	__asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
	if (!(c & (1U << 4)) || read_pkru() != TEST_APP_PKRU)
		return;
	mpk_stage = "[gflux-init] MPK stage: domain permissions\n";
	if (gflux_init_entry_pkru != TEST_APP_PKRU)
		fail();
	expect_fault(read_kernel_key, SIGSEGV);
	expect_fault(write_shared_key, SIGSEGV);
	code = (void *)syscall6(SYS_MMAP, 0, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	if ((word)code >= -4095UL)
		fail();
	jit = (void *)code;
	mpk_stage = "[gflux-init] MPK stage: MOV residual\n";
	publish_code(code, mov, sizeof(mov), PROT_READ | PROT_EXEC);
	if (jit(0) != expected_mov)
		fail();
	publish_code(code, mov_ext, sizeof(mov_ext), PROT_READ | PROT_EXEC);
	if (jit(0) != expected_mov)
		fail();
	mpk_stage = "[gflux-init] MPK stage: CMP residual\n";
	data_address = (word)code + 7 + 0x00ef010fUL;
	data_page = data_address & -PAGE_SIZE;
	if ((word)syscall6(SYS_MMAP, data_page, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1UL, 0) != data_page)
		fail();
	*(volatile word *)data_address = 42;
	publish_code(code, cmp, sizeof(cmp), PROT_READ | PROT_EXEC);
	if ((jit(42) & 0x8c1) != 0x40 || (jit(41) & 0x8c1) != 0x81)
		fail();
	if (sc2(SYS_MUNMAP, data_page, PAGE_SIZE))
		fail();
	mpk_stage = "[gflux-init] MPK stage: forbidden instructions\n";
	publish_code(code, wrpkru, sizeof(wrpkru), PROT_READ | PROT_EXEC);
	expect_fault(jit, SIGILL);
	publish_code(code, wrgsbase, sizeof(wrgsbase), PROT_READ | PROT_EXEC);
	expect_fault(jit, SIGILL);
	mpk_stage = "[gflux-init] MPK stage: GS exception repair\n";
	__asm__ volatile("rdgsbase %0" : "=r"(initial_gs));
	publish_code(code, gs_reset, sizeof(gs_reset), PROT_READ | PROT_EXEC);
	expect_fault(jit, SIGILL);
	if (initial_gs) {
		mpk_stage = "[gflux-init] MPK stage: GS syscall guard\n";
		publish_code(code, gs_syscall, sizeof(gs_syscall), PROT_READ | PROT_EXEC);
		expect_fault(jit, SIGILL);
	}
	mpk_stage = "[gflux-init] MPK stage: XRSTOR\n";
	__asm__ volatile("xrstor (%0)" : : "r"(empty_xstate), "a"(1U << 9), "d"(0) : "memory");
	if (read_pkru() != TEST_APP_PKRU)
		fail();
	mpk_stage = "[gflux-init] MPK stage: XOL\n";
	publish_code(code, result42, sizeof(result42), PROT_READ | PROT_WRITE | PROT_EXEC);
	for (i = 0; i < 16; i++)
		if (jit(0) != 42)
			fail();
	publish_code(code, getpid, sizeof(getpid), PROT_READ | PROT_WRITE | PROT_EXEC);
	if (jit(0) != (word)sc0(SYS_GETPID))
		fail();
	mpk_stage = "[gflux-init] MPK stage: executable page boundary\n";
	if (sc3(SYS_MPROTECT, code, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE))
		fail();
	for (i = 0; i < 2 * PAGE_SIZE; i++)
		code[i] = 0x90;
	code[PAGE_SIZE - 5] = 0xb8;
	code[PAGE_SIZE - 4] = 1;
	code[PAGE_SIZE - 3] = 2;
	code[PAGE_SIZE - 2] = 0x0f;
	code[PAGE_SIZE - 1] = 0x01;
	code[PAGE_SIZE] = 0xef;
	code[PAGE_SIZE + 1] = 0xc3;
	mpk_stage = "[gflux-init] MPK stage: boundary first page\n";
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_EXEC))
		fail();
	mpk_stage = "[gflux-init] MPK stage: boundary second page\n";
	if (sc3(SYS_MPROTECT, code + PAGE_SIZE, PAGE_SIZE, PROT_READ | PROT_EXEC) != -ENOEXEC)
		fail();
	mpk_stage = "[gflux-init] MPK stage: boundary NX probe\n";
	expect_fault((void *)(code + PAGE_SIZE - 2), SIGSEGV);
	if (sc2(SYS_MUNMAP, code, 2 * PAGE_SIZE) || read_pkru() != TEST_APP_PKRU)
		fail();
	mpk_stage = "[gflux-init] MPK stage: file refault\n";
	fd = sc2(SYS_MEMFD_CREATE, memfd_name, MFD_EXEC);
	if (fd < 0 || sc2(SYS_FTRUNCATE, fd, PAGE_SIZE) ||
	    syscall6(SYS_PWRITE64, fd, (word)result42, sizeof(result42), 0, 0, 0) != sizeof(result42))
		fail();
	file_code = (void *)syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_EXEC,
		MAP_PRIVATE, fd, 0);
	if ((word)file_code >= -4095UL)
		fail();
	jit = file_code;
	if (jit(0) != 42 || sc2(SYS_FTRUNCATE, fd, 0) || sc2(SYS_FTRUNCATE, fd, PAGE_SIZE) ||
	    syscall6(SYS_PWRITE64, fd, (word)result7, sizeof(result7), 0, 0, 0) != sizeof(result7) ||
	    jit(0) != 7)
		fail();
	/* Replace the backing after admission, with no executable-mmap/mprotect
	 * call. A refault must not turn these fresh bytes directly executable.
	 */
	if (sc2(SYS_FTRUNCATE, fd, 0) || sc2(SYS_FTRUNCATE, fd, PAGE_SIZE) ||
	    syscall6(SYS_PWRITE64, fd, (word)wrpkru, sizeof(wrpkru), 0, 0, 0) != sizeof(wrpkru))
		fail();
	expect_fault(jit, SIGILL);
	if (sc2(SYS_MUNMAP, file_code, PAGE_SIZE) || sc2(SYS_CLOSE, fd, 0))
		fail();
	sc3(SYS_WRITE, 1, message, sizeof(message) - 1);
	mpk_stage = 0;
}

/* Linux numbers use signed low 32 bits, while ptrace sees the full orig_rax. */
static const word number_aliases[] = {
	0x100000027UL, 0xffffffff00000027UL, 0x1ffffffffUL, 0x140000027UL,
};

static void check_number_aliases(long pid)
{
	typedef long (*call_t)(long, word, word, word, word, word, word);
	call_t call = *(call_t *)TEST_SHARED_HEADER;
	unsigned int i;

	for (i = 0; i < sizeof(number_aliases) / sizeof(number_aliases[0]); i++)
		if (call(number_aliases[i], 0, 0, 0, 0, 0, 0) != (i < 2 ? pid : -ENOSYS))
			fail();
}

static void syscall_number_tests(long pid)
{
	static const char message[] = "[gflux-init] syscall number width passed: fast=1 ptrace=1 seccomp=1 orig_ax=1\n";
	long child;
	unsigned int status, seen = 0, stops = 0, i;
	word registers[27]; /* Linux x86-64 user_regs_struct, orig_rax is word 15. */

	check_number_aliases(pid);
	child = sc0(SYS_FORK);
	if (child < 0)
		fail();
	if (!child) {
		long self = sc0(SYS_GETPID);

		if (syscall6(SYS_PTRACE, 0, 0, 0, 0, 0, 0) || sc2(SYS_KILL, self, 19))
			fail(); /* PTRACE_TRACEME, SIGSTOP */
		check_number_aliases(self);
		sc2(SYS_EXIT, 0, 0);
		fail();
	}
	if (syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child ||
	    status != (19U << 8 | 0x7f) ||
	    syscall6(SYS_PTRACE, 0x4200, child, 0, 1, 0, 0))
		fail(); /* PTRACE_SETOPTIONS: TRACESYSGOOD */
	for (;;) {
		if (++stops > 32 || syscall6(SYS_PTRACE, 24, child, 0, 0, 0, 0) ||
		    syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child)
			fail(); /* PTRACE_SYSCALL */
		if (!(status & WAIT_SIGNAL_MASK)) {
			if (status || seen != 15)
				fail();
			break;
		}
		if (status != ((SIGTRAP | 0x80U) << 8 | 0x7f) ||
		    syscall6(SYS_PTRACE, 12, child, 0, (word)registers, 0, 0))
			fail(); /* PTRACE_GETREGS */
		for (i = 0; i < 4; i++)
			if (registers[15] == number_aliases[i])
				seen |= 1U << i;
	}
	child = sc0(SYS_FORK);
	if (child < 0)
		fail();
	if (!child) {
		struct filter { unsigned short code; unsigned char jt, jf; unsigned int k; };
		struct filter allow = { 6, 0, 0, 0x7fff0000U }; /* BPF_RET ALLOW */
		struct { unsigned short len; struct filter *filter; } program = { 1, &allow };
		long self = sc0(SYS_GETPID);

		if (sc2(SYS_PRCTL, 38, 1) || sc3(SYS_PRCTL, 22, 2, &program))
			fail(); /* NO_NEW_PRIVS; SECCOMP_MODE_FILTER */
		check_number_aliases(self);
		sc2(SYS_EXIT, 0, 0);
		fail();
	}
	if (syscall6(SYS_WAIT4, child, (word)&status, 0, 0, 0, 0) != child || status)
		fail();
	if (sc3(SYS_WRITE, 1, message, sizeof(message) - 1) != sizeof(message) - 1)
		fail();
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
	static const unsigned char call_sigreturn_gate[] = { 0xff, 0x14, 0x25, 0x08, 0, 0x10, 0 };
	static const char message[] = "[gflux-init] regressions passed: user_fault=1 redzone=1 fs_signal_simd=1 jit_restore=1 fork_cow=1 brk_discard=1 rejection_nx=1\n";
	volatile word *data;
	volatile unsigned char *code;
	long pid = sc0(SYS_GETPID), child;
	unsigned int status = ~0U, i;
	long (*jit)(void);
	word old_brk, heap_page, test_fsbase;

	if (pid != 1 || gflux_init_redzone_probe() != pid || gflux_init_df_probe())
		fail();
	{
		/* Use the public CALL gate: zpoline's CALL *%rax encoding assumes
		 * a small raw syscall number before the dispatcher is reached.
		 */
		typedef long (*call_syscall_t)(long, word, word, word, word, word, word);
		call_syscall_t call = *(call_syscall_t *)TEST_SHARED_HEADER;
		static const long invalid[] = { -1, -2, 9999, 0x7fffffffffffffffL };
		static const char checked[] = "[gflux-init] invalid syscall numbers passed\n";

		for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
			if (call(invalid[i], 0, 0, 0, 0, 0, 0) != -ENOSYS)
				fail();
		if (sc3(SYS_WRITE, 1, checked, sizeof(checked) - 1) != sizeof(checked) - 1)
			fail();
	}
	syscall_number_tests(pid);
	data = (void *)syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	code = (void *)syscall6(SYS_MMAP, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
	if ((word)data >= -4095UL || (word)code >= -4095UL)
		fail();
	*data = 0x12345678;
	if (*data != 0x12345678)
		fail();
	/* Use a real application VA: the previous fixed 96 TiB address is now
	 * beyond TASK_SIZE after splitting application and kernel PGD slots.
	 */
	test_fsbase = (word)data;
	if (sc2(SYS_ARCH_PRCTL, ARCH_SET_FS, test_fsbase) || fsbase() != test_fsbase)
		fail();
	if (syscall6(SYS_RT_SIGACTION, SIGUSR1, (word)&action, 0, sizeof(word), 0, 0))
		fail();
	if (gflux_init_signal_probe(pid) || signal_seen != 1 || fsbase() != test_fsbase)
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
	/* A prefixed syscall alone can now use native fallback. Including the
	 * Flux CALL sigreturn gate requires successful rewriting: that gate
	 * cannot use native fallback. Reject the combined unsupported range,
	 * then require a real SIGSEGV when a child probes its NX boundary.
	 */
	if (sc3(SYS_MPROTECT, code, PAGE_SIZE, PROT_READ | PROT_WRITE))
		fail();
	code[0] = 0xf3;
	code[1] = 0x0f;
	code[2] = 0x05;
	code[3] = 0xc3;
	for (i = 0; i < sizeof(call_sigreturn_gate); i++)
		code[16 + i] = call_sigreturn_gate[i];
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
	/* Unsupported host facilities must fail explicitly, not silently claim
	 * per-task TSC isolation or attempt to raise shared CPL3 I/O privilege.
	 */
	{
		unsigned int mode = 0;

		if (sc2(SYS_PRCTL, 26, 1) || /* PR_SET_TSC(PR_TSC_ENABLE) */
		    sc2(SYS_PRCTL, 26, 2) != -95 ||
		    sc2(SYS_PRCTL, 25, &mode) || mode != 1 ||
		    sc2(SYS_IOPL, 0, 0) != -95 ||
		    sc2(SYS_IOPL, 4, 0) != -22 ||
		    sc3(SYS_IOPERM, 0x80, 1, 0) != -95)
			fail();
	}
	mpk_tests();
	local_return_tests();
	if (sc3(SYS_WRITE, 1, message, sizeof(message) - 1) != sizeof(message) - 1)
		fail();
}
