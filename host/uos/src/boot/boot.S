.section .multiboot, "a"
.align 4
.set MULTIBOOT_MAGIC,    0x1badb002
.set MULTIBOOT_FLAGS,    0x00000003
.set MULTIBOOT_CHECKSUM, -(MULTIBOOT_MAGIC + MULTIBOOT_FLAGS)
.set PAGE_SIZE,                 4096
.set PAGE_TABLE_ENTRIES,        512
.set HUGE_PAGE_SHIFT,           21
.set DELEGATED_PDE_FIRST,       4
.set DELEGATED_PDE_END,         20
.set DELEGATED_PT_COUNT,         (DELEGATED_PDE_END - DELEGATED_PDE_FIRST)
.set SHARED_PT_ALIAS_PDE,        3
.set PROBE_VIRTUAL_START,       (196 * 1024 * 1024)
.set PROBE_PHYSICAL_START,      {probe_physical_start}
.set KERNEL_WINDOW,             {kernel_window}
.set KERNEL_PDE_COUNT,          (KERNEL_WINDOW >> HUGE_PAGE_SHIFT)
.set USER_TEXT_PDE,             (PROBE_VIRTUAL_START >> HUGE_PAGE_SHIFT)
.set USER_STACK_PDE,            (USER_TEXT_PDE + 1)
.set USER_PDE_END,              (USER_STACK_PDE + 1)
.set MMIO_GIB_BASE,             0xc0000000
.set PTE_PRESENT,               (1 << 0)
.set PTE_WRITABLE,              (1 << 1)
.set PTE_USER,                  (1 << 2)
.set PTE_CACHE_DISABLE,         (1 << 4)
.set PDE_HUGE,                  (1 << 7)
.set PTE_NO_EXECUTE_HIGH,       (1 << 31)
.set TABLE_FLAGS,               (PTE_PRESENT | PTE_WRITABLE | PTE_USER)
.set HUGE_KERNEL_FLAGS,         (PTE_PRESENT | PTE_WRITABLE | PDE_HUGE)
.set HUGE_MMIO_FLAGS,           (HUGE_KERNEL_FLAGS | PTE_CACHE_DISABLE)
.set IA32_EFER,                 0xc0000080
.set EFER_LONG_MODE_ENABLE,     (1 << 8)
.set EFER_NO_EXECUTE_ENABLE,    (1 << 11)
.set CR0_PAGING,                (1 << 31)
.set CR4_PHYSICAL_ADDRESS_EXT,  (1 << 5)
.set KERNEL_CODE_SELECTOR,      0x08
.set KERNEL_DATA_SELECTOR,      0x10
.set BOOT_STACK_SIZE,           (64 * 1024)
.set GDT_NULL,                  0x0000000000000000
.set GDT_KERNEL_CODE64,         0x00af9a000000ffff
.set GDT_KERNEL_DATA64,         0x00af92000000ffff
.set PDPT_MMIO_ENTRY_OFFSET,    (3 * 8)
.set ENTRY_HIGH_DWORD_OFFSET,   4
.set PAGE_TABLE_ENTRY_SIZE,      8
.set KERNEL_BASE,               0xffffffffc0000000
.set DIRECT_PML4_SLOT,          256
.set KERNEL_PML4_SLOT,          511
.set KERNEL_PDPT_SLOT,          511
.set DIRECT_PD_COUNT,          4
.set DIRECT_PUD_COUNT,         64
.set SUPERVISOR_TABLE_FLAGS,   (PTE_PRESENT | PTE_WRITABLE)
.long MULTIBOOT_MAGIC
.long MULTIBOOT_FLAGS
.long MULTIBOOT_CHECKSUM

.section .boot, "ax"
.code32
.global _start
.type _start, @function
_start:
    cli
    movl $(boot_stack_top - KERNEL_BASE), %esp
    movl %eax, boot_magic - KERNEL_BASE
    movl %ebx, boot_info - KERNEL_BASE

    /* Identity-map the first GiB with 2 MiB pages. */
    movl $(pd_table - KERNEL_BASE), %edi
    xorl %ecx, %ecx
.Lfill_low_page_directory:
    cmpl $DELEGATED_PDE_FIRST, %ecx
    jb .Lmap_low_page
    cmpl $DELEGATED_PDE_END, %ecx
    jae .Lmap_low_page
    movl $0, (%edi, %ecx, 8)  /* delegated-fault test window */
    movl $0, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, 8)
    jmp .Ladvance_low_page
.Lmap_low_page:
    movl %ecx, %eax
    shll $HUGE_PAGE_SHIFT, %eax
    orl $HUGE_KERNEL_FLAGS, %eax
    cmpl $USER_TEXT_PDE, %ecx
    jb .Lstore_low_page
    cmpl $USER_PDE_END, %ecx
    jae .Lstore_low_page
    /* Relocated CPL3 payload follows the supervisor image's physical window. */
    subl $(PROBE_VIRTUAL_START - PROBE_PHYSICAL_START), %eax
    orl $PTE_USER, %eax
    cmpl $USER_TEXT_PDE, %ecx
    jne .Lstore_low_page
    andl $~PTE_WRITABLE, %eax
.Lstore_low_page:
    movl %eax, (%edi, %ecx, 8)
    movl $0, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, 8)
    cmpl $USER_STACK_PDE, %ecx
    jne .Ladvance_low_page
    movl $PTE_NO_EXECUTE_HIGH, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, 8)
.Ladvance_low_page:
    incl %ecx
    cmpl $PAGE_TABLE_ENTRIES, %ecx
    jne .Lfill_low_page_directory

    /*
     * Each AP owns one leaf PT for its delegated 2 MiB range. A second leaf PT
     * maps those pages into a temporary CPL3 alias window for direct updates.
     */
    movl $(shared_pt_alias_table - KERNEL_BASE), %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, pd_table - KERNEL_BASE + SHARED_PT_ALIAS_PDE * PAGE_TABLE_ENTRY_SIZE
    movl $0, pd_table - KERNEL_BASE + SHARED_PT_ALIAS_PDE * PAGE_TABLE_ENTRY_SIZE + ENTRY_HIGH_DWORD_OFFSET

    movl $(pd_table - KERNEL_BASE + DELEGATED_PDE_FIRST * PAGE_TABLE_ENTRY_SIZE), %edi
    movl $(delegated_pt_pages - KERNEL_BASE), %esi
    xorl %ecx, %ecx
.Linstall_delegated_page_tables:
    movl %esi, %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, (%edi)
    movl $0, ENTRY_HIGH_DWORD_OFFSET(%edi)
    addl $PAGE_TABLE_ENTRY_SIZE, %edi
    addl $PAGE_SIZE, %esi
    incl %ecx
    cmpl $DELEGATED_PT_COUNT, %ecx
    jne .Linstall_delegated_page_tables

    movl $(shared_pt_alias_table - KERNEL_BASE), %edi
    movl $(delegated_pt_pages - KERNEL_BASE), %esi
    xorl %ecx, %ecx
.Linstall_shared_pt_aliases:
    movl %esi, %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, (%edi)
    movl $PTE_NO_EXECUTE_HIGH, ENTRY_HIGH_DWORD_OFFSET(%edi)
    addl $PAGE_TABLE_ENTRY_SIZE, %edi
    addl $PAGE_SIZE, %esi
    incl %ecx
    cmpl $DELEGATED_PT_COUNT, %ecx
    jne .Linstall_shared_pt_aliases

    movl $(pd_table - KERNEL_BASE), %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, pdpt_table - KERNEL_BASE
    movl $0, pdpt_table - KERNEL_BASE + 4

    /* Map the MMIO window uncached; it contains xAPIC at 0xfee00000. */
    movl $(pd_high_table - KERNEL_BASE), %edi
    xorl %ecx, %ecx
.Lfill_mmio_page_directory:
    movl %ecx, %eax
    shll $HUGE_PAGE_SHIFT, %eax
    addl $MMIO_GIB_BASE, %eax
    orl $HUGE_MMIO_FLAGS, %eax
    movl %eax, (%edi, %ecx, 8)
    movl $0, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, 8)
    incl %ecx
    cmpl $PAGE_TABLE_ENTRIES, %ecx
    jne .Lfill_mmio_page_directory

    movl $(pd_high_table - KERNEL_BASE), %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, pdpt_table - KERNEL_BASE + PDPT_MMIO_ENTRY_OFFSET
    movl $0, pdpt_table - KERNEL_BASE + PDPT_MMIO_ENTRY_OFFSET + ENTRY_HIGH_DWORD_OFFSET

    movl $(pdpt_table - KERNEL_BASE), %eax
    orl $TABLE_FLAGS, %eax
    movl %eax, pml4_table - KERNEL_BASE
    movl $0, pml4_table - KERNEL_BASE + 4

    /* Independent supervisor-only NX direct map, including uncached MMIO.
     * Neither application roots nor the delegated low probe PTs can alter it.
     */
    movl $(direct_pd_tables - KERNEL_BASE), %edi
    xorl %ecx, %ecx
.Lfill_supervisor_direct_map:
    movl %ecx, %eax
    shll $HUGE_PAGE_SHIFT, %eax
    orl $HUGE_KERNEL_FLAGS, %eax
    cmpl $(MMIO_GIB_BASE >> HUGE_PAGE_SHIFT), %ecx
    jb .Lstore_direct_ram
    cmpl $((MMIO_GIB_BASE >> HUGE_PAGE_SHIFT) + PAGE_TABLE_ENTRIES), %ecx
    jae .Lstore_direct_ram
    orl $PTE_CACHE_DISABLE, %eax
.Lstore_direct_ram:
    movl %eax, (%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    movl %ecx, %edx
    shrl $11, %edx
    orl $PTE_NO_EXECUTE_HIGH, %edx
    movl %edx, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    incl %ecx
    cmpl $(DIRECT_PD_COUNT * PAGE_TABLE_ENTRIES), %ecx
    jne .Lfill_supervisor_direct_map

    movl $(direct_pdpt - KERNEL_BASE), %edi
    movl $(direct_pd_tables - KERNEL_BASE + SUPERVISOR_TABLE_FLAGS), %eax
    xorl %ecx, %ecx
.Linstall_direct_directories:
    movl %eax, (%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    addl $PAGE_SIZE, %eax
    incl %ecx
    cmpl $DIRECT_PD_COUNT, %ecx
    jne .Linstall_direct_directories

    /* Above the 4-GiB PCI aperture, one-GiB supervisor-only leaves avoid
     * embedding dozens of 4-KiB directory pages in the host image.
     */
    movl $DIRECT_PD_COUNT, %ecx
.Linstall_high_direct:
    movl %ecx, %eax
    shll $30, %eax
    orl $HUGE_KERNEL_FLAGS, %eax
    movl %eax, (%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    movl %ecx, %edx
    shrl $2, %edx
    orl $PTE_NO_EXECUTE_HIGH, %edx
    movl %edx, ENTRY_HIGH_DWORD_OFFSET(%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    incl %ecx
    cmpl $DIRECT_PUD_COUNT, %ecx
    jne .Linstall_high_direct
    movl $(direct_pdpt - KERNEL_BASE + SUPERVISOR_TABLE_FLAGS), %eax
    movl %eax, pml4_table - KERNEL_BASE + DIRECT_PML4_SLOT * PAGE_TABLE_ENTRY_SIZE

    /* Map the entire host image/stack/per-CPU window with supervisor leaves.
     * The separate executable high alias is not a user-accessible mapping.
     */
    movl $(kernel_pd - KERNEL_BASE), %edi
    xorl %ecx, %ecx
.Lfill_kernel_directory:
    movl %ecx, %eax
    shll $HUGE_PAGE_SHIFT, %eax
    orl $HUGE_KERNEL_FLAGS, %eax
    movl %eax, (%edi, %ecx, PAGE_TABLE_ENTRY_SIZE)
    incl %ecx
    cmpl $KERNEL_PDE_COUNT, %ecx
    jne .Lfill_kernel_directory
    movl $(kernel_pd - KERNEL_BASE + SUPERVISOR_TABLE_FLAGS), %eax
    movl %eax, kernel_pdpt - KERNEL_BASE + KERNEL_PDPT_SLOT * PAGE_TABLE_ENTRY_SIZE
    movl $(kernel_pdpt - KERNEL_BASE + SUPERVISOR_TABLE_FLAGS), %eax
    movl %eax, pml4_table - KERNEL_BASE + KERNEL_PML4_SLOT * PAGE_TABLE_ENTRY_SIZE

    movl $(pml4_table - KERNEL_BASE), %eax
    movl %eax, %cr3

    movl %cr4, %eax
    orl $CR4_PHYSICAL_ADDRESS_EXT, %eax
    movl %eax, %cr4

    movl $IA32_EFER, %ecx
    rdmsr
    orl $(EFER_LONG_MODE_ENABLE | EFER_NO_EXECUTE_ENABLE), %eax
    wrmsr

    movl %cr0, %eax
    orl $CR0_PAGING, %eax
    movl %eax, %cr0

    lgdt gdt64_ptr
    ljmp $KERNEL_CODE_SELECTOR, $long_mode_bridge

.code64
long_mode_bridge:
    movabsq $long_mode_start, %rax
    jmp *%rax

.section .text, "ax"
long_mode_start:
    movw $KERNEL_DATA_SELECTOR, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs

    leaq boot_stack_top(%rip), %rsp
    xorq %rbp, %rbp
    movl boot_magic(%rip), %edi
    movl boot_info(%rip), %esi
    call gflux_main

.Lboot_halt:
    cli
    hlt
    jmp .Lboot_halt

.section .boot, "ax"
.align 8
gdt64:
    .quad GDT_NULL
    .quad GDT_KERNEL_CODE64
    .quad GDT_KERNEL_DATA64
gdt64_end:
gdt64_ptr:
    .word gdt64_end - gdt64 - 1
    .long gdt64

.section .bss, "aw", @nobits
.align 4
boot_magic:
    .skip 4
boot_info:
    .skip 4

.align PAGE_SIZE
.global pml4_table
pml4_table:
    .skip PAGE_SIZE
.global alternate_pml4_table
alternate_pml4_table:
    .skip PAGE_SIZE
pdpt_table:
    .skip PAGE_SIZE
.global pd_table
pd_table:
    .skip PAGE_SIZE
pd_high_table:
    .skip PAGE_SIZE
direct_pdpt:
    .skip PAGE_SIZE
direct_pd_tables:
    .skip (DIRECT_PD_COUNT * PAGE_SIZE)
kernel_pdpt:
    .skip PAGE_SIZE
kernel_pd:
    .skip PAGE_SIZE
.global shared_pt_alias_table
shared_pt_alias_table:
    .skip PAGE_SIZE
.global delegated_pt_pages
delegated_pt_pages:
    .skip (DELEGATED_PT_COUNT * PAGE_SIZE)

.align 16
boot_stack_bottom:
    .skip BOOT_STACK_SIZE
boot_stack_top:

.section .note.GNU-stack,"",@progbits
