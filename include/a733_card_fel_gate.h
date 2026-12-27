#ifndef SUNSTONE_A733_CARD_FEL_GATE_H
#define SUNSTONE_A733_CARD_FEL_GATE_H
#define A733_CARD_FEL_STAGE 0x0c02
#define A733_CARD_FEL_ENTRY 1
#define A733_CARD_FEL_MODE_CHECKED 2
#define A733_CARD_FEL_WATCHDOG_SET 3
/* WDT0 policy word appended after the gate code. The card first stage
 * disarms WDT0. The FEL proof re-arms it for 16 s (the largest interval,
 * A733 manual 8.3.6.6), so a ROM that does not re-enumerate still resets
 * to FEL; docs/designs/card-fel-recovery.md has the time budget. */
#define A733_CARD_FEL_PRODUCTION_WATCHDOG 0
#define A733_CARD_FEL_PROOF_WATCHDOG 0xb1
/* Cold-boot marker: RTC IC_CHARA_REG (A733 manual 9.1.7.20), in the VDD_RTC
 * domain and zero after the RTC supply was lost. A write takes effect only
 * with key 0x16aa in bits 31:16; bits 15:0 then read 0x16aa. Only the gate's
 * cold path and the runner's first FEL contact write it. */
#define A733_CARD_FEL_RTC_MARKER 0x070901f0
#define A733_CARD_FEL_MARKER_KEYED 0x16aa16aa
#define A733_CARD_FEL_MARKER_SET 0x16aa
/* Gate record in RTC general-purpose register 2 (0x07090108) after every
 * entry: A733_CARD_FEL_STAGE in bits 31:16, the flags below, the refused
 * watchdog step (3 or 6) in bits 10:8 and the WDT0 mode read at entry in bits
 * 7:0. The gate's progress goes to the same word, so LAST keeps the record the
 * image wrote before the reset (the OS's stop record, DECISIONS D3). It never
 * equals the vendor request 0x5aa5a55a. */
#define A733_CARD_FEL_RECORD_COLD 0x8000        /* A cold path ran in this power epoch. */
#define A733_CARD_FEL_RECORD_WARM 0x4000        /* The latest entry selected FEL. */
#define A733_CARD_FEL_RECORD_UNMARKED 0x2000    /* The cold path's marker did not read back. */
#define A733_CARD_FEL_RECORD_ONCE 0x1000        /* The cold path ran because GP2 held the boot-once value. */
#define A733_CARD_FEL_RECORD_REQUESTED 0x0800   /* The latest entry found the vendor FEL request (with WARM). */
/* Boot-once value in GP2: software cannot clear the marker (measured 2026-11-12), so the runner requests one
 * card boot by writing this value and resetting. The gate consumes it: it replaces GP2 with its cold record and
 * reads that back before boot0 runs, so every later reset finds no boot-once value and, with the marker set,
 * enters FEL. It never equals the vendor request or a gate record. */
#define A733_CARD_FEL_BOOT_ONCE 0xb0070c02
/* A clean reset can request one pending slot. On the cold path only, GP2
 * bits 10:8 distinguish its record from ordinary boots (0) and refused
 * watchdog steps (3 and 6). The gate consumes the request before boot0. */
#define A733_CARD_FEL_TRIAL_A 0x7a1a0c02
#define A733_CARD_FEL_TRIAL_B 0x7a1b0c02
#define A733_CARD_FEL_RECORD_TRIAL_A 0x0400
#define A733_CARD_FEL_RECORD_TRIAL_B 0x0500
/* Running value in GP2: the OS writes it once every core service has reported,
 * so the host can reach it (USB0's console among them), and keeps it while it serves (apps/os/watchdog.c
 * os_watchdog_policy). A WDT0 reset that finds it is a hang of a serving OS: the gate takes the cold path, as at a
 * power-up, and its cold record replaces the value, so the proof is spent. The next boot earns it again only by
 * serving again; a boot that hangs before that leaves GP2 holding the gate's record or zero, and its reset enters FEL.
 * It never equals the vendor request, the boot-once value or a gate record. */
#define A733_CARD_FEL_RUNNING 0x5e7e0c02
/* One-shot DRAM retrain request in GP2: after a post-edit card DRAM restore
 * failure on an autonomous cold boot (COLD set, ONCE clear), card_stop writes
 * this value to GP2 and sets A733_CARD_DDR_STOP_RETRAIN in RTC FAULT
 * (0x07090110). On the next reset the gate takes its cold path once (with no
 * ONCE flag), replacing GP2 with the plain cold record so a second failure
 * enters FEL instead of looping; card_preflight then clears the FAULT retrain
 * bit (setting A733_CARD_DDR_STOP_CONSUMED) and falls back to full four-P-state
 * training. On a bench boot-once run (ONCE set in GP2), card_stop writes only
 * the FAULT crumb without setting this value, so WDT0 returns the board to FEL.
 * Distinct from the vendor request, boot-once, running and every gate record. */
#define A733_CARD_FEL_RETRAIN 0x7e7a0c02
/* RTC FAULT (0x07090110) crumb written by card_stop (boot/a733/card-ddr-entry.S)
 * so the stop code survives the WDT0 reset that clears SRAM 0x8601c:
 * bits 31:16 hold A733_CARD_DDR_STOP_STAGE (0x0c06), bit 8 marks a pending
 * one-shot retrain request, bit 9 marks that card_preflight consumed it, and
 * bits 7:0 hold the stop code (1..16). */
#define A733_CARD_DDR_STOP_STAGE 0x0c06
#define A733_CARD_DDR_STOP_RETRAIN 0x0100
#define A733_CARD_DDR_STOP_CONSUMED 0x0200
/* The cold path arms WDT0 for 16 s before boot0, so a hang in boot0 resets
 * into the warm path and FEL. */
#define A733_CARD_FEL_COLD_WATCHDOG 0xb1
/* Boot-loop rate. A serving OS that hangs keeps the running value in GP2, so each WDT0 reset boots the card again and
 * the OS joins the host's USB again: on 2026-12-13 a looping image re-enumerated port 3-1 every 103 s, and loops like
 * it wedged that port twice. The gate bounds the rate: when a reset finds the running value and two earlier such resets
 * happened within A733_CARD_LOOP_WINDOW, it takes the warm path to FEL instead, where the board stays (the production
 * policy word disarms WDT0) until the host acts. Three boots in ten minutes follows the owner's mimus guard
 * (tools/usb_guard.py): 12 re-enumerations per board per 10 minutes, and a card boot costs 2 to 3 (the OS's USB0, then
 * FEL or the next boot). A board that hangs once an hour recovers by itself; a loop stops after its third boot. Only
 * these resets count: `reboot` (the boot-once value), `reboot usb` (the FEL request), power-ups and the runner's
 * boot-once do not.
 *
 * The times live in the crumb TAG word, RTC general-purpose register 0 (0x07090100, include/sunstone_crumb.h), the one
 * word of the eight nothing writes during an OS's life after its EL3 start. Stage 2 puts it back before it enters the
 * OS (boot/a733/stage2/loader.c) and the OS's EL3 start keeps it in a resident boot (apps/os/boot.patch). Layout:
 * A733_CARD_LOOP_MAGIC in bits 31:24 (bit 24 set once the gate held the board: A733_CARD_LOOP_HELD), the older time in
 * 23:12 and the newer in 11:0, each the RTC calendar in 4 s units modulo 4096 (the window wraps after 4.55 h), never 0.
 * A TAG without the magic holds no times. The VDD_RTC domain keeps it across resets and loses it with the RTC supply. */
#define A733_CARD_LOOP_MAGIC 0xb0
#define A733_CARD_LOOP_HELD 0x01000000
#define A733_CARD_LOOP_UNIT_SHIFT 2
#define A733_CARD_LOOP_WINDOW 150       /* 600 s in 4 s units */
#endif
