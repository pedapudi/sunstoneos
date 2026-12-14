#include "a733_cpu_continue.h"
#include "sealed-lifetime.h"
#include "a733_cpu_coherence.h"
.section .text.a733_cpu_continue,"ax"
.balign 4
.global a733_cpu_secondary_continue
.type a733_cpu_secondary_continue,%function
a733_cpu_secondary_continue:
    mrs x4, CurrentEL
    cmp x4, #12
    b.ne .Ldead
    msr daifset, #15
    mrs x4, sctlr_el3
    mov x5, #0x1005
    movk x5, #0x0200, lsl #16
    tst x4, x5
    b.ne .Lpark
    adrp x4, a733_cached_el3_vectors
    add x4, x4, :lo12:a733_cached_el3_vectors
    msr vbar_el3, x4
    msr tpidr_el3, xzr
    mov x4, #0x3600
    movk x4, #0x016e, lsl #16
    msr cntfrq_el0, x4
    msr cntps_ctl_el1, xzr
    msr cntp_ctl_el0, xzr
    msr cntv_ctl_el0, xzr
    isb
    bl a733_cpu_continue_boot
    b .Lpark
.size a733_cpu_secondary_continue,.-a733_cpu_secondary_continue

// Primary uses its existing reserved EL3 boot stack.
.global a733_cpu_primary_continue
.type a733_cpu_primary_continue,%function
a733_cpu_primary_continue:
    mrs x4, CurrentEL
    cmp x4, #12
    b.ne .Ldead
    msr daifset, #15
    mrs x4, sctlr_el3
    mov x5, #0x1005
    movk x5, #0x0200, lsl #16
    tst x4, x5
    b.ne .Lpark
    adrp x4, a733_cached_el3_vectors
    add x4, x4, :lo12:a733_cached_el3_vectors
    msr vbar_el3, x4
    msr tpidr_el3, xzr
    mov x4, #0x3600
    movk x4, #0x016e, lsl #16
    msr cntfrq_el0, x4
    msr cntps_ctl_el1, xzr
    msr cntp_ctl_el0, xzr
    msr cntv_ctl_el0, xzr
    isb
    bl a733_cpu_continue_primary_boot
    b .Lpark
.size a733_cpu_primary_continue,.-a733_cpu_primary_continue

.global a733_cached_enter_el1
.type a733_cached_enter_el1,%function
a733_cached_enter_el1:
    // x0 core, x1 epoch, x2 startup ticks, x3 diagnostic ticks, x4 redistributor.
    // All EL3 participants already use canonical tables.
    mov x20, x0
    mov x21, x1
    mov x22, x2
    mov x23, x3
    mov x24, x4
    mov x2, #15
    msr icc_sre_el3, x2
    isb
    mrs x3, icc_sre_el3
    and x3, x3, #15
    cmp x3, x2
    b.ne a733_cached_el3_fault
    msr icc_ctlr_el3, xzr
    msr icc_igrpen0_el1, xzr
    msr icc_igrpen1_el3, xzr
    // With SCR.FIQ=1, NS PMR writes are ignored while the Secure mask is
    // below 0x80. Initialize its Secure view before entering Nonsecure EL1.
    mov x2, #255
    msr icc_pmr_el1, x2
    isb
    mrs x3, icc_pmr_el1
    tbz x3, #7, a733_cached_el3_fault
    // Zero the active priorities before any group is enabled, Group 0 first
    // (Linux gic_cpu_sys_reg_init). SCR_EL3.NS selects the ICC_AP1R0_EL1
    // copy: the Secure copy here, the Nonsecure copy at EL1. The CPU
    // interface has five priority bits, so only the APxR0 registers exist.
    mov x2, #0x534
    msr scr_el3, x2
    isb
    msr icc_ap0r0_el1, xzr
    isb
    msr icc_ap1r0_el1, xzr
    // Architectural RES1 bits4/5 accompany NS, FIQ routing, HCE and RW.
    mov x2, #0x535
    msr scr_el3, x2
    mov x2, #0x10000000
    msr mdcr_el3, x2
    msr cptr_el3, xzr
    isb
    mov x2, #15
    msr icc_sre_el2, x2
    isb
    msr icc_sre_el1, x2
    isb
    mrs x3, icc_sre_el1
    tbz x3, #0, a733_cached_el3_fault
    mov x2, #0x80000000
    msr hcr_el2, x2
    msr hstr_el2, xzr
    // MDCR_EL2.HPMN = PMCR_EL0.N gives EL1 every event counter; TPM, TPMCR
    // and HPME stay zero.
    mrs x2, pmcr_el0
    ubfx x2, x2, #11, #5
    msr mdcr_el2, x2
    msr vttbr_el2, xzr
    mov x2, #0x33ff
    msr cptr_el2, x2
    mov x2, #3
    msr cnthctl_el2, x2
    msr cntvoff_el2, xzr
    // EL2 stays unused: EL1 reads of MIDR and MPIDR return VPIDR_EL2 and
    // VMPIDR_EL2, and the EL2 physical timer (PPI 26) is disabled; all three
    // are UNKNOWN after reset (TF-A init_nonsecure_el2_unused).
    mrs x2, midr_el1
    msr vpidr_el2, x2
    mrs x2, mpidr_el1
    msr vmpidr_el2, x2
    msr cnthp_ctl_el2, xzr
    mov x2, #0x0830
    movk x2, #0x30c5, lsl #16
    msr sctlr_el2, x2
    mov x2, #0x0800
    movk x2, #0x30d0, lsl #16
    // FreeRTOS recursive locks execute WFE at EL0 under contention, and
    // idle tasks execute WFI at EL0. SCTLR_EL1.nTWE and nTWI permit those
    // waits without an EL1 trap (EC=0x01).
    orr x25, x2, #(1 << 18)
    orr x25, x25, #(1 << 16)
    // Task frames can migrate, so require FEAT_SSBS on every core.
    mrs x2, id_aa64pfr1_el1
    tst x2, #(0xf << 4)
    b.eq a733_cached_el3_fault
    orr x25, x25, #(1 << 44) // DSSBS supplies SSBS on exceptions to EL1.
    msr tpidr_el1, x20
    // TPIDRRO_EL0 is UNKNOWN at reset. A zero task field makes the FreeRTOS
    // port read the core index through SVC until it first resumes a task.
    msr tpidrro_el0, xzr
    adrp x2, a733_cpu_el1_stacks
    add x2, x2, :lo12:a733_cpu_el1_stacks
    add x3, x20, #1
    add x2, x2, x3, lsl #15
    msr sp_el1, x2
    adrp x2, a733_cached_cold_vectors
    add x2, x2, :lo12:a733_cached_cold_vectors
    msr vbar_el1, x2
    mov x2, #(3 << 20)
    msr cpacr_el1, x2
    mov x2, #3
    msr cntkctl_el1, x2
    adr x2, .Lel1
    msr elr_el3, x2
    mov x2, #0x3c5
    orr x2, x2, #(1 << 12) // The first EL1 entry also runs with SSBS set.
    msr spsr_el3, x2
    dsb sy
    isb
    msr sctlr_el1, x25
    isb
    // Restore TCR last, with M/C/I off until the stackless EL1 helper.
    mov x2, #(A733_CPU_COHERENCE_TCR & 0xffff)
    movk x2, #((A733_CPU_COHERENCE_TCR >> 16) & 0xffff), lsl #16
    movk x2, #((A733_CPU_COHERENCE_TCR >> 32) & 0xffff), lsl #32
    msr tcr_el1, x2
    isb
    eret
.Lel1:
    // No ordinary RAM access until enable and readback succeed. Keep the stack untouched.
    // The boot record (apps/os/admission.c): flush its Nonsecure alias with
    // translation off, so that the first cached read misses to DRAM. The
    // flush is stackless and keeps x20 to x25.
    adrp x0, os_boot_record
    add x0, x0, :lo12:os_boot_record
    mov x1, #64
    mov x2, x22
    bl a733_cpu_coherence_flush
    cmp w0, #1
    b.eq .Lboot_flush_done
.Lboot_flush_refused:
#ifdef SUNSTONE_A733_FAULT_PAGE
    b a733_cached_el1_fault
#else
    b a733_cached_cold_fault
#endif
.Lboot_flush_done:
    // The stack backing has no identity mapping once translation is on.
    // Clean this continuation's Nonsecure physical slice before using it.
    adrp x0, a733_cpu_el1_stacks
    add x0, x0, :lo12:a733_cpu_el1_stacks
    ldr x1, =A733_CONTINUE_STACK_BYTES
    madd x0, x20, x1, x0
    mov x2, x22
    bl a733_cpu_coherence_flush
    cmp w0, #1
    b.ne .Lboot_flush_refused
    adrp x0, a733_cached_el1_l1
    add x0, x0, :lo12:a733_cached_el1_l1
    mov x1, x22
    bl a733_cpu_coherence_enable_el1
    cmp w0, #1
#ifdef SUNSTONE_A733_FAULT_PAGE
    b.ne a733_cached_el1_fault
#else
    b.ne a733_cached_cold_fault
#endif
#include "os_memory_tables.h"
    // Enable installed the alias tables. Neither the cold vectors nor any
    // work above has accessed SP. Switch to the guarded alias before C.
    ldr x2, =OS_EL1_STACK_BASE
    ldr x3, =OS_EL1_STACK_STRIDE
    add x4, x20, #1
    madd x2, x3, x4, x2
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
    // Fill only the mapped stack, before the first access through SP.
    ldr x5, =A733_CONTINUE_STACK_BYTES
    sub x3, x2, x5
    ldr x5, =OS_EL1_STACK_WATERMARK
1:  str x5, [x3], #8
    cmp x3, x2
    b.lo 1b
#endif
    mov sp, x2
    adrp x2, a733_cached_el1_vectors
    add x2, x2, :lo12:a733_cached_el1_vectors
    msr vbar_el1, x2
    isb
    msr icc_ctlr_el1, xzr
    msr icc_bpr1_el1, xzr
    mov x2, #255
    msr icc_pmr_el1, x2
    msr icc_ap1r0_el1, xzr
    isb
    mov x2, #1
    msr icc_igrpen1_el1, x2
    isb
    mov x0, x20
    mov x1, x21
    mov x2, x22
    mov x3, x23
    mov x4, x24
    bl a733_cached_el1
    b a733_cached_el1_fault
.size a733_cached_enter_el1,.-a733_cached_enter_el1

/* Workaround ordering adapted from Trusted Firmware-A.
 * Copyright (c) 2017-2026, Arm Limited and Contributors. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause
 */
.macro block_walks
    mrs x16, tcr_el1
    orr x16, x16, #(1 << 7)
    orr x16, x16, #(1 << 23)
    msr tcr_el1, x16
    isb
    mrs x16, sctlr_el1
    orr x16, x16, #1
    msr sctlr_el1, x16
    isb
.endm
// Secure instruction fetches from NS-mapped immutable code require SIF=0.
.global a733_cached_allow_ns_code
.type a733_cached_allow_ns_code,%function
a733_cached_allow_ns_code:
    mrs x1, CurrentEL
    cmp x1, #12
    b.ne 1f
    mrs x1, scr_el3
    bic x1, x1, #(1 << 9)
    msr scr_el3, x1
    isb
    mrs x2, scr_el3
    cmp x2, x1
    b.ne 1f
    mov w0, #1
    ret
1:  mov w0, #0
    ret
.size a733_cached_allow_ns_code,.-a733_cached_allow_ns_code
.global a733_cached_block_walks
a733_cached_block_walks:
    block_walks
    ret
.global a733_cached_smc
.type a733_cached_smc,%function
a733_cached_smc:
    msr daifset, #15
#ifdef SUNSTONE_A733_FAULT_PAGE
    // A deliberate exit: no marker, whatever the status in x0.
    mov x2, #0
#endif
    smc #0
    b .Lpark
.size a733_cached_smc,.-a733_cached_smc
// In fault-page builds every EL1 vector entry sets x2 = 0x100 | slot first.
.global a733_cached_cold_fault
a733_cached_cold_fault:
    // Both pre-enable and uncertain post-enable failures use no EL1 memory.
    // This path enters the EL3 handler before any indirect branch.
    msr daifset, #15
    mov x0, #4
    mrs x1, esr_el1
    smc #0
    b .Lpark
.global a733_cached_el1_fault
a733_cached_el1_fault:
#ifdef SUNSTONE_A733_FAULT_PAGE
    // Not a vector entry: recorded as an exit with status 4.
    mov x2, #0
#endif
    b a733_cached_cold_fault
.global a733_cached_el3_fault
a733_cached_el3_fault:
    msr daifset, #15
    // Every entry to EL3 ends the image, normally or on a fault. When the
    // boot enabled a DSU L3 partition (declared ss_rt_cores or the cause
    // measurement option), drop CLUSTERPARTCR_EL1 (S3_0_C15_C4_3) and this
    // core's CLUSTERTHREADSID_EL1 (S3_0_C15_C4_0) first (Arm DSU TRM
    // 100453_0300_00_en, sections B1.12 and B1.18). Non-declared images leave
    // a733_l3_partition_active zero and execute no DSU MSR here.
    adrp x3, a733_l3_partition_active
    ldr w3, [x3, :lo12:a733_l3_partition_active]
    cbz w3, .Ll3_clear_done
    msr S3_0_C15_C4_3, xzr
    msr S3_0_C15_C4_0, xzr
    isb
.Ll3_clear_done:
    mov x20, x0
    mov x21, x1
#ifdef SUNSTONE_A733_FAULT_PAGE
    mov x22, x2
#endif
    block_walks
    mrs x0, mpidr_el1
    mov x1, #0xc1000000
    orr x1, x1, #0x700
    bic x1, x0, x1
#ifdef SUNSTONE_A733_FAULT_PAGE
    // Stop watchdog renewal before any check: every entry of every core
    // marks its byte (byte 0 for an MPIDR that names no core).
    ubfx x19, x0, #8, #3
    cmp x1, #0
    csel x2, x19, xzr, eq
    adrp x3, a733_fault_pending
    add x3, x3, :lo12:a733_fault_pending
    mov w0, #1
    strb w0, [x3, x2]
    dsb sy
    cbnz x1, .Lpark
#else
    cbnz x1, .Lpark
    ubfx x19, x0, #8, #3
#endif
    adrp x1, a733_cached_records
    add x1, x1, :lo12:a733_cached_records
    add x1, x1, x19, lsl #7
    ldr x2, [x1, #16]
    cbz x2, .Lpark
    cmp x2, #3
    b.hi .Lpark
    str xzr, [x1, #16]
    dsb sy
    ldr x2, [x1, #8]
    cmp x2, x19
    b.ne .Lpark
    mrs x2, esr_el3
    str x2, [x1, #40]
    lsr x3, x2, #26
    cmp x18, #8
    b.ne .Lexception_report
    cmp x3, #0x17
#ifdef SUNSTONE_A733_FAULT_PAGE
    b.ne .Lexception_report
    // An SMC from EL1: fill this core's retained slot.
    ldr x4, [x1]
    mov x23, x1
    mov x0, x19
    mov x1, x20
    mov x2, x21
    mov x3, x22
    bl a733_fault_capture
    mov x1, x23
    b .Lsmc_report
#else
    b.eq .Lsmc_report
#endif
.Lexception_report:
    mov x20, #4
    mov x21, x2
.Lsmc_report:
    mrs x2, far_el3
    str x2, [x1, #48]
    mrs x2, elr_el3
    str x2, [x1, #56]
    str x21, [x1, #24]
    mov x2, #6
    cbnz x20, 1f
    mov x2, #4
1:  dsb sy
    str x2, [x1, #16]
    dsb sy
    // The EL3 lifetime word (apps/os/admission.c), loaded once and kept in x9. Under the returning lifetime a
    // status-0 SMC is the success return. Returning and resident faults use the retained words below.
    adrp x9, a733_smp_lifetime
    ldr w9, [x9, :lo12:a733_smp_lifetime]
    cmp w9, #OS_LIFETIME_RETURN_WORD
    ccmp x20, #0, #0, eq
    b.eq a733_qualification_success_dispatch
    // All fatal paths converge here without using an EL1 stack or RAM.
    // Ordinary NS WB memory is safe only after every EL3 context adopted it.
    mrs x3, sctlr_el3
    mov x4, #0x1005
    and x5, x3, x4
    cmp x5, x4
    b.ne .Lpark
    tbnz x3, #25, .Lpark
    mrs x4, tcr_el3
    mov x5, #0x3019
    movk x5, #0x8082, lsl #16
    cmp x4, x5
    b.ne .Lpark
    mrs x4, mair_el3
    mov x5, #0xff00
    movk x5, #0x44, lsl #16
    cmp x4, x5
    b.ne .Lpark
    mrs x4, scr_el3
    tbnz x4, #9, .Lpark
    adrp x4, a733_cached_el3_l1
    add x4, x4, :lo12:a733_cached_el3_l1
    mrs x5, ttbr0_el3
    cmp x4, x5
    b.ne .Lpark
    adrp x5, a733_cached_records
    add x5, x5, :lo12:a733_cached_records
    add x6, x5, x19, lsl #7
    ldr x6, [x6, #64]
    cmp x3, x6
    b.ne .Lpark
    mov x6, #8
.Lstorage_adopted:
    ldr x7, [x5, #64]
    mov x8, #0x1005
    and x7, x7, x8
    cmp x7, x8
    b.ne .Lpark
    ldr x7, [x5, #72]
    cmp x7, x4
    b.ne .Lpark
    add x5, x5, #128
    subs x6, x6, #1
    b.ne .Lstorage_adopted
    // Breadcrumb fault words (include/sunstone_crumb.h): the first fault or
    // exit after entry, in RTC words that survive a watchdog reset. Only after
    // the checks above proved this core's EL3 identity map; the success SMC
    // left earlier. x20 is 4 for an exception, as in the report. Uses x2-x7.
    // Returning and resident faults survive reset. The resident supervisor's
    // deliberate status-5 SMC and the resident stop's status-6 reset ending
    // (apps/os/cpu-return.c os_stop_supervise) are stop records, not
    // exception records.
    cmp w9, #OS_LIFETIME_RETURN_WORD
    b.eq .Lcrumb_fault_lifetime
    cmp w9, #OS_LIFETIME_RESIDENT_WORD
    b.ne .Lcrumb_fault_done
    mrs x3, esr_el3
    lsr x4, x3, #26
    cmp x4, #0x17
    b.ne .Lcrumb_fault_lifetime
    cmp x20, #5
    ccmp x20, #6, #4, ne
    b.eq .Lcrumb_fault_done
.Lcrumb_fault_lifetime:
    mrs x3, esr_el3
    lsr x4, x3, #26
    cmp x4, #0x17
    ccmp x20, #0, #0, eq
    b.eq .Lcrumb_fault_done
    mov x2, #0x07090000
    ldr w5, [x2, #0x110]
    cbnz w5, .Lcrumb_fault_done
    mrs x5, mpidr_el1
    ubfx x5, x5, #8, #3
    mov w6, #0xfa000000
    orr w6, w6, w5, lsl #20
    orr w6, w6, w18, lsl #8
    and w7, w20, #0xff
    orr w6, w6, w7
    cmp x4, #0x17
    b.ne .Lcrumb_fault_el3
    orr w6, w6, #0x10000
    str w21, [x2, #0x114]
    mrs x7, elr_el1
    str w7, [x2, #0x118]
    mrs x7, far_el1
    str w7, [x2, #0x11c]
    b .Lcrumb_fault_info
.Lcrumb_fault_el3:
    orr w6, w6, #0x30000
    str w3, [x2, #0x114]
    mrs x7, elr_el3
    str w7, [x2, #0x118]
    mrs x7, far_el3
    str w7, [x2, #0x11c]
.Lcrumb_fault_info:
    dsb sy
    str w6, [x2, #0x110]
    dsb sy
.Lcrumb_fault_done:
    // Use this core's reserved Secure Device stack regardless of the fault's SP.
    adrp x3, a733_cpu_entry_stacks
    add x3, x3, :lo12:a733_cpu_entry_stacks
    add x4, x19, #1
    add x3, x3, x4, lsl #12
    msr spsel, #1
    mov sp, x3
    mov x0, x20
    bl a733_storage_maintenance_stop
    cbnz x19, .Lpark
    mov x0, x20
    mov x1, x21
    bl a733_smp_stop
.type a733_cached_park,%function
a733_cached_park:
.Lpark:
    wfe
    b .Lpark
.size a733_cached_park,.-a733_cached_park
.Ldead:
    b .Ldead

.balign 2048
.global a733_cached_el3_vectors
a733_cached_el3_vectors:
.set slot, 0
.rept 16
    mov x18, #slot
    b a733_cached_el3_fault
    .space 120
.set slot, slot+1
.endr
.balign 2048
.global a733_cached_cold_vectors
a733_cached_cold_vectors:
.set slot, 0
.rept 16
#ifdef SUNSTONE_A733_FAULT_PAGE
    mov x2, #(0x100 + slot)
    b a733_cached_cold_fault
    .space 120
#else
    b a733_cached_cold_fault
    .space 124
#endif
.set slot, slot+1
.endr
.macro el1_vector handler
.Lvector\@:
#ifdef SUNSTONE_A733_FAULT_PAGE
    .ifc \handler, a733_cached_cold_fault
    mov x2, #(0x100 + vector_slot)
    .endif
#endif
    b \handler
    .org .Lvector\@ + 128
    .set vector_slot, vector_slot+1
.endm
.balign 2048
.global a733_cached_el1_vectors
.type a733_cached_el1_vectors,%object
a733_cached_el1_vectors:
.set vector_slot, 0
// The private storage tasks run at EL1t on their trusted SP_EL0.
    el1_vector .Lsync
    el1_vector FreeRTOS_IRQ_Handler
    el1_vector a733_cached_cold_fault
    el1_vector a733_cached_cold_fault
    el1_vector .Lsync
    el1_vector FreeRTOS_IRQ_Handler
    el1_vector a733_cached_cold_fault
    el1_vector a733_cached_cold_fault
    el1_vector .Lsync
    el1_vector FreeRTOS_IRQ_Handler
.rept 6
    el1_vector a733_cached_cold_fault
.endr
.size a733_cached_el1_vectors,.-a733_cached_el1_vectors
.Lsync:
    // Classify without touching a possibly invalid SP. Exception entry masks
    // DAIF. TPIDR_EL1 holds only the core index, recoverable from MPIDR, so it
    // can preserve x16 until an SVC takes the normal stack-using path.
    msr tpidr_el1, x16
    mrs x16, esr_el1
    lsr x16, x16, #26
    cmp x16, #0x15
    b.ne .Lsync_fault
    mrs x16, tpidr_el1
    stp x16, x17, [sp, #-16]!
    mrs x16, mpidr_el1
    ubfx x16, x16, #8, #3
    msr tpidr_el1, x16
    ldp x16, x17, [sp], #16
    stp x0, x1, [sp, #-16]!
    mrs x0, esr_el1
    and x0, x0, #0xffff
    mov x1, #0x735
    cmp x0, x1
    b.eq .Lqualification
    mov x1, #0x5c0d
    cmp x0, x1
    b.eq .Lcrumb
    mov x1, #0x5c0e
    cmp x0, x1
    b.eq .Lfail_record
    mov x1, #0x5c0f
    cmp x0, x1
    b.eq .Lresult_record
    cmp x0, #119
    b.eq .Lexit
    ldp x0, x1, [sp], #16
    b FreeRTOS_SWI_Handler
.Lcrumb:
    // sunstone_crumb(stage, value) (include/sunstone_crumb.h): LAST and TIME
    // in RTC words, interrupts masked by the exception, all registers kept.
    // Stored only under the returning lifetime (the sealed copy).
    stp x2, x3, [sp, #-16]!
    adrp x2, os_crumb_lifetime
    ldr w2, [x2, :lo12:os_crumb_lifetime]
    cmp w2, #OS_LIFETIME_RETURN_WORD
    b.ne 1f
    ldp x0, x1, [sp, #16]
    bfi w1, w0, #16, #16
    mov x2, #0x07090000
    str w1, [x2, #0x104]
    mrs x3, cntpct_el0
    ubfx x3, x3, #10, #29
    mrs x0, mpidr_el1
    ubfx x0, x0, #8, #3
    orr w3, w3, w0, lsl #29
    str w3, [x2, #0x10c]
    dsb sy
1:  ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16
    eret
.Lfail_record:
    // sunstone_crumb_fail(site, value, caller) (include/sunstone_crumb.h):
    // the first board failure in the FAULT/ESR/ELR/FAR words, unless a fault
    // or exit already holds them. x2 is the caller, x1 the value. Stored
    // under the returning and resident lifetimes (the sealed copy).
    stp x2, x3, [sp, #-16]!
    stp x4, x5, [sp, #-16]!
    adrp x3, os_crumb_lifetime
    ldr w3, [x3, :lo12:os_crumb_lifetime]
    cmp w3, #OS_LIFETIME_RETURN_WORD
    b.eq .Lfail_lifetime
    cmp w3, #OS_LIFETIME_RESIDENT_WORD
    b.ne 1f
.Lfail_lifetime:
    ldp x0, x1, [sp, #32]
    mov x3, #0x07090000
    ldr w4, [x3, #0x110]
    cbnz w4, .Lfail_second
    str w0, [x3, #0x114]
    str w2, [x3, #0x118]
    str w1, [x3, #0x11c]
    mrs x4, mpidr_el1
    ubfx x4, x4, #8, #3
    mrs x5, spsr_el1
    and w5, w5, #0xf
    mov w0, #0xfa0b0000       // magic, level 0xb
    orr w0, w0, w4, lsl #20
    orr w0, w0, w5, lsl #8
    dsb sy
    str w0, [x3, #0x110]
    dsb sy
1:  ldp x4, x5, [sp], #16
    ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16
    eret
.Lfail_second:
    // A device failure after an application failure (the failure return of an application whose NPU, GPU or other device then fails):
    // this later record, the device's, replaces the words and FAULT's level becomes 0xc (SUNSTONE_CRUMB_FAIL_LEVEL_SECOND). FAULT's
    // bits 15:0 then keep the application's site (group 4 << 12 | detail), so the reset preserves both failures. Anything else keeps
    // the first record. x3 = RTC base, w4 = FAULT, x0 = site, x1 = value, x2 = caller.
    ubfx w5, w4, #16, #4
    cmp w5, #0xb
    b.ne 1b
    ldr w5, [x3, #0x114]
    ubfx w5, w5, #12, #4
    cmp w5, #4                // the first record is an application failure (SUNSTONE_CRUMB_FAIL_APPLICATION)
    b.ne 1b
    ubfx w5, w0, #12, #4
    cmp w5, #4
    b.eq 1b                   // and this one is not
    ldr w5, [x3, #0x114]      // the application's site
    and w4, w4, #0xfff00000   // magic and the application's core
    orr w4, w4, #0xc0000
    bfxil w4, w5, #0, #16
    str w0, [x3, #0x114]
    str w2, [x3, #0x118]
    str w1, [x3, #0x11c]
    dsb sy
    str w4, [x3, #0x110]
    dsb sy
    b 1b
.Lresult_record:
    // sunstone_crumb_result(word, bytes) (include/sunstone_crumb.h): a finished application's result beside the stop
    // reason, only while FAULT is clear (a fault keeps its record): ESR the payload bytes, FAR its first word, then ELR
    // the marker. Stored under the returning and resident lifetimes (the sealed copy).
    stp x2, x3, [sp, #-16]!
    adrp x3, os_crumb_lifetime
    ldr w3, [x3, :lo12:os_crumb_lifetime]
    cmp w3, #OS_LIFETIME_RETURN_WORD
    b.eq 3f
    cmp w3, #OS_LIFETIME_RESIDENT_WORD
    b.ne 4f
3:  ldp x0, x1, [sp, #16]
    mov x3, #0x07090000
    ldr w2, [x3, #0x110]
    cbnz w2, 4f
    str w1, [x3, #0x114]
    str w0, [x3, #0x11c]
    movz w2, #0x4c54
    movk w2, #0x5253, lsl #16 // SUNSTONE_CRUMB_RESULT_MAGIC
    dsb sy
    str w2, [x3, #0x118]
    dsb sy
4:  ldp x2, x3, [sp], #16
    ldp x0, x1, [sp], #16
    eret
.Lqualification:
    // The returning lifetime's terminal. In any other lifetime the call is
    // not one of these and goes on to the kernel's handler.
    adrp x0, os_crumb_lifetime
    ldr w0, [x0, :lo12:os_crumb_lifetime]
    cmp w0, #OS_LIFETIME_RETURN_WORD
    ldp x0, x1, [sp], #16
    b.ne FreeRTOS_SWI_Handler
    b a733_qualification_terminal_privileged
.Lexit:
    ldp x0, x1, [sp], #16
    b a733_smp_exit_privileged
.Lsync_fault:
    // Under the returning lifetime (the sealed copy, loaded in x16, which
    // holds only the exception class here): TPIDR_EL1 holds the core index
    // again (x16 was saved there). The failure return admits an exception
    // from an EL0 task that was open to the scheduler and returns the task
    // to EL0 on a reserved stack (apps/os/cpu-return-el0.S); it returns here
    // for any other exception. Any other lifetime goes on to the fault record.
    adrp x16, os_crumb_lifetime
    ldr w16, [x16, :lo12:os_crumb_lifetime]
    cmp w16, #OS_LIFETIME_RETURN_WORD
    b.ne .Lsync_fault_record
    mrs x3, mpidr_el1
    ubfx x3, x3, #8, #3
    msr tpidr_el1, x3
    bl os_cpu_return_el0_try
.Lsync_fault_record:
#ifdef SUNSTONE_A733_FAULT_PAGE
    // The vector slot from SPSR_EL1.M: 8 from EL0t, 0 from EL1t (images
    // whose private tasks run on SP_EL0), 4 from EL1h.
    mrs x16, spsr_el1
    and x16, x16, #0xf
    mov x2, #0x108
    cbz x16, 1f
    mov x2, #0x100
    tbz x16, #0, 1f
    mov x2, #0x104
1:
#endif
    b a733_cached_cold_fault
.section .note.GNU-stack,"",%progbits
