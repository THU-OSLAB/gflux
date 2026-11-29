ENTRY(_start)
KERNEL_BASE = 0xffffffffc0000000;
PROBE_START = 196M;
KERNEL_WINDOW = 4M;
PROBE_PHYSICAL_START = KERNEL_WINDOW;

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

    . = PROBE_START;
    .user_text ALIGN(2M) : AT(PROBE_PHYSICAL_START) {
        __user_text_start = .;
        KEEP(*(.user_text))
        . = ALIGN(2M);
        __user_text_end = .;
    }

    .user_bss ALIGN(2M) (NOLOAD) : AT(PROBE_PHYSICAL_START + 2M) {
        __user_bss_start = .;
        *(.user_bss)
        /* The first MiB becomes the host's MM registry after the probes retire.
         * Boot descriptors must survive that reuse until every guest CPU has
         * entered Linux. Keep them in a separately bounded final MiB.
         */
        ASSERT(. <= __user_bss_start + 1M, "probe state overlaps boot descriptors")
        . = __user_bss_start + 1M;
        __boot_info_start = .;
        KEEP(*(.user_bss.boot_info))
        __boot_info_end = .;
        . = ALIGN(2M);
        __user_bss_end = .;
    }

    ASSERT(__kernel_end - KERNEL_BASE <= KERNEL_WINDOW, "ring-0 image overlaps the user payload window")
    ASSERT(__user_text_start == PROBE_START, "unexpected probe text VMA")
    ASSERT(__user_bss_start == PROBE_START + 2M, "unexpected probe data VMA")
    ASSERT(__boot_info_start == PROBE_START + 3M, "unexpected boot descriptor VMA")
    ASSERT(__boot_info_end <= __boot_info_start + 4K, "boot descriptors exceed one page")
    ASSERT(__user_bss_end == PROBE_START + 4M, "probe backing exceeds reserved pages")

    /DISCARD/ : {
        *(.eh_frame .eh_frame_hdr)
        *(.comment)
    }
}
