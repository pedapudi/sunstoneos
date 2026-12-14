# Bounded native USB observation with ROM return

This is the README of `apps/usb-returning` as it stood when the image was deleted on 2026-12-13 with the board
session; the OS USB0 service (`apps/os/usb0.c`) now carries results on every boot. Paths to `apps/usb-returning` name
files that are in git history only.

This diagnostic runs the production PMIC and USB providers as two FreeRTOS tasks on the accepted returning single-core platform. It takes over an admitted ROM USB0 PIO lifetime, enumerates a vendor interface, copies a 40-byte response, and returns through the existing secure monitor. It initializes no GPU or NPU hardware. Software checks pass; physical enumeration, transfers and return for this composition remain unqualified.

The native observation ends 1.4 seconds after application setup begins. Provider ownership remains live for 1.8 seconds, allowing PMIC parking and the 150 ms detach interval before the unchanged monitor's two-second deadline. The short observation window may produce a controlled negative before the host can connect. That result does not admit a retry.

The host sends the four bytes `USB?` to bulk OUT endpoint `0x02`. Bulk IN endpoint `0x81` returns five little-endian 64-bit words: magic `0x3154455253425355`, input generation, status 1, USB preparation step, and PMIC stage. Native success requires the IN completion callback to account for all 40 copied bytes. This response length avoids TinyUSB's trailing zero-length packet behavior at 64-byte and 512-byte packet boundaries. Host success also requires matching generation, native outcome 0, received count 1, sent count 40, transferred count 40, quiescence 1, and a responsive new ROM instance.

After observation, the USB task requests PMIC parking and waits for its acknowledgment. It requires idle PMIC request slots, no rail borrows, no retained provider fault, and unheld register/I2C mutexes. It checks USB interrupts disabled and inactive, stops native USB polling, masks controller endpoint/bus/DMA/interface interrupt enables, removes soft-connect with one 8-bit store of PCTL, and waits 150 ms. Final checks include soft-connect clear, pending interrupts clear and all sixteen internal DMA channel start bits clear. Controller W1C status bits are preserved. The USB task performs no further TinyUSB work after starting shutdown.

Outcome 0 means the native response completed. Outcome 1 means observation expired without completing that response. Both normal outcomes publish `COMPLETE native USB bounded observation` only after quiescence and exit with platform status 0. Provider, malformed-request, transfer-accounting and shutdown faults exit with status 1 and omit that marker. A monitor timeout or controlled negative does not establish successful USB operation. Clock, rail, pin, provider and buffer ownership stays retained through CPU reset; there is no resource-release or restoration API.

## Source-backed return and its limits

The reused monitor writes the reset-vector base address, RVBAR, as `0x20` and requests an AArch32 warm reset with RMR=2. Address `0x20` is the captured secure ROM's forced-FEL entry. The captured path reaches dispatcher `0x2514`; instructions at `0x2580` and `0x1061c` enter nonsecure ROM at `0x17000`.

For the matched nonsecure ROM with USB selector zero at `0xf355c`, offsets `0x5a8` through `0x5bc` select USB0. Offset `0x2498` calls initialization at `0xa20`. That sequence asserts device reset and disables its gate at `0x948`, asserts PHY reset at `0x9a8`, then releases device reset and enables its gate at `0x968`. Setup at `0x1cf0` initializes PHY, endpoint FIFOs and connection. Return therefore uses ROM initialization of USB0; it does not restore saved endpoint registers.

The secure ROM binary has SHA-256 `a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa`. Its disassembly is `~/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.dis`. The separate `sources/brom/fixs-brom.dis` does not match that captured implementation. The nonsecure ROM has SHA-256 `95be69c916846a8259578565f3193a6b9ab0625294d5374f3dc6c2f667fc6169`. See [ROM takeover provenance](../usb-platform.md#rom-transfer-provenance-required-for-takeover) for transfer and DMA anchors.

The reviewed ROM and TinyUSB paths transfer USB data through CPU FIFO copies without enabling DMA. Interrupt masking and disconnect do not establish DMA drain. Clear channel start bits support return only when the entire inherited and native USB lifetime is known to have used PIO. External DMA exclusion and completed earlier DMA remain separate physical prerequisites. A secure-monitor timeout can interrupt a PIO copy without leaving a USB engine accessing application RAM, but it does not establish clean shutdown or completed transport.

The existing patched TinyUSB implementation is reused byte-for-byte from `gpu-transport-only-20261018`. Its actual configuration is `platform/a733-storage-update/tusb_config.h`: no TinyUSB OS layer, 2048-byte vendor FIFOs, high-speed PIO and four task events per run. The image recompiles its native USB provider against the returning platform's FreeRTOS configuration. It reuses accepted monitor, platform, kernel, PMIC, clock, rail and pin objects from `pmic-provider-probe-20261018`. Source snapshots, tool identities and object hashes remain in the evidence directory.

## Initialization failure records and provider contention

The first supervised image returned to ROM as `003:063` with monitor status 1 before TinyUSB initialization. Its log reported USB preparation step 5, PMIC stage 4 and USB platform stage 19. Step 5 follows matching and reaping all four PMIC supply snapshots; PMIC stage 4 is READY. Platform stage 19 is FAULTED, which overwrote the original failing stage. The old report cannot establish which platform predicate failed or whether takeover MMIO occurred. Its SMC64 exception and return address identify an explicit `platform_exit(1)` call. The recorded FAR is not a failed MMIO address for that SMC. Evidence is `~/.cache/sunstoneos/evidence/usb-returning-20261018/physical/runtime/`.

The diagnostic image with first-fault reporting returned as `003:071` with
status1. It recorded a value mismatch in ROM_CHECK at `USB0+0x40`: mask`0x700`,
expected0, observed`0x00029940`, with zero USB platform write attempts or
completions. PMIC readiness and all four supply snapshots had passed. This
word contains DEVCTL`0x99`: B-device and valid VBUS with SESSION set, while
HOSTREQ and HOSTMODE are clear. The pinned BSP field definitions and matched
ROM's BDEVICE/VBUS predicate support this inherited device state. SESSION is
not a DMA-active flag. The ROM takeover now requires BDEVICE and rejects
HOSTREQ/HOSTMODE while allowing SESSION. Detached-core and final client
checks also allow SESSION and reject both host controls. All sixteen internal
DMA checks, PIO-history requirements, retained ownership and bounded cleanup
remain in force. The failed predicate preceded the DMA loop, so that attempt
did not observe those sixteen channels or qualify later takeover/cleanup.
PMIC and pin activity is separate from the zero USB platform write count.
Evidence is `~/.cache/sunstoneos/evidence/usb-first-fault-20261018/physical-064/runtime/`.

The rank 9 image of 2026-10-23, which contains that correction, returned to
ROM on port 3-3 with status 1. It passed ROM_CHECK and the interrupt
masking, and recorded a value mismatch in ROM_DISCONNECT (stage `0x16`) at
`USB0+0x40`: mask `0x40`, expected 0, observed `0x00029940`, with three
write attempts and completions. Its 32-bit store of `0x00029900` completed,
and the readback still had SoftConn (PCTL bit 6) set. The pinned BSP,
TinyUSB and the matched ROM write PCTL with 8-bit stores. The native
adapter now writes PCTL with one byte store; the provider starts the 150 ms
disconnect interval at the first read with SoftConn clear and checks the bit
again before the device reset. The admission rule also refuses VEND0 DMA
request selection.
[USB0 takeover from the boot ROM's device session](../designs/usb-session-takeover.md)
gives the decoding, the rule and its sources. Evidence is
`~/.cache/sunstoneos/evidence/board-session-20261023/port-3-3/r9-v2-usb/`.

On 2026-10-24 the image with the byte store (`rank-9-usb-v3/`) passed on
port 3-3: SoftConn cleared, the OUT/IN exchange completed with received 1
and sent 40, the USB task quiesced and the monitor returned to the ROM, with
`native_usb.functional_success` true. Evidence is
`~/.cache/sunstoneos/evidence/board-session-20261023/port-3-3/r9-v3-usb/`.


The current provider preserves the first failed condition before entering FAULTED. The error log copies its original stage, check kind, address, mask, expected value, observation-valid flag, existing observed value, callback result and write counters. It performs no diagnostic MMIO. `USB_FAULT_WROTE` is the legacy attempted-write flag. `USB_FAULT_WRITES_ATTEMPTED` counts write callbacks attempted; `USB_FAULT_WRITES_COMPLETED` counts successful callbacks. Neither proves engine completion or bus drain. A time failure reports the last good time, the existing callback's sample and the deadline; the sample is valid only when its callback result is 1.

The numeric `USB_FAULT_KIND` identifies the following conditions:

| Kind | Condition |
| --- | --- |
| 0 | No platform fault recorded |
| 1 | Time callback failure, regression or deadline; compare callback result, last time, sample and deadline |
| 2, 3 | Read or write callback failure |
| 4 | Register value failed the recorded mask and expected value |
| 5, 6 | Clock acquisition or clock token check failed |
| 7, 8 | Authority callback or register-lock entry failed |
| 9 | Oscillator/PLL reference did not decode to 24 MHz; observation is the raw PLL word |
| 10 | PERI0 multiplier is outside the admitted range 53 through 105 |
| 11 | PERI0 rate equation failed; observation is the raw PLL word and expected is the requested parent MHz |
| 12 | USB reference gate/selector is outside the admitted selectors 0 and 1 |
| 13 | Direct oscillator selection does not supply 24 MHz; observation is the raw oscillator word |
| 14 | Required wait cannot fit before the deadline |
| 15 | Metadata BUSY followed a successful write in the same poll; partial state stays retained |
| 16 | Remaining stage-level failure without a more specific record |

For write callback failures, expected contains the complete attempted write word and observed contains its existing pre-write value. `USB_IO_DENIAL` distinguishes live-session, task, mutex, provider-health and native-adapter refusals. `USB_PROVIDER_DENIAL` identifies the failed live/task/retained-lock/rail-index/clock-owner/rail-owner check, or the clock, rail or PMIC provider. `USB_PROVIDER_RESULT` preserves that provider's result code. These fields separate an authority or metadata refusal from native MMIO-guard rejection.

A focused execution of the frozen old callback demonstrates a separate contract defect. PMIC metadata BUSY returns without MMIO, but the old native callback returned the same zero used for I/O failure. The platform then permanently faulted. This demonstrates a software defect; it does not identify the physical attempt's cause.

Native callbacks now return `A733_USB_PLATFORM_IO_BUSY` only when metadata contention prevented every MMIO access in that callback. A platform poll releases its mutex and retries the unchanged stage only when that poll completed no write callback. The provider whitelist contains no read-to-clear registers. BUSY after a successful write remains retained, preventing replay of partial reset or write sequences. All ownership checks remain required. The correction adds no scheduler or CPU mechanism.

Thirteen focused cases execute actual native callbacks, PMIC live/BUSY handling, platform polling, MMIO guards and fault serialization. They cover read/write BUSY, resumption, BUSY before and after writes, provider/context/I/O/value/deadline failures, and preservation of authority denial before a later time failure. The scheduler, mutex, clock/rail health and register effects are modeled. Evidence is `~/.cache/sunstoneos/evidence/usb-first-fault-20261018/`. Provider structures grew; rebuild consuming images and preserve matching source, object and image identities. The corrected image has no physical qualification. The later cold reconnect ended the failed image's powered lifetime; any next attempt needs fresh DDR, clock, ownership and recovery admission.

## Build and focused checks

Run from the repository root. `--platform-build DIR` names a central CMake build whose `a733-power-probe` target supplies the platform; platform and providers are compiled from the current tree, and the five accepted TinyUSB objects are reused after their header closures match it:

```sh
python3 apps/usb-returning/build.py --platform-build /absolute/central-build --evidence /absolute/new/usb-evidence
PYTHONDONTWRITEBYTECODE=1 ~/.cache/sunstoneos/venv/bin/python apps/usb-returning/check.py --evidence /absolute/new/usb-evidence
PYTHONDONTWRITEBYTECODE=1 ~/.cache/sunstoneos/venv/bin/python apps/usb-returning/host-check.py --evidence /absolute/new/usb-evidence
```

`--baseline DIR` only reproduces the 2026-10-18 evidence from its accepted provider objects; current provider headers make it refuse. The builder requires one of the two options.

The central `monitor.c` object has instructions that no board run has executed. For a board image, add `--base-monitor OBJ --base-bundle DIR --base-run SESSION_DIR`: the image then links the base kernel check's monitor object, built with the monitor's counter option. The builder refuses unless OBJ's SHA-256 matches the monitor object in DIR's `equivalence.json`, that record names DIR's image, and SESSION_DIR records a passing board run of DIR's `probe.bin`. `checks/board-bundles-apps.py --usb` writes OBJ as `base/objects/monitor-image.obj` of its output.

Twenty-seven linked cases execute actual input copying, task construction, production provider/resource constructors, response accounting, and native shutdown MMIO guards. Nineteen take their configuration from an existing session producer's retained board fields. Eight run the actual provider ROM takeover and native callbacks from the 2026-10-23 port 3-3 input, clock capture and observed USB0 word. One of them runs the image refused that day and must reproduce its fault record; the others run the built image: takeover to PREPARED, refusal at the deadline when SoftConn never clears, and five admission refusals. In the register model a 32-bit store to USB0+0x40 leaves PCTL unchanged and an 8-bit store replaces it. Scheduler behavior, TinyUSB FIFO events and register effects are modeled. Twenty-four host cases check one-attempt capture, disappearance, early admission cutoff, transport failure, result consistency, the 2026-10-23 refusal record and the kernel runner's lock/deadline integration. Earlier passing provider and TinyUSB checks are reused. These checks establish no physical operation.

The diagnostic input producer reads existing board-configuration JSON fields `fabric`, `fabric_hz`, `usb_supply_uv` and `pmic_expected`. The first three contain 3, 3 and 4 unsigned words; the last contains two three-word pin configurations. It emits a 96-byte diagnostic input with an explicit generation. This input carries configuration, not physical authority. The checker-generated fixture is not a board admission record.

```sh
python3 apps/usb-returning/prepare.py --config BOARD_CONFIG.json --generation GENERATION --output INPUT.bin
```

## Coordinator physical prerequisites and one attempt

Only the coordinator operates the board. Before admission, establish the selected physical port/current identity, reconnect permissions, contiguous DDR evidence, current launcher/cache survey, secondaries OFF, complete linker-owned RAM preservation, and the monitor's existing GIC/timer ownership. Establish exclusive USB0/PHY/reference/CCU and PMIC/pin/rail ownership, accessible Device mappings, settled supplies matching the configuration, disabled/nonactive USB INTIDs 188 through 190, and absence of other controller or firmware writers. Match both ROM hashes and selector zero. Review the actual powered-lifetime command history for PIO-only USB and establish external DMA exclusion/drain separately. Preserve both microSD cards. Record a supervised manual power-removal recovery plan.

The image owns DRAM from `0x41000000` through `0x41044abf`, including BSS and stacks. Preserve the page-rounded interval through `0x41044fff`, the result region at `0x42000000`, and the 96-byte input at `0x43000000`.

Freeze the image, 96-byte input, host tool and evidence before the attempt. Use the frozen USB runner with the same admission arguments as the accepted kernel runner, plus these arguments:

```sh
SUNSTONE_USB_PORT=PORT ~/.cache/sunstoneos/venv/bin/python EVIDENCE/host/tools/check-a733-usb-returning.py \
  --fel FEL --image EVIDENCE/probe.bin --ram-input INPUT.bin --evidence RUN_DIRECTORY \
  --expect 'COMPLETE native USB bounded observation' --return-timeout 5 \
  --ddr-evidence DDR_SESSION --platform-survey CURRENT_SURVEY
```

Supply each intervening successful return through `--warm-return`. The runner retains the existing port lock and launch/admission/failure handling. Its observation clock starts before reset64. It admits a new native request only during the first 1.05 seconds and makes one OUT request followed by one IN request, each with a maximum 100 ms timeout. Metadata observation ends by 1.65 seconds and consumes the existing total return deadline. Native absence or late enumeration sends no protocol request and preserves the controlled negative result. A transport failure stops device requests and retains ownership for coordinator recovery. PyUSB handles stay referenced on failure; successful cleanup waits until the old native instance has detached and responsive ROM return is established.

Keep the native log, copied response, input identity and ROM-return result. Functional USB success requires `native_usb.functional_success=true` in the runner's session record. A kernel completion marker alone establishes only the reported bounded outcome and normal monitor return. Stop after the first failure or disappearance; do not automatically reset, reload, reconnect or repeat the test.
