/* bare-guest.ld: the multiboot image of bare-guest.c, at 1 MiB. */
ENTRY(_start)
SECTIONS
{
    . = 1M;
    .text : { *(.multiboot) *(.text.entry) *(.text*) *(.rodata*) }
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.eh_frame*) *(.note*) *(.comment) }
}
