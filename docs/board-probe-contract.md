# Native probes return through a shared watchdog contract

This contract admits A733 RAM-only diagnostics to `tools/board.py --kind probe`
and USB host diagnostics to [`--kind usb-class`](board-runner.md#usb-class-probes-require-finite-device-cleanup).
It defines an ELF marker, a host session record, watchdog renewal, first-fault
capture, a signed result receipt and a safe return to the boot ROM's FEL loader.
Passing admission proves ELF structure only and never qualifies a peripheral.

The implementation spans [sunstone_probe.h](../include/sunstone_probe.h),
[probe.c](../platform/a733/probe.c), [probe.S](../platform/a733/probe.S) and
[board_probe.py](../tools/board_probe.py). Enabling `SUNSTONE_BOARD_PROBE`
wires the common `platform/a733` EL3 monitor to this contract while leaving
ordinary returning images unchanged.

## Attach the library and declare the image

A native probe ELF must keep its symbol table and an immutable
`sunstone_probe_marker` in read-only, file-backed load coverage. The runner
uploads the ELF's `PT_LOAD` segments and verifies every byte. Flat binaries
with JSON descriptors remain restricted to the intentional watchdog-reset
qualification diagnostic.

```cmake
include("${SUNSTONEOS_DIR}/cmake/sunstone-probe.cmake")
sunstone_enable_probe(my_probe)
```

`sunstone_enable_probe` adds `probe.c` and `probe.S` (compiled with `-Os
-mgeneral-regs-only`), include paths and `SUNSTONE_BOARD_PROBE=1`. Keep the
image's normal startup, vectors, FreeRTOS and linker inputs. The common EL3
monitor supplies the Secure Monitor Call (SMC) adapter and interrupt-restoration
hook. Any custom monitor must implement that adapter against its own saved
interrupt state.

Declare the 104-byte version-2 marker in C.

```c
#include "sunstone_probe.h"
SUNSTONE_PROBE_IMAGE(0x42000100, 256, 0, 0);
```

The macro sets `SUNSTONE_PROBE_RETURNABLE` with payload address, payload
capacity, input address and input length. To declare a read-only microSD probe,
use `SUNSTONE_PROBE_IMAGE_FLAGS(..., SUNSTONE_PROBE_RETURNABLE |
SUNSTONE_PROBE_STORAGE_READ_ONLY)`. `tools/board_probe.py` then runs
`tools/sd_read_only_scan.py` to require `SUNXI_MMC_READ_ONLY` and refuse any
linked card-write symbol. Neither the marker nor the session carries a run
duration. A probe runs until it completes or stops renewing WDT0, and the
runner bounds wait time with `--run-seconds`.

Host admission enforces strict ELF geometry.

- **Entry and RAM bounds.** Entry must be AArch64 at `0x41000000`, with all
  ordinary loads inside `0x41000000..0x41efffff`, non-overlapping and never
  both writable and executable.
- **USB arena exception.** Native USB probes (`usb-class` or `probe`) may also
  declare one standalone zero-file-byte `NOBITS` load for `.uncached_pool` at
  exact linker bounds `0x42200000..0x42a00000`. The runner excludes this arena
  from uploads and initialization.
- **Required hooks.** Strong global executable functions must define
  `sunstone_probe_begin`, `complete`, `return`, `fault`, `quiesce`,
  `restore_interrupts` and `rom`.
- **Payload and input objects.** A payload in `0x42000100..0x42003fff` uses the
  shared result reservation (zeroed by the runner before entry). A payload in
  image RAM requires a strong `sunstone_probe_payload` object (zero uploads are
  skipped when it sits inside `.bss`). Nonempty input (at most 1 MiB) requires
  a strong `sunstone_probe_input` object in writable image RAM that does not
  overlap the payload. Empty input must use address 0.

## Begin before cache maintenance and report actual progress

At Exception Level 3 (EL3), call `sunstone_probe_begin()` before cleaning or
invalidating caches. Entry requires CPU0 at EL3 with translation and caches
disabled, a valid session nonce, a matching FNV-1a-64 input hash and WDT0 in
the host-armed mode `0xb1`. The monitor saves the nonce outside EL1's BSS so
EL1 initialization cannot clear it.

The weak `sunstone_probe_acquire_secondaries()` hook normalizes cores 1 through
7 to acknowledged static OFF before whole-hierarchy cache maintenance.

1. It checks each core's PCK-600 Power Policy Unit (PPU) ID, static or dynamic
   OFF state, zero operating-mode policy and clear software-start request,
   refusing active cores before any write.
2. It logs inherited policies in the `PROBE_POLICY` RTC breadcrumb, clears each
   dynamic policy with `DSB SY`, waits for `PWSR` dynamic-disable and OFF
   acknowledgment, verifies `PWPR` and sets that core's GIC wake-disable bit.
3. One 100 ms deadline and a 65,536-sample limit bound acquisition. Because a
   PPU completes OFF in microseconds after an in-flight transition drains, a
   100 ms stall identifies a hung PPU register (fault site `0x28`), and the
   sample limit catches a stopped counter.
4. While `FAULT` stays clear, `ELR` marker `0x50505531` retains a summary
   (`ESR` bits 1–7 for inherited dynamic OFF, `FAR` bits 1–7 for completed
   static OFF) decoded as `probe_policy`. Any real first fault overwrites all
   three words.

Entry refusal sites `0x10..0x12` store the sampled CPU word. PPU refusal sites
`0x20..0x27` store the rejected register value in `ESR`, its address in `FAR`
and the checking location in `ELR`. The default
`sunstone_probe_release_secondaries()` retains static OFF and wake-disable
through the ROM return. A custom strong owner must satisfy the same checks and
release only after final cache maintenance and receipt preparation. See
[probe entry normalization](designs/probe-entry-normalization.md) for the
register comparison and write scope.

Call `sunstone_probe_progress()` only after bounded units of completed work
(SMC `0x734` from EL1, or direct call at EL3). The common monitor preserves
`x1`–`x30` across renewal and restarts WDT0 only while WDT0 still holds mode
`0xb1` (fault site 2 otherwise). Never renew WDT0 from an unrelated periodic
timer interrupt because a stalled probe must let the 16-second watchdog reset
the board to FEL. Preserve WDT0's clock, mode, configuration and output, and
declare operating-point or storage intent through the
[runner policy](board-runner.md#retain-the-electrical-and-storage-checks).

## Retire devices before completing the image

Every probe must define a strong `uint64_t sunstone_probe_quiesce(void)` that
runs in normal caller context before result publication. Return
`SUNSTONE_PROBE_READY` only after all device stops, drains, worker retirements,
DMA retirements and interrupt masks have actually completed. Any other return
value enters the fatal path.

After writing the payload, call `sunstone_probe_complete(status, payload_bytes)`
from EL1 or EL3, or `platform_exit(status)` on the common platform (which uses
`sunstone_probe_payload_used()`, defaulting to the marker's full capacity).
Status `0` marks a pass, and nonzero marks a controlled diagnostic failure with
equally complete cleanup. Faults, panics and unhandled exceptions call
`sunstone_probe_fail(site, detail)` at EL1 or `sunstone_probe_fault()` at EL3.
The EL1 vector captures `ESR_EL1`, `ELR_EL1` and `FAR_EL1` without touching a
task stack or task control block, records the first fault (never overwritten by
later faults), calls the optional bounded `sunstone_probe_abort_devices()` hook
with MMU and caches off, and parks with WDT0 armed.

Completion publishes the payload under the caller's mapping, masks interrupts,
disables EL1 `M`/`C`/`I` bits in assembly and issues SMC `0x733`. The EL3
epilogue calls the strong `sunstone_probe_restore_interrupts()` hook (including
timer shutdown), verifies EL1 `M`/`C`/`I` clear and all secondaries OFF, cleans
caches, writes the 128-byte receipt, disarms and reads back WDT0, records
`RETURN_ROM` and executes the RVBAR `0x20` and `RMR_EL3 = 2` return to ROM. Any
failed check parks with WDT0 armed.

## Bind the returned bytes to the launched session

| Record | Location and fields |
| --- | --- |
| Immutable marker | `sunstone_probe_marker`, 104 bytes. ABI version 2, watchdog mode `0xb1`, session/receipt geometry, payload/input geometry and flags. |
| Host session | `0x42004000`, 128 bytes. Version 2, full epoch, generation, lease, input FNV-1a-64 hash and uploaded image SHA-256 words (checked on host). |
| Completion mailbox | `0x42004080`, 24 bytes. Requested payload length, status and completion sentinel. |
| EL3 receipt | `0x42000080`, 128 bytes. Nonce, status, payload length and FNV-1a-64 hash, cleanup flags, retired secondary mask, start/end counters, WDT readback and final sentinel. |
| RTC breadcrumbs | `sunstone_crumb.h` layout recording `PROBE_BEGIN`, `PROBE_PROGRESS`, `PROBE_CLEAN`, first fault and `RETURN_ROM`. |

Before reading DRAM, the runner classifies WDT0 and the RTC breadcrumbs. A
normal return requires matching session nonce, verified cleanup and secondary
retirement, disarmed WDT0, bounded counters and matching payload hash. Nonzero
status yields `failure-return`. A watchdog reset loses DRAM and decodes only
RTC breadcrumbs ([runner outcomes](board-runner.md#interpret-the-result-and-recovery-state)).

## Convert the existing memtest image

Rebuild `a733-memtest` from the current tree rather than reusing older builds
that predate this contract. The target links `sunstone_enable_probe`, keeps its
128-byte contract at `0x41005000` and 4 KiB result at `0x42003000`, and retains
its four recovery pages and 1,056 beacon words. Its CPU-only quiescence hook
accepts no DMA and refuses digest, alias-decode or scan stops. Added return
code resides in unused space in the protected state page and is included in the
immutable recovery digest checked again at finish.

Build and run host-only admission without USB access.

```sh
py="$HOME/.cache/sunstoneos/venv/bin/python3"
out="$HOME/.cache/sunstoneos/build/board-probe-example"
"$py" -B tools/configure.py "$PWD" "$out/build" -DPython3_EXECUTABLE="$py"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
  cmake --build "$out/build" --target a733-memtest -j12
"$py" -B apps/memtest/probe-input.py --output "$out/input/contract.bin"
"$py" -B tools/board.py check "$out/build/a733-memtest.elf" \
  --kind probe --input "$out/input/contract.bin" --evidence "$out/admission"
```

`check` prints JSON with `admitted: true`, `physical_access: false` and fresh
session identities. `probe-input.py` defaults to an 18-second budget for
data-line, address-line and page-signature checks (pass `--march` for full-map
March C- with a 150-second ceiling). For follow-up March runs, generate the
contract with `apps/memtest/check.py prepare` from the prior run log so
failed-run exclusions are never discarded.

After review, submit the admitted image on the qualified port. Set
`REFERENCE` to the tracked hardware comparison and heading (`docs/path.md#anchor`).

```sh
"$py" -B tools/board.py submit "$out/build/a733-memtest.elf" --port "$PORT" \
  --kind probe --input "$out/input/contract.bin" --worker memtest --wait \
  --reference "$REFERENCE" --hypothesis 'The selected pages retain their address signatures'
```

Verify the returned `output.bin` with `apps/memtest/check.py verify --result
OUTPUT --contract CONTRACT`. A static-OFF or admission refusal leaves a first
fault and triggers a watchdog reset, which requires a concrete fix before
rerunning.

## Replace parking only where hardware can retire

- **PWM probes.** Stop the owned channel, wait for the driver's stopped state,
  mask and acknowledge its interrupt, and restore shared pin and clock
  ownership before calling `sunstone_probe_complete`. Leaving an active
  waveform or only clearing a DMA request fails quiescence.
- **Single-core crypto probes.** Prove engine drain, retire DMA and IRQ
  ownership and restore the custom monitor's security and interrupt state
  through a dedicated adapter rather than copying the common monitor adapter.
- **Non-retirable hardware.** If a device lacks a source-backed, host-tested
  finite stop and requires board power removal, mark it with
  `SUNSTONE_PROBE_POWER_REMOVAL` instead of `SUNSTONE_PROBE_RETURNABLE`. Host
  admission refuses that flag so watchdog resets are never mistaken for proven
  device retirement.
