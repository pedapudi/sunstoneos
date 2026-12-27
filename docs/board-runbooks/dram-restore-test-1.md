# First DRAM training-restore test (FEL path)

**Status: passed on both boards on 2026-10-31** with the clocked post-`init_DRAM`
readback helper below, and `tools/run-ddr.py` now restores by default
([operator runbook](dram-restore-records.md)). Full-map March C- and
temperature qualification remain open. This page records the 2026-10-31 FEL
bring-up iterations that narrowed the restore set from 1,036 to 899 entries
(879 PHY registers plus 20 parameter words), together with the frozen SRAM map,
artifact hashes and qualification ladder.

## The first board run stopped at a byte-lane register that does not hold a write

On 2026-10-31 (port 3-1, warm start after WDT0 reset, `dev-runs-1031/3-1-ddr-restore`),
the 1,036-register v3 set succeeded on entries 1–19 and failed entry 20 at
`0x0a9200e6` (PHY CSR `0x10073`, lane 0 offset `0xe6`), reading `0` instead of
`6` under mask `0x37`. Fallback trained fully in 14.4 s.

Because entries 1–19 in the same lane held their writes and `0x0a9200e6` is
absent from STMicroelectronics' TF-A v2.12.0 PHY header (`ddrphy_csr_all_cdefines.h`,
BSD-3-Clause, SHA-256 `96402f78fab3ba132a78e91a5144e6c921991f9a04bfabab34bb7b70cfd453a3`),
never addressed by boot0, and identical across all sixteen trained captures, it
is hardware status. Removing status offsets `0xe0`, `0xe2`, `0xe6`, `0xe8` and
`0x1c4` across all lanes cut 95 entries (to 941), and the helper was updated to
finish the pass and report the mismatch count plus the first five mismatches.
`checks/ddr-restore.py --reproduce` reproduces mailbox words 7–13 from the
frozen v3 build.

## The second board run found 125 registers that do not hold a write

Running the 941-entry v4 set on port 3-1 (`dev-runs-1031/3-1-ddr-restore-v4`,
and repeated with the clock-return build in `3-1-ddr-clock-restore` with 124
mismatches) wrote all 921 PHY entries and hit 125 readback mismatches (error 7).
The mailbox named the first five.

| Index | Register | Byte-lane offset | Written | Read |
| --- | --- | --- | --- | --- |
| 19 | `0x0a92011e` | `0x11e` (lane 0, CSR `0x8f`) | `0x9a` | `0x0000` |
| 24 | `0x0a9201ac` | `0x1ac` (lane 0, CSR `0xd6`) | `0x52` | `0x0053` |
| 25 | `0x0a9201ae` | `0x1ae` (lane 0, CSR `0xd7`) | `0x381` | `0x031f` |
| 26 | `0x0a9201b6` | `0x1b6` (lane 0, CSR `0xdb`) | `0xf9f` | `0x05a1` |
| 27 | `0x0a9201b8` | `0x1b8` (lane 0, CSR `0xdc`) | `0xfa` | `0x0096` |

Offset `0x11e` mirrors `0x4c`/`0x4e` (8 hardware copies), and lane-0 offsets
`0x1aa`–`0x1be` (21 entries) are PHY-generated values. To classify the
remaining 96 mismatches, a diagnostic survey build logged every entry before,
immediately after and at the end of the pass.

## The survey run classifies every entry

With `D=~/.cache/sunstoneos/evidence/dram-survey-1031`, run the diagnostic
survey helper after a WDT0 reset to write `survey.json` naming every mismatch
(use `record-3-3.bin` on port 3-3).

```sh
tools/run-ddr.py --fel ~/.cache/sunstoneos/build/sunxi-a733/sunxi-fel \
  --build $D/build-survey --record $D/records/record-3-1.bin \
  --fallback-build $D/build-full --evidence $S/rs-survey
```

## The survey run separated wide-memory words from registers the PHY owns

On port 3-1 (`dev-runs-1031/3-1-ddr-survey`, hook-time `MicroContMuxSel = 1`,
`UcclkHclkEnables = 3`, `MicroReset = 1`), 399 of 921 entries held immediately,
397 already matched, 83 held by end-of-pass and 42 never held.

| Group | Mismatched immediately | Wrong at end |
| --- | ---: | ---: |
| ACSM memory (`0x0a982000`, CSR `0x41000`) | 80 | 1 |
| PHY data memory (`0x0a9b0000`, CSR `0x58000`) | 8 | 4 |
| `0x30000`/`0x31000` blocks (`0x0a960000`, `0x0a962000`, offsets `0x15e`–`0x17c`) | 10 | 10 |
| Byte-lane offset `0x11e` | 8 | 8 |
| Byte-lane offsets `0x1ac`–`0x1ba` and `0x130` | 19 | 19 |

- **Wide memories.** ACSM (8-byte words) and PHY data memory (4-byte words)
  commit a write only when the highest halfword is written. The 5 end-of-pass
  mismatches (`0x0a9822b8`, `0x0a9b0030`, `0x0a9b0058`, `0x0a9b00dc`,
  `0x0a9b00e0`) lacked their highest halfword in the set. Updating the helper
  to write whole wide words in ascending halfword order fixed all five.
- **PHY-owned registers.** The other 37 mismatches plus 5 matching members of
  the same groups (including `0x0a940014`) are hardware copies or PHY-generated
  status. Excluding all 42 produced the 899-entry **v5 restore set** (879 PHY
  registers plus 20 parameter words). Every trained delay and VREF register
  held.

## The clocked readback restored DRAM on both boards

Builds from `dram-final-readback-1031/` (commit `30e575a0`, 2026-10-31).

| Run | Result |
| --- | --- |
| Port 3-1 survey (`dev-runs-1031/3-1-ddr-final-survey`) | Error 0, 879 writes, 1 hook call, 262,392 checked bytes, quick check 36.374 ms, both 4 KiB pages match, exit 0 (398 held, 393 already matching, 88 wide-stored, 0 mismatches). |
| Port 3-3 restore (`dev-runs-1031/3-3-ddr-final-restore`) | Error 0, 879 writes, quick check 34.028 ms, both 4 KiB pages match, exit 0 (~2.0 s total vs ~6.6 s plain full training in `3-3-ddr-clock-plain-2`). |

Both firmware logs reported `Training result is = 7` at 36 ms, `12288 M` 6–7 ms
later with `dram_tpr13 = 10061`, `DRAM simple test OK.`, and `clock_point_result = 0`.

## The v5 run held every write; the readback after init_DRAM read the data memory with its clock stopped

Before the clocked-readback fix, the first v5 run (`dev-runs-1031/3-1-ddr-v5-survey`)
had zero mismatches at the hook and passed boot0's simple test, but failed the
post-`init_DRAM` readback with 18 mismatches across `0x0a9b0030`–`0x0a9b003a`
(all reading `0`). boot0's `0x57310` sets `UcclkHclkEnables = 3` to read
message-block timing and leaves it `0`, causing APB reads of PHY data memory to
return `0`. Fixing the post-`init_DRAM` pass to clear `MicroContMuxSel`, set
`UcclkHclkEnables = 3`, read all entries, restore the previous clock value and
re-set `MicroContMuxSel = 1` (reporting mismatches as error `15`) produced the
passing runs above.

## The restore set comes from the existing lifetimes

Derived from the ten 2026-10-25 lifetimes ([capture runbook](dram-training-capture.md))
by `tools/analyse-ddr-captures.py`, uniting per-board P-state-0-only minus
initialization-only diffs and excluding `0xa0000` (unwritten by P-state-0-only
path), APB-only/DRTUB firmware controls, `dram_tpr10`, 27 fixed message-block
inputs, controller MR-read result words (`0x0a02002c`, `0x0a020040`,
`0x0a110094`, `0x0a510094`), status lane offsets (`0xe0`, `0xe2`, `0xe6`,
`0xe8`, `0x1c4`) and the 42 PHY-owned registers found in the survey. Values
come from a single P-state-0-only capture per board (`-27` on 3-3, `-35` on
3-1) with MR14/MR15 carried in parameter words 50–51 via `dram_tpr1` bit 31
(MR12 is not captured).

## Implemented RAM-only preparation

1. **Record builder.** `tools/training-record.py from-capture` packs chip ID,
   boot0 checksum (`0x2fce7bb3`), parameter-set index 5, strap CRC
   (`0xf874a6a5`), temperature fields, masked PHY runs and MR14/MR15 into an
   11,640-byte record.
2. **Restore wrapper.** `tools/prepare-ddr.py --variant restore` hooks boot0 at
   `0x56142` to run the masked writer and readback, then runs the clocked
   post-`init_DRAM` readback and Part A quick check (31 address-line words plus
   sixteen 4 KiB windows below 4 GiB, 262,392 bytes each way). On failure it
   restores the FEL head and returns without in-place retraining so
   `tools/run-ddr.py` can reset via WDT0 and train fully once.

## Host evidence and SRAM bounds

Frozen artifacts live in `~/.cache/sunstoneos/evidence/dram-final-readback-1031/`.
Active host checks are `checks/ddr-capture-analysis.py`, `checks/ddr-restore.py`
(22 restore cases, 23 survey cases, `--reproduce` on v3, and 2,247,330 nominal
Unicorn instructions under a 4,000,000 limit) and
`checks/training-record-copies.py` (32 paired-copy cases and 24 sector
interruption points). Earlier standalone host/wrapper/card check scripts were
consolidated or retired while their recorded results remain in
[dram-training-restore.jsonl](../evidence/dram-training-restore.jsonl).

| Artifact or reservation | Address and size |
| --- | --- |
| Wrapper | `0x85000`, 1,004 B (restore) / 892 B (plain), limit 4 KiB |
| Mailbox | `0x86000`, 128 B |
| Record | `0x87000`, 11,640 B, reservation 24 KiB |
| FEL head shadow | `0x8e000`, 12 KiB |
| Helper and address/mask table | `0x92000`, 9,684 B (9,912 B survey), reservation 32 KiB |
| Survey buffer (survey build) | `0x96000`, 7,096 B |
| Private stack | `0x9b000..0x9f000`, 16 KiB |

| File | SHA-256 |
| --- | --- |
| `restore-set-v5.json` | `7c8ae56d522515bc50acce99793436dfaed75805a33b6b87aa7c8e4681d40868` |
| `build-restore/ddr-restore.bin` | `364ba9f1dd62f203beeb1e9f6245254c7583c79a0aaf53b42fb0fe3871d98cf0` |
| `build-restore/ddr-entry.bin` | `3e7e62aec993da2dd2e7825c958f3be35472c26fa6d6af951f4324aac0ce6e5f` |
| `build-restore/manifest.json` | `9ba0eb09b85fe44345748dbf318caf364c6eca4f17de373e2ad94f395c773e65` |
| `build-survey/ddr-restore.bin` | `06b277aca5083f07427eb42a5ce50fe1060cc5048fb1c747f2a6b8a04742c3d7` |
| `build-survey/manifest.json` | `f4f0c909495cb65b9a0abeacaa2b28ab774694fa914ffeeedf72935aeda71f14` |
| `build-full/ddr-entry.bin` | `c40264b9961a5420dc218389931ee0a6d5e91296ca0608e028fe56a5563cf961` |
| `build-full/manifest.json` | `635db5a01ef60c5e8168f37b10a2e878e3d4a45eb3184e370694c8402121a10f` |
| `records/record-3-3.bin` | `c82e0a324c9748984b98081d61a3deb65ffd9e73e823d86fb883ab771cce22fa` |
| `records/record-3-1.bin` | `932c68a42f9c3da996359855b21bdd8287b66899d1d85deb901f2ea2265c130a` |

**Mailbox error codes.** Admission errors `1`–`6` (geometry, header CRC,
payload CRC, SID, boot0, strap) fail before parameter edits. Runtime errors are
`7` (hook PHY readback), `8` (size), `9` (quick check), `10` (missing/repeated
hook), `11` (cache/MMU state after boot0) and `15` (post-`init_DRAM` PHY
readback). Codes `12`–`14` are reserved for the card path.

## Commands for one board

With `F=~/.cache/sunstoneos/evidence/dram-final-readback-1031` and `S` a new
evidence directory, after a cold start (at least one hour unpowered, or a WDT0
reset from an already-trained FEL instance):

1. Run the restore (`record-3-3.bin` on port 3-3, `$F/build-restore` without
   survey) with
   `tools/run-ddr.py --fel ~/.cache/sunstoneos/build/sunxi-a733/sunxi-fel --build $F/build-survey --record $F/records/record-3-1.bin --fallback-build $F/build-full --evidence $S/rs-ddr`.
2. On exit 0, optionally run the v5 capture (`--ddr-evidence $S/rs-ddr`).
3. Run full-map March C- ([memory qualification](../memory-qualification.md))
   three to five times across all 12,288 MiB.

## Predictions

Expect `Training result is = 7` at ~36 ms, `Actual DRAM SIZE =12288 M` at
~40 ms, `DRAM simple test OK.`, quick check ~30–36 ms, 879 writes, 1 hook call,
262,392 checked bytes, WDT0 reading `0x41` armed and `0` on return, CPU clocks
back at ROM point, total DRAM time ~70 ms (vs 4,437–4,451 ms P-state 0 or
5,088–5,102 ms four-P-state), and passing full-map March C-. A restore failure
costs one WDT0 reset (~6 s) and one full training (~5.1 s).

## Qualifying the restore later

Per board, complete these five steps before enabling card restore in production.

1. Ten room-temperature restored lifetimes with full-map March C-.
2. Cold and warm restored lifetimes with March C- and stress tests to set the
   THS temperature band.
3. Fallback tests (wrong CRC, other board's SID, changed strap CRC, forced
   readback failure).
4. In-place retraining only after proving `init_DRAM` can train twice in one
   lifetime.
5. Card restore under [storage rules](../goal.md#preserve-recovery-and-storage) and
   [card-dram-restore.md](card-dram-restore.md).

## Confidence and residual risk

See [operator limits](dram-restore-records.md#what-limits-the-restore) for
frequency-scaling, temperature, ageing and quick-check bounds. Additional
set-derivation risks are rare status registers not seen flipping across ten
lifetimes (caught by readback fallback), ~2 of 941 trained registers that might
match initialization values on both boards, uncaptured ranges, the `0xa0000`
block and uncaptured MR12. Full-map March C- after both P-state-0-only training
and restored boots is the required check for all of these.
