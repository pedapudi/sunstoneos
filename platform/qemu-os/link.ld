ENTRY(_start)
/* Code and read-only data share the one block that the platform maps read-only
 * and executable. Data follows. The scenario page, the launch contract and
 * the sealed session are loaded at fixed addresses above RAM by the check, as
 * the stage-2 loader places them on the board. */
MEMORY {
    CODE (rx) : ORIGIN = 0x41000000, LENGTH = 2M
    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 10M
    TABLES (rw) : ORIGIN = 0x41c00000, LENGTH = 2M
    APP (rwx) : ORIGIN = 0x80000000, LENGTH = 0x80000000
}
SECTIONS {
    .text : { KEEP(*(.text.boot)) KEEP(*(.text.vectors)) . = ALIGN(64); *(.text.wake) *(EXCLUDE_FILE(*libsunstone-app.a:*) .text*) } > CODE
    .rodata : {
        *(EXCLUDE_FILE(*libsunstone-app.a:*) .rodata*)
        . = ALIGN(4);
        __start_sunstone_task_counts = .;
        KEEP(*(sunstone_task_counts))
        __stop_sunstone_task_counts = .;
    } > CODE
    __ram_start = ORIGIN(RAM);
    .data : { *(EXCLUDE_FILE(*libsunstone-app.a:*) .data*) } > RAM
    /* The thread-local template (C11 thread_local): each task copies it to the
     * top of its stack at creation (pxPortInitialiseStack, freertos-smp-c.patch). */
    .tdata : ALIGN(ALIGNOF(.tbss)) { __tdata_start = .; *(.tdata .tdata.*) __tdata_end = .; } > RAM
    .tbss : { *(.tbss .tbss.*) *(.tcommon) __tbss_end = .; } > RAM
    __tls_align = MAX(ALIGNOF(.tdata), ALIGNOF(.tbss));
    /* Weak references to absent functions load their address from here; without a place the linker puts the
     * orphan after the table block, which EL1 cannot read. */
    .got : { *(.got*) } > RAM
    /* Static constructors, which runtime_init() of an image with the C library's start-up runs after the admission. */
    .init_array : ALIGN(8) {
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*))) KEEP(*(.init_array))
        __init_array_end = .;
    } > RAM
    .sealed (NOLOAD) : ALIGN(64) {
        KEEP(*(.bss.os_sealed))
        . = ALIGN(64);
        __os_sealed_payload = .;
        . += 0x42000000 - 0x41f00000;
        __os_sealed_end = .;
    } > RAM
    .bss (NOLOAD) : ALIGN(64) {
        __bss_start = .;
        *(EXCLUDE_FILE(*libsunstone-app.a:*) .bss*) *(EXCLUDE_FILE(*libsunstone-app.a:*) COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM
    .stacks (NOLOAD) : ALIGN(16) {
        __exception_stacks = .;
        . += 8 * 32768;
    } > RAM
    /* The integrated image declares its startup heap. Later extensions come from the ledger. */
    .heap (NOLOAD) : ALIGN(64) {
        __heap_start = .;
        . += __runtime_heap_size;
        __heap_end = .;
    } > RAM
    .tables (NOLOAD) : ALIGN(4096) { *(.tables) } > TABLES
    /* The application image area, as the A733 OS link script places it (apps/os/sealed-link.patch): the application's
     * objects, which checks/qemu-os-boot.py links as libsunstone-app.a, in their own 2 MiB blocks from 0x80000000. */
    .app_text : { __app_image_start = .; *libsunstone-app.a:*(.text .text.*) } > APP
    .app_rodata : ALIGN(0x200000) { __app_rodata_start = .; *libsunstone-app.a:*(.rodata .rodata.*) } > APP
    .app_task_init_array : ALIGN(8) {
        __app_task_init_start = .;
        KEEP(*libsunstone-app.a:*(SORT_BY_INIT_PRIORITY(.sunstone_task_init_array.*)))
        KEEP(*libsunstone-app.a:*(.sunstone_task_init_array))
        __app_task_init_end = .;
    } > APP
    .app_data : ALIGN(0x200000) { __app_data_start = .; *libsunstone-app.a:*(.data .data.*) } > APP
    .app_bss (NOLOAD) : ALIGN(64) {
        __app_bss_start = .; *libsunstone-app.a:*(.bss .bss.* COMMON) __app_bss_end = .;
        . = ALIGN(0x200000); __app_image_end = .;
    } > APP
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
