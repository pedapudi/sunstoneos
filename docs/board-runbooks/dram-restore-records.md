# DRAM training records for the development flow

**Status: passed twice on port 3-1 via SID default (2026-10-31).** Quick checks
took 34.116 and 34.117 ms with 879 PHY writes, 12,288 MiB reported and
`clock_point_result: 0` (`~/.cache/sunstoneos/evidence/dram-default-board-1031/3-1-{203259,204839}/`).
Explicit builds passed on both boards ([first restore test](dram-restore-test-1.md)).
Full-map March C- and temperature qualification remain open.

Running `tools/run-ddr.py` without `--build` restores a board's recorded PHY
training instead of running boot0's 4.4 s P-state 0 training, cutting total
runner time on port 3-3 from ~6.6 s (full training) to ~2.0 s (~14.5 s on a
failed restore with fallback, `~/.cache/sunstoneos/evidence/dev-runs-1031`).

## The runner restores by SID and trains fully when it cannot

```sh
FEL=~/.cache/sunstoneos/build/sunxi-a733/sunxi-fel
SUNSTONE_USB_PORT=3-3 python3 tools/run-ddr.py --fel $FEL
```

The runner reads the board's fixed 128-bit chip ID (SID, `0x03006200`–`0x0300620c`)
over FEL and loads `~/.cache/sunstoneos/ddr-records/chip-<4 hex words>.bin`
(for example `chip-32c05100-4c004900-58a30214-40892413.bin` on port 3-3).
Restore requires port reconnect access (`tools/usb-access.py check-session --port $PORT`)
because a failed restore recovers through a four-second WDT0 reset and one full
training.

| Outcome | Exit | Behavior and output |
| --- | ---: | --- |
| Restored and quick check plus both 4 KiB pages pass | 0 | `PASS: DRAM restored; quick check … ms; both 4 KiB pages match.` |
| Restore failed at runtime, followed by WDT0 reset and full training | 3 | `RESTORE FAILED: <reason>. Training fully once.` then `FALLBACK PASS` |
| Missing/invalid record, missing restore build or missing reconnect rule | 3 | `NO RESTORE: <reason>. Training fully once.` then `FULL TRAINING PASS` (no reset) |
| Refusal before device access (stale build, manifest mismatch, bad flags) | 1 | Prints cause with no lock or quarantine |
| Other runtime or transport failure | other | `Stopped: …`, keeping port lock and quarantine |

Exit 0 and exit 3 both leave DRAM trained and print
`DDR evidence for the next image: DIR` (`EVIDENCE/fallback` after a WDT0
fallback) to pass as `--ddr-evidence`. `run.json` (`session.json` before
2026-12-13) records `mode: "restore-by-sid"`, `record_path`, `outcome`
(`restored`, `fallback-full-training` or `full-training-without-restore`) and
`restore_skipped`. Override defaults with `--full-training`, `--records DIR`,
`--restore-build DIR`, `--fallback-build DIR` or explicit `--build DIR`.

## One-time setup on the host

Build the wrappers separately from the OS image. The repository supplies
the wrapper sources and pins the boot0 firmware by hash. Keep the firmware,
the restore set and per-chip training records outside Git. The runner needs
both build directories for the fast path and full-training fallback.

Once the restore set is available, run these commands. The builder refuses an
existing output directory. When testing DRAM changes, use fresh paths with
`--output` and verify the manifests. The runner rejects builds without the CPU clock return or final DRAM readback.

```sh
PY=~/.cache/sunstoneos/venv/bin/python
SET=~/.cache/sunstoneos/evidence/dram-final-readback-1031/restore-set-v5.json
$PY tools/prepare-ddr.py
$PY tools/prepare-ddr.py --variant restore --restore-set $SET \
  --output ~/.cache/sunstoneos/build/a733-ddr-restore
```

To rebuild the helper for the [November 2 board run](../evidence/memory-dma.jsonl)
(`1793604795633560445-80bc01fb`), run the commands from revision
`42ae21f45`. Its restore helper has SHA-256
`364ba9f1dd62f203beeb1e9f6245254c7583c79a0aaf53b42fb0fe3871d98cf0`.
Later changes to the shared card and USB restore source can change that
binary even with the same boot0 and training records.

Install the pre-built 2026-10-25 room-temperature records by SID.

```sh
R=~/.cache/sunstoneos/ddr-records; mkdir -p $R
F=~/.cache/sunstoneos/evidence/dram-final-readback-1031/records
cp $F/record-3-1.bin $R/chip-32c05100-4c004900-58a30214-40792413.bin
cp $F/record-3-3.bin $R/chip-32c05100-4c004900-58a30214-40892413.bin
```

## Capturing a board's record

A record bundles one board's 879 trained PHY registers, 20 parameter words,
boot0/strap identities and SID from a six-stage P-state-0-only capture.
`restore-set-v5.json` and `dram-restore-v6-1208/restore-set-v6.json` share the
same pinned `PROFILE_SHA256` (v6 lists only the ten capture directories kept
after the 2026-12-08 cleanup, while the two board records survive in `records/`).
`tools/training-record.py` accepts only the two boards in the restore set. A
third board needs its own captures, restore set and review, and trains fully
until then.

Recapture port `3-1` or `3-3` in one cold room-temperature lifetime.

```sh
PORT=3-1      # or 3-3
PY=~/.cache/sunstoneos/venv/bin/python
FEL=~/.cache/sunstoneos/build/sunxi-a733/sunxi-fel
C=~/.cache/sunstoneos/evidence/dram-training-capture-v5-20261025/port-$PORT
S=<new evidence directory>
T="<room temperature, minutes since power-on, load>"
$PY tools/prepare-ddr.py --variant pstate0 --output ~/.cache/sunstoneos/build/a733-ddr-pstate0
```

1. Start from a cold power-on at room temperature (warm-captured records are
   untested).
2. Train P-state 0 only (~4.4 s, expecting `Training result is = 7`, `2040 Mhz`,
   `dram_tpr13 = 10061` and `DRAM simple test OK.`) with
   `$PY tools/run-ddr.py --fel $FEL --build ~/.cache/sunstoneos/build/a733-ddr-pstate0 --evidence $S/p0-ddr`.
3. Capture all six stages in the same lifetime with
   `$PY tools/run-ddr-capture.py --fel $FEL --build $C/capture-build --ddr-evidence $S/p0-ddr --evidence $S/p0-capture-1 --temperature-note "$T"`.
4. Build the next generation record (current records are generation 1) and note
   the printed `record_name`.

   ```sh
   $PY tools/training-record.py from-capture --capture $S/p0-capture-1 \
     --restore-set $SET \
     --boot0 ~/.cache/sunstoneos/sources/board-boot/boot0_sdcard_orangepizero3w.fex \
     --generation 2 --output $S/record.bin
   ```

5. Archive the old record under `~/.cache/sunstoneos/ddr-records/old/`, copy
   `$S/record.bin` to `record_name`, and verify `PASS: DRAM restored` on a new
   lifetime with `tools/run-ddr.py --fel $FEL`.

## When a record is stale

Staleness appears as quick-check error 9, a RAM-page mismatch, a non-returning
restore or later memory errors, each triggering fallback training (~11 s extra
per boot). By contrast, readback errors (7 at the hook or 15 after `init_DRAM`)
indicate a restore-set or helper defect rather than ageing, so report them
instead of recapturing.

- **Off-temperature failure.** Return the board to room temperature and retest
  before recapturing.
- **Two room-temperature fallbacks on the same record.** Recapture.
- **boot0, parameter-set or hardware change.** Previous records no longer apply
  and boot0 changes require a new hook review.

## What limits the restore

- **No DRAM frequency scaling.** Restore clears `dram_tpr13` bit 2 (`10061`
  vs `10065`), programming 2040 MHz P-state 0 only (not 1165, 816 or 408 MHz).
  DRAM frequency scaling requires full training until lower P-states are
  captured and restored.
- **Room-temperature only.** Existing records carry unknown capture temperature
  (`INT32_MIN`) and the runner has no temperature gate. Warm starts at room
  temperature have passed, while hot and cold margins remain unqualified.
- **Record ageing.** Records captured on 2026-10-25 worked six days later.
  Across two P-state-0-only lifetimes, VREF bytes shifted by a median of 2
  codes (max 13) and some byte-lane delays by one coarse `0x40` step. Long-term
  drift is unmeasured.
- **Quick-check coverage.** The quick check tests 31 address lines and sixteen
  4 KiB windows below 3 GiB (plus boot0's 32 KiB simple test). Full-map 12 GiB
  March C- has not run after a restore.
- **Board scope.** Only the two boards in the restore set can restore.
