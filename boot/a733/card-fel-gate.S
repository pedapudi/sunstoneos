/* Stackless, position-independent first-stage gate, also entered by FEL exe.
 * Vendor sequence and limits: docs/designs/card-fel-recovery.md. */
#include "a733_card_fel_gate.h"
#include "a733_card_ddr_decision.h"
.syntax unified
.arch armv8-a
.arm
.section .text,"ax"
.global a733_card_fel_gate
.global a733_card_fel_gate_end
.type a733_card_fel_gate,%function
.macro progress value
    movw r2,#\value
    movt r2,#A733_CARD_FEL_STAGE
    str r2,[r0]
    dsb sy
.endm
a733_card_fel_gate:
    cpsid ifa
    ldr r0,=0x07090108
    ldr r1,[r0]
    ldr r2,=0x5aa5a55a
    ldr r4,=A733_CARD_FEL_RTC_MARKER
    mov r8,#0                 /* The record's flags, gathered below. */
    cmp r1,r2
    beq requested
    /* The runner's boot-once value takes the cold path once, with the marker set. */
    ldr r2,=A733_CARD_FEL_BOOT_ONCE
    cmp r1,r2
    moveq r8,#A733_CARD_FEL_RECORD_ONCE
    beq cold
    /* Only a clean OS trial stop (LAST, status 6, target 7) in the same
     * RTC power epoch can request a pending image. FAULT must be clear.
     * Stage 2 binds the remaining RTC words to the card and generation. */
    ldr r2,=A733_CARD_FEL_TRIAL_A
    bic r3,r1,#(A733_CARD_FEL_TRIAL_A ^ A733_CARD_FEL_TRIAL_B)
    cmp r3,r2
    bne 1f
    ldr r3,[r4]
    uxth r3,r3
    movw r2,#A733_CARD_FEL_MARKER_SET
    cmp r3,r2
    ldreq r3,[r0,#8]
    cmpeq r3,#0
    ldreq r3,[r0,#-4]
    ldr r2,=0x01116007
    cmpeq r3,r2
    bne warm
    tst r1,#(A733_CARD_FEL_TRIAL_A ^ A733_CARD_FEL_TRIAL_B)
    moveq r8,#A733_CARD_FEL_RECORD_TRIAL_A
    movne r8,#A733_CARD_FEL_RECORD_TRIAL_B
    b cold
1:
    /* A serving OS's running value: its hang reset boots the card again, as a
     * power-up does, with no ONCE flag; the cold record spends the value.
     * The boot-loop rate decides first (running). */
    ldr r2,=A733_CARD_FEL_RUNNING
    cmp r1,r2
    beq running
    /* One-shot DRAM retrain after a post-edit card restore failure on an
     * autonomous cold boot: take the cold path once (with no ONCE flag) and
     * replace GP2 with the plain cold record so a later failure enters FEL;
     * card_preflight consumes the RTC FAULT retrain flag and trains fully. */
    ldr r2,=A733_CARD_FEL_RETRAIN
    cmp r1,r2
    beq cold
    /* An earlier gate record keeps its cold-path flag for this power epoch. */
    lsr r2,r1,#16
    movw r3,#A733_CARD_FEL_STAGE
    cmp r2,r3
    andeq r8,r1,#A733_CARD_FEL_RECORD_COLD
    ldr r2,[r4]
    uxth r2,r2
    cmp r2,#0
    beq cold
warm:
    /* The marker is set or unknown: every other warm or unknown reset selects
     * FEL: a hang before the OS served (GP2 zero, or the gate's own record
     * after a hang in boot0 or stage 2), a stop that hung, or a stray value. */
    orr r8,r8,#A733_CARD_FEL_RECORD_WARM
    b selected
requested:
    /* The vendor FEL request, written before a reset by the OS's stops that end
     * in FEL (apps/os/boot.c) and by the runner. Its record carries the
     * request flag, which the warm path never sets. */
    mov r8,#(A733_CARD_FEL_RECORD_WARM|A733_CARD_FEL_RECORD_REQUESTED)
selected:
    /* Progress and the record go to GP2, so LAST keeps the image's breadcrumb
     * or stop record. The first progress store consumes a request. */
    movt r8,#A733_CARD_FEL_STAGE
    progress A733_CARD_FEL_ENTRY
    mov r7,#1                 /* Local translation/cache entry. */
    mrc p15,0,r1,c1,c0,0
    tst r1,#5
    bne refuse
    /* Both card ROM and FEL can enter with I-cache enabled. */
    bic r1,r1,#0x1000
    mcr p15,0,r1,c1,c0,0
    isb
    mov r1,#0
    mcr p15,0,r1,c7,c5,0
    dsb sy
    isb
    mov r7,#2                 /* ROM redirect state. */
    ldr r3,=0x070501c0
    ldr r1,[r3]
    ldr r2,[r3,#4]
    orrs r1,r1,r2
    bne refuse
    ldr r1,[r3,#0x14]
    cmp r1,#0
    bne refuse
    mov r7,#3                 /* Watchdog mode, configuration and output. */
    /* The WDT0 policy word follows the code: zero disarms (card first stage);
     * a nonzero mode re-arms WDT0 and restarts its interval (FEL proof). */
    ldr r3,a733_card_fel_gate_end
    uxth r3,r3
    ldr r5,=0x02050014
    ldr r1,[r5]
    uxth r1,r1
    and r2,r1,#0xff
    orr r8,r8,r2
    /* A disarm is safe in every WDT0 state; after a watchdog reset the
     * configuration and output words are unmeasured. */
    cmp r3,#0
    beq mode_checked
    cmp r1,#0
    cmpne r1,#1
    cmpne r1,#0x41
    cmpne r1,#0xb1
    bne watchdog_refused
    ldr r2,[r5,#-4]
    uxth r2,r2
    cmp r2,#1
    bne watchdog_refused
    ldr r2,[r5,#4]
    uxth r2,r2
    cmp r2,#2
    bne watchdog_refused
mode_checked:
    progress A733_CARD_FEL_MODE_CHECKED
    mov r7,#6                 /* Apply the policy. */
    ldr r2,=0x16aa0000
    /* A re-arm first disarms: every WDT0 arming that the board has shown to
     * expire started from mode 0 (docs/designs/card-boot-chain.md). */
    cmp r3,#0
    strne r2,[r5]
    dsb sy
    orr r2,r2,r3
    str r2,[r5]
    dsb sy
    ldr r2,[r5]
    uxth r2,r2
    cmp r2,r3
    bne watchdog_refused
    /* Restart only a mode that read back enabled. */
    ldr r2,=0x14af            /* WDT_CTRL restart key (A733 manual 8.3.6.4). */
    cmp r3,#0
    strne r2,[r5,#-8]
    dsb sy
    progress A733_CARD_FEL_WATCHDOG_SET
clear:
    /* Store the record, with readback. */
    str r8,[r0]
    dsb sy
    isb
    ldr r2,[r0]
    cmp r2,r8
    beq enter_rom
    progress 0x84             /* The record did not read back. */
enter_rom:
    mov r0,#0
    mcr p15,0,r0,c7,c5,6
    dsb sy
    isb
    mov r0,#0x20
    bx r0
watchdog_refused:
    /* WDT0 is left as found; FEL keeps the board reachable over USB. */
    movw r2,#0x80
    orr r2,r2,r7
    movt r2,#A733_CARD_FEL_STAGE
    str r2,[r0]
    dsb sy
    orr r8,r8,r7,lsl #8
    b clear
refuse:
    /* Translation or caches on, or a ROM redirect armed: ROM 0x20 is unsafe. */
    movw r2,#0x80
    orr r2,r2,r7
    movt r2,#A733_CARD_FEL_STAGE
    str r2,[r0]
    dsb sy
parked:
    wfi
    b parked
running:
    /* Boot-loop rate (include/a733_card_fel_gate.h, A733_CARD_LOOP_*): the
     * times of the last two hang resets are in TAG. A third within the window
     * takes the warm path, FEL with WDT0 as the policy word sets it, and marks
     * TAG held; otherwise this reset's time replaces the older one. Now: the
     * RTC calendar (A733 manual 9.1.7: DAY 0x10 bits 15:0, HMS 0x14 hour
     * 20:16, minute 13:8, second 5:0) in seconds, to 4 s units modulo 4096,
     * made nonzero. A read that straddles midnight is a day late: that reset
     * then counts as outside the window. */
    ldr r3,=0x07090000
    ldr r5,[r3,#0x10]
    ldr r6,[r3,#0x14]
    uxth r5,r5
    ldr r2,=86400
    mul r9,r5,r2
    ubfx r2,r6,#16,#5
    movw r10,#3600
    mla r9,r2,r10,r9
    ubfx r2,r6,#8,#6
    mov r10,#60
    mla r9,r2,r10,r9
    and r2,r6,#63
    add r9,r9,r2
    ubfx r9,r9,#A733_CARD_LOOP_UNIT_SHIFT,#12
    orr r9,r9,#1
    ldr r10,[r3,#0x100]
    lsr r2,r10,#25
    cmp r2,#(A733_CARD_LOOP_MAGIC>>1)       /* the magic, held or not */
    movne r10,#0
    ubfx r11,r10,#12,#12                    /* the older time, 0 for none */
    ubfx r12,r10,#0,#12                     /* the newer time */
    cmp r11,#0
    beq loop_record
    sub r2,r9,r11
    ubfx r2,r2,#0,#12
    cmp r2,#A733_CARD_LOOP_WINDOW
    bhs loop_record
    orr r10,r10,#A733_CARD_LOOP_HELD
    str r10,[r3,#0x100]
    dsb sy
    b warm
loop_record:
    lsl r2,r12,#12
    orr r2,r2,r9
    orr r2,r2,#(A733_CARD_LOOP_MAGIC<<24)
    str r2,[r3,#0x100]
    dsb sy
cold:
    /* The RTC supply was lost, the runner asked for one card boot, or a
     * serving OS hung: mark this power epoch, then continue to boot0. */
    ldr r2,=A733_CARD_FEL_MARKER_KEYED
    str r2,[r4]
    dsb sy
    ldr r2,[r4]
    uxth r2,r2
    movw r3,#A733_CARD_FEL_MARKER_SET
    cmp r2,r3
    orrne r8,r8,#(A733_CARD_FEL_RECORD_COLD|A733_CARD_FEL_RECORD_UNMARKED)
    bne warm
    ldr r5,=0x02050014
    ldr r1,[r5]
    and r1,r1,#0xff
    orr r8,r8,r1
    orr r8,r8,#A733_CARD_FEL_RECORD_COLD
    movt r8,#A733_CARD_FEL_STAGE
    /* The cold record replaces the boot-once value; boot0 runs only after it reads back. */
    str r8,[r0]
    dsb sy
    ldr r2,[r0]
    cmp r2,r8
    bne warm
    /* Disarm, then arm WDT0 in the runner's measured order: output, system
     * reset, mode, restart (docs/watchdog.md; A733 manual 8.3.6.4-8.3.6.7).
     * After a watchdog reset WDT0 still reads the mode armed before it; the
     * board has shown expiry only for an arming from mode 0
     * (docs/designs/card-boot-chain.md). */
    ldr r2,=0x16aa0000
    str r2,[r5]
    dsb sy
    ldr r2,=0x16aa0002
    str r2,[r5,#4]
    ldr r2,=0x16aa0001
    str r2,[r5,#-4]
    ldr r2,=0x16aa0000|A733_CARD_FEL_COLD_WATCHDOG
    str r2,[r5]
    ldr r2,=0x14af
    str r2,[r5,#-8]
    dsb sy
    /* Record gate timestamp in shared SRAM timeline (0x86080..0x8609f) on
     * card boots only, after WDT0 is armed so recovery paths are untouched. */
    mrrc p15,0,r2,r3,c14
    ldr r1,=A733_BOOT_TIMELINE_ADDR
    mov r0,#0
    str r0,[r1,#16]
    str r0,[r1,#20]
    str r0,[r1,#24]
    str r0,[r1,#28]
    str r2,[r1,#8]
    str r3,[r1,#12]
    ldr r0,=A733_BOOT_TIMELINE_MAGIC
    str r0,[r1]
    dsb sy
    /* boot0's reset stub sets its own mode, SCTLR and stack (0x47b00). */
    ldr r0,=0x47b00
    bx r0
    .ltorg
.balign 4
a733_card_fel_gate_end:            /* The policy word is appended here. */
.size a733_card_fel_gate,.-a733_card_fel_gate
