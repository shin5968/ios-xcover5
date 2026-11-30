ENTRY(_start)

SECTIONS
{
    . = 0;                  /* S-Boot puts it anywhere: nothing in it is an absolute address */
    .text : {
        *(.text.boot)
        *(.text .text.*)
    }
    .rodata : {
        *(.rodata .rodata.*)
    }
    .data : {
        *(.data .data.*)
    }
    . = ALIGN(16);
    .bss : {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }
    . += 0x8000;
    . = ALIGN(16);
    _stack_top = .;
    . += 0x2000;
    . = ALIGN(16);
    _watcher_stack_top = .;
    _end = .;
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
