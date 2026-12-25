# DRAM training captures on ports 3-1 and 3-3

**Status: ten room-temperature lifetimes completed on 2026-10-25 (all passing).**
Cold and warm temperature captures await future power cycles.

| Board | Four P-states | P-state 0 only | Initialization only |
| --- | --- | --- | --- |
| 3-3 | `board-session-20261025-21`, `-36` | `-25`, `-27` | `-34` |
| 3-1 | `board-session-20261025-26`, `-36` | `-31`, `-35` | `-33` |

Measured `DRAM BOOT DRIVE INFO` to `Actual DRAM SIZE` intervals were
5,088–5,102 ms (four P-states), 4,437–4,451 ms (P-state 0 only) and 40 ms
(initialization only, `Training result is = 7` at 36 ms, `dram_tpr10 = 0x80010000`,
failing simple test as predicted). Each lifetime captures twice to separate
`status`, `lifetime`, `board` and `constant` registers via
`tools/analyse-ddr-captures.py`. See [first restore test](dram-restore-test-1.md)
for how these captures produced the 899-entry v5 restore set.

The capture writes no storage, stages its reader in SRAM (`0x71000` and
`0x85000`) and DRAM (`0x43000000`–`0x43258000`), and temporarily toggles only
`MicroContMuxSel` (`0x0aaa0000`) and `UcclkHclkEnables` (`0x0aa80100`) before
restoring both. Earlier capture sets (`dram-fast-boot-20261025`, v1, v2, v4)
are superseded by v5 below.

## Frozen inputs

`F=~/.cache/sunstoneos/evidence/dram-training-capture-v5-20261025` (built from
`work/dram-fast-boot-1025` at `84de8552`, byte-identical across `port-3-1` and
`port-3-3`).

| Input | SHA-256 prefix |
| --- | --- |
| `capture-build/manifest.json` (388 B `ddr-capture.bin` at `0x85000`: `0da3194f…`) | `6cb19cbf…` |
| `capture-sram/manifest.json` (reader `f9aa11e8…`) | `bd2c4a6e…` |
| `ddr-pstate0/manifest.json` (wrapper `efe58d3b…`) | `d3f61d2f…` |
| `ddr-init-only/manifest.json` (wrapper `31c5435e…`) | `fbcc95f7…` |
| `$F/source/tools/run-ddr-capture.py` / `analyse-ddr-captures.py` / `run-ddr.py` | `812a2227…` / `581a9f3d…` / `ea7a597a…` |
| `~/.cache/sunstoneos/build/a733-ddr/manifest.json` (wrapper `a401ce2b…`) / `sunxi-fel` | `4f20beed…` / `4a54cdc1…` |

`freeze.json` stores full hashes and host check results (`checks/ddr-capture.py`
and `checks/ddr-capture-analysis.py` remain active, while earlier standalone
variant-wrapper checks were retired with their results preserved in `freeze.json`).

| Stage | Content | Registers | Bytes |
| --- | --- | ---: | ---: |
| 1 | SID `0x03006200`–`0x0300620c` and thermal calibration `0x03006244`–`0x0300624c` | 7 | 28 |
| 2 | boot0 save window (2 regs × 9 lanes × 4 byte blocks) | 72 | 144 |
| 3 | Controller (`0x0a020000`, `0x0a021800`, `0x0a021d00`, `0x0a030000`, `0x0a110000`, `0x0a510000`) | 1,842 | 7,368 |
| 4 | PHY blocks over boot0 extents (APB-only, DRTUB, master, `0x30000`, 4 byte lanes, ACSM, initeng, `0xa0000`) | 32,007 | 64,040 |
| 5 | Training firmware message block (`0x0a9b0000`) | 1,233 | 2,468 |
| 6 | PHY `0x0000`–`0xbfff` (`0x0a900000`–`0x0a917fff`, unused by boot0, runs last) | 49,152 | 98,304 |

## Commands for one lifetime

Start from a fresh cold power-on with reconnect permissions verified
(`tools/usb-access.py check-session --port $PORT`).

```sh
PORT=3-1      # or 3-3
PY=~/.cache/sunstoneos/venv/bin/python
FEL=~/.cache/sunstoneos/build/sunxi-a733/sunxi-fel
V=~/.cache/sunstoneos/evidence/board-bundles-20261023
F=~/.cache/sunstoneos/evidence/dram-training-capture-v5-20261025
C=$F/port-$PORT
S=<new evidence directory>
T="<temperature note>"

$PY -B $V/common/bundle-run.py $PORT $S/dc-ddr 300 \
  "Board $PORT: cold DDR before the DRAM training captures" \
  "boot0 trains LPDDR5 and reports stage 5 with 12,288 MiB; both 4 KiB pages read back." \
  -- $PY -B $F/source/tools/run-ddr.py --fel $FEL \
     --build ~/.cache/sunstoneos/build/a733-ddr --evidence $S/dc-ddr

for N in 1 2; do
  $PY -B $V/common/bundle-run.py $PORT $S/dc-capture-$N 300 \
    "Board $PORT: DRAM parameter block, chip ID and controller and PHY register capture" \
    "The mailbox equals dc-ddr's; stages 1 to 6 complete with MicroContMuxSel read as 1." \
    --artifact $C/freeze.json --artifact $C/capture-build/manifest.json \
    -- $PY -B $F/source/tools/run-ddr-capture.py --fel $FEL --build $C/capture-build \
       --ddr-evidence $S/dc-ddr --evidence $S/dc-capture-$N --temperature-note "$T"
done
```

Stop on any nonzero exit (the runner keeps the port lock and quarantines the
instance). If stage 6 hangs the bus, future captures on that board pass
`--stages 5`.

## Schedule

Remaining captures target cold (at least one hour unpowered in a cool room) and
warm (within one minute of power removal after sustained CPU/memory load)
P-state-0-only lifetimes to set the THS temperature band (8 power cycles total,
4 per board).

| Kind, per board | Room temperature | Cold | Warm | Still needed |
| --- | --- | --- | --- | --- |
| P-state 0 only (`p0-`) | 2, done | 2 | 2 | 2 cold, 2 warm |
| Initialization only (`in-`) | 1, done | — | — | none |
| Four P-states (`dc-`) | 1, done | — | — | none |

A WDT0 relaunch resets MBUS/NSI/DRAM and retrains, but keeps DRAM rails up and
starts warm without recreating power-on PHY state. Until a comparison proves
relaunch values stay within cold-start spread, temperature captures require
power cycles. Analyze completed batches on the host with
`tools/analyse-ddr-captures.py` (`--trained-kind pstate0 --baseline-kind
init-only --exclude-block phy-csr-0xa0000`). Parameter words `n` start at
offset `0x400` of `bootparam-buffer.bin` (words 32–51 are file words 288–307).
See [first restore test](dram-restore-test-1.md) and
[operator limits](dram-restore-records.md#what-limits-the-restore) for set
agreement, spread and residual risk.

## Predictions and pass criteria

A run passes when every command exits 0 and all six checks hold.

- `dc-ddr/firmware.log` shows results `7` for P-states 1, 2, 3 and 0,
  `12,288 MiB`, 5,083–5,103 ms interval and `select dram para5`.
- Each capture `run.json` (`session.json` before 2026-12-13) has
  `complete: true`, all six stages done and matching `port`.
- `muxsel` reads `1` in every PHY stage (`ucclk` is recorded with no
  prediction).
- Stage 1 chip ID is constant per board and distinct across boards.
- `parameter_block` words 0–31 match `dc-ddr/dram-parameters.bin`
  (`dram_tpr13 = 0x10065`), words 32–51 are nonzero and identical across the
  two captures, and words 52–127 are zero.
- Stage 2 halfwords are below `0x80` (record any exception and continue).

## P-state-0-only and initialization-only captures

Both variants passed independent review on 2026-10-25 (and `a1caa6f3` for
SRAM-only init-only capture).

- **P-state 0 only.** Use `--build $C/ddr-pstate0` (`p0-ddr`, `p0-capture-1`,
  `p0-capture-2`). Expect one `Training result is = 7` (`2040 Mhz`),
  `12,288 MiB`, `DRAM simple test OK.`, 4,400–4,650 ms, `dram_tpr13 = 0x10061`,
  `dram_tpr10 = 0x925f0000`, `0x0a9b0010 = 0x125f`, nonzero parameter words
  32–51 and six stages.
- **Initialization only.** Use `--build $C/ddr-init-only --allow-untrained`
  (`in-ddr`) and `--build $C/capture-sram --allow-untrained` (`in-capture-1`,
  `in-capture-2`, storing tables at `0x4a000` and results at `0x4b000`–`0x5f9a4`
  and omitting stage 6). Expect return to FEL within 30 s, `Actual DRAM SIZE =12288 M`,
  `dram_tpr13 = 10061`, failing simple test (`dram_mib = 0`, `dram_tpr10 = 0x80010000`),
  five completed stages and power removal afterward.

## After the runs

Each `stageN-*.bin` stores registers in table order per `manifest.json`'s
`entries` list. `analyse-ddr-captures.py` outputs `restore_candidates` and
`varying` to feed the reviewed restore set.
