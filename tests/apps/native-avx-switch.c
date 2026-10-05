#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned char init_image[4096] __attribute__((aligned(64)));
static uint64_t pattern[8]
    __attribute__((aligned(64))) = {1, 2, 3, 4, 5, 6, 7, 8};
static atomic_int failed;
static void raw_yield(void) {
    register long nr __asm__("rax") = 24;
    __asm__ volatile("syscall" : "+a"(nr) : : "rcx", "r11", "memory", "cc");
    if (nr)
        atomic_store(&failed, 1);
}
static void *worker(void *input) {
    uintptr_t id = (uintptr_t)input;
    uint64_t actual[8] __attribute__((aligned(64))), mask;
    for (unsigned int i = 0; i < 4096; i++) {
        if (id) {
            __asm__ volatile(
                "vmovdqu64 %0,%%zmm31; mov $0x1357,%%rax; kmovq %%rax,%%k7"
                :
                : "m"(pattern)
                : "rax", "zmm31", "k7", "memory");
        } else {
            __asm__ volatile("xrstor64 (%0)"
                             :
                             : "r"(init_image), "a"(0xe7), "d"(0)
                             : "memory");
        }
        raw_yield();
        __asm__ volatile("vmovdqu64 %%zmm31,%0; kmovq %%k7,%1"
                         : "=m"(actual), "=r"(mask)
                         :
                         : "memory");
        if (id) {
            if (memcmp(actual, pattern, 64) || mask != 0x1357)
                atomic_store(&failed, 1);
        } else {
            for (int j = 0; j < 8; j++)
                if (actual[j])
                    atomic_store(&failed, 1);
            if (mask)
                atomic_store(&failed, 1);
        }
    }
    return 0;
}
int main(void) {
    if (!__builtin_cpu_supports("avx512f"))
        return 77;
    *(uint16_t *)(init_image + 0) = 0x37f;
    *(uint32_t *)(init_image + 24) = 0x1f80;
    pthread_t threads[2];
    if (pthread_create(&threads[0], 0, worker, (void *)0) ||
        pthread_create(&threads[1], 0, worker, (void *)1))
        return 2;
    pthread_join(threads[0], 0);
    pthread_join(threads[1], 0);
    if (atomic_load(&failed)) {
        puts("[native-avx-switch] FAILED");
        return 1;
    }
    puts("[native-avx-switch] passed: zmm31=1 k7=1 init-state-clearing=1 "
         "raw-yield-rounds=8192");
    return 0;
}
