/* SPDX-License-Identifier: GPL-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../gflux-r3/arch/gflux/include/uapi/gflux/syscall.h"

/* Assembly fixtures consume the same registry as C and R0. */
#define GFLUX_R0_OP(rust_name, c_name, number) \
    asm(".set GFLUX_TEST_OP_" #c_name ", " #number);
#include "../../gflux-r3/arch/gflux/include/uapi/gflux/syscall_defs.h"
#undef GFLUX_R0_OP

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line=%d errno=%d: %s\n", __LINE__, errno, #c); exit(2); } } while (0)
#define SAMPLES 1024
extern long file_getpid(void);
extern long file_private_op(void);
extern long file_private_buffer(unsigned long op, unsigned long address, unsigned long length);
extern const unsigned char file_syscall[];
/* Keep the forbidden bytes in data, not in a compiler-generated immediate
 * inside this fixture's own executable text. Construct the test at runtime.
 */
static const volatile unsigned char forbidden[] = {0x0f, 0x01, 0xef, 0xc3};
asm(".pushsection .text\n"
    ".global file_getpid\n"
    "file_getpid:\n"
    "mov $39, %eax\n"
    ".global file_syscall\n"
    "file_syscall: syscall\n"
    "ret\n"
    ".global file_private_op\n"
    "file_private_op: mov $GFLUX_TEST_OP_MM_CREATE, %eax\n"
    "bts $63, %rax\n"
    "syscall\n"
    "ret\n"
    ".global file_private_buffer\n"
    "file_private_buffer: mov %rdi, %rax\n"
    "mov %rsi, %rdi\n"
    "mov %rdx, %rsi\n"
    "syscall\n"
    "ret\n"
    ".popsection\n");

static uint64_t ticks(void)
{
    unsigned int low, high;
    asm volatile("lfence; rdtsc; lfence" : "=a"(low), "=d"(high) : : "memory");
    return (uint64_t)high << 32 | low;
}

static int compare(const void *left, const void *right)
{
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

int main(int argc, char **argv)
{
    static const unsigned char original[] = {0xb8, 39, 0, 0, 0, 0x0f, 0x05, 0xc3};
    unsigned char *code;
    uint64_t samples[SAMPLES], empty[SAMPLES];
    cpu_set_t allowed, pinned;
    int native, cpu, status;
    long pid = getpid();
    struct rlimit limit = {0, 0};

    CHECK(argc == 2 && (!strcmp(argv[1], "a") || !strcmp(argv[1], "b")));
    native = !strcmp(argv[1], "a");
    CHECK(!setrlimit(RLIMIT_CORE, &limit));
    CHECK(!sched_getaffinity(0, sizeof(allowed), &allowed));
    for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &allowed); cpu++);
    CHECK(cpu < CPU_SETSIZE);
    CPU_ZERO(&pinned); CPU_SET(cpu, &pinned);
    CHECK(!sched_setaffinity(0, sizeof(pinned), &pinned));
    CHECK(file_syscall[0] == (native ? 0x0f : 0xff));
    CHECK(file_syscall[1] == (native ? 0x05 : 0xd0));
    CHECK(file_getpid() == pid);
    errno = 0;
    CHECK(syscall(SYS_clone, CLONE_SETTLS | SIGCHLD, 0, NULL, NULL, ~0UL) == -1 && errno == EPERM);
    /* MM_CREATE is R0's tagged private namespace, not an App capability. */
    if (native) {
        const unsigned int operations[] = {
            GFLUX_R0_SYSCALL_CONSOLE_WRITE, GFLUX_R0_SYSCALL_MM_CREATE,
            GFLUX_R0_SYSCALL_CPU_REGISTER, GFLUX_R0_SYSCALL_PATH_COUNTERS,
            GFLUX_R0_SYSCALL_CONSOLE_READ, GFLUX_R0_SYSCALL_IRQ_BIND,
            GFLUX_R0_SYSCALL_MMIO_CLASSIFY, GFLUX_R0_SYSCALL_CONTEXT_RESUME,
        };
        CHECK(file_private_op() == -EPERM);
        for (unsigned int i = 0; i < sizeof(operations) / sizeof(*operations); i++)
            /* Reject App before dereferencing a deliberately invalid pointer,
             * even when trusted-domain buffer walks are compiled out.
             */
            CHECK(file_private_buffer((1UL << 63) | operations[i], 1, 64) == -EPERM);
        puts("app private gates denied: operations=8 invalid_pointer=1");
    }
    code = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(code != MAP_FAILED);
    memcpy(code, original, sizeof(original));
    CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
    CHECK(code[5] == file_syscall[0] && code[6] == file_syscall[1]);
    CHECK(((long (*)(void))code)() == pid);
    for (unsigned int i = 0; i < 64; i++) CHECK(file_getpid() == pid);
    for (unsigned int i = 0; i < SAMPLES; i++) {
        uint64_t begin = ticks();
        uint64_t end = ticks();
        empty[i] = end - begin;
        begin = ticks();
        long result = file_getpid();
        end = ticks();
        CHECK(result == pid);
        samples[i] = end - begin;
    }
    qsort(samples, SAMPLES, sizeof(*samples), compare);
    qsort(empty, SAMPLES, sizeof(*empty), compare);
    printf("DISPATCH mode=%s samples=%u getpid_median=%" PRIu64 " getpid_p95=%" PRIu64
           " getpid_max=%" PRIu64 " empty_median=%" PRIu64 " unit=tsc_ticks\n",
           argv[1], SAMPLES, samples[SAMPLES / 2], samples[(SAMPLES - 1) * 95 / 100],
           samples[SAMPLES - 1], empty[SAMPLES / 2]);
    CHECK(!mprotect(code, 4096, PROT_READ | PROT_WRITE));
    CHECK(!memcmp(code, original, sizeof(original)));
    /* Re-admission after a write must still deny a PKRU-changing payload. */
    memset(code, 0x90, 4096);
    for (unsigned int i = 0; i < sizeof(forbidden); i++) code[i] = forbidden[i];
    CHECK(!mprotect(code, 4096, PROT_READ | PROT_EXEC));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) { ((void (*)(void))code)(); _exit(3); }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
    CHECK(!munmap(code, 4096));
    puts("syscall-dispatch passed: file_bytes=1 jit_bytes=1 native_result=1 write_revalidation=1");
    return 0;
}
