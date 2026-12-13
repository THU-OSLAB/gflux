SECTIONS
{
    .gflux.constants : ALIGN(4096) { *(.gflux.constants) }
}
INSERT BEFORE .rodata;

SECTIONS
{
    __ex_table : ALIGN(16)
    {
        __start___ex_table = .;
        KEEP(*(__ex_table))
        __stop___ex_table = .;
    }
}
INSERT AFTER .rodata;
