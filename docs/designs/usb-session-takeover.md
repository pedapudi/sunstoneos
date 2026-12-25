# USB0 takeover from the boot ROM's device session

This historical design records the deleted `A733_USB_ROM_DEVICE` Universal Serial Bus (`USB`) 0 takeover mode as it stood on 2026-12-14. The document stays at this path because committed evidence records in [usb-session-takeover.jsonl](../evidence/usb-session-takeover.jsonl) reference it. Its consumers, the single-core supervised returning images, were removed along with the old board session. Current OS startup resets the entire USB0 block uniformly from any entry state ([USB platform](../usb-platform.md)). The mode-specific identifiers and returning-image paths below exist in Git history only.

At deletion, the mode was implemented and physically qualified on port `3-3` in bundle `rank-9-usb-v3`, while later refinements were host-modeled only. The admission check and takeover stages ran in `drivers/usb/a733_usb_platform.c`, and all USB0 register writes went through `a733_usb_platform_native_write` (`drivers/usb/a733_usb_platform_native.c`). In `usb-session-takeover-r9-v3` ([usb-session-takeover.jsonl](../evidence/usb-session-takeover.jsonl)), the 8-bit `PCTL` store cleared `SoftConn`, the bulk exchange completed, the USB task quiesced, and the monitor returned to a responsive boot ROM. Two later refinements in `rank-9-usb-v4`, timing the 150 ms detach delay from the first clear `SoftConn` read and accepting `LSDEV`/`FSDEV` in the admission mask, have host-model coverage only.

When a native returning image started after a `FEL` (Allwinner USB boot-ROM recovery) launch, the boot ROM's USB0 device controller was still enumerated by the host with its `D+` pull-up enabled. `A733_USB_ROM_DEVICE` validated that inherited state, removed the pull-up to disconnect cleanly, reset the device controller, and then ran the standard cold physical-layer transceiver (`PHY`) setup.

## The packed word at USB0+0x40

USB0 resides at `0x04100000` (A733 user manual V1.00 memory map, `0x04100000`–`0x041FFFFF`). Manual section 18.5 mentions soft connect/disconnect, an internal Direct Memory Access (`DMA`) controller, and an external `DMA` interface, without publishing a register table. The byte-register layout at `USB0+0x40` therefore comes from two pinned sources, TinyUSB `src/portable/sunxi/musb_def.h` (revision `d668b0ab`) and the Orange Pi Allwinner Board Support Package (`BSP`) header `bsp/drivers/usb/sunxi_usb/include/sunxi_usb_bsp.h` (revision `2ac08e8c`, SHA-256 `829b22d7…`). Both pack four 8-bit Mentor USB (`MUSB`) registers into one 32-bit word.

| Byte | Offset | Register | TinyUSB | BSP |
| --- | --- | --- | --- | --- |
| 0 | `0x40` | `PCTL` (`MUSB` `POWER`) | `USBC_REG_o_PCTL`, line 96 | line 57 |
| 1 | `0x41` | `DEVCTL` | `USBC_REG_o_DEVCTL`, line 131 | line 92 |
| 2 | `0x42` | `EPIND` (endpoint index) | `USBC_REG_o_EPIND`, line 104 | line 65 |
| 3 | `0x43` | `VEND0` | `USBC_REG_o_VEND0`, line 138 | line 99 |

Bit definitions appear in TinyUSB lines 264–271, 450–457, and 468–469, and `BSP` lines 405–412, 606–613, and 624–625. Bit 6 of the word is `PCTL` bit 6 (`USBC_BP_POWER_D_SOFT_CONNECT`), which drives the `D+` pull-up so the host detects a connected device.

The matched nonsecure boot ROM (SHA-256 `95be69c9…`, disassembly `sources/brom/ns-brom.dis`) leaves `0x00029940` in `USB0+0x40`, decoding into four bytes.

- `PCTL` `0x40` has `SoftConn` set, with high-speed enable, high-speed mode, reset, resume, and suspend clear.
- `DEVCTL` `0x99` has `SESSION` (bit 0), `VBUS` level 3 (bits 3 and 4, `VBUS` valid), and `BDEVICE` (bit 7) set, with `HOSTREQ`, `HOSTMODE`, `LSDEV`, and `FSDEV` clear.
- `EPIND` `0x02` reflects endpoint 2 last selected by the ROM.
- `VEND0` `0x00` selects Programmed Input/Output (`PIO`) bus access with no `DMA` request active.

In that ROM binary, the connection routine sets `SoftConn` with `ldrb`/`orr #64`/`strb` (`0x1db8`–`0x1dc4`), selects endpoint 2 with `strb` (`0x1d50`), writes `INTUSBE` `7` with `strb` (`0x1d68`), sets `INTTxE` bit 0 with `ldrb`/`strb` (`0x1d70`–`0x1d78`), and clears `VEND0` bit 0 with `strb` (`0x2458`). Its device check (`0x23bc`–`0x23e8`) requires `BDEVICE` and `VBUS` level 3.

## PCTL is written with an 8-bit store

Every pinned reference updates `PCTL` with an 8-bit byte store.

- TinyUSB `dcd_disconnect` (`dcd_sunxi_musb.c`, lines 879–883) calls `USBC_REG_clear_bit_b`, an 8-bit read-modify-write (`musb_def.h`, lines 18 and 63). `dcd_init` calls it first (line 841), followed under `patches/tinyusb-a733-dcd.patch` by `a733_usb_prepare` for the 150 ms detach hold and controller reset.
- `BSP` `USBC_Dev_ConectSwitch` (`usbc/usbc_dev.c`, lines 681–694) calls `USBC_REG_set_bit_b` and `USBC_REG_clear_bit_b`, implemented with `readb` and `writeb` (`sunxi_usb_bsp.h`, lines 23–47). The sole 32-bit `PCTL` write in the `BSP` is the test-packet helper in `udc/sunxi_udc.c` (lines 144–146).
- The matched boot ROM writes `PCTL`, `EPIND`, `VEND0`, and `INTUSBE` strictly with `strb`.

On port `3-3`, a 32-bit store to `0x04100040` left `SoftConn` set (`usb-session-takeover-r9-v2`), whereas a single 8-bit store cleared it (`usb-session-takeover-r9-v3`). No published A733 manual specifies how a 32-bit store spanning `PCTL`, `DEVCTL`, `EPIND`, and `VEND0` behaves in hardware.

## Admission rule for the inherited state

`ROM_CHECK` reads `USB0+0x40` before any register write, and every later writing stage (`ROM_MASK`, `ROM_DISCONNECT`, `ROM_RESET_ASSERT`) rechecks the same rule first.

| Bits of the word | Field | Rule | Reason |
| --- | --- | --- | --- |
| 0 to 5, 7 | `PCTL` except `SoftConn` | Inherited | `ROM_RESET_ASSERT` returns them to reset defaults and none selects host role or `DMA` |
| 6 | `SoftConn` | Inherited, then cleared | The ROM sets it to stay enumerated and the takeover clears it before reset |
| 8 | `SESSION` | Inherited | Marks a B-device session without selecting host role or `DMA` |
| 9 | `HOSTREQ` | Refused | Host-role request |
| 10 | `HOSTMODE` | Refused | Host role active |
| 11, 12 | `VBUS` level | Inherited | Status reported by the `PHY` |
| 13, 14 | `LSDEV`, `FSDEV` | Inherited | Host-side speed indicators with no documented device-role hazard while `HOSTMODE` is refused |
| 15 | `BDEVICE` | Required | Confirms device role, matching the ROM's own check |
| 16 to 23 | `EPIND` | Inherited | Selects the indexed endpoint window at `0x80` and clears on reset |
| 24 | `VEND0` bus selection | Inherited | `USBC_SelectBus` (`usbc/usbc.c`, lines 543–577) sets it for `PIO` transfers as well |
| 25 to 31 | `VEND0` `DMA` request selection | Refused | `USBC_SelectBus` sets these bits only for `DMA` transfers |

The provider enforces the refused and required bits using mask `0xfe008600` and expected value `0x8000`. Because `USBC_SelectBus` encodes TX endpoint 1 as `DRQ_SEL` 0 (leaving only bit 24 set, identical to `PIO`), `VEND0` alone cannot catch every `DMA` configuration. Three additional guards protect against active `DMA`.

- All sixteen internal `DMA` channel start bits (bit 31 of `0x04100540 + 16n`, `BSP` `USBC_REG_o_DMA_CHAN_CFN`, line 160) must read clear at every takeover stage and at final verification.
- The `DMA` interrupt enable word at `0x04100500` (`BSP` `USBC_REG_o_DMA_INTE`, line 158) is cleared and verified.
- Coordinator admission still requires a `PIO`-only USB history for the power cycle and external `DMA0` held in reset with gates off, because clear start bits do not prove that earlier `DMA` transactions finished.

## Takeover sequence

Each stage holds the shared register mutex, executes at most the writes listed below, and verifies its deadline before and after each callback. Any failure records the first fault and retains ownership with no further Memory-Mapped Input/Output (`MMIO`).

| Stage | Registers | Source |
| --- | --- | --- |
| `BASELINE` | Clock, fabric, and `PERI0` predicates, Clock Control Unit (`CCU`) `0x1300` `PHY` reset deasserted, `0x1304` device gate and reset on with host gates and resets off, `0x1340` 24 MHz reference | [Cold USB0 device preparation](../usb-platform.md) and matched ROM setup at `0xa20` |
| `ROM_CHECK` | `USB0+0x40` admission mask and sixteen `DMA` start bits | This document |
| `ROM_MASK` | Clear `INTTxE`/`INTRxE` (`0x48`), `INTUSBE` (`0x50`), `DMA` interrupt enables (`0x500`), and `ISCR` enables (`0x400` bits 3:0) while writing zero to write-one-to-clear bits 6:4 | TinyUSB `musb_def.h` lines 99–102 and 166, `BSP` lines 60, 63, 125, and 158 |
| `ROM_DISCONNECT` | One 8-bit store to `PCTL` clearing `SoftConn` when set, followed by one 32-bit read of `USB0+0x40` | TinyUSB `dcd_disconnect` and `BSP` `USBC_Dev_ConectSwitch` |
| `ROM_WAIT_SOFTCONN` | While `SoftConn` still reads set, one read of `USB0+0x40` per poll with no writes, bounded by the provider deadline | This document (no vendor delay specified) |
| `ROM_WAIT_DISCONNECT` | No `MMIO` for 150 ms starting at the first clear `SoftConn` read | `drivers/usb/a733_usb.c` `a733_usb_prepare` (no vendor specification proves 150 ms suffices for every host) |
| `ROM_RESET_ASSERT` | Recheck `SoftConn`, `HOSTREQ`, `HOSTMODE`, and all interrupt and `DMA` enables clear, then clear `CCU+0x1304` bit 24 while keeping the bus gate on | Device reset sequence in `a733_usb_prepare` |
| `ROM_WAIT_RESET` | No `MMIO` for 1 ms | `a733_usb_prepare` |
| `ROM_RESET_RELEASE` | Set `CCU+0x1304` bit 24 | `a733_usb_prepare` |
| `ROM_WAIT_RELEASE` | No `MMIO` for 40 µs | Pinned platform sequence ([usb-platform.md](../usb-platform.md)) |
| `ROM_CORE_CHECK`, then `PHY_CONTROL` through `VERIFY` | Standard cold initialization stages | [Cold USB0 device preparation](../usb-platform.md) |

The provider requested the disconnect as a single write callback with `old & ~0x40`. `a733_usb_platform_native_write` verified the current word, rejected any other bit difference, and executed an 8-bit store to the low byte bracketed by `dsb sy`, while reads of `USB0+0x40` remained 32-bit. All returning-image consumers reached that guard through `a733_usb_platform_native_write` (directly or via `platform/a733/native_usb.c`).

If `SoftConn` read clear immediately in `ROM_DISCONNECT`, the 150 ms detach hold started at once. If it still read set, the provider entered `ROM_WAIT_SOFTCONN` and re-read once per poll without writing again, starting the 150 ms hold on the first clear read. A bit that never cleared expired at stage `0x1d` with no reset written, recording a time failure (kind 1) with the last observed word. In the returning image, the USB task's own `live()` deadline ran first, so the board report typically showed `startup deadline/provider` with `USB_STAGE=0x1d` and an empty provider fault record. `ROM_RESET_ASSERT` re-verified `SoftConn` clear before asserting reset.

Shutdown in the deleted `apps/usb-returning/main.c` removed `SoftConn` through the same byte-store guard and rechecked it after 150 ms. In total, the takeover performed at most seven register writes before the cold sequence (four in `ROM_MASK`, one `PCTL` byte, and two `CCU` reset writes), using absolute counter deadlines with no hardware spin loops.

## Performance

The provider advanced one stage per poll. The returning USB task called `a733_native_usb_step` and waited `vTaskDelay(1)` (1 ms at `configTICK_RATE_HZ = 1000`) after each unfinished poll. From `BASELINE` to `PREPARED`, the takeover required about 166 polls (about 166 ms), consisting of 16 non-wait stage polls plus tick waits across the 150 ms detach, 1 ms reset, and 40 µs release holds.

Those tick waits satisfied [section 1.3](../performance-architecture.md#13-avoid-one-step-per-tick-polling) at the time because USB0 interrupts were unqualified and both the 150 ms and 1 ms delays spanned whole ticks. Advancing back-to-back non-wait stages inside one poll would have removed the roughly 16 ms spent on the 16 non-wait transitions.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Takeover and return on port `3-3` | Received 1 packet, sent 40 bytes, `native_usb.functional_success` true | [usb-session-takeover.jsonl](../evidence/usb-session-takeover.jsonl) (`usb-session-takeover-r9-v3`) |
| Baseline polls, `BASELINE` to `PREPARED` | About 166 polls (16 non-wait) | [usb-session-takeover.jsonl](../evidence/usb-session-takeover.jsonl) (`usb-session-takeover-r9-v4`, host model) |

## Unproven

- Hardware semantics of a 32-bit store across `PCTL`, `DEVCTL`, `EPIND`, and `VEND0`, beyond the board observation that an 8-bit store cleared `SoftConn`.
- Sufficiency of a 150 ms detach interval for every USB host (verified with one Linux host on port `3-3`).
- Invariance of `LSDEV` and `FSDEV` in device role across all conditions.
- Completion of any `DMA` issued earlier in the power cycle, leaving `PIO`-only history as a coordinator admission prerequisite.
- Physical execution of `rank-9-usb-v4/` (detach timed from the first clear read and the 12 GiB Exception Level 1 (`EL1`) memory map) on a board.

## Checks

All archived checks for this deleted mode were offline register models.

- No active check in the current tree exercises the deleted takeover stages (`ROM_CHECK`, delayed `SoftConn` clear at 30 ms, never-clearing `SoftConn`, or the inherited and refused word variants).
- In Git history, `apps/usb-returning/check.py` ran the linked returning-image provider against a register model where a 32-bit store left `PCTL` unchanged and an 8-bit store updated it, covering never-clearing `SoftConn` and five admission refusals.
- In Git history, `apps/usb-returning/host-check.py` verified that the 2026-10-23 session record never classified as functional success.
