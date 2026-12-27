# Run and queue A733 images

`tools/board.py` owns each physical Orange Pi Zero 3W board from USB identity
checking through result capture and recovery. Workers build images, run offline
checks (`board.py check`) and submit frozen jobs without opening USB. The
coordinator runs the queue daemon (`board.py serve`), which runs at most one
job per port (`3-1` and `3-3` concurrently) under each port's `board_lock`.

`tools/board_readme.py --manifest BUILD_MANIFEST --image IMAGE_ELF` generates
a run README from a build manifest. Examples below abbreviate the runner command as `$board`.

```sh
board="$HOME/.cache/sunstoneos/venv/bin/python3 -B tools/board.py"
$board serve
```

## Choose the DRAM mode

Every run resets the board and reinitializes DRAM from its training record
before uploading, so DRAM residue from an earlier run never carries over.

- **Development mode (default).** Skips full DRAM save, restore and readback
  while keeping every retirement check (CPU/NPU reports, output capture, RTC
  breadcrumbs, WDT0 handling and USB checks). The pre-launch rail helper still
  saves and restores its own ~0.3 MB footprint. Results record
  `dram_mode: "development"`, `dram_unsaved: true`, `dram_restored: false` and
  never quarantine for DRAM ownership (transport faults, unproven retirement
  and `no-return` still quarantine).
- **Preserved mode (`--preserve-dram`).** Allowed only for standalone returning
  probes (refused for native OS bench runs, which end in a system reset). Use
  it only when proving DRAM preservation itself, exercising the save/restore
  path, carrying DRAM state into a second launch or when requested by the
  coordinator. Preserving 27.3 MB across seven regions added ~148 s (~47 s
  backup + ~101 s restore/verify at ~0.55 MB/s, measured 2026-11-01).

## Submit a frozen image and hypothesis

```sh
$board submit /absolute/image.elf --kind cpu-return --port any \
  --no-wait --worker cpu-integration \
  --hypothesis 'Both CPU clusters reach the reviewed operating points' \
  --reference docs/cpu-clock.md#operating-points-come-from-the-26-mhz-table-columns
$board status
$board watch
```

Every submission requires `--reference PATH#ANCHOR`, naming a tracked `docs/`
file and GitHub heading slug that derives the vendor sequence and code diff.
Reuse the established comparison until the sequence or its assumptions
change. Predict an observable result in `--hypothesis`. Isolate one variable
when diagnosing a fault. Test combinations when the claim is integration.
Read-only register probes may pass `--reference none --approved-by coordinator
--reference-reason TEXT`.

`submit` freezes the image, inputs and optional `--decoder` under
`~/.cache/sunstoneos/board-queue/` (`--queue DIR` isolates a queue), storing
images and inputs deduplicated by SHA-256 via read-only hard links in `images/`
(`tools/board_image_store.py verify` / `fold [--apply]`). By default `submit`
waits and prints `result.json`'s path (`--no-wait` returns immediately). Pass
`--wait` to print outcome, stage, first failure and decoded summary and mirror
pass/fail in the exit code. `status` shows active, queued and the last 20
completed entries per port, while `ledger.jsonl` appends every state transition.

### Retain board evidence

Queued development runs stage upload segments, the bench volume and
readbacks in RAM when space permits. A clean return saves their sizes,
addresses and hashes in `run/transfers.json`. Verification still compares
the uploaded bytes or their digests. The runner keeps the original image,
inputs, measurements and device state. It saves transfer files on failure.
If that copy fails, `transfer_error` identifies the RAM directory.

Use `--keep-transfers` when you need the files even after a crash.
Direct runs, storage writes, DRAM preservation and card recovery already
use disk. A host reboot loses any remaining RAM files.

For older runs, review `python3 tools/board_image_store.py compact`.
Add `--keep ID` for each investigation in progress. Repeat the command
with the same exclusions and `--apply --expect DIGEST` using the printed
digest. The queue must be idle. Only archived runs with an explicit pass
and no contrary verdict in current main evidence qualify. The tool keeps
recent history, probes and all historical readbacks. It records hashes
and sizes before removing generated launch segments and volumes.

### Time budget in the hypothesis

Reuse a measured budget for a matching run. Recalculate when deadlines,
stages or inputs change materially. Include worst observed stage times and
upload size (image segments plus used clusters of the bench volume,
written and verified inside `launch` before `--run-seconds` starts).

| Stage or term | Dev run on 3-3 (2026-11-13) | Port 3-1, 87 `cpu-return` runs: median, worst |
| --- | --- | --- |
| `reset` | 4.8 s | 5.99 s, 16.68 s (`1794737603260902304-932612d9`) |
| `rails` (helper) | 3.3 s (1.6 s pre-OS) | 4.47 s, 15.90 s (`1794709523506388744-2c14e520`) |
| `dram` | 2.2 s | 2.14 s, 17.43 s (`1794709523506388744-2c14e520`) |
| `prepare` / `capture` / `identity` | ~0.8 s combined | 0.71 / 0.56 / 0.10 s median, 1.62 / 2.78 / 1.36 s worst |
| `launch` (image segments) | ~7 s (2 MB) | ~5 s (1.2 MB OS image) |
| `launch` (bench volume) | ~1.92 s/MB (`digest`) or ~3.6 s/MB (`readback`) plus 0.4 MB radio FW + 0.26 MB FAT | |

### Build, package, submit and wait

Run [offline preparation](#launch-an-os-image-on-the-bench) for a changed
image, input, decoder or launch plan. Reuse that preparation only while the
package and captured state match. Freezing files does not exercise all the
preparation steps. Submit with `--no-wait` when independent work remains.

```sh
python3 tools/configure.py SRC BUILD -DSUNSTONE_A733_OS=ON ...
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build BUILD --target sunstone-a733-os -j8
python3 tools/board.py submit BUILD/sunstone-a733-os.elf --kind cpu-return --port any --worker NAME \
  --input model.nb=IN0 --input IN1 [--decoder FILE] --hypothesis TEXT --reference PATH#ANCHOR --wait
```

Each `--input [NAME=]PATH` appears as `/input/NAME` on the bench volume (or
use `--decode-application` so the application's `host.py` `inputs()` supplies
inputs, such as `/input/data` for `hello-compute`, whose result is `<IIQ`
Adler-32, zero, length, and whose second input `block` exercises `reboot usb`
reclaim). The runner checks frozen SHA-256 hashes at claim. A successful
return alone cannot establish the application result. The coordinator
compares it with the prediction and records the conclusion via [`tools/evidence.py add`](evidence.md#recording-a-result).

## Resident completion test

`--lifetime resident` expects an OS image to keep serving until reclaimed with
`reboot usb` (at result completion or `--run-seconds`) rather than exiting on
its own. It refuses `--preserve-dram` because the expected EL3 system reset
(`WDT_SRST_REG`) loses DRAM. The observation bound is `--run-seconds` + 16 s
backup watchdog + 10 s margin.

A clean bench stop requires the run's RTC tag, an EL3 core-0 stop crumb
(stage `0x0111`, value `0x6003` — status 6, `REBOOT_USB`, no overrun, faulted
owner or unparked core), disarmed WDT0, GP2 request or card-gate record, no
fault record and no cleanup error. A WDT0 expiry fails the run with its RTC
breadcrumbs preserved. [Resident FEL entry](designs/resident-fel.md) accepts
the same dynamic-OFF state as returning entry.

## Deliver a Wi-Fi credential

`--wifi NAME` delivers a credential stored via `tools/wifi-credential.py`
([wifi-credentials.md](wifi-credentials.md)) without ever writing the password
into the queue or bench volume archive.

- `submit` checks directory mode `0700`, file mode `0600` and user ownership,
  storing only `options.wifi` (private queue files) and an 8-byte HMAC-SHA256
  fingerprint of the Pairwise Master Key (PMK) in evidence. Any mode change or
  fingerprint drift at claim or launch refuses the run (`refused-before-launch`)
  naming the file only as "for the --wifi name".
- Images must link `os_wifi_card_load`. The bench volume reserves 260 zero
  bytes at `/sunstone/wifi/network`, and at launch the runner streams
  `card_file` bytes from an anonymous memory file directly into that cluster,
  verifies readback in memory and zeroes the host copy (`wifi_delivered`).
- On every exit, the runner verifies or overwrites the cluster with zeros
  (`credential_wipe`: `wiped-by-os` or `zeroed-by-runner`). If wiping fails, a
  marker under `credential-residue/` blocks the port's next credential run until
  a zero write succeeds. Associating radio stages (`--radio-stage-limit` 5–8)
  require `--wifi` on bench runs.

## Launch an OS image on the bench

Use `check` with captured board words to prepare an OS image without opening
USB. The following example uses the hello-compute decoder and its default
1 MiB input. Supply the same image, kind and decoder options to `submit`.

```sh
$board check BUILD/sunstone-a733-os-hello.elf --kind cpu-return \
  --decode-application --state "$HOME/.cache/sunstoneos/board-words.json" \
  --evidence DIR
```

For a different application, select its ELF and kind explicitly. Repeated
`--input` options replace the decoder's default inputs in command-line order.
The offline check and the locked runner use the same upload plan
(`tools/board_images.py` `bench_plan`).

| Address | Upload | Notes |
| --- | --- | --- |
| `PT_LOAD` addresses | Image load segments | `tools/check-a733-smp.py` `image_parts` |
| Volume base | `volume.bin` (used clusters) | [The bench volume](#the-bench-volume) |
| `0x42000000` | 16 KiB zeros | Result page |
| `0x42004000` | `contract.bin` (4 KiB) | 224-byte `struct a733_smp_contract` |
| `0x52d00` | 8 bytes zeros | Launcher report word |
| `0x52000` | `launch.bin` (<= `0xc00` B) | `apps/os/bench-launch.c` + `launch.S` |

The 224-byte version-3 contract (`platform/a733-smp-cached/boot.h`) carries a
random odd 62-bit epoch (low 16 bits tag RTC breadcrumbs), generation, lease,
`inverse_generation`, 32-byte build ID, `boot_source = 2` (bench),
`volume_base`, `volume_bytes` and either zeros or the admitted microSD CID
(four 32-bit words) plus 64-bit sector count when `--storage-write` is
approved (for images linking `ss_card_open`).

The runner arms WDT0 in mode `0x41` (4 s reset, config 1, output 2) and runs
`exe 0x52000` in AArch32 on CPU0. The launcher verifies `CNTFRQ` (0 or 24 MHz),
unpublished contract, clear FEL/redirect/GP2 words (`0x070501c0`, `0x070501c4`,
`0x070501d4`, `0x07090108`), and armed WDT0, restarts WDT0 (`0x14af` to
`0x0205000c`), populates `armed_at`, `startup_deadline`, `diagnostic_deadline`
(`UINT64_MAX`) and `expires_at` (`+4 s`), publishes `A733_OS_CONTRACT_MAGIC`,
sets `RVBAR = 0x41000000`, checks reset occurs within 1 ms, writes `9` to the
report word and warm-resets into EL3 AArch64 (`checks/board-runner.py`
`bench_launcher_cases`). Any refusal writes step `1`–`8` and parks for WDT0.
Images linking USB host entry points (`USB_HOST_ENTRY_POINTS`) require
`--approved-by coordinator`.

## The bench volume

`tools/fat32_image.py` builds an in-memory MBR + single-FAT FAT32 partition
(`0x0c` at sector 1) holding `/input/NAME`, `/output`, optional
`/sunstone/wifi/network` (260 zero bytes) and `/sunstone/firmware/radio-profile.bin`
plus the four pinned radio firmware blobs when linked. Default size is file bytes plus a 32 MiB output margin rounded up to 2 MiB
(at least 65,541 512-byte clusters, ~33 MB, overridden with even `--volume-mib N`). Free clusters cost DRAM
only and are never uploaded. `tools/memory_layout.py` places the volume at the
lowest non-overlapping 2 MiB-aligned address below 4 GiB outside the image,
`0x41000000..0x42200000` and `0x47000000..0x47400000` (`checks/fat32-image.py`).

### Source revisions for a queued run

Each entry binds two detached Git checkouts (`tools/board_revisions.py` under
`sources/`). The `daemon` checkout owns board safety, USB, DRAM, watchdog,
rails, storage bounds, launchers, retirement validators and
`tools/board-policy-paths.txt`, while `run-PORT` holds the submitted commit
(application ABI headers and decoders).
Cleanliness is checked before and after every checkout move. To test an
unlanded branch touching a policy file after coordinator review, run
`board.py approve-policy REVISION --reason TEXT`, which records the reviewed
Git blob IDs in `policy-approvals.json` (any further edit or dirty file is
refused). The daemon still executes its own reviewed runner code.

### The daemon follows main between runs

Start `board.py serve` from the coordinator's `main` checkout (`daemon.json`).
When `main` advances and no entries are queued (including paused) or running,
the daemon takes the exclusive admission lock, re-execs on the new commit and
logs `daemon-reexec`. After a policy change, confirm the running revision
in `daemon.json` before relying on the new rules. Landing approval and
approval of unlanded policy bytes serve separate purposes.

### The recorded board words

For OS images, pass `--state FILE` to `board.py check`. The runner records
CPU, thermal and clock registers,
PF bank `0x02000040`/`48`/`70`, PL bank `0x07025340`/`48`, and NPU gates/PCK4
`0x070101ac`, `0x020025c0`, `0x020025e0`, `0x07064000`, `0x07064008`
in `~/.cache/sunstoneos/board-words.json`. The runner refreshes the file after
returning runs and when the NPU passes admission with its domain on.
The offline check validates the recorded values with `board_state.state_check`.
Identify the capture by source port, revision and digest when relying on it.
A shared filename alone cannot identify a board. Live admission still checks
the selected hardware. For a disposable check, put `--evidence` under a
private temporary directory with space for the bundle. Retain the report
and any files needed for diagnosis before releasing it.

## Board runs keep their timing while the gate runs

Four host mechanisms prevent integration gates from distorting board runs.

- **Priorities and sparse copies.** [`tools/host_priority.py`](../tools/host_priority.py)
  sets gates/landings to `nice +10` + idle I/O (`ionice -c3`) and the board
  runner/daemon to best-effort I/O level 0. `harness.copy_image` keeps sparse
  disk images sparse.
- **Selective journal `fsync`.** `board.py` (`fel_effects`) syncs `run.json`
  only before board-mutating operations (register writes outside `FEL_SRAM`
  `0x71000`/`0x74000..0xf3fff` or straddling boundaries, `exe`/`reset64`/`spl`,
  and the first DRAM write of an epoch) and once at run end, avoiding hundreds
  of shared-ext4 `fsync` stalls while keeping recovery durable.
- **FEL lock.** The runner holds `~/.cache/sunstoneos/board-fel.lock` during
  active FEL transfers (releasing it while the OS or card boots). Gates wait
  between steps (`gate_slots.wait_for_board`). Checks importing `board.py`
  redirect `board.CACHE` into their own output directory (`checks/gate-slots.py`).
- **Reserved xHCI CPU.** Gates exclude CPU 23 (`reserved_cpus` in
  `tools/gate-slots.json`), where the board's xHCI IRQ runs. Results record
  `/proc/pressure/{io,cpu,memory}` deltas (`host_pressure.start`/`end`).

## A run establishes its prerequisites

Use [queued submission](#submit-a-frozen-image-and-hypothesis) for
development. The daemon invokes `run` internally. Direct invocation bypasses
the queue. The runner records `run.json`, transfer details, results and
breadcrumbs. Before a normal RAM launch it verifies the A733 ROM bytes,
obtains a fresh FEL instance via 4 s WDT0 reset (treating transient sysfs
`ENODEV`/`ENOENT` during re-enumeration as absent,
`checks/usb-access-discover.py`), and initializes DRAM via `tools/run-ddr.py` (SID restore record from
`~/.cache/sunstoneos/ddr-records`, falling back to full training, overridden
with `--training-dir`, `--ddr-restore` and `--ddr-build`).

Before every OS launch, the runner ensures both CPU rails (DCDC3 and DCDC5)
are at 800 mV. When the pinned rail helper (`state.RAIL_HELPER`, bundle 33)
runs, the runner arms both WDT0 and `S_WDG` in mode `0xb1` (16 s crystal /
18.2 s RC), verifies the returned device node's kernel `statx` birth time is
under 14 s from arming (extending discovery by 30 s if udev permissions lag),
checks WDT0 armed and disarms both watchdogs.

### The rails before a launch

Before invoking the ~3.3 s rail helper, `Live.rails_at_target` reads S_TWI0
(left active by boot0) over FEL without touching R_CCU gates, pins or divisor.
It skips the helper (`rails.path: "read-only"`) only when `board_state.rails_bus_findings`
and `rails_value_findings` confirm open S_TWI0 on PL0/PL1 at 10–400 kHz idle,
boot CPU PLL/mux words, speed bin 4, 26 MHz DCXO, DCDC3/DCDC5 enabled (`0x10`
bits 2 and 4) and selectors `0x14`/`0x16` both equal to 30 (800 mV). Any other
result or TWI error runs the pinned helper (`rails.path: "helper"`).

## Verify uploads by digest

USB full-speed FEL moves ~0.56 MB/s each way. `--verify digest` (the default,
with `--verify readback` reading every byte back) writes each 4-byte-aligned,
non-overlapping DRAM upload once and hashes batches on the board with a
1,152-byte A32 SHA-256 helper ([`boot/a733/upload-digest.S`](../boot/a733/upload-digest.S))
at `0x52000` (request block `0x52800`, up to 34 ranges/batch, ~2 s/batch under
16 s WDT0 `0xb1`, falling back to readback if `ID_ISAR5.SHA2 == 0` or slower
than 0.55 MB/s). SRAM payloads, rail helpers, Wi-Fi credentials, probes,
first-stage recovery plans and `--preserve-dram` restorations always use full
readback.

Measured on port 3-3 (2026-11-13, helper 6.2–6.8 MB/s with I-cache off, ~1.92
vs ~3.54 s/MB, tested in `checks/upload-digest.py` and `checks/board-runner.py`).

| Run | DRAM upload | Mode | `launch` stage | Total |
| --- | --- | --- | ---: | ---: |
| `1794107014170351336-e7854a09` (CPU mimus) | 16.3 MB | readback | 60.5 s | 78.6 s |
| `1794596384126694694-84ec8555` (same image) | 16.3 MB | digest (3 calls, 2.4 s) | 33.3 s | 48.1 s |
| `1794595892235825416-6bdcd39c` (NPU mimus) | 43.8 MB | readback | 155.4 s | 171.0 s |
| `1794596079966938149-24a0a868` (same image) | 43.8 MB | digest (5 calls, 6.5 s) | 89.1 s | 102.9 s |

## An OS bench run ends over USB0

`Live.bench` launches over FEL, waits for OS USB0 (`bcdDevice 0x0100`), polls
`SS_HOST_RESULT_OP` until ready (or until `--run-seconds`, default 180 s),
sends `halt`, reads result, `/output` files and records via `SS_HOST_MEMORY_OP`
(`tools/usb0_console.py`), sends `reboot usb`, waits for FEL, reads breadcrumbs
and clears GP2. If the OS hangs, WDT0 (4 s) and `S_WDG` (16 s, armed on first
OS renewal, [watchdog.md](watchdog.md#the-resident-os-renews-two-watchdogs))
reset the board to FEL with RTC breadcrumbs retained.

## Interpret the result and recovery state

| Outcome | Meaning |
| --- | --- |
| `returned` | Clean OS bench `reboot usb` stop (EL3 core-0 stop crumb) or valid probe retirement receipt with status 0. `decoded` holds decoder output. |
| `left-running` | Approved card boot reached `@leave`. OS continues serving until reclaimed by a later run. |
| `failure-return` | Clean return with nonzero status, wrong epoch or malformed report (`first_failure` records cause, [failure-return.md](designs/failure-return.md#where-failures-end)). Port stays unpaused. |
| `watchdog-reset` | Fresh FEL instance returned with WDT0 armed. Breadcrumbs record last stage and first fault. DRAM is lost, runner disarms WDT0 (`dram_released_by_reset`) and releases the port without quarantine. |
| `no-return` | No fresh FEL instance within watchdog + margin. Quarantined and port paused. |
| `refused-before-launch` | Image, input, helper or prerequisite check refused before launch. |
| `upload-fault` | Pre-launch readback or digest mismatch (no image ran, no quarantine, unchanged resubmit allowed). |
| `host-error` | Host code, transport, post-launch readback or decoder error. Check `first_failure` and `quarantined`. |

**Quarantine, pauses and coordinator controls.** The daemon pauses a port
(`paused-PORT.json`) after a USB health refusal, `no-return`, quarantine or two
consecutive DRAM failures. Never repeat a failing image without a concrete fix.

- `$board resume PORT` archives `paused-PORT.json` without clearing a failed
  USB instance record or replaying any image.
- `$board stop PORT --reason TEXT [--entry ID]` (coordinator only) pauses the
  port, opens Linux `pidfd`s on the runner's isolated session, freezes and
  kills the runner and all helpers (max 3 s freeze + 3 s exit), confirms
  `board_lock` is free, and reclaims any serving OS over USB0 (`reboot usb`,
  logged in `host-stop/run.json`). The [reason for reclaiming USB0](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/board-runner.md) was a serving OS left behind by host cancellation (run `1797254609910500557-08f5b96a`). Any surviving helper or missing session keeps
  the claim and pause in place.
- `$board withdraw ID --reason TEXT` (coordinator only) cancels a queued entry
  with outcome `refused-before-launch`.
- `$board release PORT --reason TEXT` (coordinator only) archives a stale
  unresolved-DRAM quarantine from an older runner version only for the
  currently enumerated ROM instance after a verified `watchdog-reset`
  (`rom_returned` + `dram_lost`) or a pre-launch refusal with disarmed helper.

## USB safety

Both boards share PC xHCI controller `0000:80:14.0` with input devices and
Bluetooth. Two incidents set the policy in [`tools/usb_guard.py`](../tools/usb_guard.py)
(`checks/usb-guard.py`). Sending writes across a disconnect crashed the xHCI
controller ("HC died", 2026-10-14), and issuing `USBDEVFS_RESET` to an
unresponsive device wedged port `3-1` until xHCI unbind/rebind (2026-12-13),
whereas thousands of clean disconnects caused no fault.

- **Stop on first error, never reset USB.** Check node identity before every
  FEL request and close immediately on the first failed transfer (`usb0_console.py`
  sends not even a closing reset). Timeouts or I/O/pipe/overflow errors mark
  `usb_unresponsive`, abort waits and pause the port for a power cycle.
  Nothing in the runner calls `USBDEVFS_RESET`.
- **Recorded events and post-error pause.** Intended re-enumerations are logged
  in `/tmp/mimus-usb-churn.json` (one per boot). Healthy re-enumerations have
  no rate cap, waiting only for an open event on the same board or for 6 s
  after an errored event on the same controller (1 s beyond Linux's 5 s
  stop-endpoint timeout).
- **Reset loops and controller health.** More than two unexplained connects on
  a port in 10 minutes pauses the port until `resume`. Any kernel-logged "HC
  died", stop-endpoint hang or failed port enumeration blocks board work until
  power cycle or `/sys/bus/pci/drivers/xhci_hcd/{unbind,bind}` (`tools/sunstone.py usb run`
  applies the same guard).

## Retain the electrical and storage checks

Reviewed operating points are CPU-L 1794 MHz @ 1000 mV, CPU-B 2002 MHz @
1050 mV, GPU 1008 MHz @ 960 mV and NPU 852 MHz @ 800 mV (helper normalization
800 mV). Anything outside requires `--approved-by coordinator` without bypassing
native silicon checks. Raw watchdog-reset diagnostics require `IMAGE.board.json`
(`sunstone-board-probe-v1`) bound to the image SHA-256. [Card authority](goal.md#preserve-recovery-and-storage)
applies to OS images with `--storage-write` (`tools/storage_bounds.py admit_os`)
and the separately bounded [boot writer](../apps/sd-boot-write-probe/README.md). `--kind npu` runs NPU-linking OS images on the
same bench path (merging preservation spans into <= 4 MiB hashed chunks when
`--preserve-dram` is used on returning probes).

## First-stage FEL recovery uses its own SRAM proof

`--kind probe --approved-by coordinator` admits [first-stage recovery images](designs/card-fel-recovery.md)
(`a733_card_fel_profile` at `0x52400`, AArch32 gate at `0x52000`, WDT0 `0xb1`,
no DRAM setup, frozen reviewed `sunxi-fel`).

At first contact on every run, before writing anything, the runner reads
`power_epoch` and `contact` words (cold-boot marker RTC `IC_CHARA` `0x070901f0`,
all eight RTC GP words `0x07090100..0x0709011c`, WDT0 config/output/IRQ,
`LOSC_CTRL` `0x07090000`, `LOSC_AUTO_SWT_STA` `0x07090004`, ROM redirects
`0x070501c0`/`c4`/`d4`, boot config `0x000f3504` and SID `0x03006210`). It then
clears GP2 and ensures `IC_CHARA` holds `0x16aa16aa` (survives WDT0 reset,
clears on VDD_RTC loss). `--marker-clear-test --approved-by coordinator` tests
writing `0x16aa0000` then restoring `0x16aa16aa` in one disarmed FEL command.

### Observe a running card image

For the first job after a physical power cycle, add `--observe-boot` to
the [card boot command](#boot-the-card-once). Name the port and omit
`--usb0-run`, measurements and inputs. The runner records
`info diag/boot-timeline`, `info app` and `df` in `boot_console` under
one port lock. The three reads share the `--run-seconds` deadline.
It then requests `reboot usb` and checks the live ROM and stop words.
The check requires the expected slot and generation, a running
application with a published sample, a successful volume query and no
boot loop. It fails if the board is already in FEL and never starts
another boot.

Record power removal separately. Inspect application entry, the expected
application output and the mounted volume before claiming a cold boot.
Any ordinary job on the same port reboots the OS before collecting these
observations.

### Boot the card once

`--boot-once-slot MANIFEST.json --approved-by coordinator --lifetime resident`
verifies all ELF extents against the manifest, writes
`0xb0070c02` to GP2, resets via `WDT_SRST_REG` with no upload or DRAM setup,
waits up to `boot_once_deadline()` (278 s default = 3 s start + 16 s gate WDT0
+ 30 s stage-2 load + 180 s `--run-seconds` + 23 s OS stop + 16 s reset
fallback + 10 s margin), reclaims via `reboot usb` and checks `GP2 = 0x0c024800`,
`marker = 0x16aa16aa`, `LAST = 0x01116003` and `FAULT = 0`.

- **USB0 commands (`--usb0-run CMD`, repeatable).** Runs each console command
  over `SS_HOST_CONSOLE_OP` (prefix `@expect N` for expected nonzero status),
  appends a refusal probe and repeats the first command unless `reboot usb`
  ends the sequence. Special steps are `@stall` (triggers `apps/usb0-hold` stall
  op `0x10` and continues after WDT0 reboot), `@wifi` (runs console `setup` for
  `--wifi`) and `@leave` (ends with `left-running`). The owner can use
  `tools/sunstone.py usb --port P run COMMAND` on an independently serving
  system outside queue ownership. Keep development tests on the runner.
- **Reclaiming a serving OS.** Any run finding an OS USB0 device instead of FEL
  takes `board_lock`, sends `reboot usb` and waits for FEL (`reclaimed` phase
  `contact`, `deadline`, `stop` or `limit`).
- **Stage-2 WDT0 measurement (`--boot-once-measure os --approved-by coordinator`).**
  Uses the 64 s deadline on diagnostic stage 2 (`GP2 = 0x0c024041`, tag
  `0x53320001`, `LAST = 0x0c030f00`, decoded in `boot_once.decoded.stage2`).

### WDT0 re-arm expiry test

`--rearm-expiry MODE --approved-by coordinator` tests WDT0 re-arming over an
enabled watchdog across four modes.

- **`runner`.** Host writes mode `0x41` then `0xb1` with no disarm between.
- **`gate`.** Warm-entry proof leaves gate `0xb1` armed.
- **`stage2`.** Replays gate and stage-2 `arm()` via `boot/a733/rearm-stage2.S`
  (verified under Unicorn by `checks/rearm-stage2.py`).
- **`srst`.** Writes `0x16aa` plus bit 0 to `WDT_SRST_REG` (`0x02050008`) and
  waits 10 s.

A reset within 5 s after the armed interval (16 s for `0xb1`, 4 s for `0x41`)
passes as `watchdog-reset` with `expected_reset: true`. If no reset arrives,
the runner disarms WDT0 on the same instance and reports `failure-return`.

## USB class probes require finite device cleanup

`--kind usb-class` (or `--kind probe` on an ELF linking `a733_usb2_native_poll`)
uses [the probe contract](board-probe-contract.md) and requires
`--approved-by coordinator` after source and VBUS current-cutoff review. VBUS
approval remains pending, and backup geometry includes `.uncached_pool`
(`0x42200000..0x42a00000`) only when exact linker bounds match.

## Qualify on port 3-1

[`checks/board-runner.py`](../checks/board-runner.py) covers fake-board, queue
and launcher cases (`--hello` adds CPU/GPU prep). Physical records live in
[board-runner.jsonl](evidence/board-runner.jsonl) and
[dram-training-restore.jsonl](evidence/dram-training-restore.jsonl).

NPU-linking images require the NPU domain already ON. Under `board_lock` after
DDR and rails, the runner reads `0x070101ac`, `0x020025c0` (bit 6),
`0x020025e0` (bit 18), and PCK4 `0x07064000`/`0x07064008` (both low nibbles
`8`) without writing any register (`board.py check` requires captured values
for all five). Decoder `decode` output is saved under `decoded` and optional
`failures` under `decoder_failures`. Non-JSON fields set `decode_error` while
keeping `result.json` and `output.bin`, making `--wait` fail. Malformed thermal
captures return `failure-return` while retaining raw bytes.
