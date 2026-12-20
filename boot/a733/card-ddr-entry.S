/* Optional pinned boot0 hook. Each section fits after a zero slot-presence word. */
#include "a733_card_ddr_decision.h"
.syntax unified
.arch armv8-a
.thumb
.macro slot n
.section .slot\n,"ax",%progbits
.balign 4
.endm
slot 8
.global card_boot
.thumb_func
card_boot:
    push {r0,r1,r4-r11,lr}
    sub sp,sp,#4
    mov r4,sp
    ldr sp,=0x9f000
    ldr r5,=A733_CARD_DDR_MAILBOX_ADDR
    movs r0,#0
    movs r1,#32
1:  str r0,[r5],#4
    subs r1,#1
    bne 1b
    bl card_tl_enter
    bl card_preflight
    cmp r0,#0
    bne card_decline
    mrrc p15,0,r0,r1,c14
    ldr r2,=0x86040
    strd r0,r1,[r2]
    movs r0,#0
    bl card_load
    cbnz r0,2f
    movs r0,#1
    bl card_load
    cmp r0,#0
    beq card_helper_decline
2:  ldr r3,=0x92000
    blx r3
    cmp r0,#0
    beq card_fallback
    mov sp,r4
    ldr r0,[sp,#4]
    ldr r1,[sp,#8]
    bl vendor_init
    ldr sp,=0x9f000
    ldr r3,=0x92008
    blx r3
    b.w card_done
.ltorg

slot 9
.thumb_func
card_load:
    push {r4-r7,lr}
    sub sp,sp,#4
    ldr r7,=card_config
    add.w r0,r7,r0,lsl #2
    ldr r4,[r0,#12]
    adds r4,#64
    ldr r5,=0x92000
    ldr r6,[r7,#20]
    addw r6,r6,#511
    lsrs r6,r6,#9
1:  mov r0,r4
    movs r1,#1
    mov r2,r5
    bl card_read
    adds r4,#1
    add.w r5,r5,#512
    subs r6,#1
    bne 1b
    ldr r0,=0x92000
    ldr r1,[r7,#20]
    bl card_crc
    ldr r1,[r7,#24]
    subs r0,r0,r1
    clz r0,r0
    lsrs r0,r0,#5
    add sp,sp,#4
    pop {r4-r7,pc}
card_helper_decline:
    movs r0,#3
    orr r0,r0,#(A733_CARD_DDR_STEP_HELPER_CRC<<16)
card_decline:
    orr r0,r0,#(A733_CARD_DDR_OUTCOME_DECLINED<<24)
    ldr r1,=A733_CARD_DDR_MAILBOX_ADDR
    str r0,[r1,#4]
    ldr r0,=A733_CARD_DDR_MAGIC
    str r0,[r1]
    dsb sy
    b.w card_fallback
.ltorg

slot 10
.global card_timer
.thumb_func
card_timer:
    ldr r0,=read_active
    ldr r0,[r0]
    cbz r0,1f
    push {r1,lr}
    bl card_deadline
    pop {r1,lr}
1:  mrrc p15,0,r2,r3,c14
    b.w vendor_timer_tail
.global card_deadline
.thumb_func
card_deadline:
    mrrc p15,0,r2,r3,c14
    ldr r0,=0x86040
    ldr r1,[r0]
    ldr r0,[r0,#4]
    subs r2,r2,r1
    sbcs r3,r3,r0
    cbnz r3,card_timeout
    ldr r0,=card_config
    ldr r0,[r0,#28]
    cmp r2,r0
    bhs card_timeout
    bx lr
card_timeout:
    movs r0,#12
    b.w card_stop
.thumb_func
card_preflight:
    push {lr}
    bl card_policy_gate
    movs r2,#A733_CARD_DDR_STEP_POLICY
    cbnz r0,8f
    bl vendor_selector
    uxtb r0,r0
    movs r2,#A733_CARD_DDR_STEP_SELECTOR
    cbnz r0,8f
    bl card_sd0_check
    movs r2,#A733_CARD_DDR_STEP_SD0
    cbnz r0,8f
    mov r0,r1
    bl card_capacity
    cbz r0,9f
    movs r2,#A733_CARD_DDR_STEP_CAPACITY
8:  orr.w r0,r0,r2,lsl #16
9:  pop {pc}
.ltorg
.global read_active
read_active: .word 0

slot 11
.global card_read
.thumb_func
card_read:
    push {r0-r7,lr}
    sub sp,sp,#4
    bl card_deadline
    ldr r4,=read_active
    movs r0,#1
    str r0,[r4]
    ldr r5,=0x60670
    ldrb r6,[r5]
    movs r0,#0
    strb r0,[r5]
    ldr r0,[sp,#4]
    ldr r1,[sp,#8]
    ldr r2,[sp,#12]
    bl vendor_read
    cmp r0,#0
    bne card_read_error
    bl card_deadline
    movs r0,#0
    str r0,[r4]
    strb r6,[r5]
    add sp,sp,#4
    pop {r0-r7,pc}
.ltorg

.thumb_func
card_policy_gate:
    ldr r2,=0x07090110
    ldr r0,[r2]
    lsrs r1,r0,#24
    cmp r1,#0xfa
    beq 2f
    lsrs r1,r0,#8
    ldr r3,=0x000c0601
    cmp r1,r3
    bne 1f
    add.w r0,r0,#0x100
    str r0,[r2]
    dsb sy
    movs r0,#A733_CARD_DDR_POLICY_RETRAIN
    bx lr
2:  movs r0,#A733_CARD_DDR_POLICY_OS_FAULT
    bx lr
1:  ldr r2,=card_config
    ldr r0,[r2,#8]
    ldr r1,[r2,#32]
    orrs r0,r0,r1
    ite ne
    movne r0,#0
    moveq r0,#A733_CARD_DDR_POLICY_DISABLED
    bx lr
.ltorg

slot 12
.thumb_func
card_sd0_check:
    movs r0,#A733_CARD_DDR_SD0_INIT_FLAG
    ldr r1,=0x83c14
    ldr r1,[r1]
    cmp r1,#1
    bne 9f
    adds r0,#1
    ldr r1,=0x83648
    ldr r1,[r1]
    ldr r2,=0x838f8
    cmp r1,r2
    bne 9f
    adds r0,#1
    ldr r2,[r1,#0x20]
    ldr r3,=0x83858
    cmp r2,r3
    bne 9f
    adds r0,#1
    ldr r2,[r3]
    ldr r12,=0x04020000
    cmp r2,r12
    bne 9f
    adds r0,#1
    ldr r2,[r3,#0x14]
    add.w r12,r12,#512
    cmp r2,r12
    bne 9f
    adds r0,#1
    ldr r2,[r1,#0xa8]
    ldr r3,=0x5b32d
    cmp r2,r3
    bne 9f
    adds r0,#1
    ldr r2,[r1,#0x90]
    cmp r2,#512
    bne 9f
    adds r0,#1
    ldr r2,[r1,#0xe8]
    cbz r2,9f
    movs r0,#0
9:  bx lr
.ltorg

slot 13
.global card_timing
.thumb_func
card_timing:
    push {r0,r1,r4,lr}
    mov.w r4,#A733_CARD_DDR_MAILBOX_ADDR
    ldr r4,[r4,#0x38]
    cbz r4,1f
    mov.w r3,#0x92000
    adds r3,#4
    blx r3
    cmp r0,#0
    bne card_stop
1:  pop {r0,r1,r4,lr}
    b.w vendor_timing

.thumb_func
card_crc:
    mov.w r2,#-1
    ldr r12,=0xedb88320
1:  ldrb r3,[r0],#1
    eors r2,r3
    movs r3,#8
2:  lsrs r2,r2,#1
    it cs
    eorcs r2,r2,r12
    subs r3,#1
    bne 2b
    subs r1,#1
    bne 1b
    mvn r0,r2
    bx lr

.thumb_func
card_tl_enter:
    ldr r2,=A733_BOOT_TIMELINE_MAGIC
    ldr r1,[r5]
    cmp r1,r2
    beq 2f
    str r2,[r5]
    movs r1,#28
1:  str r0,[r5,r1]
    subs r1,#4
    bne 1b
2:  movs r1,#A733_BOOT_TL_DRAM_ENTER
.thumb_func
card_tl_stamp:
    mrrc p15,0,r2,r3,c14
    add r12,r5,r1,lsl #2
    strd r2,r3,[r12,#8]
    ldr r2,[r5,#4]
    orrs r2,r1
    str r2,[r5,#4]
    dsb sy
    bx lr
.ltorg

slot 14
.global card_stop
.thumb_func
card_stop:
    mov.w r1,#A733_CARD_DDR_MAILBOX_ADDR
    str r0,[r1,#0x1c]
    ldr r3,=0x07090108
    ldr r1,[r3,#8]
    cbz r1,0f
    lsrs r2,r1,#16
    movw r1,#0x0c06
    cmp r2,r1
    bne 2f
0:  uxtb r2,r0
    movt r2,#0x0c06
    movs r1,#0
    str r1,[r3,#12]
    str r1,[r3,#16]
    str r1,[r3,#20]
    ldr r1,[r3]
    lsrs r1,r1,#8
    ldr r0,=0x000c0280
    cmp r1,r0
    bne 1f
    orr r2,r2,#0x100
    str r2,[r3,#8]
    dsb sy
    ldr r1,=0x7e7a0c02
    str r1,[r3]
    b 2f
1:  str r2,[r3,#8]
2:  cpsid if
    dsb sy
3:  wfe
    b 3b
card_read_error:
    movs r0,#13
    b card_stop
card_fallback:
    mov sp,r4
    ldr r0,[sp,#4]
    ldr r1,[sp,#8]
    bl vendor_init
card_done:
    mov sp,r4
    mov.w r5,#A733_CARD_DDR_MAILBOX_ADDR
    adds r5,#0x80
    movs r1,#A733_BOOT_TL_DRAM_READY
    bl card_tl_stamp
    add sp,sp,#12
    pop {r4-r11,pc}
.ltorg

slot 15
.thumb_func
card_capacity:
    ldr r2,[r0,#0xec]
    mrc p15,0,r0,c1,c0,0
    movw r1,#0x1005
    tst r0,r1
    bne 2f
    /* BROM and boot0 never write CNTFRQ; admit 0 (reset) or 24 MHz, refuse any other rate. */
    mrc p15,0,r0,c14,c0,0
    cbz r0,1f
    ldr r1,=24000000
    cmp r0,r1
    bne 3f
1:  ldr r0,=card_config
    ldr r1,[r0,#12]
    ldr r0,[r0,#16]
    cmp r0,r1
    it lo
    movlo r0,r1
    adds r0,#128
    bcs 4f
    cmp r2,r0
    blo 5f
    movs r0,#0
    bx lr
2:  movs r0,#A733_CARD_DDR_CAP_SCTLR
    bx lr
3:  movs r0,#A733_CARD_DDR_CAP_CNTFRQ
    bx lr
4:  movs r0,#A733_CARD_DDR_CAP_OVERFLOW
    bx lr
5:  movs r0,#A733_CARD_DDR_CAP_TOO_SMALL
    bx lr
.ltorg
.org 80
.global card_config
card_config:
    .word 0x44524343,2,EXPERIMENTAL,UNIT_A,UNIT_B,HELPER_BYTES,HELPER_CRC,IO_BUDGET_TICKS,TEMP_BAND_MC
