#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
#include "a733_cpu_entry.h"
#endif
.section .text.a733_smp_boot,"ax"
#if defined(SUNSTONE_A733_OS)
.weak __app_bss_start
.weak __app_bss_end
#endif
.global a733_smp_entry
.type a733_smp_entry,%function
a733_smp_entry:
    msr daifset, #15
    mrs x0, CurrentEL
    cmp x0, #12
    b.ne .Lpark
    mrs x0, mpidr_el1
    mov x1, #0xc1000000
    bic x0, x0, x1
    cbnz x0, .Lpark
    mrs x0, sctlr_el3
    mov x1, #0x1005
    movk x1, #0x0200, lsl #16
    tst x0, x1
    b.ne .Lpark
    msr spsel, #1
    ldr x0, =__a733_smp_boot_stack_top
    mov sp, x0
    adrp x0, a733_cached_el3_vectors
    add x0, x0, :lo12:a733_cached_el3_vectors
    msr vbar_el3, x0
    mov x0, #0x3600
    movk x0, #0x016e, lsl #16
    msr cntfrq_el0, x0
    msr cntps_ctl_el1, xzr
    msr cntp_ctl_el0, xzr
    msr cntv_ctl_el0, xzr
    isb
    ldr x0, =__bss_start
    ldr x1, =__bss_end
.Lclear:
    cmp x0, x1
    b.hs .Lmonitor
    str xzr, [x0], #8
    b .Lclear
.Lmonitor:
#if defined(SUNSTONE_A733_OS)
    /* The application image area's bss (docs/designs/application-memory-layout.md): the loaders write only file bytes.
     * Both symbols are zero in an image without the area. */
    ldr x0, =__app_bss_start
    ldr x1, =__app_bss_end
.Lclear_app:
    cmp x0, x1
    b.hs .Lmonitor_bss
    str xzr, [x0], #8
    b .Lclear_app
.Lmonitor_bss:
#endif
    ldr x0, =__monitor_bss_start
    ldr x1, =__monitor_bss_end
.Lclear_monitor:
    cmp x0, x1
    b.hs .Lboot
    str xzr, [x0], #8
    b .Lclear_monitor
.Lboot:
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
    ldr x0, =__monitor_bss_end
    add x0, x0, #4095
    and x0, x0, #-4096
    mov x1, sp
    ldr x2, =A733_ENTRY_STACK_WATERMARK
.Lpaint:
    cmp x0, x1
    b.hs .Lboot_c
    str x2, [x0], #8
    b .Lpaint
.Lboot_c:
#endif
    bl a733_smp_boot
.Lpark:
    wfe
    b .Lpark
.section .note.GNU-stack,"",%progbits
