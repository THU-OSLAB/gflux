/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <elf.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <linux/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL %s:%d: %s errno=%d\n", __func__, __LINE__, #test, errno); _exit(2); } } while (0)
#define EMULATED_RESULT 53
static volatile sig_atomic_t trapped;
static atomic_int worker_ready, worker_go;
static int worker_cpu;

static long raw_call(long number, long first, long second, long third)
{
	asm volatile("syscall" : "+a"(number) : "D"(first), "S"(second), "d"(third) : "rcx", "r11", "memory");
	return number;
}

static long raw_call6(long number, const unsigned long args[6])
{
	register unsigned long fourth asm("r10") = args[3];
	register unsigned long fifth asm("r8") = args[4];
	register unsigned long sixth asm("r9") = args[5];
	asm volatile("syscall" : "+a"(number) : "D"(args[0]), "S"(args[1]), "d"(args[2]),
		"r"(fourth), "r"(fifth), "r"(sixth) : "rcx", "r11", "memory");
	return number;
}

static void timed_out(int signal)
{
	(void)signal;
	_exit(124);
}

static void install_filter(unsigned int action, int synchronize)
{
	struct sock_filter code[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, action),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog program = { .len = sizeof(code) / sizeof(code[0]), .filter = code };
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	if (synchronize) CHECK(!syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program));
	else CHECK(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program));
	CHECK(prctl(PR_GET_SECCOMP) == SECCOMP_MODE_FILTER);
}

#define filter(action) install_filter(action, 0)

static void argument_filter(void)
{
	struct sock_filter code[43];
	unsigned long args[6];
	unsigned int count = 0;

	code[count++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
	code[count++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
	code[count++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
	code[count++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
	code[count++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getppid, 1, 0);
	code[count++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
	for (unsigned int arg = 0; arg < 6; arg++) {
		args[arg] = 0x1122334455660000UL + arg;
		for (unsigned int word = 0; word < 2; word++) {
			code[count++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
				offsetof(struct seccomp_data, args) + arg * 8 + word * 4);
			code[count++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
				(unsigned int)(args[arg] >> (word * 32)), 1, 0);
			code[count++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EINVAL);
		}
	}
	code[count++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES);
	CHECK(count == sizeof(code) / sizeof(code[0]));
	struct sock_fprog program = { .len = count, .filter = code };
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	CHECK(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program));
	for (int changed = -1; changed < 12; changed++) {
		unsigned long altered[6];
		memcpy(altered, args, sizeof(args));
		if (changed >= 0) altered[changed / 2] ^= 1UL << (32 * (changed % 2));
		int expected = changed < 0 ? EACCES : EINVAL;
		CHECK(raw_call6(SYS_getppid, altered) == -expected);
		errno = 0;
		CHECK(syscall(SYS_getppid, altered[0], altered[1], altered[2], altered[3], altered[4], altered[5]) == -1 && errno == expected);
	}
}

static void errno_calls(void)
{
	errno = 0;
	CHECK(syscall(SYS_getppid) == -1 && errno == EACCES);
	CHECK(raw_call(SYS_getppid, 0, 0, 0) == -EACCES);
	CHECK(syscall(SYS_getpid) > 0 && raw_call(SYS_getpid, 0, 0, 0) > 0);
}

static void *filtered_worker(void *unused)
{
	cpu_set_t cpus;
	(void)unused;
	CPU_ZERO(&cpus); CPU_SET(worker_cpu, &cpus);
	CHECK(!sched_setaffinity(0, sizeof(cpus), &cpus));
	atomic_store_explicit(&worker_ready, 1, memory_order_release);
	while (!atomic_load_explicit(&worker_go, memory_order_acquire)) asm volatile("pause");
	CHECK(prctl(PR_GET_SECCOMP) == SECCOMP_MODE_FILTER);
	errno_calls();
	return NULL;
}

static void threaded_filter(void)
{
	cpu_set_t available, sender;
	pthread_t thread;
	int first = -1;
	CHECK(!sched_getaffinity(0, sizeof(available), &available));
	worker_cpu = -1;
	for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) if (CPU_ISSET(cpu, &available)) {
		if (first < 0) first = cpu;
		else { worker_cpu = cpu; break; }
	}
	CHECK(worker_cpu >= 0);
	CPU_ZERO(&sender); CPU_SET(first, &sender);
	CHECK(!sched_setaffinity(0, sizeof(sender), &sender));
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	CHECK(!pthread_create(&thread, NULL, filtered_worker, NULL));
	while (!atomic_load_explicit(&worker_ready, memory_order_acquire)) asm volatile("pause");
	install_filter(SECCOMP_RET_ERRNO | EACCES, 1);
	errno_calls();
	atomic_store_explicit(&worker_go, 1, memory_order_release);
	CHECK(!pthread_join(thread, NULL));
}

static void sigsys(int signal, siginfo_t *info, void *context)
{
	ucontext_t *uc = context;
	if (signal != SIGSYS || info->si_code != 1 || info->si_syscall != SYS_getppid ||
	    info->si_arch != AUDIT_ARCH_X86_64 || info->si_errno != 0x4a || !info->si_call_addr) {
		/* write is async-signal-safe; retain raw fields for a failed probe. */
		unsigned long details[] = { signal, info->si_code, info->si_syscall,
			info->si_arch, info->si_errno, (unsigned long)info->si_call_addr };
		if (write(STDERR_FILENO, details, sizeof(details)) != sizeof(details))
			_exit(5);
		_exit(3);
	}
	uc->uc_mcontext.gregs[REG_RAX] = EMULATED_RESULT;
	trapped++;
}

static int restart_write_fd;
static volatile sig_atomic_t restart_signal;

static void restart_handler(int signal)
{
	char byte = 'R';
	(void)signal;
	restart_signal++;
	if (write(restart_write_fd, &byte, 1) != 1)
		_exit(6);
}

/* The pipe is empty until the handler runs, so success requires the blocked
 * read to restart with the original fd, buffer and length after sigreturn.
 */
static void restart_case(int raw, int filtered)
{
	int pipefd[2];
	char byte = 0;
	struct sigaction action = { .sa_handler = restart_handler, .sa_flags = SA_RESTART };
	CHECK(!pipe(pipefd));
	restart_write_fd = pipefd[1];
	sigemptyset(&action.sa_mask);
	CHECK(!sigaction(SIGALRM, &action, NULL));
	if (filtered) filter(SECCOMP_RET_ALLOW);
	alarm(1);
	long result = raw ? raw_call(SYS_read, pipefd[0], (long)&byte, 1) :
		syscall(SYS_read, pipefd[0], &byte, 1);
	CHECK(result == 1 && byte == 'R' && restart_signal == 1);
	close(pipefd[0]);
	close(pipefd[1]);
}

/* A stop/continue interrupts nanosleep without a user handler. Its restart
 * must enter __NR_restart_syscall, not replay the original nanosleep number.
 * Denying just that number makes this observable without a timing threshold.
 */
static void restart_block_case(int raw)
{
	int status;
	/* The OCI entry process is PID 1 and intentionally ignores SIGSTOP. */
	pid_t subject = fork();
	CHECK(subject >= 0);
	if (subject) {
		CHECK(waitpid(subject, &status, 0) == subject && WIFEXITED(status) && !WEXITSTATUS(status));
		return;
	}
	struct sock_filter code[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_restart_syscall, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog program = { .len = sizeof(code) / sizeof(code[0]), .filter = code };
	struct timespec pause = { .tv_nsec = 100000000 }, request = { .tv_sec = 5 };
	pid_t parent = getpid(), child = fork();
	CHECK(child >= 0);
	if (!child) {
		CHECK(!nanosleep(&pause, NULL));
		CHECK(!kill(parent, SIGSTOP));
		CHECK(!nanosleep(&pause, NULL));
		CHECK(!kill(parent, SIGCONT));
		_exit(0);
	}
	CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	CHECK(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program));
	errno = 0;
	long result = raw ? raw_call(SYS_nanosleep, (long)&request, 0, 0) :
		syscall(SYS_nanosleep, &request, NULL);
	CHECK(raw ? result == -EACCES : result == -1 && errno == EACCES);
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
	_exit(0);
}

static void seccomp_case(const char *mode)
{
	int status;
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		if (!strcmp(mode, "seccomp-errno")) {
			filter(SECCOMP_RET_ERRNO | EACCES);
			errno_calls();
			pid_t grandchild = fork();
			CHECK(grandchild >= 0);
			if (!grandchild) { errno_calls(); _exit(0); }
			CHECK(waitpid(grandchild, &status, 0) == grandchild && WIFEXITED(status) && !WEXITSTATUS(status));
			execl("/bin/syscall-work", "syscall-work", "filtered-exec", NULL);
			CHECK(0);
		} else if (!strcmp(mode, "seccomp-args")) {
			argument_filter();
			_exit(0);
		} else if (!strcmp(mode, "seccomp-tsync")) {
			threaded_filter();
			_exit(0);
		} else if (!strcmp(mode, "seccomp-trap")) {
			struct sigaction action = { .sa_sigaction = sigsys, .sa_flags = SA_SIGINFO };
			sigemptyset(&action.sa_mask);
			CHECK(!sigaction(SIGSYS, &action, NULL));
			filter(SECCOMP_RET_TRAP | 0x4a);
			CHECK(syscall(SYS_getppid) == EMULATED_RESULT && trapped == 1);
			CHECK(raw_call(SYS_getppid, 0, 0, 0) == EMULATED_RESULT && trapped == 2);
			_exit(0);
		} else {
			filter(SECCOMP_RET_KILL_PROCESS);
			(void)raw_call(SYS_getppid, 0, 0, 0);
			_exit(4);
		}
	}
	CHECK(waitpid(child, &status, 0) == child);
	if (!strcmp(mode, "seccomp-kill")) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS);
	else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void ptrace_case(int emulate, int raw)
{
	int status, pipefd[2], target = emulate ? SYS_write : SYS_getpid;
	struct user_regs_struct regs;
	struct ptrace_syscall_info info;
	char byte = 'X';
	unsigned long args[6] = { 0x1234567812345678UL, 0xabcdef0187654321UL,
		0x3456789034567890UL, 0x4567890145678901UL,
		0x5678901256789012UL, 0x6789012367890123UL };
	CHECK(!pipe(pipefd));
	if (emulate) {
		args[0] = pipefd[1]; args[1] = (unsigned long)&byte; args[2] = 1;
	}
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		close(pipefd[0]);
		CHECK(!ptrace(PTRACE_TRACEME, 0, 0, 0));
		CHECK(!raise(SIGSTOP));
		long result = raw ? raw_call6(target, args) : syscall(target,
			args[0], args[1], args[2], args[3], args[4], args[5]);
		CHECK(result == EMULATED_RESULT);
		_exit(0);
	}
	close(pipefd[1]);
	CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
	CHECK(!ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL));
	for (int step = 0;; step++) {
		CHECK(step < 20);
		CHECK(!ptrace(emulate ? PTRACE_SYSEMU : PTRACE_SYSCALL, child, 0, 0));
		CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == (SIGTRAP | 0x80));
		memset(&info, 0, sizeof(info));
		CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, child, sizeof(info), &info) > 0);
		if (info.op == PTRACE_SYSCALL_INFO_ENTRY && info.entry.nr == (unsigned int)target) break;
	}
	CHECK(info.arch == AUDIT_ARCH_X86_64 && info.instruction_pointer && info.stack_pointer);
	for (int i = 0; i < 6; i++) CHECK(info.entry.args[i] == args[i]);
	if (!emulate) {
		CHECK(!ptrace(PTRACE_SYSCALL, child, 0, 0));
		CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == (SIGTRAP | 0x80));
		memset(&info, 0, sizeof(info));
		CHECK(ptrace(PTRACE_GET_SYSCALL_INFO, child, sizeof(info), &info) > 0);
		CHECK(info.op == PTRACE_SYSCALL_INFO_EXIT && info.exit.rval == child && !info.exit.is_error);
	}
	CHECK(!ptrace(PTRACE_GETREGS, child, 0, &regs));
	struct user_regs_struct regset;
	struct iovec vector = { .iov_base = &regset, .iov_len = sizeof(regset) };
	CHECK(!ptrace(PTRACE_GETREGSET, child, NT_PRSTATUS, &vector));
	CHECK(vector.iov_len == sizeof(regset) && !memcmp(&regs, &regset, sizeof(regs)));
	errno = 0;
	CHECK(ptrace(PTRACE_GETREGS, child, 0, (void *)-1UL) == -1 && errno == EFAULT);
	regs.rax = EMULATED_RESULT;
	if (raw) CHECK(!ptrace(PTRACE_SETREGS, child, 0, &regs));
	else {
		vector.iov_base = &regs;
		/* A prefix write must preserve all registers past rax. */
		vector.iov_len = offsetof(struct user_regs_struct, rax) + sizeof(regs.rax);
		CHECK(!ptrace(PTRACE_SETREGSET, child, NT_PRSTATUS, &vector));
	}
	CHECK(!ptrace(PTRACE_GETREGS, child, 0, &regset));
	CHECK(!memcmp(&regs, &regset, sizeof(regs)));
	CHECK(!ptrace(PTRACE_CONT, child, 0, 0));
	CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(read(pipefd[0], &byte, 1) == 0); /* SYSEMU must not execute the write. */
	close(pipefd[0]);
}

/* Existing generic PTRACE_GETEVENTMSG needs no architecture regset ABI. */
static void ptrace_events_case(int raw)
{
	static const unsigned long expected[] = {
		PTRACE_EVENTMSG_SYSCALL_ENTRY, PTRACE_EVENTMSG_SYSCALL_EXIT, PTRACE_EVENTMSG_SYSCALL_ENTRY };
	int status, stops = 0;
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		pid_t self = getpid();
		CHECK(!ptrace(PTRACE_TRACEME, 0, 0, 0));
		CHECK(!raw_call(SYS_kill, self, SIGSTOP, 0));
		CHECK((raw ? raw_call(SYS_getpid, 0, 0, 0) : syscall(SYS_getpid)) == self);
		raw_call(SYS_exit, 0, 0, 0);
		_exit(3);
	}
	CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
	CHECK(!ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL));
	for (;;) {
		unsigned long event = 0;
		CHECK(!ptrace(PTRACE_SYSCALL, child, 0, 0));
		CHECK(waitpid(child, &status, 0) == child);
		if (WIFEXITED(status)) { CHECK(!WEXITSTATUS(status) && stops == 3); break; }
		CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == (SIGTRAP | 0x80) && stops < 3);
		CHECK(!ptrace(PTRACE_GETEVENTMSG, child, 0, &event));
		CHECK(event == expected[stops]);
		stops++;
	}
}

int main(int argc, char **argv)
{
	struct rlimit core = { 0, 0 };
	CHECK(argc == 2 && !setrlimit(RLIMIT_CORE, &core));
	CHECK(signal(SIGALRM, timed_out) != SIG_ERR);
	alarm(20);
	if (!strcmp(argv[1], "filtered-exec")) {
		CHECK(prctl(PR_GET_SECCOMP) == SECCOMP_MODE_FILTER);
		errno_calls();
		return 0;
	}
	if (!strcmp(argv[1], "restart-libc")) restart_case(0, 0);
	else if (!strcmp(argv[1], "restart-raw")) restart_case(1, 0);
	else if (!strcmp(argv[1], "seccomp-restart-libc")) restart_case(0, 1);
	else if (!strcmp(argv[1], "seccomp-restart-raw")) restart_case(1, 1);
	else if (!strcmp(argv[1], "restart-block-libc")) restart_block_case(0);
	else if (!strcmp(argv[1], "restart-block-raw")) restart_block_case(1);
	else if (!strncmp(argv[1], "seccomp-", 8)) seccomp_case(argv[1]);
	else if (!strcmp(argv[1], "trace-events-libc")) ptrace_events_case(0);
	else if (!strcmp(argv[1], "trace-events-raw")) ptrace_events_case(1);
	else if (!strcmp(argv[1], "trace-libc")) ptrace_case(0, 0);
	else if (!strcmp(argv[1], "trace-raw")) ptrace_case(0, 1);
	else if (!strcmp(argv[1], "sysemu-libc")) ptrace_case(1, 0);
	else if (!strcmp(argv[1], "sysemu-raw")) ptrace_case(1, 1);
	else CHECK(0);
	printf("syscall-work %s passed\n", argv[1]);
	return 0;
}
