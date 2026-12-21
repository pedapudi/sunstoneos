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

### Where the time went

The slowest step in the passing gate spent 84.5 seconds checking GPU
compiler output. The only changed input it listed was
`tools/host_evidence.py`. It reaches that module through the GPU tools.
The [compiler check](../../checks/pvr-pco-fte-invariant.py) builds patched
Mesa in its own fresh output directory. Its reuse stamp disappears with
that directory. The other expensive checks were linked scheduler behavior
(83.0 s), the gate fixture (63.7 s) and QEMU boot (57.8 s).

Separate host compiler setup from evidence creation first. Reuse an
existing verified compiler build when the archive, patches, compiler,
libraries and options match. Check all 30 programs against both the
intermediate representation and the encoded instructions. Compare the
same 7,735 groups in each representation for this revision. Account for
retained build space before adopting another persistent cache.

## Next improvements

1. **Avoid repeating successful checks after a failure.** A failed gate
   cannot establish a passing tree. A single deterministic check can still
   supply evidence if its complete inputs match. Start with an expensive
   linked-image check. Require matching image bytes, checker and helper
   code, arguments, fixtures and tool versions. Recheck on missing inputs
   or a previous timeout. Keep repeatability and timing studies explicit.
2. **Share CMake configuration work.** The build graph currently configures
   targets separately even when they share a project and flags. Group
   targets by the complete configure command and source tree. Compare the
   resulting source lists with CMake's file API, including deletion and
   rename cases. Keep temporary graph builds in bounded scratch and cache
   the lists. Check cold selection cost separately from build time.
3. **Start checks as their inputs become ready.** The gate finishes all
   builds before it starts checks. A ready queue could overlap independent
   work with the last builds. Respect the worker limit, memory guard, board
   timing and exclusive timing checks. Keep the simpler schedule unless
   traces show a shorter path to a trustworthy result.
