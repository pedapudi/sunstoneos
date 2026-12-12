ENTRY(_start)
MEMORY {
    CODE (rx) : ORIGIN = 0x41000000, LENGTH = 2M
    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 14M
}
SECTIONS {
    .text : { KEEP(*(.text.boot)) KEEP(*(.text.vectors)) . = ALIGN(64); *(.text.wake) *(.text*) } > CODE
    .rodata : { *(.rodata*) } > CODE
    sunstone_gpu_program : ALIGN(4) {
        __start_sunstone_gpu_program = .;
        KEEP(*(sunstone_gpu_program))
        __stop_sunstone_gpu_program = .;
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
        . += DEFINED(SUNSTONE_SMP_STACKS) ? SUNSTONE_SMP_STACKS * 32768 : 2 * 32768;
    } > RAM
    __model_free_ram = ALIGN(., 64);
    __model_ram_end = ORIGIN(RAM) + LENGTH(RAM);
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
