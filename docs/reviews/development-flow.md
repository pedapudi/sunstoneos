# Development flow and host writes

**21 December 2026.** For ordinary edits, keep a compatible
build directory, run the experiments the engineering question needs and
let the coordinator integrate the combined change once. A fresh build,
an alternative implementation or a sustained test can provide evidence
that an incremental build cannot. Choose the experiment on that basis.

[Landing and reuse](../landing.md#integration-evidence) ·
[Gate and evidence](../validation.md#select-the-integration-gate-explicitly) ·
[Device priorities](robotics-and-inference.md)

## What the gate should keep

| Work | Keep | Release |
| --- | --- | --- |
| Compiler and linker | One incremental build per slot and configuration | Per-step scratch when the step ends |
| Gate decisions | Tested tree, base, scope, selected inputs, verdicts and timings | Duplicate copies of the record in the lookup index |
| Power bundles | One manifest per passing variant, complete inputs and outputs on failure | Successful host-only intermediates after their consumers finish |
| Board work | Exact submitted bytes, admission and recovery records | Only unreferenced outputs after checking their owners |

A directory count alone says little about waste. Two configurations can
compile the same source with different flags. Concurrent writers need
different directories. Avoid rebuilding and retaining duplicate outputs
when the inputs match. Review the dry run of
`tools/clean-generated.py stale-builds DAYS` before retiring older builds.
The age sweep protects active configurations and gate records, including
records stored under repeated labels.

## Measurements

These are host results. The December 13–14 device counters showed about
2.86 TB of host writes across the machine. The available data cannot
assign a fraction to each process or establish NAND wear. The recorded
swap-out counter stayed unchanged across the two gates described below.

### Power bundle builds

The CPU rail checks exercise two variants of the same probe. Of 523
recorded bundle builds and hits in the top-level gate summaries inspected
on December 21, six were cache hits. The cost of building both variants
was about five seconds. Keeping a writable copy per revision yielded little
reuse. An interruption after linking could leave an incomplete build
that the gate would accept.

For the same two variants, compare slot 0 at `79aa337bd` and `70c4d7430`.
The toolchain hashes, platform object hashes and provider maps match.
Each provider map contains 65 files. The gate now takes one snapshot per
variant and exposes it through both manifest fields. The passing pair
retains two receipts, **106,496 allocated bytes**, in place of two trees
using **12,083,200 allocated bytes**. The measurements include the files
and directories specific to those outputs. They exclude shared builds
and logs. Allocation measures retained space. It cannot establish a
corresponding reduction in SSD writes.

| Variant | ELF SHA-256 prefix | Binary SHA-256 prefix | Passing host cases |
| --- | --- | --- | ---: |
| `opp33` | `0d26a8ad88c6` | `b47044fb5656` | 19 |
| `opp33-dcdc3` | `824aeb7f6a7a` | `b63c3c045422` | 10 |

All four full hashes matched their earlier files. The two variants remain
distinct. The [gate fixture](../../checks/integration-gate.py) covers an
interruption after linking, a wrong variant, corrupt input, a failed
consumer and recovery. Physical admission remains separate.

### Validation time and writes

Two gates in slot 0 selected the same 153 checks and ran the same 240
steps. They recorded identical SHA-256 values for all 40 images. The first
gate linked 23 images and had no reusable interrupt proofs. The second
followed a host-only fix. It reused the outputs, verified the required
relocations and matched the saved proofs for all 14 eligible images.

| Measurement | `70c4d7430` | `5bfa5111e` |
| --- | ---: | ---: |
| Passed steps | 239 | 240 |
| Failed steps | 1 | 0 |
| Image builds that linked | 23 | 0 |
| Interrupt audit | 109.0 s | 18.3 s |
| Gate step wall time | 298 s | 236 s |
| Process `write_bytes` | 1,303,314,432 | 913,530,880 |
| Process `cancelled_write_bytes` | 425,492,480 | 438,677,504 |

The first gate kept evidence from a failing host fixture. The fixture
confused the parent and child gates' paths and reused timing data between
cases. The corrected fixture passed all 59 cases. Both gates ran both
power variants. Host load, cached work and failure retention differed
between runs. This comparison describes one incremental change. It
cannot isolate a speedup from parallelism alone. Gate step time excludes
selection, queuing and pushing. Independent steps overlap in time.

For reproducibility, look under `~/.cache/sunstoneos/build/` for the
December 21 runs `gate-land-codex-flow-1221-1221-111906` and
`gate-land-codex-flow-1221-1221-112532`. Compare `affected.json`,
`commands.txt`, `images.json`, `timing.txt`, `summary.txt` and
`image-irq-general-regs.log`. The write counters cover the gate and the
children it waited for. Keep cancellations separate since one process can
cancel another's dirty pages. Neither value measures physical SSD wear.

An earlier 514-step comparison recorded 18.6 GB of process writes with
disk-backed scratch, 2.83 GB with RAM evidence and 2.13 GB after moving
step temporaries into RAM. RAM scratch peaked at 3.3 GB. Those changes
landed in `dd22f83b6` and `a352d5866`. The selection differed from
the 240 steps above. Of the 2.13 GB in the earlier comparison, 1.18 GB
came from configuration and 0.78 GB from builds. CMake often writes a
temporary file to compare it with an existing file, then removes the
temporary. Check the cancellation counter alongside gross writes.

### Model source discovery

The [selector](../../checks/check-index.py) uses the recipe table of
each revision, including targets removed from the current checkout. It
extracts a historical tree on the first cache miss and removes it when
the inventory closes. Recipes with the same project and configure command
share a CMake reply. Each target retains its own list of dependencies.
The checkout and one reply at a time use executable shared memory when
space and inodes permit. The cache directory provides the fallback.

A cold scan of all 17 non-OS recipes at `99feb7484` took 18.6 seconds with
one checkout and 12 configurations. The warm scan took 0.087 seconds with
no extraction or configuration. All 234 source entries matched the saved
lists for that revision. The 17 JSON files totaled 7,799 bytes. The test
placed those files in RAM too. Ordinary runs persist them in `index-graph`.
These timings cover model discovery only. The
[selection fixture](../../checks/affected-checks.py) checks target
separation, removal of both recipes and reuse after checkout cleanup.

### Linked scheduler checks

The same 90 guest cases ran at `27e26d83d` and `3e806dd55` with zero
reused results. The linked scheduler step took **762.7 s and 258.7 s**
respectively. Both runs passed the ten unmodified models, the wake
regression, 27 delay cases and 52 injected faults. The second run used
seven workers from the gate budget. Independent faults ran concurrently.
The healthy publication model completed all 16 rounds. With the relay
removed, the first stranded task established failure, and the fixture
printed the counters after both waiters finished.

Compare `timing.txt` and `evidence/images/scheduler-control-linked-0/`
under `gate-land-codex-flow-1221-1221-143119` and
`gate-land-codex-flow-1221-1221-144906` in the build cache. The gates
had different selections and competing work. The 66% reduction applies
to the observed scheduler step. Total gate durations cannot establish
the same saving for a full landing.

### Where the time went in the 240-step comparison

The slowest step in the passing gate spent 84.5 seconds checking GPU
compiler output. The only changed input it listed was
`tools/host_evidence.py`. It reaches that module through the GPU tools.
The other expensive checks were linked scheduler behavior
(83.0 s), the gate fixture (63.7 s) and QEMU boot (57.8 s).

The [compiler check](../../checks/pvr-pco-fte-invariant.py) builds patched
Mesa in temporary storage. It shares identical compiler adapters within
the run. Each program still gets an independent compilation, reference
comparison and inspection of both representations. Against the same Mesa
build, `ec0b8c743` linked seven adapters in place of 55. The shader phase
took 6.86 s versus 26.92 s and used 86 MiB versus 624 MiB of scratch.
All 30 programs, both sets of 7,735 instruction groups and the result
report matched. The comparison excludes the fresh Mesa build.

### Limiting retained files

Use [one named host check](../validation.md#find-the-checks-that-cover-a-change)
when its behavior covers the edit. The runner publishes compact passing
records and preserves failed outputs. A sparse image just over 32 MiB
occupied 4 KiB after the fixture copied it across filesystems. Ordinary
copies can fill every hole in a multi-gigabyte image.
The [host RTOS fixtures](../../checks/host_rtos.py) use a separate ccache
with a 32 MiB eviction target. The target is approximate. The linker's
temporary objects survive cache eviction until the link finishes.

The [gate](../validation.md#temporary-files-and-retained-evidence) compresses
distinct failed build roots directly from the locked slot. For example,
`gate-os-services-1214-pre4` retained 33 roots after one missing header.
Streaming those saved roots through GNU tar with sparse files and zstd
level 1 produced 658,139,792 bytes for 2,731.7 MiB of input. This is a
replay of one historical failure. The archive size excludes other device
writes. Keep the original failure until its owner has diagnosed it.

These policies limit duplicate files within a run and across fixture builds.
Gate history, manual builds, board submissions and captured evidence have
independent lifetimes. Before retiring them, check the recorded paths and
whether a subsequent run still needs those exact bytes.

## Next improvements

1. **Avoid repeating successful checks after a failure.** A failed gate
   cannot establish a passing tree. A single deterministic check can still
   supply evidence if its complete inputs match. Start with an expensive
   linked-image check. Require matching image bytes, checker and helper
   code, arguments, fixtures and tool versions. Recheck on missing inputs
   or a previous timeout. Keep repeatability and timing studies explicit.
2. **Start checks as their inputs become ready.** The gate finishes all
   builds before it starts checks. A ready queue could overlap independent
   work with the last builds. Respect the worker limit, memory guard, board
   timing and exclusive timing checks. Keep the simpler schedule unless
   traces show a shorter path to a trustworthy result.
