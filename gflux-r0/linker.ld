ENTRY(_start)

SECTIONS
{
    . = 1M;

    .multiboot ALIGN(4K) : {
        KEEP(*(.multiboot))
    }

    .text ALIGN(4K) : {
        *(.boot)
        KEEP(*(.ap_trampoline))
        KEEP(*(.text.gflux_ap_main))
        *(.text .text.*)
    }

    .rodata ALIGN(4K) : {
        *(.rodata .rodata.*)
    }

    .data ALIGN(4K) : {
        *(.data .data.*)
    }

    .percpu_template ALIGN(4K) : {
        __percpu_template_start = .;
        KEEP(*(.percpu.00 .percpu.00.*))
        KEEP(*(SORT_BY_NAME(.percpu.*)))
        __percpu_template_end = .;
    }
    __percpu_template_size = ABSOLUTE(__percpu_template_end - __percpu_template_start);
    __percpu_stride = ABSOLUTE((__percpu_template_size + 63) & ~63);

    .percpu_areas ALIGN(4K) (NOLOAD) : {
        __percpu_areas_start = .;
        . = . + __percpu_stride * 16;
        __percpu_areas_end = .;
    }

    .bss ALIGN(4K) (NOLOAD) : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        __bss_end = .;
    }

    __kernel_end = .;

    .user_text ALIGN(2M) : {
        __user_text_start = .;
        KEEP(*(.user_text))
        . = ALIGN(2M);
        __user_text_end = .;
    }

    .user_bss ALIGN(2M) (NOLOAD) : {
        __user_bss_start = .;
        *(.user_bss)
        . = ALIGN(2M);
        __user_bss_end = .;
    }

    ASSERT(__kernel_end <= 2M, "ring-0 image overlaps the user payload window")
    ASSERT(__user_text_start == 2M, "user text must occupy the 2-4 MiB huge page")
    ASSERT(__user_bss_start == 4M, "user data must occupy the 4-6 MiB huge page")

    /DISCARD/ : {
        *(.eh_frame .eh_frame_hdr)
        *(.comment)
    }
}
