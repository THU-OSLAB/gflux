/* SPDX-License-Identifier: GPL-2.0 */
/* Guest-only regression: kernel fault recovery must preserve App denials. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "kernel-pkey failed: line %d\n", __LINE__); exit(2); } } while (0)
static volatile sig_atomic_t seen, expected_code, expected_pkey_fault, writing;
static void *expected_address;
extern void pkey_read(void *), pkey_write(void *);
extern const char pkey_read_resume[], pkey_write_resume[];
__asm__(".text\n"
        ".global pkey_read,pkey_read_resume,pkey_write,pkey_write_resume\n"
        "pkey_read: movb (%rdi),%al\n"
        "pkey_read_resume: ret\n"
        "pkey_write: movb $0,(%rdi)\n"
        "pkey_write_resume: ret\n");

static void fault(int signal, siginfo_t *info, void *opaque)
{
    ucontext_t *context = opaque;
    unsigned long error = context->uc_mcontext.gregs[REG_ERR];
    if (signal != SIGSEGV || info->si_code != expected_code ||
        info->si_addr != expected_address || context->uc_mcontext.gregs[REG_TRAPNO] != 14 ||
        !!(error & 2) != !!writing ||
        !!(error & 32) != !!expected_pkey_fault)
        _exit(3);
    context->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)
        (writing ? pkey_write_resume : pkey_read_resume);
    seen++;
}

static void denied(void *address, int code, int pkey_fault, int write_access)
{
    int i;
    expected_address = address; expected_code = code;
    expected_pkey_fault = pkey_fault; writing = write_access;
    for (i = 0; i < 64; i++) {
        int before = seen;
        if (writing) pkey_write(address); else pkey_read(address);
        CHECK(seen == before + 1);
        CHECK(getpid() > 0); /* Complete a normal syscall between faults. */
    }
}

int main(int argc, char **argv)
{
    struct sigaction action = { .sa_sigaction = fault, .sa_flags = SA_SIGINFO };
    unsigned char *page;
    char *end;
    unsigned long long kernel_address;

    if (argc != 2) {
        fprintf(stderr, "usage: %s writable-kernel-address (from matching ELF, e.g. _sdata)\n", argv[0]);
        return 2;
    }
    errno = 0;
    kernel_address = strtoull(argv[1], &end, 0);
    CHECK(!errno && end != argv[1] && !*end &&
          kernel_address >= 0x700000000000ULL && kernel_address < 0x800000000000ULL);
    CHECK(!sigemptyset(&action.sa_mask) && !sigaction(SIGSEGV, &action, NULL));
    /* Use a writable key-zero mapping present in the actual guest image.
     * A fixed 4-GiB physical address is absent in the default low-RAM allocation.
     * The existing signal ABI reports MAPERR outside the App arena, while
     * retaining the hardware PKU bit in the saved error. Run only in a VM.
     */
    denied((void *)(uintptr_t)kernel_address, SEGV_MAPERR, 1, 0);
    denied((void *)(uintptr_t)kernel_address, SEGV_MAPERR, 1, 1);
    page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    *page = 0xa5;
    CHECK(!mprotect(page, 4096, PROT_READ));
    denied(page, SEGV_ACCERR, 0, 1);
    CHECK(*page == 0xa5 && !munmap(page, 4096));
    denied(page, SEGV_MAPERR, 0, 0);
    CHECK(seen == 256);
    printf("[native-kernel-pkey] passed: kernel_read=64 kernel_write=64 readonly=64 unmapped=64\n");
    return 0;
}
