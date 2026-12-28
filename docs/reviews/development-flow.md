# Development flow and host writes

Use [one landing check](../landing.md#integration-evidence) for the combined
change. The [validation guide](../validation.md#select-the-integration-gate-explicitly)
covers selection and the [device review](robotics-and-inference.md) covers
hardware priorities.

## What survives a run

A build directory is safe to reuse only if another run may overwrite it.
Anything needed to diagnose a failure, verify a board result or recover a
device must survive that overwrite. Give each output one owner and release
it when its last consumer finishes.

| Owner | What to keep | When to release it |
| --- | --- | --- |
| Experiment or check | Command, result and any unique inputs or observations | Discard scratch after exporting the result. Use [`configure.py --once`](../build.md#reuse-compatible-host-builds) for a single image. Keep it until the board queue freezes it. |
| Gate slot | One incremental tree per configuration used by that slot | Reuse across revisions. Retire a disused configuration as a unit under the slot lock. Removing just the dependency files can hide header changes. |
| Gate run | Tested tree, base, selection, commands, verdicts, logs, timings and image hashes | Release passing scratch after its consumers finish. Preserve failed or inconclusive output until diagnosis. |
| Board runner | [Frozen inputs, measurements and recovery records](../board-runner.md#retain-board-evidence) | Share identical inputs by hash. Retire generated transfers only under the runner's rules. Keep archived readbacks. |

Use RAM for short-lived work that fits. If it would force swapping, use a
private temporary directory on disk and remove it on exit. Compress debug
data before freezing the image. Rewriting it later changes its identity.

### Cleanup order

1. **Stop accumulation at the producer.** Use the [gate's existing scratch
   and failure handling](../validation.md#temporary-files-and-retained-evidence).
   A successful repeat should update compatible builds and add a small run
   record. For a [manual check](../validation.md#find-the-checks-that-cover-a-change),
   omit `--output` to keep only failures. Count bytes written separately
   from bytes left on disk.
2. **Separate inputs from generated files.** Move durable test inputs to
   `inputs/` and recovery sets to `checkpoints/` under `~/.cache/sunstoneos/`. Update
   and verify each reader before retiring the old copy. The NPU catalogue
   lives at `inputs/npu-board/session-artifacts.json`. Keep its model, input
   and reference files together and update absolute paths when moving them.
   The offline card model in `checkpoints/card33-layout/` is separate from
   [recovery data for physical cards](../goal.md#preserve-recovery-and-storage).
   Keep current recovery ranges with their card identities. Release old
   captures when the owner clears them. Keep the runner's
   [DRAM helpers](../board-runbooks/dram-restore-records.md#one-time-setup-on-the-host).
3. **Release resolved failures.** Keep the first useful reproducer, its
   input identities, the observed failure and the check that verified the fix.
   Verify any archive before removing duplicates. Preserve the originals
   if the failure remains unexplained or the archive cannot reproduce it.
4. **Retire unused builds.** After removing an image recipe, run the
   [cleaner](../validation.md#temporary-files-and-retained-evidence) in
   `retired-images` mode. It can remove that recipe's complete builds
   without disabling a slot. Use `stale-builds` for disabled slots.
   When the build layout changes, check both slots for obsolete configurations
   under the slot lock. Cache hits can leave every file timestamp unchanged.

### References and deletion

For new work, keep one record per run. Refer to the run by ID and identify
each required input by path and hash. A command log can show where a build
ran even after that directory has been reused. Preserve the bytes for active
inputs, unique observations, recovery and unresolved investigations.

The cleaner still treats ambiguous legacy references as dependencies.
Check each reader before narrowing a reference to individual files.
If a copy fails, retain the source and report its location. The landing
tool's search window limits lookup time and cannot establish that an older
result is disposable.

## Measurements

The December 2026 measurements below cover the host. Device counters for December 13–14 recorded
about 2.86 TB of host writes across the machine (process attribution and NAND
wear cannot be inferred). Swap-out stayed unchanged across the two gates below.

### Power bundle builds

Out of 523 power-bundle builds inspected on December 21, only six were cache
hits (building both variants took ~5 s). Replacing per-revision trees with one
RAM snapshot per variant reduced retained space from **12,083,200 allocated
bytes** to **106,496 allocated bytes** (two receipts) across identical slot-0
outputs at `79aa337bd` and `70c4d7430` (65 provider files each, all four full
hashes identical).

| Variant | ELF SHA-256 prefix | Binary SHA-256 prefix | Passing host cases |
| --- | --- | --- | ---: |
| `opp33` | `0d26a8ad88c6` | `b47044fb5656` | 19 |
| `opp33-dcdc3` | `824aeb7f6a7a` | `b63c3c045422` | 10 |

[`checks/integration-gate.py`](../../checks/integration-gate.py) tests
post-link interruption, wrong variant, corrupt input, consumer failure and
recovery.

### Validation time and writes

Two slot-0 gates ran the same 153 checks (240 steps) and produced identical
SHA-256 hashes for all 40 images. The first linked 23 images with no reusable
interrupt proofs, while the second (after a host-only fix) reused all 14
eligible interrupt proofs after relocation checks.

| Measurement | `70c4d7430` | `5bfa5111e` |
| --- | ---: | ---: |
| Passed steps | 239 | 240 |
| Failed steps | 1 | 0 |
| Image builds that linked | 23 | 0 |
| Interrupt audit | 109.0 s | 18.3 s |
| Gate step wall time | 298 s | 236 s |
| Process `write_bytes` | 1,303,314,432 | 913,530,880 |
| Process `cancelled_write_bytes` | 425,492,480 | 438,677,504 |

Reproducible directories under `~/.cache/sunstoneos/build/` are
`gate-land-codex-flow-1221-1221-111906` and
`gate-land-codex-flow-1221-1221-112532` (`affected.json`, `commands.txt`,
`images.json`, `timing.txt`, `summary.txt`, `image-irq-general-regs.log`).
Compare `write_bytes` and `cancelled_write_bytes` separately because CMake
creates and deletes temporary comparison files and one process can cancel
another's dirty pages. An earlier 514-step comparison (`dd22f83b6`,
`a352d5866`) dropped process writes from 18.6 GB (disk scratch) to 2.83 GB
(RAM evidence) and 2.13 GB (RAM step temporaries, peaking at 3.3 GB RAM, with
1.18 GB from configuration and 0.78 GB from builds).

### Model source discovery

[`checks/check-index.py`](../../checks/check-index.py) shares CMake replies
among recipes with identical configure commands in RAM (falling back to cache
disk) and persists dependency lists in `index-graph`. At `99feb7484`, scanning
all 17 non-OS recipes took 18.6 s cold (one checkout, 12 configurations, 234
source entries, 7,799 bytes JSON) and 0.087 s warm.
[`checks/affected-checks.py`](../../checks/affected-checks.py) verifies target
separation, recipe removal and reuse.

### Linked scheduler checks

Running all 90 linked scheduler guest cases (10 models, 1 wake regression, 27
delay cases, 52 injected faults, zero reuse) dropped from **762.7 s** at
`27e26d83d` to **258.7 s** at `3e806dd55` (-66% on the scheduler step) by
running independent faults across seven gate workers (`gate-land-codex-flow-1221-1221-143119`
vs `gate-land-codex-flow-1221-1221-144906`).

### Where the time went in the 240-step comparison

The slowest passing steps were GPU compiler validation (84.5 s, triggered via
`tools/host_evidence.py`), linked scheduler checks (83.0 s), the gate fixture
(63.7 s) and QEMU boot (57.8 s). In `ec0b8c743`,
[`checks/pvr-pco-fte-invariant.py`](../../checks/pvr-pco-fte-invariant.py)
shared identical compiler adapters (7 linked instead of 55), cutting the shader
phase from 26.92 s (624 MiB scratch) to 6.86 s (86 MiB scratch) across all 30
programs and 7,735 instruction groups, excluding the fresh Mesa build.

### Limiting retained files

Run [single host checks](../validation.md#find-the-checks-that-cover-a-change)
for local edits, use sparse copies (`harness.copy_image`, where a 32 MiB sparse
image uses 4 KiB on disk) and rely on the gate's
[retention and sparse zstd failure archiving](../validation.md#temporary-files-and-retained-evidence)
and 32 MiB host-shim ccache. Replaying `gate-os-services-1214-pre4` (33 failed
build roots, 2,731.7 MiB) with sparse `tar` + `zstd -1` compressed to
658,139,792 bytes.

## Next improvements

1. **Reuse deterministic checks after a failed gate.** Allow a passing
   linked-image check to skip rerunning after an unrelated failure only when
   image bytes, checker code, arguments, fixtures and tool versions all match
   (never skipping timeouts or repeatability studies).
2. **Start ready checks while the last builds finish.** Overlap independent
   checks with remaining builds while honoring worker caps, memory guards,
   board timing and exclusive timing locks, only if traces show a net speedup.
