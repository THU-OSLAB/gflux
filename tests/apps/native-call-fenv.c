#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
static atomic_int failed;
static void *worker(void *input) {
    uintptr_t id = (uintptr_t)input;
    uint32_t expected_mxcsr = id ? 0x3f80 : 0x5f80, mxcsr;
    uint16_t expected_cw = id ? 0x77f : 0xb7f, cw;
    for (int i = 0; i < 20000; i++) {
        if (i >= 10000)
            expected_cw = id ? 0x37e : 0x37f;
        __asm__ volatile("fnclex; ldmxcsr %0; fldcw %1"
                         :
                         : "m"(expected_mxcsr), "m"(expected_cw)
                         : "memory");
        if (i >= 10000 && !id)
            __asm__ volatile("fldz; fldz; fdivp; fstp %%st(0)"
                             : : : "st", "memory");
        if (sched_yield())
            atomic_store(&failed, 1);
        /* A pending masked exception in the other thread must not become
         * an unmasked exception when this thread resumes its C call. */
        if (i >= 10000 && id)
            __asm__ volatile("fld1; fstp %%st(0)" : : : "st", "memory");
        __asm__ volatile("stmxcsr %0; fnstcw %1"
                         : "=m"(mxcsr), "=m"(cw)
                         :
                         : "memory");
        if (mxcsr != expected_mxcsr || cw != expected_cw)
            atomic_store(&failed, 1);
    }
    return 0;
}
int main(void) {
    pthread_t a, b;
    if (pthread_create(&a, 0, worker, (void *)0) ||
        pthread_create(&b, 0, worker, (void *)1))
        return 2;
    pthread_join(a, 0);
    pthread_join(b, 0);
    if (atomic_load(&failed)) {
        puts("[native-call-fenv] FAILED");
        return 1;
    }
    puts(
        "[native-call-fenv] passed: mixed-mxcsr=1 mixed-x87-cw=1 "
        "unmasked-x87-isolation=1 rounds=40000");
    return 0;
}
