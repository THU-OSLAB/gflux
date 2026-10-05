/* SPDX-License-Identifier: GPL-2.0 */
/* Guest ABI regression for fault entry and complete signal-frame delivery. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fault-state failed at line %d\n", __LINE__); exit(2); } } while (0)
enum { BASIC, PROTECTION, NESTED, QUEUED, BAD_FRAME, RF_COMPARE, STEP, BAD_TARGET };
static volatile sig_atomic_t mode, seen, nested_seen, handler_failed, clear_rf, rf_seen;
static pid_t process_id, thread_id;
static uid_t user_id;
static unsigned char *alternate, *protected_page;
static unsigned char *step_address;
static volatile sig_atomic_t step_seen;
static const size_t alternate_bytes = 65536;
static const unsigned char pattern[16] __attribute__((aligned(16))) =
    { 1, 3, 5, 7, 9, 11, 13, 15, 2, 4, 6, 8, 10, 12, 14, 16 };
static const unsigned char nested_pattern[16] __attribute__((aligned(16))) =
    { 31, 29, 27, 25, 23, 21, 19, 17, 32, 30, 28, 26, 24, 22, 20, 18 };
static unsigned char nested_result[16];
static const uint32_t expected_mxcsr = 0x3f80;
static const uint32_t handler_mxcsr = 0x5f80;

extern void fault_state_signal_probe(int, const void *, void *, pid_t, pid_t);
extern void fault_state_write_probe(void *, const void *, void *);
extern void fault_state_read_pages(void *, size_t, const void *, void *, const void *);
extern const char fault_state_write_instruction[], fault_state_write_resume[];
extern void fault_state_step_probe(pid_t, pid_t);
extern const char fault_state_step_target[], fault_state_step_after[], fault_state_step_done[];
__asm__(
    ".text\n"
    ".global fault_state_signal_probe\n"
    ".type fault_state_signal_probe,@function\n"
    "fault_state_signal_probe:\n"
    "movq %rdx,%r9\n"
    "movdqu (%rsi),%xmm15\n"
    "movl %edi,%edx\n"
    "movl %ecx,%edi\n"
    "movl %r8d,%esi\n"
    "movl $234,%eax\n" /* __NR_tgkill */
    "syscall\n"
    "movdqu %xmm15,(%r9)\n"
    "ret\n"
    ".size fault_state_signal_probe,.-fault_state_signal_probe\n"
    ".global fault_state_write_probe\n"
    ".type fault_state_write_probe,@function\n"
    "fault_state_write_probe:\n"
    "movdqu (%rsi),%xmm15\n"
    ".global fault_state_write_instruction\n"
    "fault_state_write_instruction:\n"
    "movb $1,(%rdi)\n"
    ".global fault_state_write_resume\n"
    "fault_state_write_resume:\n"
    "movdqu %xmm15,(%rdx)\n"
    "ret\n"
    ".size fault_state_write_probe,.-fault_state_write_probe\n"
    ".global fault_state_read_pages\n"
    ".type fault_state_read_pages,@function\n"
    "fault_state_read_pages:\n"
    "movdqu (%rdx),%xmm15\n"
    "ldmxcsr (%r8)\n"
    "1: movq (%rdi),%rax\n"
    "addq $4096,%rdi\n"
    "subq $1,%rsi\n"
    "jnz 1b\n"
    "movdqu %xmm15,(%rcx)\n"
    "ret\n"
    ".size fault_state_read_pages,.-fault_state_read_pages\n"
    ".global fault_state_step_probe\n"
    ".type fault_state_step_probe,@function\n"
    "fault_state_step_probe:\n"
    "movl $234,%eax\n"
    "movl $12,%edx\n" /* SIGUSR2 redirects the return to the cold load. */
    "syscall\n"
    "ud2\n"
    ".global fault_state_step_target\n"
    "fault_state_step_target:\n"
    "movq (%rdi),%rax\n"
    ".global fault_state_step_after\n"
    "fault_state_step_after:\n"
    "ud2\n"
    ".global fault_state_step_done\n"
    "fault_state_step_done:\n"
    "ret\n"
    ".size fault_state_step_probe,.-fault_state_step_probe\n");

static int bytes_equal(const unsigned char *, const unsigned char *, size_t);
static atomic_int mapping_ready, mapping_stop, mapping_error;
static const size_t contended_bytes = 64*1024*1024;

static void *mapping_worker(void *address)
{
    cpu_set_t set;
    CPU_ZERO(&set); CPU_SET(1, &set);
    if (sched_setaffinity(0, sizeof(set), &set)) atomic_store(&mapping_error, 1);
    atomic_store(&mapping_ready, 1);
    while (!atomic_load(&mapping_stop) && !atomic_load(&mapping_error)) {
        if (mprotect(address, contended_bytes, PROT_READ) ||
            mprotect(address, contended_bytes, PROT_READ | PROT_WRITE) ||
            madvise(address, contended_bytes, MADV_DONTNEED))
            atomic_store(&mapping_error, 1);
    }
    return NULL;
}

static long sleeping_fault_state_test(size_t page)
{
    unsigned char *address, changed[16], result[16];
    struct rusage before, after;
    pthread_t thread;
    size_t offset;
    unsigned int round, byte;
    uint32_t mxcsr;

    address = mmap(NULL, contended_bytes, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(address != MAP_FAILED);
    for (offset = 0; offset < contended_bytes; offset += page) address[offset] = 1;
    CHECK(!pthread_create(&thread, NULL, mapping_worker, address));
    while (!atomic_load(&mapping_ready)) __asm__ volatile("pause");
    CHECK(!getrusage(RUSAGE_THREAD, &before));
    for (round = 0; round < 128; round++) {
        for (byte = 0; byte < sizeof(changed); byte++) changed[byte] = 37 + byte + round;
        /* No syscall inside the assembly walk: a voluntary switch here must
         * come from resolving a hardware fault while the other CPU owns MM.
         * Change the live SIMD value each round so an old task image fails.
         */
        fault_state_read_pages(address, contended_bytes/page, changed, result, &expected_mxcsr);
        __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
        if (!bytes_equal(result, changed, sizeof(changed)) || mxcsr != expected_mxcsr)
            fprintf(stderr, "sleeping fault state: round=%u vector_equal=%d mxcsr=%x expected=%x\n",
                    round, bytes_equal(result, changed, sizeof(changed)), mxcsr, expected_mxcsr);
        CHECK(bytes_equal(result, changed, sizeof(changed)) && mxcsr == expected_mxcsr);
    }
    CHECK(!getrusage(RUSAGE_THREAD, &after));
    atomic_store(&mapping_stop, 1);
    CHECK(!pthread_join(thread, NULL) && !atomic_load(&mapping_error));
    CHECK(after.ru_nvcsw > before.ru_nvcsw);
    CHECK(!munmap(address, contended_bytes));
    return after.ru_nvcsw - before.ru_nvcsw;
}

static __attribute__((always_inline)) inline long send_nested_signal(void)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result)
                     : "0"((long)SYS_tgkill), "D"((long)process_id),
                       "S"((long)thread_id), "d"((long)SIGUSR2)
                     : "rcx", "r11", "memory");
    return result;
}

static int bytes_equal(const unsigned char *left, const unsigned char *right, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) if (left[i] != right[i]) return 0;
    return 1;
}

static void handler(int signal, siginfo_t *info, void *opaque)
{
    ucontext_t *context = opaque;
    volatile unsigned char on_stack;
    unsigned int i;
    const unsigned char *expected = signal == SIGUSR2 ? nested_pattern : pattern;

    if ((uintptr_t)&on_stack < (uintptr_t)alternate ||
        (uintptr_t)&on_stack >= (uintptr_t)alternate + alternate_bytes ||
        context->uc_stack.ss_sp != alternate || context->uc_stack.ss_size != alternate_bytes ||
        info->si_signo != signal)
        handler_failed = 1;
    for (i = 64; i < sizeof(*info); i++)
        if (((const unsigned char *)info)[i]) handler_failed = 1;
    if (mode == BAD_FRAME) {
        context->uc_mcontext.fpregs = (void *)1;
        return;
    }
    if (mode == BAD_TARGET) {
        context->uc_mcontext.gregs[REG_RIP] = (greg_t)(1ULL << 47);
        return;
    }
    if (mode == STEP) {
        if (signal == SIGUSR2) {
            context->uc_mcontext.gregs[REG_RDI] = (greg_t)(uintptr_t)step_address;
            context->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)fault_state_step_target;
            context->uc_mcontext.gregs[REG_EFL] |= 1 << 8;
        } else if (signal == SIGTRAP) {
            if (info->si_code != TRAP_TRACE ||
                (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)fault_state_step_after)
                handler_failed = 1;
            context->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)(1 << 8);
            context->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)fault_state_step_done;
            step_seen++;
        } else {
            handler_failed = 1;
        }
        return;
    }
    if (mode == QUEUED) {
        if (info->si_code != SI_QUEUE || info->si_pid != process_id ||
            info->si_uid != user_id || info->si_value.sival_int != 0x13579)
            handler_failed = 1;
        seen++;
        return;
    }
    if (!context->uc_mcontext.fpregs ||
        !bytes_equal((const unsigned char *)&context->uc_mcontext.fpregs->_xmm[15], expected, 16) ||
        context->uc_mcontext.fpregs->mxcsr != expected_mxcsr)
        handler_failed = 1;
    if (mode == PROTECTION || mode == RF_COMPARE) {
        if (signal != SIGSEGV || info->si_code != SEGV_ACCERR ||
            info->si_addr != protected_page || context->uc_mcontext.gregs[REG_TRAPNO] != 14 ||
            (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)fault_state_write_instruction ||
            (mode == PROTECTION && !sigismember(&context->uc_sigmask, SIGUSR2)))
            handler_failed = 1;
        if (context->uc_mcontext.gregs[REG_EFL] & (1 << 16)) rf_seen++;
        if (clear_rf) context->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)(1 << 16);
        context->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)fault_state_write_resume;
    } else if (info->si_code != SI_TKILL || info->si_pid != process_id || info->si_uid != user_id) {
        handler_failed = 1;
    }
    if (mode == NESTED && signal == SIGUSR1) {
        __asm__ volatile("movdqu %0,%%xmm15; ldmxcsr %1"
                         : : "m"(nested_pattern), "m"(expected_mxcsr) : "xmm15");
        if (send_nested_signal()) handler_failed = 1;
        __asm__ volatile("movdqu %%xmm15,%0" : "=m"(nested_result));
        if (!bytes_equal(nested_result, nested_pattern, 16)) handler_failed = 1;
    }
    __asm__ volatile("pxor %%xmm15,%%xmm15; ldmxcsr %0"
                     : : "m"(handler_mxcsr) : "xmm15");
    if (signal == SIGUSR2) nested_seen++;
    else seen++;
}

static void check_result(const unsigned char *result)
{
    uint32_t mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    CHECK(!handler_failed && bytes_equal(result, pattern, 16) && mxcsr == expected_mxcsr);
}

static void cow_state_test(size_t page)
{
    unsigned char result[16], byte, *address;
    int ready[2], release[2], status, reuse;
    pid_t child;

    for (reuse = 0; reuse < 2; reuse++) {
        address = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(address != MAP_FAILED); *address = 7;
        CHECK(!pipe(ready) && !pipe(release));
        child = fork(); CHECK(child >= 0);
        if (!child) {
            close(ready[0]); close(release[1]);
            if (reuse && munmap(address, page)) _exit(3);
            if (write(ready[1], "R", 1) != 1 || read(release[0], &byte, 1) != 1) _exit(4);
            if (!reuse && *address != 7) _exit(5);
            _exit(0);
        }
        close(ready[1]); close(release[0]);
        CHECK(read(ready[0], &byte, 1) == 1);
        __asm__ volatile("ldmxcsr %0" : : "m"(expected_mxcsr));
        fault_state_write_probe(address, pattern, result);
        check_result(result); CHECK(*address == 1);
        CHECK(write(release[1], "G", 1) == 1);
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(!close(ready[0]) && !close(release[1]) && !munmap(address, page));
    }
}

static unsigned long resident_pages(int fd)
{
    char buffer[128], *next;
    ssize_t count = pread(fd, buffer, sizeof(buffer)-1, 0);
    CHECK(count > 0); buffer[count] = 0;
    strtoul(buffer, &next, 10);
    return strtoul(next, NULL, 10);
}

static void file_rss_test(size_t page)
{
    const size_t bytes = 32*1024*1024, block_bytes = 1024*1024;
    unsigned long before, mapped, after, pages = bytes/page;
    unsigned char *buffer, *mapping;
    volatile unsigned char sum = 0;
    size_t offset;
    int fd, statm;

    fd = open("/tmp/fault-state-rss", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && !unlink("/tmp/fault-state-rss"));
    buffer = calloc(1, block_bytes); CHECK(buffer);
    for (offset = 0; offset < bytes; offset += block_bytes)
        CHECK(write(fd, buffer, block_bytes) == (ssize_t)block_bytes);
    free(buffer);
    statm = open("/proc/self/statm", O_RDONLY | O_CLOEXEC); CHECK(statm >= 0);
    before = resident_pages(statm);
    mapping = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0); CHECK(mapping != MAP_FAILED);
    for (offset = 0; offset < bytes; offset += page) sum += mapping[offset];
    mapped = resident_pages(statm);
    /* RSS is an approximate per-CPU counter; allow its bounded batch error,
     * while rejecting missing/double accounting for the complete mapping.
     */
    CHECK(!sum && mapped + 128 >= before + pages && mapped <= before + pages + 128);
    CHECK(!munmap(mapping, bytes));
    after = resident_pages(statm); CHECK(after <= before + 128);
    CHECK(!close(statm) && !close(fd));
}

static void rf_return_compare(void)
{
    unsigned char result[16];
    unsigned int round, clear, iteration;
    struct timespec before, after;
    uint64_t elapsed;

    mode = RF_COMPARE;
    for (round = 0; round < 3; round++) {
        for (clear = 0; clear < 2; clear++) {
            clear_rf = (round & 1) ? !clear : clear;
            rf_seen = 0;
            CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW, &before));
            for (iteration = 0; iteration < 1000; iteration++)
                fault_state_write_probe(protected_page, pattern, result);
            CHECK(!clock_gettime(CLOCK_MONOTONIC_RAW, &after));
            check_result(result); CHECK(rf_seen == 1000);
            elapsed = (uint64_t)(after.tv_sec-before.tv_sec)*1000000000 +
                      after.tv_nsec-before.tv_nsec;
            printf("RF_DIAG round=%u clear_user_rf=%d faults=1000 mean_ns=%llu\n",
                   round, clear_rf, (unsigned long long)(elapsed/1000));
        }
    }
    clear_rf = 0;
}

int main(int argc, char **argv)
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *mapping, *cold, result[16];
    struct sigaction action = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    stack_t stack;
    sigset_t blocked, original;
    union sigval value = { .sival_int = 0x13579 };
    pid_t child;
    int status, iteration, invalid_case;
    long sleeping_switches;
    uint32_t initial_mxcsr;
    int single_cpu = argc == 2 && !strcmp(argv[1], "single-cpu");

    CHECK(page == 4096 && (argc == 1 || single_cpu ||
          (argc == 2 && !strcmp(argv[1], "rf-compare"))));
    process_id = getpid(); thread_id = (pid_t)syscall(SYS_gettid); user_id = getuid();
    mapping = mmap(NULL, alternate_bytes + 2*page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    alternate = mapping + page;
    CHECK(!mprotect(alternate, alternate_bytes, PROT_READ | PROT_WRITE));
    stack = (stack_t){ .ss_sp = alternate, .ss_size = alternate_bytes };
    CHECK(!sigaltstack(&stack, NULL));
    CHECK(!sigemptyset(&action.sa_mask));
    CHECK(!sigaction(SIGUSR1, &action, NULL) && !sigaction(SIGUSR2, &action, NULL) &&
          !sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGTRAP, &action, NULL));
    __asm__ volatile("stmxcsr %0; ldmxcsr %1" : "=m"(initial_mxcsr) : "m"(expected_mxcsr));

    cold = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(cold != MAP_FAILED);
    for (iteration = 0; iteration < 32; iteration++) {
        CHECK(!madvise(cold, page, MADV_DONTNEED));
        fault_state_write_probe(cold, pattern, result);
        check_result(result);
    }
    mode = BASIC;
    fault_state_signal_probe(SIGUSR1, pattern, result, process_id, thread_id);
    check_result(result); CHECK(seen == 1);
    mode = NESTED;
    fault_state_signal_probe(SIGUSR1, pattern, result, process_id, thread_id);
    check_result(result); CHECK(seen == 2 && nested_seen == 1);

    protected_page = cold; CHECK(!mprotect(cold, page, PROT_READ));
    CHECK(!sigemptyset(&blocked) && !sigaddset(&blocked, SIGUSR2));
    CHECK(!sigprocmask(SIG_BLOCK, &blocked, &original));
    mode = PROTECTION;
    fault_state_write_probe(cold, pattern, result);
    check_result(result); CHECK(seen == 3);
    CHECK(!sigprocmask(SIG_SETMASK, NULL, &blocked) && sigismember(&blocked, SIGUSR2));
    CHECK(!sigprocmask(SIG_SETMASK, &original, NULL));

    mode = QUEUED; CHECK(!sigqueue(process_id, SIGUSR1, value)); CHECK(seen == 4 && !handler_failed);
    step_address = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(step_address != MAP_FAILED);
    mode = STEP; fault_state_step_probe(process_id, thread_id);
    CHECK(step_seen == 1 && !handler_failed && !*step_address);
    CHECK(!munmap(step_address, page));
    for (invalid_case = 0; invalid_case < 2; invalid_case++) {
        child = fork(); CHECK(child >= 0);
        if (!child) {
            struct sigaction death = { .sa_handler = SIG_DFL };
            sigaction(SIGSEGV, &death, NULL);
            mode = invalid_case ? BAD_TARGET : BAD_FRAME;
            fault_state_signal_probe(SIGUSR1, pattern, result, getpid(), (pid_t)syscall(SYS_gettid));
            _exit(9);
        }
        CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    }
    cow_state_test(page);
    file_rss_test(page);
    /* The contention proof pins its MM writer to CPU1. Keep the full test
     * mandatory by default; a declared UP run exercises the other cases.
     */
    sleeping_switches = single_cpu ? 0 : sleeping_fault_state_test(page);
    if (argc == 2 && !single_cpu) rf_return_compare();
    __asm__ volatile("ldmxcsr %0" : : "m"(initial_mxcsr));
    CHECK(!munmap(cold, page));
    stack = (stack_t){ .ss_flags = SS_DISABLE }; CHECK(!sigaltstack(&stack, NULL));
    CHECK(!munmap(mapping, alternate_bytes + 2*page));
    printf("[native-fault-state] passed: demand_fault=32 protection=1 cow_copy=1 cow_reuse=1 file_rss=1 siginfo=1 altstack=1 nested=1 xstate=1 tf_after_fault=1 rejected_frame=1 rejected_target=1 sleeping_switches=%ld single_cpu=%d\n", sleeping_switches, single_cpu);
    return 0;
}
