ENTRY(_start)
KERNEL_BASE = 0xffffffffc0000000;

SECTIONS
{
    . = 1M;

    .multiboot ALIGN(4K) : {
        KEEP(*(.multiboot))
    }

    .bootstrap ALIGN(4K) : {
        *(.boot)
    }

    . += KERNEL_BASE;
    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_BASE) {
        KEEP(*(.ap_trampoline))
        KEEP(*(.text.gflux_ap_main))
        *(.text .text.*)
    }

    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_BASE) {
        *(.rodata .rodata.*)
    }

    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_BASE) {
        *(.data .data.*)
        *(.got .got.*)
    }

    .percpu_template ALIGN(4K) : AT(ADDR(.percpu_template) - KERNEL_BASE) {
        __percpu_template_start = .;
        KEEP(*(.percpu.00 .percpu.00.*))
        KEEP(*(SORT_BY_NAME(.percpu.*)))
        __percpu_template_end = .;
    }
    __percpu_template_size = ABSOLUTE(__percpu_template_end - __percpu_template_start);
    __percpu_stride = ABSOLUTE((__percpu_template_size + 63) & ~63);

    .percpu_areas ALIGN(4K) (NOLOAD) : AT(ADDR(.percpu_areas) - KERNEL_BASE) {
        __percpu_areas_start = .;
        . = . + __percpu_stride * 16;
        __percpu_areas_end = .;
    }

    .bss ALIGN(4K) (NOLOAD) : AT(ADDR(.bss) - KERNEL_BASE) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    __kernel_end = .;

    . = 2M;
    .user_text ALIGN(2M) : AT(ADDR(.user_text)) {
        __user_text_start = .;
        KEEP(*(.user_text))
        . = ALIGN(2M);
        __user_text_end = .;
    }

    .user_bss ALIGN(2M) (NOLOAD) : AT(ADDR(.user_bss)) {
        __user_bss_start = .;
        *(.user_bss)
        . = ALIGN(2M);
        __user_bss_end = .;
    }

    ASSERT(__kernel_end - KERNEL_BASE <= 2M, "ring-0 image overlaps the user payload window")
    ASSERT(__user_text_start == 2M, "user text must occupy the 2-4 MiB huge page")
    ASSERT(__user_bss_start == 4M, "user data must occupy the 4-6 MiB huge page")

    /DISCARD/ : {
        *(.eh_frame .eh_frame_hdr)
        *(.comment)
    }
}
