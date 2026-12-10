ENTRY(_start)
MEMORY {
    CODE (rx) : ORIGIN = 0x41000000, LENGTH = 2M
    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 14M
}
SECTIONS {
    .text : { KEEP(*(.text.boot)) KEEP(*(.text.vectors)) *(.text*) } > CODE
    .rodata : { *(.rodata*) } > CODE
    .init_array : {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*))) KEEP(*(.init_array))
        __init_array_end = .;
    } > CODE
    .data : { *(.data*) } > RAM
    /* The thread-local template (C11 thread_local): each task copies it to the
     * top of its stack at creation (pxPortInitialiseStack, freertos-smp-c.patch). */
    .tdata : ALIGN(ALIGNOF(.tbss)) { __tdata_start = .; *(.tdata .tdata.*) __tdata_end = .; } > RAM
    .tbss : { *(.tbss .tbss.*) *(.tcommon) __tbss_end = .; } > RAM
    __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss));
    .bss (NOLOAD) : ALIGN(64) {
        __bss_start = .;
        *(.bss*) *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM
    .stacks (NOLOAD) : ALIGN(16) {
        __exception_stacks = .;
        . += (DEFINED(__smp_cores) ? __smp_cores : 2) * 32768;
        __exception_stacks_end = .;
    } > RAM
    .heap (NOLOAD) : ALIGN(64) {
        __heap_start = .;
        . += 4M;
        __heap_end = .;
    } > RAM
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
