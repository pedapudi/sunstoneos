ENTRY(sd_single_core_entry)

MEMORY {
    CODE (rx) : ORIGIN = 0x41000000, LENGTH = 2M
    RAM (rw) : ORIGIN = 0x41200000, LENGTH = 14M
    MONITOR (rw) : ORIGIN = 0x42000000, LENGTH = 2M
}
SECTIONS {
    .text : {
        KEEP(*(.text.sd_single_core_boot)) KEEP(*(.text.boot)) KEEP(*(.text.vectors)) *(.text*)
    } > CODE
    .rodata : { *(.rodata*) } > CODE
    .data : { __npu_clean_start = .; *(.data*) } > RAM
    .result 0x42000000 (NOLOAD) : {
        __a733_smp_result = .; . += 0x4000; __a733_smp_result_end = .;
    } > MONITOR
    .contract 0x42004000 (NOLOAD) : {
        __a733_smp_contract = .; . += 0x1000; __a733_smp_contract_end = .;
    } > MONITOR
    .monitor_state 0x42005000 (NOLOAD) : ALIGN(4096) {
        __monitor_state_start = .; *(.monitor_state)
        . = ALIGN(16); __monitor_state_end = .;
    } > MONITOR
    .monitor_stack (NOLOAD) : ALIGN(4096) {
        . += 16384; __monitor_stack_top = .;
    } > MONITOR
    .platform_log 0x42020000 (NOLOAD) : { . += 0x4000; } > MONITOR
    .tables 0x421f0000 (NOLOAD) : ALIGN(4096) {
        __tables_start = .; *(.bss.a733_cached_tables) __tables_end = .;
    } > MONITOR
    .npu_retained (NOLOAD) : ALIGN(16) {
        __npu_retained_start = .; *(.npu_runtime_retained)
        . = ALIGN(16); __npu_retained_end = .;
        __npu_platform_log = .; . += 16384;
    } > RAM
    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .; *(.bss*) *(COMMON)
        . = ALIGN(16); __bss_end = .;
    } > RAM
    .exception_stack (NOLOAD) : ALIGN(16) {
        . += 32768; __exception_stack_top = .;
    } > RAM
    __heap_end = .;
    /* The NPU runtime image (build.py --runtime) defines the size of the
     * runtime's parent allocation: whole 2 MiB blocks of image RAM after the
     * stacks, inside the returned clean range. Other profiles leave it empty
     * and keep their layout. */
    .npu_runtime_parent (NOLOAD) : {
        . = DEFINED(__npu_runtime_parent_bytes) ? ALIGN(0x200000) : .;
        __npu_runtime_parent_start = .;
        . += DEFINED(__npu_runtime_parent_bytes) ? __npu_runtime_parent_bytes : 0;
        __npu_runtime_parent_end = .;
    } > RAM
    ASSERT(!DEFINED(__npu_runtime_parent_bytes) ||
           (!DEFINED(__device_pool_size) && !DEFINED(__npu_large_graph) &&
            __npu_runtime_parent_bytes % 0x200000 == 0 && __npu_runtime_parent_end <= 0x41e00000),
           "NPU runtime parent overlaps a device pool or the uploaded session")
    /* An absent pool preserves the previous image extent and section layout.
     * The large NPU graph (build.py --shufflenet) takes the fixed 4 MiB pool
     * of include/a733_device_memory_layout.h; the returned clean range then
     * ends at its end. */
    ASSERT(!DEFINED(__npu_large_graph) || __heap_end <= 0x41600000,
           "image state overlaps the large graph pool")
    .device_pool (DEFINED(__npu_large_graph) ? 0x41600000 : .) (NOLOAD) : {
        /* The allocator never reads an unissued record. Its metadata stays in
         * privileged WB RAM alongside, but outside, the DMA backing. */
        . = DEFINED(__a733_device_record_size) && DEFINED(__device_pool_size) && __device_pool_size ? ALIGN(8) : .;
        __device_pool_records_start = .;
        . += DEFINED(__a733_device_record_size) && DEFINED(__device_pool_size) ?
             (__device_pool_size / 4096) * __a733_device_record_size : 0;
        __device_pool_records_end = .;
        . = DEFINED(__device_pool_size) && __device_pool_size ? ALIGN(4096) : .;
        __device_pool_start = .;
        . += DEFINED(__device_pool_size) ? __device_pool_size : 0;
        __device_pool_end = .;
    } > RAM
    ASSERT(!DEFINED(__device_pool_size) || (__device_pool_size % 4096) == 0,
           "device pool must contain complete pages")
    ASSERT(!DEFINED(__npu_large_graph) ||
           (__device_pool_start == 0x41600000 && __device_pool_end == 0x41a00000),
           "large NPU graph requires its admitted pool span")
    ASSERT(__device_pool_start == __device_pool_end || __device_pool_end <= 0x41f00000,
           "device pool exceeds image RAM reservation")
    /* Optional complete L2 block: never share cached and uncached aliases. */
    .uncached_pool (DEFINED(__uncached_pool_size) && __uncached_pool_size ?
                    0x41c00000 : .) (NOLOAD) : {
        __uncached_pool_start = .;
        . += DEFINED(__uncached_pool_size) ? __uncached_pool_size : 0;
        __uncached_pool_end = .;
    } > RAM
    ASSERT(!DEFINED(__uncached_pool_size) || !__uncached_pool_size ||
           __uncached_pool_size == 2097152,
           "uncached pool requires one complete 2 MiB block")
    ASSERT(__uncached_pool_start == __uncached_pool_end ||
           (__device_pool_end <= 0x41c00000 && __uncached_pool_start == 0x41c00000 &&
            __uncached_pool_end == 0x41e00000),
           "uncached pool overlaps image state or write-back pool")
    ASSERT(__device_pool_end <= 0x41f00000, "NPU pool overlaps uploaded session")
    ASSERT(__tables_end <= 0x42200000, "NPU tables exceed reservation")
    ASSERT(__monitor_stack_top <= 0x42020000, "monitor state overlaps platform log")
    /DISCARD/ : { *(.comment) *(.eh_frame*) *(.note*) }
}
