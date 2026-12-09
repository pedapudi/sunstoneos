# Design: the video encoder service and its cold start

Status: the cold start is implemented and host-modeled; the OS service, the class interface and every board run are
open. Stage 1 of the encoder work ends with one JPEG encode on a board; this document fixes what stage 1 builds so that
stages 2 (repeated frames) and 3 (H.264) need no new structure.

## Purpose and shape

Any application that holds raw pictures and needs compressed ones uses the encoder: a camera pipeline that sends
frames over a network, a recorder, a thumbnail generator. The encoder is a device class like the decoder
([video-decode-os.md](../video-decode-os.md)): an application declares `video-encode` in its manifest, one OS owner task
makes every register access, and the application calls a class interface. The interface names no application and no
platform. It takes a picture format, dimensions, a codec and its parameters, and buffers that the application owns; the
per-part facts (register values, supported sizes and formats) stay behind it in the encoder binding, and the board
description supplies the clock and the interrupt. A second encoder part would add a binding and a description entry,
not a change to the interface.

Buffers belong to the application through the memory ledger. The owner never copies a frame: it maps the
application's input region read-only and its output region write-only for the encoder's IOMMU master (master 3),
checks the extents against the regions, and detaches them when the application releases them. Completion is the
encoder's interrupt (INTID 80), delivered to the owner task, which wakes the caller. Nothing polls the device.

## The cold start of the encoder

The board leaves the encoder dark at FEL entry: PLL_VE1 is disabled at `0x41205600`, the module word `+0xa80` is 0, and
the critical MBUS clock `0x5e4` bit 1 is closed (`0x5e4` reads `0x4`). The encoder's cold start is the decoder's
([video-pll.md](video-pll.md)) on the encoder's own registers. Every register and bit comes from the pinned vendor
sources: the clock tree `ccu-sun60iw2.c`, the device tree `sun60iw2p1.dtsi` (ve2 node), the VE driver `cedar_ve.c`,
and the PCK600 domain driver `pck600_domains.c`.

| Step | Decoder | Encoder | Source |
| --- | --- | --- | --- |
| Power domain | 2 | 3, VE_ENC; same delay row (`0x1f1f1f`, `0x1f1f`, `0x08080808`, `0x0808`, `8`) | `pck600_domains.c` 540-560; the power-domain check compares the rows |
| Supply | DCDC2, 800 mV | DCDC2, 800 mV (VDD-VE) | [video-pll.md](video-pll.md), supply |
| Critical gates | `0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18 | `0x5c0` bit 1 (`ve-enc-ahb-gate`), `0x5e0` bit 12 (`ve-mbus-gate`), `0x5e4` bit 1 (`ve-mclk`) | `ccu-sun60iw2.c` 617-620, 668-671, 729-732 |
| MBUS clock open | key value `0x40302` ORed into `0x5e4` | the same write: it sets bits 1, 8, 9 and 18 together | `ccu_gate.c` 213-240 |
| Reset release, bus gate | `0xa8c` bits 18, 2 | `0xa8c` bits 16, 0 | `ccu-sun60iw2.c` 987-990, 2099 |
| Module word | `0xa88`, mux 1 = PLL_VE0 | `0xa80`, mux 1 = PLL_VE1 | `ccu-sun60iw2.c` 965-981 |
| PLL | `0x220`, N=78, P0=3 | `0x240`, N=78, P0=3: the same word `0x00204d00` | `ccu-sun60iw2.c` 291-333: identical fields and limits |
| Pulse | `VE+0x804` bits 0 and 4 | `VE+0x804` in the encoder window | `cedar_ve.c` 388-405, 1836 (`ve_top_reg_offset` 0x800) |
| Identity | window `+0xe0`, three versions | window `+0x8e0`, `0x0003331000021320` | existing descriptor |
| Interrupt | INTID 81 (SPI 49) | INTID 80 (SPI 48) | `sun60iw2p1.dtsi` 847-893 |

The order is the vendor's (`cedar_ve.c` 144-148): reset released, rate set with the module clock closed, MBUS gate, bus
gate, module clock last. The PLL table is the manual's enable method 2 with the kernel's lock wait, as the decoder's. At
the FEL word the LDO is already on, so the table writes `0x41204d00`, `0xc1204d00`, `0xe1204d00`, waits for three LOCK
reads, then writes `0xe9204d00` and reads `0xf9204d00`. The close runs in the reverse order and leaves `0x01204d00`.

One difference matters for ownership. Opening `0x5e4` bit 1 also sets bit 18, the decoder's gate, because the key value
is one write. The encoder's open therefore leaves the decoder's MBUS clock open, as the decoder's open leaves the
encoder's. Both are critical clocks in the vendor tree.

What no source states, and the board must show: how the encoder's `VE+0x804` pulse bits read back (the decoder's read
zero), and whether the encoder has an autonomous power word like the decoder's `0x1b10`. The cold start checks neither;
the record keeps the words read.

## What the host check covers

`checks/video-encode-cold.py` runs the actual binding, the clock and PCK managers and the power-domain owner against a
register model that starts from the FEL words. It asserts the 11 open writes and 7 close writes above in order, that the
binding writes no PCK600 word and no master gate, that every read passes the native read allowlist and every CCU write
the native write rule, and that the lock wait spaces its reads at least 4 microseconds apart. It also covers domain 3
adopted ON, PLL_VE1 adopted or left enabled, refusals before any write, a PLL that never locks closed by the fault close,
and 21 mutants.

## The clock point: PLL_VE1 at 624 MHz

| | |
| --- | --- |
| Rate | PLL_VE1 at 624 MHz: N=78, P0=3, a 1,872 MHz oscillator divided by 3; the encoder module at mux 1, divider 1 |
| Rail | DCDC2 at 800 mV, which the decoder run already used at this rate on PLL_VE0 |
| Source | `sun60iw2p1-cpu-vf.dtsi` 2142-2189 (VE table, 624 MHz at 800 mV, every bin); `cedar_ve.c` 351-366; the ve2 node gives the encoder PLL_VE1 as its parent |
| Why it is new | PLL_VE1 has never been enabled on a board; the factors are the qualified PLL_VE0 ones on a PLL with an identical register layout |
| Time budget | the reset takes 16.68 s; open about 1 ms of register work after the supply verification (at most 105 ms from provider start); PLL lock wait at most 420 us; one encode bounded at 100 ms; close under 1 ms; the run ends in about 22 s, as the decoder run did |
| Failure handling | a PLL that does not lock fails the open with the PLL enabled and the output closed; the close then disables it. No module clock opens before LOCK and the output gate |

## Stages

1. One JPEG encode of a 640 by 480 frame generated on the board, decoded on the host and compared by PSNR with the
   source. The JPEG programming is the pinned vendor trace's, which has never run on a board, so the first run tests it as
   well as the clock; a bad picture will show in the output and the record.
2. Repeated frames per image lifetime: the executor and the binding take a new job per frame on the same open and the
   same mappings, and the interface gains a queue of frames. Sizes beyond 640 by 480 need the geometry registers of the
   trace generalized, which the vendor library shows only for VGA; the derivation comes before the run.
3. H.264, from the existing binding.
