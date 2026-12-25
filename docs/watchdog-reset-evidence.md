# Reset observations do not yet identify a retained watchdog cause

The inspected A733 manuals, bootloader sources, and board kernel sources define
no retained hardware register that identifies a watchdog expiry after the boot
Read-Only Memory (ROM) reconnects over USB. The deferred
[expiry diagnostic](watchdog-expiry.md) therefore keeps its original acceptance
limits, establishing a protected reset and fresh live ROM session under the
declared conditions while leaving conclusive hardware reset-source attribution
and recovery from a stalled peripheral bus transaction unqualified. To separate
cold power-on from warm and watchdog resets in card boot without a hardware
cause latch, SunstoneOS instead uses the `VDD_RTC` software marker
`IC_CHARA_REG` (`0x070901f0`) documented in
[card-fel-recovery.md](designs/card-fel-recovery.md).

The physical ROM updates a software progress word in the Real-Time Clock (RTC)
domain at `0x07090304` during reset entry before checking CPU redirection. That
word can serve as a supplementary observation of ROM execution, while remaining
a software progress record rather than a hardware reset-cause latch. Never
write `0x07090304` as a diagnostic marker or interpret its bits as a watchdog
cause.

## The reference watchdog registers do not supply the missing cause

The inspected U-Boot revision is `b791be842935b27268ae3d00e943a9075495f30a`,
pinned in [sources.lock.json](../sources.lock.json). Its register definitions
live in `arch/arm/include/asm/arch-sunxi/watchdog.h` under
`CONFIG_SUNXI_WDT_V2`.

| Address | Source-defined function | Consequence for reset evidence |
| --- | --- | --- |
| `0x02050000` | Interrupt enable | An enabled interrupt does not identify a completed reset. |
| `0x02050004` | Interrupt status | The user manual defines bit 0 as interval pending, cleared by writing one. It does not specify retention across reset. Do not treat it as retained reset cause. |
| `0x02050008` | Software reset (`srst`) | This is a reset command in the reference implementation. It must not be mistaken for a reset-status register. |
| `0x0205000c` | Feed/control | The reviewed diagnostic feeds once after enabling. It does not feed inside the expiry wait. |
| `0x02050010`, `0x02050014` | Reset configuration and timer mode | Readback establishes programming before the wait; post-reset values alone do not identify what caused reset. |
| `0x02050018` | Reset-output configuration | The bootloader selects `2` before its software-reset command. Reset scope and retention still require physical evidence. |

U-Boot's A733 reset path (`arch/arm/mach-sunxi/board_sun60iw2.c`) writes the
keyed software-reset register (`0x02050008`), so it provides no reference for
countdown expiry. The native expiry diagnostic instead enables the countdown
through the mode register and enters an interrupt-masked branch without writing
`srst`.

The pinned Linux board kernel's `sunxi_wdt.c` selects the `wdt-v103` layout,
and neither its probe nor its restart path reads a hardware reset-cause latch.
The device tree provides the main watchdog base address and interrupt without a
clock or retention contract. This source audit shows that none of these
references define a hardware cause latch without proving whether undocumented
silicon state exists.

A733 datasheet version 0.93 (§3.9.10) lists watchdogs in both the main `CPUX`
and always-on `CPUS` domains with programmable intervals, interrupts, and reset
generation. The datasheet does not specify whether either watchdog's clock and
reset path survives a stalled interconnect, so the existence of a second
watchdog alone does not prove bus-stall independence.

The pinned A733 User Manual V1.00 (`a733-user-manual-1.00` in
[sources.lock.json](../sources.lock.json), cached under
`~/.cache/sunstoneos/sources/camera-research/`) documents register fields in
§8.3.6 (printed pages 378–381). Configuration bit 8 selects the RTC 32 kHz
clock or `DCXO/750`, mode bits 7–4 select the timeout interval, and the output
register configures reset pulse duration. Those fields confirm the countdown
configuration without guaranteeing interrupt-status retention or stalled-bus
operation.

Manual §3.1.4 (printed pages 14–17) confirms that holding the FEL pin low
forces USB upgrade mode before boot-media probing, matching the captured ROM
and supporting the deferred `BOOT`-to-`GND` procedure. Section 9.1.7.16 defines
the `DCXO` control register's system-reset status bit as current assertion
level only, with no retained cause latch.

## ROM writes identify a progress record

The authoritative ROM capture is the 69,632-byte board dump with SHA-256
`a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa`
([ROM capture record](watchdog.md#captured-board-rom-and-reset-ownership)).

At ROM address `0x7c`, the reset entry reads `0x07090304`, inspects bit 15, and
performs one of two stores at `0xa8` or `0xc4` before continuing at `0x114`.

- If bit 15 is clear, the ROM preserves bits 16–30, clears bit 31, and writes
  `0x8001` to bits 15–0.
- If bit 15 is set, the ROM preserves bits 0–14, clears bit 15, and writes
  `0x8001` to bits 31–16.

CPU0 redirect dispatch runs later at `0x164`–`0x178`. Direct forced-FEL entry
at `0x20` skips this reset-path update and joins common initialization at
`0x17c`.

ROM helper `0xd14` also writes `0x07090304`, choosing the active 16-bit half
from bit 15 and encoding progress or error arguments (for example, `7, 2`
writes `0x8702`). Because software performs all of these writes, a changed word
cannot independently prove a hardware watchdog expiry.

A one-off host emulation of the captured ROM reset prefix and helper `0xd14`
passed five cases covering both initial selector states, direct forced-FEL
entry at `0x20`, and both active halves in the helper with synthetic
Memory-Mapped I/O (MMIO) and no skipped instructions. That script is no longer
retained, and its hashes and case summaries are preserved in
[watchdog-reset-evidence.jsonl](evidence/watchdog-reset-evidence.jsonl).
Because the captured ROM also branches past its end (`0x11000` and `0x17000`),
later ROM writes remain outside that model.

## Keep the next physical decisions separate

The deferred enable/disarm and expiry proposals retain their prerequisites,
requiring physical confirmation of the `BOOT`-to-`GND` bridge and a
same-instance FEL input check. Neither a software model nor an elapsed wait
replaces those checks.

A future coordinator-reviewed diagnostic may record `0x07090304` before and
after reset as supplementary data after confirming readable access and FEL
initialization effects, without using its half-word selector as an automatic
pass rule. Establishing a hardware reset-cause criterion would require an
A733-specific register definition specifying bit meanings, clearing rules,
reset retention, and ROM interaction.

The bounded 4 s expiry diagnostic tests reset from an interrupt-masked CPU loop
without stalling the interconnect. Qualifying bus-stall recovery additionally
requires a defined fault mechanism, proof that the watchdog clock and reset
path stay live during that fault, and observed ROM return under the active
fault. Never provoke an unspecified hang by reading an arbitrary unclocked
peripheral or re-enabling the erroneous Universal Flash Storage (UFS) probe
order. Once protected reset is qualified, a corrected UFS probe can validate
UFS access without claiming stalled-transaction recovery.
