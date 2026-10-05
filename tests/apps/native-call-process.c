#define _GNU_SOURCE
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
struct shared {
    atomic_int ready, go, done;
};
static int child(struct shared *s, unsigned id) {
    uint64_t pattern[8] __attribute__((aligned(64))),
        actual[8] __attribute__((aligned(64))), mask;
    uint16_t expected_cw = id ? 0x77f : 0xb7f, cw;
    uint32_t expected_mxcsr = id ? 0x3f80 : 0x5f80, mxcsr;
    uint64_t expected_mask = id ? 0x2468 : 0x1357;
    for (int j = 0; j < 8; j++)
        pattern[j] = 0x1122334400000000ULL + (id << 8) + j;
    atomic_fetch_add(&s->ready, 1);
    while (!atomic_load(&s->go))
        sched_yield();
    for (unsigned i = 0; i < 10000; i++) {
        __asm__ volatile(
            "vmovdqu64 %0,%%zmm31; kmovq %3,%%k7; ldmxcsr %1; fldcw %2"
            :
            : "m"(pattern), "m"(expected_mxcsr), "m"(expected_cw),
              "r"(expected_mask)
            : "zmm31", "k7", "memory");
        if (sched_yield())
            return 2;
        __asm__ volatile(
            "vmovdqu64 %%zmm31,%0; kmovq %%k7,%1; stmxcsr %2; fnstcw %3"
            : "=m"(actual), "=r"(mask), "=m"(mxcsr), "=m"(cw)
            :
            : "memory");
        if (mxcsr != expected_mxcsr || cw != expected_cw)
            return 3;
        /* Caller-clobbered data may retain this task's data or be initialized,
         * but must never contain the other process's data. */
        for (int j = 0; j < 8; j++)
            if (actual[j] && actual[j] != pattern[j])
                return 4;
        if (mask && mask != expected_mask)
            return 5;
    }
    atomic_fetch_add(&s->done, 1);
    return 0;
}
int main(void) {
    if (!__builtin_cpu_supports("avx512f"))
        return 77;
    struct shared *s = mmap(0, 4096, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (s == MAP_FAILED)
        return 2;
    pid_t p[2];
    for (unsigned id = 0; id < 2; id++) {
        p[id] = fork();
        if (p[id] < 0)
            return 2;
        if (!p[id])
            _exit(child(s, id));
    }
    while (atomic_load(&s->ready) < 2)
        sched_yield();
    atomic_store(&s->go, 1);
    while (atomic_load(&s->done) < 2) {
        sched_yield();
        for (int id = 0; id < 2; id++) {
            if (p[id] < 0)
                continue;
            int status;
            pid_t reaped = waitpid(p[id], &status, WNOHANG);
            if (reaped == p[id]) {
                if (!WIFEXITED(status) || WEXITSTATUS(status)) {
                    printf("[native-call-process] FAILED: child=%d status=%d\n",
                           id, status);
                    return 1;
                }
                p[id] = -1;
            }
        }
    }
    for (int id = 0; id < 2; id++)
        if (p[id] > 0) {
            int status;
            if (waitpid(p[id], &status, 0) != p[id] || !WIFEXITED(status) ||
                WEXITSTATUS(status))
                return 1;
        }
    puts("[native-call-process] passed: process-mxcsr=1 process-x87-cw=1 "
         "avx512-isolation=1 rounds=20000");
    return 0;
}
