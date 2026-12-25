# Prepare protected watchdog enable and expiry trials

**Status: deferred.** No standalone SRAM watchdog reset trial is currently
scheduled because the required physical `BOOT`-to-`GND` wire bridge is
unavailable and USB power-control automation is paused. This preserved procedure
does not block unrelated software development or separately reviewed supervised
RAM-only runs.

The isolated Static RAM (SRAM) watchdog diagnostic implements two separate
phases (enable/disarm and expiry). Its instruction-model and host-protocol
checks passed on the host, while neither phase has run on physical hardware.
The earlier configuration-and-restoration check remains valid without needing
repetition.

Before running either phase on a board, the coordinator must confirm a stable
`BOOT`-to-`GND` bridge (holding the FEL boot pin low across reset) and obtain a
passing [physical input inspection](../tools/check-fel-input.py). Keep the
bridge attached throughout both phases and any reset. The
[board wiring record](board-wiring.md) identifies those pads. Sampling the pin
low confirms its level at the moment of sampling while leaving continuity
across reset to physical confirmation.

## Execute one explicitly selected phase

Build the isolated diagnostic image from its pinned sources.

```sh
bash tools/build-watchdog-expiry.sh
```

The script compiles with Clang 21 and the cached linker into
`~/.cache/sunstoneos/build/watchdog-expiry` (overridable via
`SUNSTONE_WATCHDOG_BUILD`). The flat binary is 1,388 bytes with no static data
or `.bss` and SHA-256
`fe0735093d01cdf115cc9e605c2e18f64d2bd65042526d66c33348148e388993`. The host
harness accepts only those exact bytes, the pinned FEL binary, and the captured
physical Read-Only Memory (ROM) image identified in [watchdog.md](watchdog.md).

After reviewing a queue proposal, the coordinator runs the enable/disarm phase
first.

```sh
python3 tools/check-watchdog-expiry.py --phase arm-disarm \
  --confirm-bridge-stable \
  --input-evidence /absolute/path/fel-input/run.json \
  --fel "$HOME/.cache/sunstoneos/build/sunxi-a733/sunxi-fel" \
  --rom "$HOME/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.bin" \
  --evidence /absolute/path/watchdog-arm-disarm
```

This phase sets up ROM redirection, selects a 4 s watchdog interval, enables
and feeds Watchdog Timer 0 (WDT0), then immediately disables WDT0 and restores
all saved registers. The harness checks the diagnostic result, saved registers,
and SRAM restoration. Because a failed disable could still trigger expiry, the
`BOOT`-to-`GND` bridge is required for this phase as well.

The expiry phase requires the passing enable/disarm record from the exact same
image and live USB instance.

```sh
python3 tools/check-watchdog-expiry.py --phase expiry \
  --confirm-bridge-stable \
  --input-evidence /absolute/path/fel-input/run.json \
  --arm-disarm-evidence /absolute/path/watchdog-arm-disarm/run.json \
  --fel "$HOME/.cache/sunstoneos/build/sunxi-a733/sunxi-fel" \
  --rom "$HOME/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.bin" \
  --evidence /absolute/path/watchdog-expiry
```

The diagnostic enables the 4 s interval and enters an infinite branch with
asynchronous aborts, Interrupt Request (IRQ), and Fast Interrupt Request (FIQ)
masked, issuing no further feed or software reset so the hardware timer must
reset the SoC. The host waits up to 20 s for a distinct accessible ROM instance
on the same USB port and sends zero requests to the prior instance during that
wait.

After reconnection, the runner verifies the A733 identity and key physical ROM
bytes, recording host elapsed time and post-reset registers. Its 2–20 s
acceptance window (covering ROM initialization and USB enumeration) filters out
an immediate unexpected restart or a missing return and serves as a liveness
window rather than a watchdog clock measurement.

A passing run establishes protected reset and live ROM recovery under those
conditions. Because the diagnostic lives in SRAM that the ROM clears on reset,
and because the A733 lacks a qualified hardware reset-cause register
([watchdog-reset-evidence.md](watchdog-reset-evidence.md)), this run alone
cannot prove that watchdog expiry caused the reset or that recovery works
during a stalled peripheral bus transaction. Treat DDR as uninitialized after
reset.

## Preserve ownership and host backups

The runner acquires `/tmp/sunstoneos-a733-<USB-port>.lock`, checks host USB
health, requires the port's reconnect access rule, and refuses quarantined
instances. It verifies the ROM reset prefix and boot-input routine against the
physical ROM capture before execution. Both phases reserve the shared USB
re-enumeration budget because a failed disable can trigger a reset, while a
clean enable/disarm records zero resets. Workers submit proposals, and only the
coordinator executes either phase.

Before altering SRAM or registers, the harness saves SRAM to host files,
records initial registers, and flushes both backups and an execution-intent
record to disk before sending the single execute command. Each request carries
a nonzero random nonce and its bitwise complement, and the SRAM entry accepts
only the diagnostic magic, a valid command, and a matching nonce pair. The
nonce correlates the request with the run and provides no cryptographic
authentication.

Both phases refuse an already-enabled watchdog, an active CPU redirect, or an
active alternate ROM dispatcher. The host checks the `BOOT` pin immediately
before launch, and the SRAM diagnostic samples it four times before arming.
The diagnostic installs the ROM entry before activating its redirect flag and
verifies the reset policy before enabling WDT0.

Enable/disarm restores the original watchdog mode, configuration, reset output,
bootloader Real-Time Clock (RTC) flag, and CPU redirect entry. If disabling
WDT0 fails, the diagnostic keeps the redirect intact so recovery remains
available. When returning normally, the SRAM wrapper restores the FEL caller's
registers, stack pointer, and Current Program Status Register (`CPSR`).

Once a distinct ROM instance enumerates after expiry, the harness reads the
returned registers first and refuses restoration if WDT0 is still enabled, the
alternate dispatcher changed, or the CPU redirect shows an unexpected owner.
For recognized state, it clears and verifies the redirect flag before restoring
the entry address, watchdog policy, and saved bootloader RTC flag, then
verifies every restored register. Reset retention of those registers is treated
as a physical observation to measure rather than an assumed guarantee.

The harness saves and restores the fresh ROM instance's own SRAM around helper
calls and never overwrites a fresh ROM session with SRAM from an earlier
instance. Neither phase touches DDR or storage, and neither writes an extra RTC
word as a result marker.

Any failed USB transaction, unexpected disappearance, failed acceptance check,
or unknown restoration state halts the run immediately. The runner saves the
failure record and quarantines any instance whose state may have changed,
issuing zero automatic cleanup requests or retries. Inspect saved state and
live host processes before releasing a queue claim, because a host timeout does
not prove that the board or watchdog stopped.

## Focused checks cover instructions and host request boundaries

The one-off instruction-model and host-protocol check scripts used to verify
this diagnostic have been retired, with their recorded results preserved under
`~/.cache/sunstoneos/evidence/watchdog-expiry-20261016/` and referenced in
[buses-rtc.md](status/buses-rtc.md) (`buses-rtc-watchdog-fel-return`).

The instruction model passed 15 cases covering enable/disarm, the masked expiry
wait, invalid requests, pre-existing owners, a high `BOOT` pin, ignored
writes, failed restoration, caller register preservation, and stack guards. It
modeled keyed Memory-Mapped I/O (MMIO) writes without modeling a physical
watchdog clock, reset, register retention, USB, or a stalled bus.

The host-protocol model passed both phase paths, upload corruption, injected
failures on each of the seven host requests (confirming zero subsequent
requests, single execution, and prior durable-intent logging), redirect
restoration order, ownership refusal, same-instance prerequisite checks, and
two main-runner fake-transport fault cases verifying budget reservation,
failure persistence, and quarantine. Those host checks modeled transport
callbacks and did not exercise physical FEL transactions or real resets.

An initial instruction-model assertion that treated a feed write as proof of
enabling even when the enable write was ignored was corrected and rerun against
the unchanged 1,388-byte binary. Unrelated configuration, kernel, mimus, NPU,
GPU, and performance suites were not repeated for that audit.
