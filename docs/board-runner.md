# Run and queue A733 images

`tools/board.py` owns one physical port from identity checking through result
capture. The host implementation has fake-board and offline-image checks.
Physical qualification remains the coordinator's responsibility. Workers submit
images without opening a USB device.

`tools/dev-run.py` is a compatibility wrapper around this runner. Its existing
`cpu-return`, `gpu-return`, `npu` and `rail-helper` commands remain available;
`usb-class` selects the native USB probe route described below.
`--state` always selects offline preparation; force and skip-normalization
options cannot bypass admission. Offline application checks use `board.py check
IMAGE --kind cpu-return --state CAPTURE --evidence OUTPUT`; native probes keep
the default `probe` kind. `tools/board_readme.py --manifest BUILD_MANIFEST --image IMAGE_ELF` writes an image's
README (path, SHA-256, queue command, first-failure decode) from its build manifest; it admits nothing. The

Use `~/.cache/sunstoneos/venv/bin/python3 -B tools/board.py` in this checkout.
The examples abbreviate that command as `$board`:

```sh
board="$HOME/.cache/sunstoneos/venv/bin/python3 -B tools/board.py"
$board serve
```

The daemon runs at most one entry per board. The two ports can run concurrently.
A second daemon refuses the daemon lock. Every device command uses the existing
per-port lock and checks the selected instance; an outside runner holding that
lock leaves queued work pending.

## Choose the DRAM mode

Every run resets the board and initializes DRAM from the training record before
the first upload (the `reset` and `dram` stages). Nothing that a run leaves in
DRAM survives into the next run, and no later stage reads bytes that a saved
copy would restore: the pre-launch rail helper restores what it overwrites, and the host decodes only the reports it copied out of DRAM after the
return. Saving the image's DRAM before launch and writing it back after
retirement therefore serves only a claim that the run leaves DRAM as it found
it. A development run makes no such claim.

A development run is the default. It skips the DRAM save before launch, the
restoration after retirement and the restoration readback. It keeps every proof
of retirement: the CPU return report, the native NPU stop report, the output
capture, the breadcrumbs, the watchdog handling and the USB source checks. The pre-launch rail helper still
saves and restores its own two regions (the helper load region and its result
buffer, about 0.3 MB), because it writes into the region the image is about to
load and the image should start on the DRAM that initialization produced, not on
helper residue. The result records `dram_mode` as `development`, `dram_unsaved` as true and
`dram_restored` as false. A development run never quarantines for DRAM
ownership: no DRAM was promised, so no run leaves it unresolved. A run still
quarantines when native retirement is unproven, when a transfer fails, or when no
instance returns.

`--preserve-dram` selects the qualification mode, which saves and restores the
DRAM as described below and records `dram_mode` as `preserved`. A run is a
qualification run, and requires the flag, when any of these holds:

- Its claim includes that the run leaves DRAM as it found it, for example a
  qualification of a CPU or accelerator run.
  Other passing records come from development runs; each record states its
  `dram_mode`.
- It exercises the save, restoration, readback or quarantine path itself, such as
  the helper DRAM preservation and the return chain.
- It stores state in DRAM for a later image on the same boot, or is followed by a
  storage write that depends on DRAM contents.
- The coordinator asks for it.

Any other run, including iterations on an image under development, a hypothesis
probe and a run that only reads hardware facts, uses the default. The mode is
frozen in the queue entry (`preserve_dram`).

Measured on 2026-11-01 for a generic image that preserves 27,262,976 bytes in
seven regions, a preserving run takes about 171 seconds. Reading the backup takes
about 47 seconds of the 52-second `launch` stage. Restoration takes about 101
seconds of the `capture` stage: about half writing and half verifying the
readback, at about 0.55 MB/s in each direction. The remaining stages take about
23 seconds in total, and a development run omits the two transfers.

## Submit a frozen image and hypothesis

```sh
$board submit /absolute/image.elf --kind cpu-return --port any \
  --worker cpu-integration \
  --hypothesis 'The corrected cache cleanup permits all cores to retire' \
  --reference docs/cpu-clock.md#operating-points-come-from-the-26-mhz-table-columns
$board status
$board watch
```

`--reference PATH#ANCHOR` is required. PATH is a file under `docs/` that is
tracked in the host tree (`--host-tree`, otherwise this checkout), as an absolute
path or relative to that tree's root. ANCHOR is the anchor GitHub derives from a
heading in that file: the heading text in lowercase, with punctuation removed,
spaces replaced by hyphens, and `-1`, `-2` appended to repeated headings. The
heading holds the subsystem's vendor sequence and the diff of our code against
it, so the run tests only predictions from that diff. `submit` refuses a missing
flag, a missing or untracked file, a file outside `docs/` and an unknown anchor,
before it creates an entry. The entry and the result record the reference
(`reference`, with the file's SHA-256 in the entry), and `tools/evidence.py add`
copies it into the evidence record.

`--reference none` exempts a run whose purpose is to read hardware facts, such as
an image that only reports register values. It is accepted only with
`--approved-by coordinator` and a nonempty `--reference-reason`; the reason is
stored with the entry and the result.

`submit` copies the image and inputs into
`~/.cache/sunstoneos/board-queue/entries/`. It blocks until a result exists and
prints its JSON path. `--no-wait` prints the future result path immediately.
`--wait` also prints the outcome, the stage, the first failure and the decoded
summary before the path, and exits 0 for a returned image whose decoder reports
no failure or the exact expected resident stop described below.

### Time budget in the hypothesis

Every hypothesis states a worked time budget: the stage durations summed and compared with the run's limits, so that an overrun fails cleanly. Take each term from the result's `durations` of a recent run of the same kind, and count every byte the run uploads. The runner uploads the image's segments and the bench volume (its bytes up to the last used cluster, which hold every `--input` file) over USB FEL and verifies them (`upload_verify`), all inside the `launch` stage, before the image starts.

| Term | Development run on port 3-3, 2026-11-13 | Port 3-1, 87 cpu-return runs, 2026-11-13 to 2026-11-15: median, worst |
| --- | --- | --- |
| `reset` | 4.8 s | 5.99 s, 16.68 s (run `1794737603260902304-932612d9`) |
| `rails` | 3.3 s | 4.47 s, 15.90 s (run `1794709523506388744-2c14e520`) |
| `dram` | 2.2 s | 2.14 s, 17.43 s (run `1794709523506388744-2c14e520`) |
| `prepare` | about 0.8 s with `capture` and `identity` | 0.71 s, 1.62 s (run `1794709282140895201-ecaca3d5`) |
| `launch`: start-up and the image's own segments | about 7 s for the 2 MB storage-write-test image | about 5 s for a 1.2 MB OS image |
| `launch`: the bench volume, written and verified | about 3.6 s per MB of input, plus the 0.4 MB of radio firmware and the FAT (0.26 MB at the smallest size) | |
| `launch`: the image's own work | what the hypothesis predicts | |
| `capture` | in `prepare`'s 0.8 s | 0.56 s, 2.78 s (run `1794709360767028442-88474900`) |
| `identity` | in `prepare`'s 0.8 s | 0.10 s, 1.36 s (run `1794709523506388744-2c14e520`) |
| `rails`: the pinned helper before an OS launch | 1.6 s | 2.76 s, 12.98 s (run `1794709282140895201-ecaca3d5`, then after the return) |
| `rails` when the FEL read finds both rails at 800 mV | not yet measured: three PMIC bytes of about seven FEL requests each | |

A bound in a hypothesis takes the worst measured value of its term, not the last run's.

The upload term is the one most often left out. On 2026-11-13 an 8.4 MB raw-extent input added 29.6 s to `launch` (run `1794597286400818219-efba4fcf`: 51.1 s in total against a predicted 23 s), and a 2.1 MB input added 7.6 s (run `1794597791506349833-a4fde388`). The image's own work runs inside the runner's limit (`--run-seconds`, below), which starts at launch; the upload comes before it. A preserving run adds its two DRAM transfers, as measured above.

### Build, package, submit and wait

Three commands take a source tree to a board result. None needs a script of its own:

```sh
python3 tools/configure.py SRC BUILD -DSUNSTONE_A733_OS=ON ...        # every pinned dependency path
PATH=~/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH cmake --build BUILD --target sunstone-a733-os -j8
python3 tools/board.py submit BUILD/sunstone-a733-os.elf --kind cpu-return --port any --worker NAME \
    --input model.nb=IN0 --input IN1 [--decoder FILE] --hypothesis TEXT --reference PATH#ANCHOR --wait
```

`tools/configure.py` takes the dependency paths from `sources.lock.json` through
`checks/image_dependencies.py`, and refuses with the fetch command when one is
missing. The application reads each `--input [NAME=]PATH` as `/input/NAME` on the
bench volume (NAME defaults to the file's own name), and writes its outputs there
(see [Launch an OS image on the bench](#launch-an-os-image-on-the-bench)). The image
carries its code, the contract carries the run's identity and the volume, and the files
carry the data.
`--decoder` copies the application's decoder, which the application's own tool writes (for the graph study,
`apps/npu-graphs/host.py`).
`watch ENTRY_ID` waits for that entry; `watch` prints status when it changes.
`--port 3-1` or `--port 3-3` fixes the target. `any` selects the first eligible
board, respecting submission order among entries eligible for that board.

The hypothesis is the prediction: it states the result that the diff of our code against the vendor sequence leads
us to expect, and the runner does not compare the output with any expected value. The coordinator compares the
decoded result with the hypothesis in review. The queue freezes the image and input bytes at submission, each input
as `input-I/NAME` in command-line order; the runner refuses a claim whose frozen bytes changed. The result records the
submitted and daemon revisions. The runner supplies no input of its own: each input's name under `/input` comes from
`--input NAME=FILE` (or the file's own name), or, with `--decode-application` and no `--input`, from the application's
`host.py` `inputs()`, which returns `{name: bytes}` named as the image opens them. hello-compute opens `/input/data`, so
run it with `--input data=FILE` or `--decode-application`. Its result is the little-endian Adler-32 checksum, a zero reserved
word and the input length, packed as `<IIQ`. With a second input named `block`,
hello-compute waits inside an OS call instead of finishing, so the run ends with the runner's `reboot usb` at its limit:
the bench check that a stop suspends an application blocked in an OS call and still ends in the EL3 stop's reset.

The OS's generic path has no mimus dependency.

The entry inventories its image, decoder and inputs by SHA-256. The daemon checks them at claim. The rail helper has
its own binary pin, and DRAM initialization uses the runner's training records. Status includes running entries, eligible queued entries and the last
20 completed entries per board. `ledger.jsonl` appends each queue submission,
start, result, withdrawal, pause and resume. Entry files and earlier evidence are retained.
`--queue DIR`, before the subcommand, selects an isolated queue.

The queue keeps each image and input once and writes it once. It is stored as `images/SHA256` with the file's own suffix
in the queue directory, read-only, and an entry holds it only as hard links to that file: the submitted file
(`image.elf`, `input-I/NAME`) and the runner's frozen copy (`run/image.elf`, `run/input-I/NAME`). A submission writes
the stored file only when no entry holds those bytes yet, and a run writes nothing (`place` in
`tools/board_image_store.py`); before this, every run wrote the image twice, 38 MB for an all-services image. A present
stored file is checked against its name and size before it is linked. Each path keeps its bytes, so nothing that the
runner uploads or admits changes and no reader needs to resolve a hash. A queued image stays an input that cannot
change: the stored file is read-only, the claim checks every queued file's SHA-256 again, and the run hashes the bytes
it uploads. Where a path cannot be linked to the store (another file system), it gets a copy. Entries made before this
hold copies in up to four places (`image.elf`, `run/image.elf`, `run/bundle/image.elf` and, from before the session was
removed, `template/board/image.elf`); after a run has finished, the daemon replaces each copy with a hard link to the
stored file and records an `images-folded` ledger event. A copy is replaced only after its SHA-256 and size match the
stored file, whose own SHA-256 is checked against its name first, and the replacement is an atomic rename.
`tools/board_image_store.py fold --apply` folds every entry whose `entry.json` says it is done (an entry refused at
claim never reaches the daemon's fold), and `verify` checks every stored file against its name; a stored file with a
link count of 1 belongs to no entry. On 2026-11-13 the fold held 2,711 copies (17.7 GB) as 678 stored images (4.2 GB).
`checks/board-image-store.py` and the daemon cases of `checks/board-runner.py` check this.

## Resident completion test

`--lifetime resident` selects the resident expectation of the end for an OS
image (`--kind cpu-return`). The default lifetime remains returning. USB0 is a
core service of every OS image, so the runner reclaims a run still serving at its
deadline with `reboot usb` (`Live.wait`, `reclaim_os`), and the four-second WDT0
resets a hung one; no stop-on-finish profile is required. A resident test uses development DRAM mode; `--preserve-dram` is
refused because the expected reset destroys DRAM.

Both lifetimes use the one bench launch ([Launch an OS image on the
bench](#launch-an-os-image-on-the-bench)). The observation bound is the
runner's limit (`--run-seconds`) plus the WDT0 interval and the 10 s margin.

The run ends as every OS bench run does: once the result is ready the runner
sends `halt`, reads over USB0 and sends `reboot usb`. On that stop (power-plan
D2) the OS runs its stop routine and EL3 writes LAST, sets the FEL request in
GP2, disarms WDT0 and resets the system through `WDT_SRST_REG`. The card gate
keeps LAST and stores its request record (D3); a board without the gate keeps
the request itself. The runner recognizes that reset by the record or the
request in GP2, since WDT0 then reads disarmed. Success requires the run's RTC
tag, an EL3 stop on core 0 with stage `0x0111` and value `0x6003` (status 6,
target REBOOT_USB, no overrun, faulted-owner or unparked-core flag), no fault
record, and no cleanup failure. A run reclaimed at the runner's limit ends with
the same stop; its reset is expected (`expected_reset: true`), but it has no
result. A WDT0 expiry fails the run: an application failure is a board failure
and ends there, with its record in the breadcrumbs.

[Resident FEL entry](designs/resident-fel.md) accepts the same dynamic-OFF state
as returning entry. Cold card boot retains stage 2's static-OFF contract.

## Deliver a Wi-Fi credential

`--wifi NAME` selects a credential that the user stored with `tools/wifi-credential.py`
([Wi-Fi credentials](wifi-credentials.md)). The password never enters the queue:

- `submit` loads the file to compute its fingerprint and refuses a missing file or a file with unsafe modes before it
  creates an entry. The entry and `state.json` carry the name as the runner's input (`options.wifi`) and the record
  `wifi: {fingerprint}`; the runner's command line carries the name and the fingerprint. These are the queue's private
  files. The fingerprint is the first 8 bytes of HMAC-SHA256 of the PMK under a fixed label, so it identifies the
  stored network and password, not the name, and does not reveal either.
- When the daemon claims the entry, and again in the runner process before any device work, it reads the file from
  `~/.config/sunstoneos/wifi`. A missing file, a directory that is not mode 0700, a file that is not a plain mode 0600
  file owned by the user, or a fingerprint that differs from the submitted one refuses the run as
  `refused-before-launch` with the reason. The run's evidence (its result, its records and the ledger line) carries
  `wifi: {fingerprint}` only; a refusal's text names the file as "for the --wifi name", never by its path.
- The image must link `os_wifi_card_load`, the loader of the card's network files; any other image is refused before
  device access.
- The bench volume reserves `/sunstone/wifi/network` as 260 zero bytes (`CARD_FILE_BYTES`: the 256-byte record and the
  network's priority), so the bundle holds no credential byte. At launch, after the volume's upload, the runner writes
  the file's bytes (`card_file` of `tools/wifi-credential.py`) into the file's cluster as a separate transfer. The
  source and the readback are anonymous memory files, so the bytes are written to no file, and they are compared in
  memory. The host copy is zeroed after the upload and the result records `wifi_delivered`.
- On every exit of the run the runner writes the cluster with zeros and reads it back (`credential_wipe`:
  `wiped-by-os` when it already read zero, else `zeroed-by-runner`). If that cannot run, a marker under the queue's
  `credential-residue` directory keeps the port's next credential run from starting until a zero write succeeds.

A run whose radio stage associates (`--radio-stage-limit` 5 to 8) needs `--wifi`: on the bench the OS reads its networks
only from the volume. A boot-once card run reads the card's own `/sunstone/wifi` files.

## Launch an OS image on the bench

An OS image on the bench is its load segments, the bench volume and one contract. `check` builds the same plan offline
from captured board words (`--state`), and the runner builds it again under the port lock (`tools/board_images.py`
`bench_plan`). The uploads, in order:

| Address | Upload | Notes |
| --- | --- | --- |
| each `PT_LOAD` address | the image's segments | `tools/check-a733-smp.py` `image_parts` |
| the volume base | `volume.bin`, the bench volume up to its last used cluster | [The bench volume](#the-bench-volume) |
| `0x42000000` | 16 KiB of zeros, the result page | |
| `0x42004000` | `contract.bin`, the 4 KiB contract page | below |
| `0x52d00` | 8 bytes of zeros, the launcher's report word | |
| `0x52000` | `launch.bin`, at most `0xc00` bytes | `apps/os/bench-launch.c` with `platform/a733-smp-observe/launch.S` |

The contract is `struct a733_smp_contract` (`platform/a733-smp-cached/boot.h`, 224 bytes) as the runner writes it:
magic 0, version 3, size 224, a random odd 62-bit epoch, generation and lease (the epoch names the run: its low 16 bits tag the RTC
breadcrumbs, and a result record or USB0 result frame is this run's when it carries the epoch; the result's generation word
is reserved and not read), `inverse_generation`, the image's build ID, and three words that the OS names through a union over
`reserved[0..2]`: `boot_source` 2 (bench; 1 is a card boot), `volume_base` and `volume_bytes`. The timing and watchdog
words and the FEL and redirect words are zero.

The runner then arms WDT0 over FEL in mode `0x41` (a four-second reset, configuration 1, output 2; `Live.arm`) and
executes `exe 0x52000`. The launcher, in AArch32 on CPU0:

1. requires CNTFRQ to be zero or 24 MHz;
2. requires the contract to be the unpublished version-3 bench contract above, with nonzero identities;
3. requires the FEL request and redirect words (`0x070501c0`, `0x070501c4`, `0x070501d4`, RTC GP2 `0x07090108`) to be
   zero, so that a watchdog reset takes the ROM's path back to FEL;
4. requires WDT0 to hold mode `0x41`, configuration 1 and output 2, restarts it (`0x14af` to `0x0205000c`), which starts
   the window at `armed_at`, and requires the same words again;
5. writes `armed_at`, `startup_deadline` = `armed_at` + `A733_BOARD_STARTUP_SECONDS`, `diagnostic_deadline` =
   `UINT64_MAX` (none), `expires_at` = `armed_at` + 4 s and the watchdog words, then publishes the magic
   `A733_OS_CONTRACT_MAGIC`;
6. returns to `launch.S`, which sets RVBAR to `0x41000000`; the last check requires that RVBAR and that the reset
   follows the restart within 1 ms, writes 9 to the report word, and the RMR warm reset enters the image at EL3 in
   AArch64.

Any refusal writes its step (1 to 8) to the report word and parks the core; the armed WDT0 then resets the board to FEL
within four seconds. The image's EL3 admission checks the published contract again. `checks/board-runner.py` runs the
launcher's own instructions (`bench_launcher_cases`) on the contract the runner writes and on each refused variant.

The run is bounded by the runner's limit (`--run-seconds`, below), after which a still-serving OS is reclaimed with
`reboot usb`, and by WDT0, which the OS restarts while it runs. An OS image whose application links a USB host class entry point (`USB_HOST_ENTRY_POINTS` in
`tools/board_images.py`) is a USB class launch and needs `--approved-by coordinator`.

What the runner does not check, and why: the OS owns every device, so there is no host admission of devices, card
writes or CPU operating points, and no run length in the image. The OS starts its optional services
when the application opens them, bounds each wait by the operation's own timeout, and opens the SD card for writing only
when asked (`--storage-write`, still classified and approved by `tools/storage_bounds.py`). The pinned rail helper
restores the CPU rails before every OS launch, so whatever an earlier run left, this one starts at 800 mV.

## The bench volume

The volume is a FAT32 disk built in memory (`tools/fat32_image.py`): an MBR with one partition of type `0x0c` at
sector 1, as the OS's `fwr_probe` expects, and one FAT. It holds:

- `/input/NAME` for each `--input [NAME=]PATH`, in command-line order;
- `/input` and `/output`, the directory the application writes its outputs to;
- `/sunstone/wifi/network` for `--wifi NAME`, reserved as zero bytes. The path is fixed because a run carries at most
  one network: the credential's name stays in the job's `--wifi` option and never enters the volume or a saved bundle ([Deliver a Wi-Fi credential](#deliver-a-wi-fi-credential));
- `/sunstone/firmware/radio-profile.bin` and the four radio firmware blobs it names, for an image whose catalogue pins
  one of the known firmware sets (every OS image links the radio owner, an optional service). The profile is the one a
  card run uses, with the firmware addresses zero: the OS reads the blobs from the files.

The size is the files (each rounded to 512 bytes, plus 512 for its entries) plus a margin of 32 MiB for outputs,
rounded up to 2 MiB, and at least the smallest FAT32 volume (65,541 clusters of 512 bytes, about 33 MB). The runner
cannot know how much an application writes, so the margin is a default, not a bound: free clusters cost DRAM only, as
they are not uploaded, and a run that writes more passes `--volume-mib N` (an even number of MiB). The cluster size is
the largest that keeps at least 65,541 clusters, which keeps the FAT between 256 and 512 KiB up to 2 GiB; the FAT is
uploaded whole.

The volume lies at the lowest 2 MiB-aligned base, below 4 GiB (the reach of FEL's 32-bit addresses), that overlaps none
of the image's load segments or application extents, the OS image RAM and monitor block (`0x41000000` to
`0x42200000`) and stage 2's window (`0x47000000` to `0x47400000`); it tries the run-data window, then level-1 slot 1,
then the upper memory (`tools/memory_layout.py`). A preserving run backs up the whole volume, since the OS may write
anywhere in it. Results come back over USB0; files the application wrote under `/output` are read back the same way.
`checks/fat32-image.py` mounts volumes of four sizes with the OS's own FAT32 code and `fsck.fat`, and writes and reads
back an output.

### Source revisions for a queued run

Each entry names two Git commits. The daemon commit owns the physical board.
The submitted commit owns the application formats. A queued entry
uses detached copies of those commits even if either working branch moves.

The copies are a few fixed checkouts in the queue's `sources` directory, one per concurrent user, each moved in place
to the commit it needs (`tools/board_revisions.py`): `daemon` (the daemon and its runners, moved only when the daemon is
idle and follows main), `submit` (a submission's admission, held by one submission at a time) and `run-PORT` (the
entry a port runs, moved at the claim, when the port runs nothing). A move writes only the files that differ between
the two commits. Each checkout must be exactly its commit with no change, ignored files included, before and after a
move, or the run is refused; nothing deletes files there. A finished entry keeps no source copy: its result names the
submitted commit, from which a checkout can be made again.

| Source used by the runner | Files and reason |
| --- | --- |
| Daemon | The queue, USB access and power control, DRAM initialization and ownership, watchdog and ROM return, rail and clock checks, DMA authority, storage classification and approvals, boot-chain recovery, and the SRAM launchers decide which physical operations may take place. These checks use the daemon's own parsers and operating-point table. |
| Daemon | The native probe and CPU-return host validators select physical read addresses or authorize restoration after retirement. Their mandatory receipts and linked memory bounds belong to the same revision as the transport. |
| Daemon | The bench launch: the launcher (`apps/os/bench-launch.c`), the contract it completes and the bench volume (`tools/fat32_image.py`). |
| Submitted commit | Optional result decoders and the application ABI describe the image's output. This includes `include/sunstone_app.h`, the counter clock interfaces and network headers. |
| Both | A record reader can serve two callers. A decoder that reads an application result cannot authorize DRAM restoration. |

The [board policy paths](../tools/board-policy-paths.txt) list the files whose
contents must agree, grouped by the decision each protects. This classification
also covers physical drivers and launcher inputs outside the host import
closure. All other files belong to the submitted commit. Where a policy module uses one of those files, it resolves it
inside the daemon copy. The runner reports each differing policy path before it
publishes the entry.

A branch that changes a policy file can still run on a board before it lands,
once the coordinator has reviewed the change. `board.py approve-policy REVISION
--reason TEXT` records the Git object ID of every policy file that REVISION's
branch changed (since its merge base with the daemon) and that differs from the
daemon's revision, in `policy-approvals.json` in the queue
directory. Admission and the claim admit a committed difference whose content
matches an approved object ID. Any later edit of that file, and any uncommitted
change, is refused again. Approval admits the reviewed content into the
submitted image; the daemon still executes its own runner code. Physical helpers, the launcher and its linker script, and
native retirement validators always execute from reviewed sources. Queue
bookkeeping (`board_image_store`, `gate_slots`, `host_priority`, `host_space`
and `host_evidence`) also runs with the daemon.

The application decoder reads its repository-relative data from the submitted
tree. A generated standalone decoder travels with the entry. The CPU
qualification, thermal, GPU and NPU report readers used during physical capture
come from the daemon's return validator. Application payload and radio result
decoding use the submitted revision.

The queue assumes trusted local developers. Python decoders run under the board
user's account. The file comparison enforces revision consistency for reviewed
board policy.

### The daemon follows main between runs

Start `serve` from the coordinator's main checkout. It records the checkout,
its detached policy tree and its commit in `daemon.json`. A check or submission
holds a shared lock through admission and queue publication. A waiting client
releases that lock before it waits for a result.

When main advances, the daemon takes the admission lock exclusively and checks
the queue under the queue lock. Queued entries, including paused ones, and
running entries keep the current revision. Once both lists are empty the daemon
executes the new main commit with the daemon and admission locks open. It
publishes the revision before admitting more work. The log and the
`daemon-reexec` ledger event identify both commits. An installation predating
this protocol needs one coordinator restart while the queue is idle.

### The recorded board words

An offline `check` needs board words that a live run reads under the port lock:
the CPU, thermal and clock state words (with the PF pin bank's withstand mode, level and supply selector at `0x02000040`, `0x02000048` and `0x02000070`, and the PL bank's withstand mode and level at `0x07025340` and `0x07025348`, read just before launch), and the NPU entry state (the
three entry gates at `0x070101ac`, `0x020025c0`, `0x020025e0` and the two PCK4
words at `0x07064000` and `0x07064008`). `--state FILE` supplies them from a run's
`state-after.json`. The runner also keeps them in
`~/.cache/sunstoneos/board-words.json`, each with the run that read it, and
refreshes the file whenever a run completes: the NPU entry state from the
result's `npu_on_admission` when its status is ON, and the state words
from `live_words` when the run returned. A refused entry state never refreshes
the file. The evidence capture of the CPU thermal state is the base the recorded
words are laid over. The words are consistency inputs, not liveness: the state
check (`tools/board_state.py state_check`) validates them against each other.

## Board runs keep their timing while the gate runs

The host stages of a run (DRAM bring-up, preparation) are timed against the disk and CPUs the integration gate also uses. When the
gate's power-loss sweep wrote 170 to 290 MB/s, those stages took 29 to 74 s and 11 to 18 s instead of about 2.3 s and 0.6 s, on both ports
and for every worker. [host_priority.py](../tools/host_priority.py) sets the priorities, in code, so a restart keeps them:

| Process | Where it is set | Setting |
| --- | --- | --- |
| The gate and everything it starts (builds, checks, sweeps) | first statement of `main()` in `tools/integration-gate.py` and `tools/land.py` | nice +10, idle I/O class (`ionice -c3`) |
| The runner, its run processes and the queue daemon | first statement of `main()` in `tools/board.py` | best-effort I/O class at level 0 (the default is 4); CPU niceness unchanged |

The gate's image-copying checks write sparse copies (`harness.copy_image`, `cp --sparse=always --reflink=auto`): the `fat32-rw` sweep wrote
271 GiB in 5,339 copies of a 52 MiB image of which 55 of 13,312 blocks hold data, and writes about 1.4 GiB now.

Three more rules keep a run's FEL work off the load of the gates (measured 2026-11-13; the host stages of run `1794607200843702122-d2ed7876` took
launch 10.7 s, DRAM 3.0 s and a total of 27.2 s with four gates running, against about 6.7, 2.2 and 21 s):

- **The journal syncs only where recovery needs it.** The runner saved and synced its journal (then `session.json`, now `run.json`) before and after every FEL transaction
  (182 saves of two syncs each in a 91-transaction run, 364 syncs, and 42 more for the readback files); one `fsync` takes 1.3 ms on an idle host
  and 66 ms at the median, 980 ms at the 99th percentile beside three writers, even in the idle I/O class, because the ext4 journal is shared.
  `tools/board.py` now classifies each transaction (`fel_effects`) and syncs the write-ahead entry only before one that recovery must know:
  a register write (rail, clock, watchdog and power state, and any write that is not wholly inside the SRAM ranges the runner stages into or wholly in DRAM, so an MMIO bulk write or a range straddling a boundary is synced), an execute (`exe`, `reset64`, `spl`; each starts a new DRAM epoch) and the first DRAM
  write of an epoch (the DRAM ownership). A read, an SRAM staging write (wholly inside `FEL_SRAM`: the launcher reservation, the ROM scratch at 0x71000, shared SRAM 0x74000 to 0xf3fff; the helpers an `exe` starts, and every `exe` syncs) and the later DRAM
  writes of an epoch are saved without sync: the atomic replacement survives the death of the runner, and the next synced entry, which holds the
  whole record, carries them to disk. The readback files and the journal are synced once at the end of the run. A host crash in the middle of a
  run can therefore lose the unsynced reads and staging writes of the last stretch; it cannot lose the record of anything that changed the board.
  The queue's own recovery (`Queue.recover`) reads no journal, only `result.json` and the runner's process record; a person or
  `tools/finish-fel-read.py` reads `run.json` to learn what the board may hold.
- **A gate holds its next step during the FEL work.** The runner holds a shared lock on `~/.cache/sunstoneos/board-fel.lock` from the moment it owns the port (not while it waits for
  another run's port lock), releases it while the board runs the application or the card boots, and takes it again for the restore. A gate (`gate_slots.wait_for_board`) asks for the
  lock without waiting before it starts each step and waits while a runner holds it; the steps already running continue. The kernel frees the
  lock when a runner dies; a live runner holds it only across FEL work, whose every transfer has its own timeout.
  The runner finds the lock under its module's `CACHE`, so a check that runs the runner's code with a modeled board would take the real
  lock and hold every gate. Every check that loads `tools/board.py` therefore assigns that module's `CACHE` to a directory inside its own
  output, which also keeps the run evidence, queue trash and pre-flight scratch out of `~/.cache/sunstoneos`; `checks/gate-slots.py` fails a
  check that loads the runner without that assignment.
- **Gates stay off CPU 23.** The xhci interrupt of the board's USB port is handled almost entirely on CPU 23 (1.19 million of its interrupts
  there, `/proc/interrupts`), and the runner's FEL transfers wait on it. The gate and everything it starts run with CPU 23 removed from their
  affinity (`reserved_cpus` in `tools/gate-slots.json`). A nice +10 process does not delay a normal-priority thread's wake-up (99th percentile
  0.14 ms with 48 busy processes), so this is protection for the interrupt, not for the runner's threads.

Every result carries `host_pressure.start` and `host_pressure.end`: the kernel's `/proc/pressure/io`, `cpu` and `memory` figures
(`some` and `full`, `avg10`, `avg60`, `avg300` and `total`) read when the run began and when it finished. The totals are microseconds of
stall, so their difference is the stall time of the run itself, which attributes a slow host stage to the host.

## A run establishes its prerequisites

```sh
$board run /absolute/image.elf --port 3-1 --kind cpu-return
```

A direct run prints a one-line outcome and result path. It does not enter the
queue. Its evidence directory contains the frozen image, `run.json`, transfers,
readbacks, outputs, return report, decoded breadcrumbs and `result.json`.
`--evidence DIR` selects a new destination.

The runner verifies the A733 ROM instructions, protects the `readl` helper's
SRAM scratch, and uses the measured four-second WDT0 sequence to obtain a fresh
FEL instance. It waits for the new instance's udev permissions. While the board
re-enumerates, a sysfs attribute read can fail with ENODEV or ENOENT; discovery
treats both as an absent device and the wait continues until its deadline
([`checks/usb-access-discover.py`](../checks/usb-access-discover.py)). DRAM setup reuses
`tools/run-ddr.py` under the same lock. A matching SID selects a cached training
record; missing or rejected restoration falls back to full training. The default
record directory is `~/.cache/sunstoneos/ddr-records`;
`--training-dir`, `--ddr-restore` and `--ddr-build` override those inputs.

OS images run the SHA-256-pinned rail helper first, after the run's DRAM setup. It
normalizes both CPU rails to 800 mV after checking the speed bin and boot
clocks. It accepts either rail already at 800 mV, writes raised DCDC3 before
DCDC5, and verifies each changed rail. Helper refusals stop the run. A reset alone does not establish PMIC rail values.

The pinned helper returns without disarming WDT0 or writing breadcrumbs. For
this helper, the runner arms WDT0 and S_WDG, the CPUS-domain watchdog, both in
mode `0xb1` on the RTC 32 kHz clock: 16 s on a crystal and 18.2 s on the RC
oscillator the boards run on. It disarms S_WDG after the helper's return, which
is a core reset, not the system reset whose ROM path disarms S_WDG. WDT0 on
DCXO/750 (configuration `0x101`) never expired on port 3-1, and WDT0 cannot reset
the board in an epoch that its own expiry started; S_WDG can
([resident watchdogs](../apps/os/watchdog.c)). The countdown runs on the board, so the runner decides from
what the board and the kernel report, not from how long the host took to notice:
the kernel's creation time of the new instance's device node (`statx` birth time)
minus the host's stamp before the arm must be under 14 seconds, WDT0 must read
back armed on that instance and then clear after the disarm, and the host must
have talked to that one instance throughout (a later expiry would have removed
its node and failed the transaction). Under a loaded host the old host-elapsed
figure reached 16.8 s on a normal run (usual 2 s) and refused a healthy board.
A return the kernel dates later than the cutoff is refused without reading DRAM;
a node the kernel cannot date falls back to the host's `CLOCK_BOOTTIME` elapsed
time. A wait for a new instance extends by 30 s once an instance has enumerated
but udev's permission grant is late. Ordinary returning images use their
breadcrumb contract and the existing RTC watchdog clock.

Preparation creates fresh run identities, checks the native allocations, builds
the bench volume and the contract, and builds the one SRAM launcher (see
[Launch an OS image on the bench](#launch-an-os-image-on-the-bench)). Every upload is verified before the image is launched, by
reading it back or by an on-board digest (see
[Verify uploads by digest](#verify-uploads-by-digest)). WDT0 supervises DRAM
helpers, rail normalization and the submitted image. The returned watchdog state
and retained RTC breadcrumbs are classified before any DRAM result read.

The pinned rail helper (`state.RAIL_HELPER`, board bundle 33) runs before every OS launch, never after the run: an OS
run ends in a system reset that loses DRAM, where the helper runs. It reads both CPU rails at FEL, lowers DCDC3 and then
DCDC5 to 800 mV from any voltage between 800 mV and the bin's top point, and writes nothing to a rail already at 800 mV.
So a run whose stop lowered the rails, as the OS stop's clock close does, costs no write, and one whose raises expired
with DCDC3 at 1,050 mV is restored before the next launch. The result records the entry voltages and the rails written
(`rails`, with `already_normalized` true when nothing was written).

### The rails before a launch

Before an OS launch the runner first reads the rails itself, inside the FEL instance (`Live.rails_at_target`), and runs
the pinned helper only when that read does not find them at 800 mV. The helper returns through RMR, which
re-enumerates the board, and its own work takes about 3.3 s (35 runs of 2026-12-14), so skipping it saves both. 34 of
those 35 runs found both rails at 800 mV and wrote nothing.

The read uses S_TWI0 as boot0's DRAM setup leaves it (the `dram` stage sets DRAM_VCC through it). The runner reads its
words, and the PMIC's bytes, through FEL `readl` and `writel`. It writes only the controller's DATA and CNTR words, in
the PMIC driver's byte-mode sequence (`apps/os/boot.c` `pmic_byte`), and SRST only when a STOP does not return the bus to
idle. It never writes S_TWI0's gate and reset (R_CCU `0x0701019c`), its pins (`0x07025000`) or its divisor. The helper
is skipped only when all of these hold (`board_state.rails_bus_findings` and `rails_value_findings`):

- S_TWI0's gate and reset are open, PL0 and PL1 are on S_TWI0, the divisor gives 10 to 400 kHz, and the bus is idle.
  These are the PMIC driver's own startup requirements (`drivers/power/a733_pmic.c` `route` and `baseline`).
- The three CPU domains read their boot PLL, mux, pattern and LFM words. The speed bin is 4 and the DCXO is 26 MHz, as
  the helper requires.
- Three PMIC bytes read without error: the DCDC enable register `0x10`, with DCDC3 (bit 2) and DCDC5 (bit 4) set, and
  selectors `0x14` and `0x16`, each 30 (800 mV).

Any other finding, a NACK or a phase not done within 2 s runs the helper exactly as before. The read only ever skips
the helper; it never refuses a run. The run record keeps the words, the bytes, any TWI failure and the path taken
(`rails_read`). `rails` carries `path`: `read-only`, or `helper` with the helper's own readbacks.

## Verify uploads by digest

The FEL loader in the boot ROM is a USB full-speed device (12 Mbit/s). It moves
about 0.56 MB/s in each direction: in the DRAM stage of a run on 2026-11-12, the
246,776 bytes of boot0 and its entry code took 0.442 s to write and 0.442 s to
read back. Reading every upload back therefore doubles the upload time. A speech
recognition run that uploaded about 44 MB of image, session and inputs spent
about 155 s of its 170 s run in the `launch` stage, about 79 s of it reading
bytes back.

`--verify digest`, the default, writes each DRAM upload once and has the board
compute its SHA-256. `--verify readback` reads each upload back in the
transaction that writes it and compares the bytes. The digest path works as
follows:

1. The runner builds the digest helper
   ([boot/a733/upload-digest.S](../boot/a733/upload-digest.S)), 1,152 bytes of
   A32 code, and uploads it with a readback to `0x52000`, the start of the
   launcher's SRAM reservation (`0x52000..0x52d80`).
2. It writes the image segments, the bench volume and other DRAM uploads without
   reading them back.
3. For each batch of ranges, it arms WDT0 in mode `0xb1` (16 s), writes the
   request block at `0x52800`, executes the helper and reads the block back,
   all in one FEL transaction, then disarms WDT0. The helper enables the
   floating-point unit, hashes each range with the SHA-256 instructions,
   restores CPACR and FPEXC, and returns to the ROM. The block holds at most 34
   ranges, the number that fits between `0x52800` and the end of the
   reservation; a longer upload is split into several ranges.
4. The runner compares each digest with the SHA-256 of the bytes it sent.
5. It uploads the launcher, request and report into the reservation, with a
   readback, and launches.

A helper call lasts about 2 s, a fifth of the 10 s USB transfer timeout of
`sunxi-fel` (the request that follows the execute command waits for the helper
to finish). The first batch assumes the readback rate, 550,000 bytes/s; each
later batch is sized from the rate the previous call measured. A board whose
core has no SHA-256 instructions (ID_ISAR5.SHA2 is 0), or a first call no
faster than the readback rate, makes the runner read the remaining ranges back
instead; the result records the reason as `upload_verify.fallback`.

On port 3-3 on 2026-11-13 the helper hashed 6.2 to 6.8 MB/s, and writes moved
0.565 MB/s, so a digest upload takes about 1/0.565 + 1/6.7 = 1.92 s per MB,
against 3.54 s per MB with readback. A `launch` stage therefore lasts about
1.92 s per MB of DRAM upload plus 2 to 5 s of other transfers, as in these runs:

| Run | DRAM upload | Verification | First upload to launch | `launch` stage | Total |
| --- | --- | --- | --- | --- | --- |
| Recognition, CPU only, 1794107014170351336-e7854a09 | 16.3 MB | readback | 59.6 s | 60.5 s | 78.6 s |
| The same image, 1794596384126694694-84ec8555 | 16.3 MB | digest: 28.8 s writing, 2.4 s in 3 helper calls | 31.7 s | 33.3 s | 48.1 s |
| Recognition with the NPU, 1794595892235825416-6bdcd39c | 43.8 MB | readback | 155.8 s | 155.4 s | 171.0 s |
| The same image, 1794596079966938149-24a0a868 | 43.8 MB | digest: 76.9 s writing, 6.5 s in 5 helper calls | 86.6 s | 89.1 s | 102.9 s |

Both digest runs completed every helper call with status `DONE` and no fallback.
The CPU-only run returned the reference result. The NPU run's image was built
before the NPU runtime's bounded idle wait, and its application stopped at the
completion idle check, as a readback-mode run of another such image
(1794506252076994875-247497f5) did; its uploads had been verified.

The helper adds 0.565/6.7, about 8.4 %, to the write time. To bring upload time
within 1 % of the write time alone, the helper would need about 57 MB/s, about
8.5 times its measured rate. It executes about 120 instructions per 64-byte
block ([checks/upload-digest.py](../checks/upload-digest.py)), so 6.7 MB/s is
about 12.5 million instructions a second: the helper runs with the instruction
cache off (`sunxi-fel` turns it off for the ROM's FEL code) and fetches every
instruction from SRAM. Enabling the instruction cache for the helper's duration is the
first change to measure.

The digest path applies to a plan that executes `0x52000` and uploads into the
launcher's reservation: generic and legacy images. It verifies each
DRAM upload whose address is a multiple of 4 and that no later upload overlaps;
the helper's loads need 4-byte alignment, because with the MMU off a data access
is to Device memory, where an unaligned access faults. These transfers keep the
readback in either mode: the ROM scratch restoration, the rail helpers and their
saved DRAM, the DRAM stage's SRAM payloads, the Wi-Fi credential, every upload of
a probe or first-stage recovery plan, and the DRAM restoration of a preserving
run, which runs after the returned ROM owns SRAM.

The result's `upload_verify` records the mode, the reason when the digest path
does not apply, the helper's SHA-256, ID_ISAR5 and each batch's ranges, bytes,
seconds and status. `check` reports which uploads each mode verifies.
[checks/upload-digest.py](../checks/upload-digest.py) runs the helper's bytes
under Unicorn against hashlib and holds it to the accesses described in its
source; [checks/board-runner.py](../checks/board-runner.py) runs both modes on
the fake board, including a flipped byte and a short write.

The images authenticate only part of what they receive. The image's load
segments are bound only by the 32-byte build identity that the contract names;
the bench volume is checked by the OS's FAT32 mount and nothing more. The
contract, the launcher and the zeroed result and report pages have field or
sentinel checks at most. The runner's verification therefore covers every
upload itself, before launch.

## An OS bench run ends over USB0

A bench run of an OS image (`tools/board.py` `Live.bench`): FEL launch; wait
for the OS device (bcdDevice `0x0100`); poll the result (`SS_HOST_RESULT_OP`)
until the OS reports it ready; send `halt` on the USB0 console and wait for the
halt; read the result, outputs and records over USB0 (`SS_HOST_MEMORY_OP`,
`tools/usb0_console.py`); send `reboot usb` and wait for FEL; read the
breadcrumbs and restore the rails over FEL.

The OS does not stop at its application's end, and nothing in the image bounds
how long a run takes; the runner decides. `--run-seconds N` (frozen with the
submission; default `RUN_SECONDS`, 180 s, whose reason is given beside it in
`tools/board.py`) is the limit from launch. A run whose result is not ready when
the limit passes is reclaimed with `reboot usb` as well (`reclaimed` phase
`limit`): the board comes back as asked, so the reset is expected, but the run
has no result. A run of a length its caller chooses, such as an interactive
login (`tools/sunstone.py`), passes its own limit. A board that never serves
USB0, or an OS that hangs, stops restarting the WDT0 arming the runner set at
launch (mode `0x41`, four seconds). WDT0 bounds a hang, not the run: the OS
renews it while it is healthy. The reset finds GP2 without the running value,
which a bench boot never writes, so the board comes back in FEL; the runner
waits the limit plus the WDT0 interval and 10 s for it. An application failure
is a board failure (the record is in the breadcrumbs) and ends at the watchdog.
The stop leaves the FEL request in GP2, which the runner clears; every
OS launch requires GP2 and the ROM redirect words clear. A bench run ends with
a system reset, so `--preserve-dram` is refused for it. Standalone probe images
keep their FEL read-back.

## Interpret the result and recovery state

| Outcome | Meaning |
| --- | --- |
| `returned` | For an OS bench run: the result was read over USB0 after the halt and the board stopped with `reboot usb` (EL3 stop crumb on core 0, reset words of the stop); for a probe image: matching return breadcrumbs and a valid retirement report. In both, a success result record. The output is recorded, and `decoded` holds the application decoder's result. This does not qualify the device's complete functionality. |
| `failure-return` | The run ended as `returned` but with a result record that is not a success record: a result with a nonzero status, a result of another run (another epoch) or a malformed report. The breadcrumbs and the result record describe the failure ([where failures end](designs/failure-return.md#where-failures-end)). The result is failed (exit status 1) and `first_failure` holds the record. The port is not quarantined and not paused. |
| `watchdog-reset` | A new permitted FEL instance returned with WDT0 still enabled. Breadcrumbs identify the last stage and any first fault. DRAM is lost. The runner disarms WDT0 on the fresh instance and releases it: the result records `dram_released_by_reset`, the instance is not quarantined, and the port is not paused. |
| `no-return` | No accessible new FEL instance appeared within the watchdog window and margin. Recovery is unresolved. |
| `refused-before-launch` | Image, input, helper or prerequisite validation stopped the submitted image before launch. Earlier setup helpers may have run. |
| `upload-fault` | An upload read back, or hashed on the board, differently from the bytes the runner sent, before launch. No image ran and the instance is not quarantined; an unchanged resubmission may pass. `first_failure` names the method (`upload-readback` or `upload-digest`), the address, size, source file and offset, and the expected and observed SHA-256 or the first differing byte. |
| `host-error` | Host code, transport or evidence handling failed, including an upload that reads back differently after launch and a result that the decoder cannot decode. Inspect the first failure and quarantine fields. |

Each result records the image SHA-256, Git revision, per-stage durations,
evidence path and first failure. A watchdog reset uses the decoded fault ELR
when available, otherwise the last breadcrumb stage. A host exception after a
confirmed normal return does not quarantine the returned instance.

Quarantine applies only to an instance whose transport state is unknown, or a
board that misses its recovery deadline. A failed transfer ends commands to that
instance. If WDT0 may be armed, the runner retains the port lock and observes
host metadata through its recovery window. A verified fresh instance can be
disarmed and released. There is no automatic repeat of the submitted image.

A watchdog reset loses DRAM, and every run initializes DRAM from the training
record before launch, so DRAM saved before a reset has no later use. After a
reset the runner therefore releases a fresh instance that has `dram_lost` and
`rom_returned` recorded and a read-back disarmed WDT0, even when the run had
unrestored DRAM backups (`dram_dirty`, `npu_dirty`). The following state
survives a reset and is not trusted across runs: PMIC rails and CPU supplies
(a run normalizes them), the NPU power domain, the RTC breadcrumb words (the
next arm clears them) and the host-side DDR training record (validated before
use). A later NPU image reads the gated PPU and fabric state read-only and is
refused when the domain is not coherently on. Unresolved DRAM ownership still
quarantines a normal return on the same instance whose restoration or
retirement failed, and every no-return, transport failure or unresolved return.

The daemon pauses a port after:

- A no-return or a quarantined result.
- Two consecutive failed DRAM bring-ups.
- A worker resubmits the same image hash with the same hypothesis.
- Three failures at the same first-failure site under the same hypothesis.

A duplicate entry receives a refusal result. An `any` duplicate pauses the
previously assigned board; if neither entry has an assignment, it pauses both.
A generous backstop refuses a worker's 41st submission within an hour.
There is no smaller per-run count limit.

`paused-PORT.json` states the reason. After investigating it, the coordinator
uses `$board resume 3-1`. Resume archives the pause file. It does not clear a
failed USB instance or repeat an image. Daemon restart collects an existing
child result after that process stops; it never replays an interrupted image.
Resume changes only the selected port's pause. Only the daemon collects orphan
results; recovery skips a live runner even after it has written its result.
An interrupted spawn with no recorded child identity remains paused for
coordinator inspection. On a normal shutdown, including SIGTERM or Ctrl-C, the
daemon uses the scoped host stop operation below for its live runners. A crash
leaves their recorded identities for reconciliation.

`$board stop PORT --reason TEXT` pauses the selected port and terminates its
verified host runner and helpers. The coordinator alone uses it. Add
`--entry ID` to require a particular running entry on that port. Queued entries
remain queued, and the pause prevents their launch. A port with no running
entry is paused without signalling a process.

The daemon starts each runner in an isolated process session and records its
PID, start time, process group and session. Stop takes the queue lock before
launch admission and verifies this identity before sending signals. It opens
Linux process descriptors (pidfds) that retain process identities, freezes the
runner and its session helpers, then kills the frozen processes. This prevents
termination handlers from issuing device cleanup commands or spawning helpers.
Stop waits at most three seconds for freezing and three seconds for exit. It
archives the claim only after the session has no live processes and the host
port lock is free. It then stops the board, so that an OS does not serve on
until the next run's contact reclaim (entry 1797254609910500557-08f5b96a): under
the port lock, an OS serving USB0 is sent `reboot usb` and its return to FEL is
awaited with the runner's own reclaim (`Queue.stop_board`, `Live.reclaim_os`);
a board already in FEL is left alone. The outcome is recorded under
`host_stop.board` (`fel`, `no-return` or `unreachable`) and in the entry's
`host-stop/run.json`, and the lock is released. An OS that does not answer
fails the command and leaves the port paused, as a failed reclaim does.

A missing or reused runner identity, a live runner without a recorded isolated
session, surviving helpers or a held port lock leaves the claim and pause in
place. The ledger records the refusal for coordinator inspection. Stop retains
an existing runner result, including its failure and quarantine. If no result
exists, it records `host-error`, a cancellation with unverified board retirement,
and `quarantined: true`. Host retirement is recorded under `host_stop`; a board
stop that reached FEL does not establish DRAM ownership or clear a quarantine. The port stays paused until the coordinator
investigates and explicitly resumes it. Failed USB instance records remain in
force.

Shutdown signals received during worker launch are deferred until the daemon
has registered the child and saved its identity. An exited runner with live
session helpers keeps its claim and pauses the port, including during daemon
shutdown and orphan recovery. The coordinator must inspect those helpers before
retirement can be established.

`$board withdraw ID --reason TEXT` removes one queued entry before it starts;
the coordinator alone uses it. It takes the queue lock, accepts only an entry in
the queued state, and records the ordinary `refused-before-launch` result with
the reason and the withdrawal in `ledger.jsonl` (events `result` and
`withdrawn`). It refuses an unknown ID, a missing reason, and a running or
finished entry. It changes no pause and applies no admission rule. The daemon
skips a withdrawn entry because the entry is no longer queued.

`$board release PORT --reason TEXT` clears a quarantine that an earlier runner
version recorded for a fresh post-reset instance; the coordinator alone uses it.
It reads sysfs metadata and the device node identity and never opens the USB
device. It accepts only the instance currently enumerated on PORT, only when the
quarantine reason is the unresolved-DRAM-ownership reason, and only when the
finished run that ended on that instance has outcome `watchdog-reset`,
`rom_returned` and `dram_lost` true, or was refused before any launch (outcome
`refused-before-launch`, `launch_attempted` false) with the rail helper's disarm
read back clear and a reset to a fresh instance, on an instance whose sysfs ROM
descriptor is the A733 service; either way with no cleanup failure. A run refused
before launch leaves no DRAM owner: no image ran, the helper wrote only its two
runner-owned regions, and the next run's DRAM stage reinitializes DRAM from the
training record before anything depends on it. It moves the
quarantine record to `~/.cache/sunstoneos/trash/recovery-required-released/`,
records the reason and run in `ledger.jsonl` (event `released`), and refuses a
no-return, transport failure, unresolved return or another instance. It does not
change a pause; `$board resume PORT` does.

## USB safety

The boards share the PC's xHCI controller `0000:80:14.0` with the owner's keyboard and Bluetooth adapter, and a
failure of that controller takes those with it. Two incidents set the rules below, and what they showed is that the
failures follow what the host does to a device that is leaving or has stopped answering, not how often boards
re-enumerate.

- On 2026-10-14 (the owner's mimus project) a tool wrote to an ESP32's serial port every 0.3 s across the board's
  disconnect. The controller logged 19 failing writes, then "not responding to stop endpoint command" and "HC died", and
  every device on it was lost until a reboot. Those were the only failing writes in 26 boots, and the previous disconnect
  was 12 s earlier.
- On 2026-12-13 port 3-1 stopped enumerating twice ("device descriptor read/64, error -110"), each time after a run in
  which the board stopped answering mid-run (`no-return`), in periods when many runs ended in a watchdog reset (9 of 17
  before the second). In the second, a manual `USBDEVFS_RESET` of the unanswering device was followed by a host-side port
  state that only an unbind and rebind of the controller cleared.
- Thousands of disconnects less than 5 s apart (about 1,000 less than 2 s apart) caused no failure, and port 3-3 has had
  380 runs ending in a watchdog reset without a lockup.

The rules ([`tools/usb_guard.py`](../tools/usb_guard.py), [`checks/usb-guard.py`](../checks/usb-guard.py)):

- **No requests to a vanished or silent device.** Each FEL request first checks the node's identity. The first failed
  request ends all requests to that instance. The USB0 console client
  ([`tools/usb0_console.py`](../tools/usb0_console.py)) closes at the first failed transfer and sends nothing after
  it, not even its closing channel reset. A device node that changes under it counts as a device that left.
- **A device that does not answer is final.** A FEL request that times out, or fails with libusb's I/O, pipe or overflow
  error (EPROTO becomes I/O), records `usb_unresponsive`. So does a console transfer that does the same. The runner then
  waits for nothing more from that board: no recovery wait, no reclaim. The queue pauses the port with "board
  unresponsive on the USB bus; needs a power cycle". Nothing in the runner issues a USB reset (USBDEVFS_RESET).
- **Recorded events, and a pause after an error.** Every intended re-enumeration is recorded in
  `/tmp/mimus-usb-churn.json` (the name mimus gave it), which every process shares, one file per host boot. These are:
  the reset to FEL, each rail helper's return, the image's launch and return, a card boot, and a reclaim's or the
  console's `reboot`. An OS run re-enumerates its board 3 times (reset, the pre-launch rail helper, the return), one more
  when its OS enumerates USB0. A probe run does it twice, and a card boot twice (its OS, then FEL). The DRAM helper
  returns within its instance. The count recorded for each event is the number of connects the kernel log shows. A
  planned re-enumeration of a healthy board waits for nothing: not for other boards, because the incidents do not
  depend on how close disconnects are, and not for its own board's settling, because the runner waits for the new FEL or
  OS instance by identity before it sends a request. There is no cap on planned re-enumerations for the same reason
  (port 3-1 made 64 in 10 minutes without a fault). It waits in two cases. Another process has an event open on the same
  board: one process at a time disconnects a board. And the last event on the same controller ended in an error (an
  unanswered transfer, `no-return`, an I/O error, any exception) less than 6 s ago. The kernel gives a stop-endpoint
  command 5 s to complete, and an unanswered transfer is what can leave one pending, so a pause a little longer lets it
  complete or time out before another disconnect adds a command. The 5 s is the kernel's; the extra second is a
  judgement. This costs a healthy run nothing.
- **Reset loops.** Before it starts a run on a port, the queue counts that port's connects in the last 10 minutes that
  no recorded event covers. Past 2, it pauses the port: a board in a reset loop, a replug, or a cable. `resume`
  acknowledges the connects seen before it.
- **Health.** Board work on a port is refused, and the queue pauses the port, while this boot's kernel log shows one of
  two things. One is a controller with "HC died" or "not responding to stop endpoint" that has not registered its bus
  since. The other is the port's last enumeration failing (descriptor read, address, enumerate) with no device
  enumerated there since. The refusal prints the recovery: a power cycle of the board, or a reboot or a rebind of the
  controller (`/sys/bus/pci/drivers/xhci_hcd/{unbind,bind}`, needs sudo).

`tools/sunstone.py usb run` applies the same health check, records a `reboot` as an event, and stops at the first failed
transfer.

## Retain the electrical and storage checks

The reviewed operating points are CPU-L 1794 MHz at 1000 mV, CPU-B 2002 MHz at
1050 mV, GPU 1008 MHz at 960 mV and NPU 852 MHz at 800 mV. The rail helper's
normalization point is 800 mV. Image descriptors outside that set require
`--approved-by coordinator`. The flag does not bypass native speed-bin, clock or
voltage checks.

Native probes follow [the probe contract](board-probe-contract.md) and use
`board.py check` for host-only admission. A raw watchdog-reset diagnostic
requires `IMAGE.board.json`, schema `sunstone-board-probe-v1`, bound
to the image SHA-256. It names entry `0x41000000`, report `0x42000000`, watchdog
mode and run length in seconds (`watchdog: {mode, seconds}`), `purpose: watchdog-reset-diagnostic`, storage-write
intent and any operating points.
Declarations describe a reviewed probe; they do not establish electrical facts.

Storage-write intent requires coordinator approval. The runner executes no
storage write from a probe declaration, even with that flag; card writes run from
an OS image with `--storage-write` (`tools/storage_bounds.py` `admit_os`) and must
meet [goal section 4](goal.md). Read-only execution grants no card or NVMe writes.

`--kind npu` takes an OS image whose application uses the NPU (it links an NPU
entry point); it launches on the bench like any OS image.
`--host-tree` selects the commit for application decoding. The daemon verifies retirement with its own parser.
With `--preserve-dram`, before image uploads the runner saves the image and monitor DRAM, the whole bench volume and the linked NPU pool. It merges
overlapping preservation spans and refuses uploads outside protected DRAM or
the launcher SRAM reservation. Backups use chunks of at most four MiB with
SHA-256 hashes.

After a matching normal return without a retained fault, the runner copies the
CPU return report, application output, native NPU stop report and optional
telemetry. Mandatory CPU and NPU retirement proofs authorize DRAM restoration. A preserving run validates every backup and its complete range inventory before writing any
saved bytes, then verifies each restoration by readback. The returning ROM owns
SRAM. Missing retirement, uncertain return or incomplete restoration quarantines
the instance. Malformed application output
or optional telemetry fails the result after established cleanup. Each helper preserves its
full linked DRAM image, including BSS, stacks and heap, and its result buffer.
It restores those bytes after its validated normal return. The serialization
establishes no physical qualification.

## First-stage FEL recovery uses its own SRAM proof

`--kind probe --approved-by coordinator` admits the
[first-stage recovery images](designs/card-fel-recovery.md) through their
immutable `a733_card_fel_profile`. Each image holds only the exact AArch32 gate
code at `0x52000`, followed by its WDT0 policy word `0xb1`, and the read-only
profile at `0x52400`. The profile's entry field selects the request image or the
warm-entry image. Neither image carries input, storage, DRAM, clock or
power-transition authority, and the runner initializes no DRAM. The runner
refuses any FEL binary other than the reviewed one, which disables the
instruction cache before each register command, and runs a frozen copy.

At first contact with a board, before the run's watchdog reset, every
run reads the cold-boot marker (RTC `IC_CHARA`, `0x070901f0`), the GP2 gate
record, the crystal control word and the WDT0 configuration and output words,
and records them as `power_epoch`. The same read-only transaction also reads
all eight RTC general-purpose words `0x07090100..0x0709011c` (tag, LAST, GP2,
time, fault, ESR, ELR, FAR), the WDT0 interrupt status `0x02050004`, the RTC
clock-source control and status words `LOSC_CTRL` (`0x07090000`) and
`LOSC_AUTO_SWT_STA` (`0x07090004`), and the ROM redirect flag, entry and
alternate flag (`0x070501c0`, `0x070501c4`, `0x070501d4`), the boot ROM's
cached boot-configuration word `0x000f3504` and its eFuse source, SID offset
`0x10` (`0x03006210`), and records them under `contact`. Bit 18 of that word
decides whether the ROM checks the checksum of a card image longer than
128 KiB ([card-boot.md](designs/card-boot.md), step 6). WDT0 counts the RTC 32 kHz clock in configuration 1, and
vendor boot0 rewrites `LOSC_CTRL`; the card first stage refuses to enter FEL
while a redirect word is nonzero. These words survive a watchdog reset and a power
loss short enough to keep VDD_RTC up. After a run that never returned, they
are the only record of where the boot stopped, so nothing is written before
they are read. It then clears the gate record and, if the
marker's low half does not read `0x16aa`, writes the keyed value `0x16aa16aa`.
A run whose marker or cleared record does not read back stops before
launch. The marker is an RTC-domain register; it survives watchdog resets and
reads 0 only after VDD_RTC loses power. After each watchdog return the runner
records the same words, decodes and then clears any gate record, and treats
the recorded WDT0 mode at gate entry as the mode at reset.

`--marker-clear-test`, which requires `--approved-by coordinator`, tests
whether software can clear the marker. At first contact, after the marker is
set and with WDT0 read disarmed, the runner writes `0x16aa0000` to the marker,
reads it, writes `0x16aa16aa` and reads it again, all in one FEL command.
Both readbacks are recorded as `marker_clear_test`. If the marker does not
read `0x16aa` after the second write, the run stops before launch. WDT0 is
disarmed throughout, so no reset can take the gate's cold path while the
marker reads clear.

### Boot the card once

`--boot-once-slot MANIFEST.json` replaces the launch with one boot of the
card's slot. It requires `--approved-by coordinator` and `--lifetime resident`
and is frozen into the queue entry; the queued copy of the manifest is
hashed with the other inputs. The image argument is the slot's runtime ELF.
Submission and the run flatten
it as `apps/os/card.py` does and refuse it unless the SHA-256 of the result
equals the hash of the runtime extent (kind 1) in the manifest, which is the
plan of `tools/boot-slots.py`. The result then names what the card boots.

After the normal first contact, which sets the marker and clears GP2, the runner:

1. writes the boot-once value `0xb0070c02` to GP2 and reads it back together with
   the marker. A value that does not read back, or a marker that is not set,
   clears GP2 again and refuses the run before any reset;
2. resets the system through `WDT_SRST_REG` from a disarmed WDT0. It uploads
   and executes nothing and brings up no DRAM;
3. waits with no FEL session. The card gate takes its cold path once, boot0
   trains DRAM and loads the package, the stage-2 monitor loads the slot and
   enters the image. The OS serves until the wait's deadline, when the runner
   reclaims it with `reboot usb` (below), and EL3 resets the system with the
   FEL request, which the gate's requested path turns into FEL;
4. reads, in the one transaction that also disarms WDT0, the reset words and the
   breadcrumb words, then clears GP2.

The wait is `boot_once_deadline()` in `tools/board.py`, a sum of named terms
in seconds from the arming of WDT0:

| Term | Seconds | Source |
| --- | --- | --- |
| `start_s` | 3 | the software reset request's bound |
| `gate_watchdog_s` | 16 | the gate's cold-path WDT0 (`0xb1`), which covers boot0, DRAM training (about 5.1 s) and the package load |
| `slot_load_s` | 30 | the stage-2 loader's bound for the whole slot load |
| `run_s` | the runner's limit, `--run-seconds` (180 by default) | an OS run has no length of its own |
| `stop_s` | 23 | the OS's stop: six quiesce classes and the park of cores 1-7 at the shared 3 s bound (`OS_FAILURE_RETURN_US`, chosen) and the console reply's 2 s drain; an image whose owners declare longer bounds can end unresolved |
| `reset_fallback_s` | 16 | EL3's WDT0 `0xb1` arming if its software reset does not come |
| `margin_s` | 10 | FEL re-enumeration, as in every other wait |

The total is 278 s with the default limit. A board that has not reappeared by then
is a no-return: the instance is quarantined, the port pauses, and the runner
never retries or resets again.

The result records `boot_once`: the value written and read back, the marker,
the deadline terms, the seconds to return, WDT0 mode before and after the
return, the reset words with the gate record decoded, the breadcrumb words and
their decoding, the LAST word and the stop value. The pass is the gate's warm
request record `0x0c024800` (WARM, REQUESTED, the disarmed mode 0), the marker
`0x16aa16aa`, LAST `0x01116003` (stage `0x0111`, the REBOOT_USB stop after a
`reboot usb` over USB0) and no fault; the outcome is then `watchdog-reset` with
`expected_reset: true`. Any other words give the same outcome with a
`first_failure` that lists the expected and observed words.

`--usb0-run COMMAND` (repeatable) talks to the image while it runs. Once the
OS USB0 device (the ROM's IDs with bcdDevice `0x0100`) appears on the port
with access, the runner runs each command over USB0 on a newly opened channel
(`tools/usb0_console.py`, `SS_HOST_CONSOLE_OP` in
`include/sunstone_app.h`), then sends a request the OS must refuse, then
runs the first command again. Each step is bounded by 10 s and all of them by
the boot's deadline. `boot_once.usb0_run` records each step's exit status and
output, the refusal's reason, or the first failure, which ends the steps. The
wait, its deadline and the pass rule are those of the same boot without the
option. The step `@stall` sends
usb0-hold's stall request (`apps/usb0-hold/main.c`, operation `0x10`): the image
replies and stops reporting, WDT0 resets the board, and the steps go on with
the OS device of the next boot (`recovered_s`) or end when FEL appears first.
The step `@wifi` saves the `--wifi` network on the board with the console's
`setup` command, and only its exit status is recorded.
The last step `@leave` ends the run with the outcome `left-running` once the
others have passed. The card's OS keeps serving, as after a power-up, and the
port's next run reclaims it.
Outside a run, `tools/sunstone.py usb --port P run COMMAND` does the same
under the port's board lock, so it refuses while a run holds the port.

**Reclaiming a serving OS.** Every card slot boots on a power-up
([card boot, rule 3](designs/card-boot.md#the-escape-one-arming-per-card-boot)),
so after a host power loss the port can hold the OS USB0 device instead of
FEL. A run that finds no FEL device and one accessible OS device takes the
port's board lock on it, sends `reboot usb` and waits for FEL (`reclaim_os`
in `tools/board.py`); a boot-once wait whose deadline finds the OS still
serving does the same once. The wait for FEL is the stop's bound plus the
gate's `0xb1` interval and the 10 s margin, because a stop that hangs ends in
WDT0's reset and the gate's warm path. The result lists each reclaim under
`reclaimed` (phase `contact` or `deadline`; a bench run's are `stop` and
`limit`). The slot's OS has no end of its own, so a boot-once run passes after
a deadline reclaim with the `reboot usb` stop.

`--boot-once-measure os` adds to a boot-once run the measurement of the OS
row's WDT0 arming after boot0 ([card-boot-chain.md](designs/card-boot-chain.md),
"Measuring the OS row"). It requires `--approved-by coordinator` and is
admitted only while `measurable()` in `tools/boot_chain.py` returns nothing.
The card must hold the diagnostic stage 2, which parks after its `0x41`
arming. The deadline then has no run term (64 s), and the pass is the
warm record `0x0c024041`, the marker `0x16aa16aa`, the stage-2 tag
`0x53320001`, LAST `0x0c030f00` and no fault. The result decodes the
stage-2 progress words under `boot_once.decoded.stage2`.

The runner uploads both loads, arms WDT0 in mode `0x41`, sets and reads back
the run's RTC tag and the entry state, and executes `0x52000`. The request image
sets the vendor RTC request `0x5aa5a55a`. The warm-entry image sets no request
and requires the marker set at first contact; the gate then takes the path a
watchdog-reset card boot takes. Either path re-arms WDT0 for 16 seconds and
branches to the ROM's FEL entry from inside that execute command. The ROM
normally reports the command's status before running the code. If the
disconnect loses that status, the runner ends the transaction after 2 seconds;
a failed or ended execute transaction is the expected USB disconnect, but only
for this command after it has started with the watchdog and entry state armed.
The runner then sends nothing to the old instance and waits for a new one.
Acceptance requires WDT0 still at `0xb1` when first read, the new instance
within 16 seconds of the execute request, the matching tag and no fault word.
The request image also requires the cleared request and LAST `0x0c020005`. The
warm-entry image requires the gate record `0x0c0240NN` in GP2, where `NN` is
the armed mode, LAST unchanged at 0 and the marker still set. The runner then
disarms WDT0. If the ROM does not re-enumerate, WDT0 resets the board to FEL;
the result is `watchdog-reset` with the RTC words, crumbs and elapsed time
recorded. Any other invalid receipt quarantines the instance. The evidence
qualifies only these SRAM paths. Card loading remains a separate test.

### WDT0 re-arm expiry test

Every WDT0 expiry the board has shown followed an arming from mode 0. The
card first stage and stage 2 once re-armed WDT0 over an enabled watchdog with
no disarm, and the first card boot under test control never returned.
`--rearm-expiry`, with `--approved-by coordinator` and the warm-entry proof
image, measures whether such a re-arm resets the board:

- `runner`: from a disarmed WDT0 the runner arms mode `0x41`, then writes
  mode `0xb1` and a restart with no disarm between, and reads back `0xb1`,
  configuration 1 and output 2. It uploads and launches nothing.
- `gate`: the runner runs the warm-entry proof as above. The gate re-arms
  `0xb1` over the runner's `0x41`, and the runner leaves it armed after the
  proof's FEL return.
- `stage2`: the WDT0 history of a boot-once card boot without boot0, on a
  board whose card holds the first stage. The run is refused before any WDT0
  write when the first contact reads `LOSC_CTRL` bit 0 set (the crystal
  selected) or a nonzero redirect word. The runner's `0x41` expiry resets
  the board through the card gate's warm path. On the new instance the runner
  uploads the arming replay (`boot/a733/rearm-stage2.S`) into the launcher
  SRAM and runs its two entry points with the FEL execute command. The first
  makes the gate's cold-path WDT0 writes: mode 0, output 2, configuration 1,
  mode `0xb1` and the restart key. Three seconds later, in place of boot0's DRAM
  training and the package load, the second makes stage 2's `arm()` accesses
  in order: the redirect, GP2 and WDT0 state reads, the disarm, the output and
  configuration writes and their reads, the counter read, mode `0x41`, the
  restart, the step `0x0e` store to LAST and the final reads. Each access
  sits between two `dsb sy`, as `rd()` and `wr()` place it. The replay
  leaves out the gate's GP2 record store and runs in A32 state from the ROM's
  FEL, so its timing between accesses is not stage 2's. It records every value
  it reads and the status `arm()` would return; the result's `rearm_writes`
  holds them. `checks/rearm-stage2.py` runs the replay's bytes under Unicorn
  and compares its register accesses with the gate and stage-2 sources.
- `srst`: not a re-arm. From a disarmed WDT0 the runner writes the key
  `0x16aa` with bit 0 to WDT0's software reset register `0x02050008` (A733
  manual 8.3.6.3), which resets the system, and waits up to 10 seconds for a
  new FEL instance. The board may leave USB before the request reports, so a
  request that fails at the transport still counts as sent. A new instance
  matches; if none appears and the request completed, the board is still in
  FEL on the same instance and the outcome is `failure-return`. A failed
  request with no new instance is a no-return. The run uploads and launches
  nothing.

The runner then reads WDT0 without a disarm and waits for a new FEL instance
until 10 seconds after the interval of the mode it read: 16 seconds for
`0xb1`, 4 seconds for the `0x41` that `stage2` arms. A reset within 5
seconds after that interval, counted from the re-arm (the restart, the
execute request for `gate`, or the end of the stage-2 execute request for
`stage2`), matches the prediction: the outcome is `watchdog-reset` with
`expected_reset: true`. A `stage2` replay whose `arm()` refused is a failure
whatever reset follows; the result names the refusal. An
earlier reset means the 4-second arming fired and the re-arm did not apply. If
no new instance appears, the board is still in FEL: the runner disarms WDT0
on the same instance and the outcome is `failure-return`, so the port stays
usable. The result's `rearm_expiry` records the mode read, the interval, the
deadline, whether a reset came and its time.

## USB class probes require finite device cleanup

`--kind usb-class` uses the existing [native probe contract](board-probe-contract.md).
The ELF must link `a733_usb2_native_poll`, the immutable probe marker and the
strong device-quiescence and interrupt-restoration hooks. Preparation creates
the standard probe launch record and uploads; capture validates the standard nonce,
cleanup flags, retired CPU mask, disabled watchdog and payload checksum.
The route needs no captured CPU clock state.

Every USB class probe requires `--approved-by coordinator` after review of the
source and current-cutoff evidence. Selecting `--kind probe` for the same linked
USB image preserves that requirement. The approval field records coordinator
authorization; it supplies no electrical evidence. VBUS approval remains pending.
The development wrapper accepts the same kind, descriptor and approval fields.

A finite accessory-free control must first implement a source-backed stop and
restore sequence under the probe contract. Its source and selected image must
establish whether VBUS is touched. No control image or OS class image is frozen
while these prerequisites remain unresolved. A watchdog reset records failure
and loses DRAM; it does not authorize reading retained application output.

Backup geometry includes the fixed `0x42200000..0x42a00000` USB memory arena only when
the actual writable, non-executable `.uncached_pool` load allocation and strong
linker bounds cover the exact range. Application result bounds remain unchanged.

## Qualify on port 3-1

The host checks build a deliberate watchdog probe:

```sh
~/.cache/sunstoneos/venv/bin/python3 -B checks/board-runner.py \
  --out /absolute/new/check-directory --hello /absolute/cpu-return-hello.elf
```

Without `--hello`, the check runs its fake board, queue and probe instruction
cases. Supplying the control ELF also checks real CPU and cached GPU preparation.
The following artifacts are already built in the local cache:

```sh
hello="$HOME/.cache/sunstoneos/build/board-runner-1031/merged-hello/sunstone-a733-os-hello.elf"
checks="$HOME/.cache/sunstoneos/build/board-runner-1031/probe-final"
gpu="$HOME/.cache/sunstoneos/build/gpu-bisect-1031/crumbs/ladder-wdt4/2-firmware/sunstone-a733-os.elf"
$board run "$hello" --port 3-1 --kind cpu-return
$board run "$gpu" --port 3-1 --kind gpu-return
$board run "$checks/qualification/watchdog-probe.bin" --port 3-1 --kind probe
```

Run these in order, inspecting each result before proceeding. The first expected
outcome is `returned`, with the exact hello-compute payload read over USB0
after the halt. The GPU control also predicts `returned`, with a decoded GPU
receipt. A native GPU failure instead produces its retained first
failure; it is physical evidence requiring investigation.

The final probe records `EL3_ENTRY` and parks without touching storage or
processor operating points. Its expected outcome is `watchdog-reset`, with
`breadcrumbs.this_run=true`, last stage `EL3_ENTRY`, `dram_lost=true` and
`quarantined=false`. Its CLI exit code is 1 because a watchdog reset is a failed
image run. It tests recovery without repeating a failed workload. Stop after
any unexpected transport failure or no-return and preserve the result path.

NPU image preparation requires the domain already ON. Under the port lock,
after reset, DDR preparation and the pre-run rail helper, the runner reads the
PCK clock gate at `0x070101ac`. A closed gate refuses PPU access. It then
requires the existing NPU AHB and MBUS gates at `0x020025c0` bit 6 and
`0x020025e0` bit 18 before reading PCK4 policy and status at `0x07064000`
and `0x07064008`. Both low nibbles must be 8. This admission writes no gate,
clock or power register and accesses no NPU engine register. CPU-only images
skip these reads. The run's journal (`run.json`) retains the fresh raw observations.

Offline `board.py check` requires captured values for all five registers;
missing, OFF or uncertain values refuse preparation. Modeled values in host
checks are specimens and establish no physical admission. A historical ON
observation cannot replace the live runner check.

A decoder's `decode` result is recorded as `decoded`, and the value of its optional `failures` function as `decoder_failures`; neither changes the outcome. A value that JSON cannot hold, such as bytes, is left out, and `decode_error` names the field and the serialization error instead; result.json is still saved, output.bin keeps the payload for a later decode, and `submit --wait` reports the run as not passed.
Malformed or incomplete thermal captures yield `failure-return` while retaining
the native return, application, GPU and thermal bytes.
