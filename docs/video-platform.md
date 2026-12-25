# Native A733 JPEG platform binding

The native Video Engine (VE) platform binding connects the
[codec executors](video-codecs.md) to ordered AArch64 memory-mapped I/O (MMIO)
accesses, authenticated clock and power leases, and a shared platform register
mutex. Both host models and OS board runs on port 3-1 execute through this
binding for JPEG, H.264 and HEVC decode at 624 MHz (see
[OS video decoder](video-decode-os.md) and [video status](status/video.md)).
Fault recovery under load and wider codec coverage remain open.

The binding supports two startup modes. Inherited mode adopts an already
powered, quiet decoder handed off by earlier software. Cold mode
(`A733_VIDEO_COLD_NS_ROM`) identifies the SoC through immutable non-secure
boot ROM, powers and clocks `VE0`, runs the vendor Video Control Unit (VCU)
reset pulse and reads the decoder's compound hardware identity before any
codec programming. Both modes require compound identity admission before
memory mapping or codec configuration, because available sources do not
guarantee that VE identity registers are readable while external reset is
asserted.

The public declarations live in
[`include/a733_video_platform.h`](../include/a733_video_platform.h) and the
implementation in
[`drivers/video/a733_video_platform.c`](../drivers/video/a733_video_platform.c).
Calling `a733_video_platform_jpeg_ops()` supplies the callback table for
`a733_video_jpeg_begin()`, with the platform struct as context. Callers must
keep configuration structs immutable and serialize all calls to each object.

## One resource core serves the decoder and encoder

Both decoder (`VE0`) and encoder (`VE1`) bindings share one resource core in
[`include/a733_video_unit.h`](../include/a733_video_unit.h) and
[`drivers/video/a733_video_unit.c`](../drivers/video/a733_video_unit.c). That
core checks clock and Power Control Kit (PCK) leases, retries briefly when a
registry lock is busy, manages the shared register mutex, enforces job
deadlines on every register access, and validates fabric clocks, the Digitally
Controlled Crystal Oscillator (DCXO) reference, the selected VE Phase-Locked
Loop (PLL), `PLL_PERI0` outputs, powered baselines and compound hardware
identities.

A static descriptor captures the hardware differences between the two units.

| Field | Decoder (`VE0`) | Encoder (`VE1`) |
| --- | --- | --- |
| Register window | `0x01c0e000` | `0x01c10000` |
| PCK600 power domain | 2, at `0x07062000` | 3, at `0x07063000` |
| Module clock register | CCU `0xa88` | CCU `0xa80` |
| Reset and bus gate at CCU `0xa8c` | Bits 18 and 2 | Bits 16 and 0 |
| Local gates at CCU `0x5c0`, `0x5e0`, `0x5e4` | Bits 0, 14 and 18 | Bits 1, 12 and 1 |
| Autonomous power control at CCU `0x1b10` | Checked | Unchecked |
| Interrupt ID | 81 | 80 |
| Module mux value selecting `PLL_VE0` | 1 | 0 |
| Exclusive clock scope | `A733_CLOCK_VE_DEC` | `A733_CLOCK_VE_ENC` |
| Identity block | Window offset `0xe0`, three admitted versions | Window offset `0x8e0`, one admitted version |

Codec-specific job structs, register allowlists and sequencing remain
separate. `struct a733_video_decoder` wraps decoder admission, cold or
inherited start, identity, memory and reset sequencing while forwarding typed
jobs to JPEG, H.264 and HEVC `admit` and `memory` hooks. The HEVC binding
selects decoder mode 4 and enables the H.265 register allowlist. On the encode
side, `struct a733_video_encoder` serves both JPEG and H.264 encoders in the
same way. Cold non-secure ROM checks, JPEG drain and the retained-copy gate
belong exclusively to the decoder.

An archived host fixture drove all four codec bindings through nominal,
cold-start, identity, contention, uncertain-write, refused-mutex,
parent-selection and job-mismatch cases, matching digests from the earlier
separate implementations. See [video-platform.jsonl](evidence/video-platform.jsonl).

## Admission authenticates existing resource ownership

The binding borrows live tokens from the shared clock registry and the shared
GPU/PCK resource manager (which tracks the shared oscillator and PCK600 bus
clock without acquiring GPU hardware).

| Resource | Required ownership |
| --- | --- |
| Decoder clock, reset, local gates and PCK domain 2 | Exclusive `A733_CLOCK_VE_DEC` (bit 27) |
| Selected decoder PLL | Shared `A733_CLOCK_PLL_VE0` (bit 25) or `A733_CLOCK_PLL_VE1` (bit 26), or exclusive `A733_CLOCK_PLL_VE0` for 624 MHz cold start |
| Reference clock and oscillator | Shared `A733_CLOCK_REF` and `A733_CLOCK_OSC` |
| AHB, NSI and MBUS fabric | Shared `A733_CLOCK_FABRIC`, plus selected parent scopes |
| Peripheral PLL, when selected by fabric | Shared `A733_CLOCK_PERI0` |
| PCK clock | Live `OSC | PCK` lease in the resource manager |
| Both decoder Input-Output Memory Management Unit (IOMMU) masters and interrupt 81 | Platform admission excluding competing users |
| Input, outputs, physical aliases and operating point | Separate platform admission and OS memory services |

Every writer must honor both the lifetime lease registries and the transient
register mutex, because a mutex serializes individual writes while leases
protect lifetime ownership. Before register access, the core checks tokens
with `a733_clock_token_status()` and `a733_gpu_resources_status()`. Forged,
stale or faulted tokens fail immediately. If a registry returns busy (another
task holds its short critical section), the binding retries for up to 2 ms
(two 1 ms scheduler ticks) under [the clock registry contract](clock-leases.md)
so an equal-priority holder on the same core can finish. Staying busy past
that bound yields pending where allowed or faults with resources retained.
Tokens remain held in both `DONE` and `FAULT`.

The `admit` callback must confirm startup handoff, frozen inputs, exclusive
ownership of both IOMMU masters and `INTID 81`, prior transaction drain,
Device-nGnRnE mappings, watchdog recovery and electrical validity of the
operating point. Numeric tokens or idle registers alone never prove those
conditions.

## Clock and power observations precede VE register access

Before touching the decoder registers at `0x01c0e000`, the binding checks the
Clock Control Unit (CCU, base `0x02002000`), PCK600 domain 2 (`0x07062000`)
and the PCK bus clock gate (`R_CCU 0x070101ac`).

Decoder clock mux `0` selects `PLL_VE1` and mux `1` selects `PLL_VE0`. The
binding derives the module frequency from the DCXO oscillator (24, 19.2 or
26 MHz normalized to a 24 MHz reference via `a733_clock_reference.h`, using
multiplier 96 and divider 104 on a 26 MHz crystal), PLL factors and decoder
divider. The rate must match configuration metadata and stay at or below
720 MHz. The binding changes no voltage and programs a PLL only during a
624 MHz cold start.

For the selected VE PLL, the binding verifies enable, LDO, lock-enable, lock
and output-gate bits, rejects fractional or spread-spectrum modulation, and
checks No-Auto mode, software enable (`CCU 0x1918`) and effective gate status
(`CCU 0x1998`) separately. Supported fabric parents are the 24 MHz oscillator
and `PLL_PERI0` outputs at 400, 480, 600 and 800 MHz, checked against
`0x1908` and `0x1988`.

In inherited mode, the decoder AHB gate, MBUS gate, MBUS clock, bus gate and
module clock must already be open with reset released and PCK domain 2 policy
and status both ON. Autonomous VE power control (`CCU 0x1b10`) must be
disabled and ON. Cold mode establishes these states after ROM verification.
Interrupt 81 is checked masked, non-pending, non-active and level-triggered in
the Generic Interrupt Controller (GIC) distributor (`0x03400000`). The binding
leaves GIC enable and end-of-interrupt management to the OS service.

## Preparation follows the admitted runtime policy

The pinned A733/T736 CedarC package assigns reset policies by compound
hardware identity. The binding rereads and validates compound identity before
mapping memory or resetting the engine.

| Compound identity | Package policy index | Reset path |
| --- | --- | --- |
| `0x0003332100021321` | 45 | Kernel external CCU reset |
| `0x0003331000021320` | 51 | Decoder top offset `0x04` bit 16 pulse |
| `0x0003052000012011` | 52 | Kernel external CCU reset |

On port 3-1, physical hardware reports `0x0003331000021320` (policy 51). For
policies 45 and 52, external reset asserts `CCU 0xa8c` bit 18 for 10 µs,
releases it with readback, and pulses bits 0 and 4 at decoder offset `0x804`
without readback (since pulse readback is undocumented).

Preparation selects mode 7 before reset, then selects MPEG mode 0 for legacy
JPEG (or mode 4 for HEVC), configures output defaults, disables scaling and
rotation, sets the [width mode](vendor-firmware/data/jpeg-decode.json)
(updating it within an open JPEG session when frame width crosses the
threshold), and writes internal DRAM interface mode 5 to match `VeInitialize`.
Before reset runs, the `memory` callback must map both IOMMU masters, cover
full burst extents, exclude physical aliases and clean input caches. Hardware
reset never proves prior DMA drain, which `admit` must already have ensured.

## Native accesses retain ownership on uncertainty

Native MMIO reads and writes enforce explicit physical-address allowlists,
volatile 32-bit stores (plus byte writes for JPEG), and AArch64 `DSB SY`
barriers. `a733_video_unit_native_map` verifies once at initialization (outside
any register-lock hold) that every accessed page is identity-mapped
Device-nGnRnE. Non-AArch64 host builds refuse the native callbacks so host
models must supply explicit register callbacks. Shared CCU writes preserve
all unrelated bits.

Monotonic deadline checks wrap every operation. Any uncertain register access
or lock error retains the mutex, tokens and memory reservations permanently
with no further callbacks. On clean JPEG completion, after the executor masks
and acknowledges codec status, the binding calls the separate `drain` callback
to confirm idle status, fault-free IOMMU masters and output cache invalidation
before reporting `DONE`.

## Focused checks preserve source and dependency identities

[`checks/a733-video-platform.c`](../checks/a733-video-platform.c) composes the
binding with the JPEG parser, executor and real clock/PCK lease managers
under AddressSanitizer and UndefinedBehaviorSanitizer. It verifies all three
identity policies, pending drain, unknown identity, invalid No-Auto bits,
powered-off entry, active interrupt, memory failure, uncertain or late writes,
forged tokens, missing gate status, autonomous power states, 24 MHz and
26 MHz DCXO inputs (`0x983fb0f7` and `0xf8675f00`), and busy clock/PCK
registries.

[`checks/video-decode-reference.py`](../checks/video-decode-reference.py) runs
original `libVE.so` `VeReset` instructions against the pinned libraries in
the source cache and confirms identical final register images and reset pulses
for all three identities. Source manifests and SHA-256 records live in
[video-platform.jsonl](evidence/video-platform.jsonl).

## Register-lock holds bound band-2 waits

The access counts below come from [`checks/video-cold.py`](../checks/video-cold.py)
starting from FEL words. Native writes add an old-word read, plus three
consumer-clock checks on each `PLL_VE0` write and up to two checks on a gated
`0xa88` write. The core timestamps only the start and end of each hold, skipping per-access
clock reads.

| Phase | Model accesses (writes) | Native accesses | Lock |
| --- | --- | --- | --- |
| ROM identity, before entry hold | 15 (0) | 15 | none |
| Entry | 22 (0) | 22 | held |
| Row request and answer | 0 | 0 in decoder (6 Power Policy Unit writes and reads in power owner if domain is OFF) | none |
| Hold A | 22 (7) | 40 (22 plus 7 old-word reads, 9 PLL policy reads and 2 `0xa88` policy reads) | held |
| PLL lock wait | 4 to 100 PLL reads | same | none |
| Hold B | 34 (4) | 41 (34 plus 4 old-word reads and 3 PLL policy reads) | held |
| `prepare`, identity | 3 (0) | 3 | held |
| `prepare`, each of 18 steps | at most 3 (1) | at most 4 | held, one step per call |
| Quiesce | 18 (7) | 38 (18 plus 7 old-word reads, 12 PLL policy reads and 1 `0xa88` policy read) | held |

The longest register-lock hold is hold B (41 native accesses). Priority
inheritance on the shared mutex raises the decoder task to a waiting task's
priority, bounding wait time to one hold plus higher-priority preemptions.
The OS decoder runs `prepare`'s 18 steps back to back in separate holds of at
most 4 accesses each.

`struct a733_video_cold_record` timestamps each phase in microseconds
(`entry_at` to `entered_at`, `on_at` to `hold_a_at`, `hold_a_at` to
`locked_at`, `locked_at` to `hold_b_at`, and `close_at` to `closed_at`),
decoded as `durations_us` by `apps/vdec-check/host.py`. On board port 3-1
with CPU-L at 494 MHz (run `1794714415147688285-6b3ec3f5`), the entry hold
took 75 µs for 37 accesses (~2 µs per access with earlier per-access page
walks), hold A took 59 µs, and hold B took at most 78 µs (99 µs including the
21 µs settle).

## Memory authority and physical qualification remain required

In the OS image, [`apps/os/video_decode.c`](../apps/os/video_decode.c)
supplies guarded IOMMU master 6 and 7 mappings, cache maintenance, `INTID 81`
handling and fault close, and board port 3-1 has observed compound identity
`0x0003331000021320` and decoded JPEG, H.264 and HEVC streams across reopens
([video status](status/video.md)). Physical fault containment during active
DMA, wider codec profiles and sustained multi-session streams remain open.

## Cold startup identifies a fixed ROM profile before power-on

`A733_VIDEO_COLD_NS_ROM` starts `VE0` from an admitted OFF state. Fabric and
PCK clocks must already be stable, and at `0x81000000` / 624 MHz the cold
start takes exclusive `PLL_VE0` ownership to enable the PLL before opening
the module gate ([video PLL design](designs/video-pll.md)).

To verify silicon identity without touching undocumented Security ID (SID) or
System Control (`SYSCTRL`) writes, the binding reads 15 instruction and data
words from non-secure boot ROM (`0x17000`–`0x21fff`, offset `0x2a88`–`0x2ac0`
of the [published A733 ROM](https://github.com/smaeul/sunxi-blobs/blob/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1/ns-brom/blob.hex)),
checking the FEL signature `AWUSBFEX`, identity literal `0x00190300` (SoC ID
`0x1903`) and scratch address `0x000ee800`. This check requires privileged
identity mappings to immutable ROM. (The earlier captured low-ROM dump at
`0..0x10fff`, SHA-256
`a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa`, covers a
different ROM region.)

Cold start requires a registered PCK600 domain-2 row
([power-domains.md](power-domains.md)) so the power-domain owner handles all
PCK600 register writes. The sequence runs in six phases.

| Phase | Register-lock hold | Accesses |
| --- | --- | --- |
| ROM identity, before entry hold | no | 15 immutable ROM words once |
| Entry, before row request | yes | Fabric and parent clocks, reset asserted (`0xa8c` bit 18 clear), bus and module gates closed, `0x1b10 & 0x30001 == 0x20000`, `INTID 81` quiet. Records `0x5c0`, `0x5e0` and `0x5e4` without reading PCK600. |
| Row request and wait | no | Calls `a733_power_domain_request(row, 1)` once and returns pending until answered. `REFUSED` or `FAILED` fails cleanly with nothing written. |
| Hold A | yes | Opens `0x5e4` bit 18 if needed, checks `0x5c0` bit 0, `0x5e0` bit 14 and `0x5e4` bit 18 set, releases reset (`0xa8c` bit 18), opens bus gate (`0xa8c` bit 2), writes module selector/divider and `PLL_VE0` up to lock enable. |
| PLL lock wait | no | At most about 420 µs |
| Hold B | yes | Opens `PLL_VE0` output gate and module gate (`0xa88` bit 31), checks powered baseline (including PCK2 policy and status), and issues the cold VCU pulse at `0x01c0e804` (bits 0 and 4 set then cleared). |

**The MBUS clock gate.** `CCU 0x5c0` bit 0, `0x5e0` bit 14 and `0x5e4` bit 18
are critical clocks (`ccu-sun60iw2.c`). At FEL entry, `0x5c0` (`0x110103ff`)
and `0x5e0` (`0xf1055803`) are already set while `0x5e4` (`0x4`) has bit 18
clear. Following Linux `ccu_gate_helper_enable`, the binding ORs the key
`0x40302` into `0x5e4` once (unless already set) and verifies bit 18 is set
with all non-key bits preserved. It never writes `0x5c0` or `0x5e0`.

**Write policy.** `a733_video_platform_write_policy` permits only `0xa8c`
bits 18 and 2, `0xa88` bit 31 (and mux/divider while gated off), `PLL_VE0`
bits `0xf870ff02` when unused, `0x5e4` key `0x40302`, and VE decoder
registers, rejecting all other CCU and PCK600 writes. Every failure releases
the register lock while recording `uncertain` or `late` status and the last
accessed address and value.

### Close

`a733_video_decoder_close(p, d, faulted)` shuts down either a clean decoder
(`faulted = 0`) or a faulted one (`faulted = 1`) under one register-lock hold
in the vendor's reverse order. It closes the module gate, closes the bus gate,
asserts decoder reset, and clears `PLL_VE0` output gate, lock enable, enable
and LDO with readback, leaving `0x01204d00` (plus board bit 24). Domain 2 and
the critical MBUS gates stay open, returning CCU registers to a valid entry
state.

- Close writes only CCU registers, so it never accesses a wedged decoder.
- After a value or deadline fault, close runs once to quiesce clocks. An
  uncertain hardware failure is left untouched.
- A readback mismatch during close fails the unit and releases the lock.
- A clean close calls `a733_video_unit_rearm` so the next open can cold-start
  again (including switching codecs, verified on port 3-1). After a fault,
  the decoder stays permanently closed for the rest of the power cycle.

The OS service calls close once per normal close and once on fault
([video-decode-os.md](video-decode-os.md#faults-after-the-first-write)).

[`checks/video-cold.py`](../checks/video-cold.py) runs the composed model
`checks/a733-video-cold.c` against the real lease managers, power-domain
owner, published ROM bytes and JPEG fixture. It tests non-vendor points, all
16 PLL entry and lock states, hold-B fault entry rejection, critical gate
checks, two-session reopen with domain-2 adoption, both VCU pulse readback
behaviors, fault close, read/write allowlists and 35 driver mutants that must
all fail.
