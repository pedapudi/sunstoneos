# Card DRAM Training Restore: Coordinator Runbook (Port 3-3)

Status: **host-tested; not yet run on a board.** Every composed-binary path
passes in Unicorn (`checks/card-ddr.py`, 34 cases; `checks/card-fel-recovery.py`,
139 cases). Do not leave card restore enabled on a card until full-map 12 GiB
March C- has passed on that board after a FEL restore
([memory qualification](../memory-qualification.md)).

This runbook gives the exact coordinator commands to back up port 3-3's boot
area, install the paired helper, training record, and composed first stage,
measure the boot-time reduction against the 8.948 s full-training baseline
(`1796767622451232592-ba45f3ca`), verify both negative paths (corrupt record
fallback to full training, and forced check failure reaching `card_stop` and
returning to FEL), and restore the original backup.

## Prerequisites and fixed paths

Run from a clean checkout of the tree holding the composed first-stage changes.
All generated files stay under `$WORK`.

```sh
PY="$HOME/.cache/sunstoneos/venv/bin/python3"
BOARD="$PY -B tools/board.py"
WORK="$HOME/.cache/sunstoneos/build/card-dram-restore-run"
BOOT0="$HOME/.cache/sunstoneos/sources/board-boot/boot0_sdcard_orangepizero3w.fex"
RSET="$HOME/.cache/sunstoneos/evidence/dram-restore-v6-1208/restore-set-v6.json"
REC33="$HOME/.cache/sunstoneos/evidence/dram-restore-v6-1208/records/record-3-3-session-27.bin"
CID33=$($PY -B -c "import json; from pathlib import Path; s=json.loads((Path.home()/'.cache/sunstoneos/coordinator-1031/scratch-cards.json').read_text()); print(next(k for k,v in s.items() if v['port']=='3-3'))")
# Frozen mode-10 raw-extent writer admitted by storage_boot_area (tools/storage_bounds.py).
WRITER="$HOME/.cache/sunstoneos/board-queue/entries/1796804650055437382-c554f28b/image.elf"
WRITER_SHA="26da5ff8358cda483b8abe82fb2b5a5d0fa502a73cbb2239773c1a2ff4d7e373"
# Existing stage-2 baseline slot plan and ELF from run 1796767622451232592-ba45f3ca.
BASE_ENTRY="$HOME/.cache/sunstoneos/board-queue/entries/1796767622451232592-ba45f3ca"
mkdir -p "$WORK"
```

Verify the port 3-3 scratch-card standing approval (`boot_area: true`) and
restore point (`a3fb00d2…`) before any write:

```sh
cat "$HOME/.cache/sunstoneos/coordinator-1031/approvals/storage-card-${CID33}.json"
cat "$HOME/.cache/sunstoneos/coordinator-1031/restore-points.json"
```

## Card layout and basis of parameters

The 48 MiB span `[40960, 139264)` holds twelve 4 MiB SD allocation units (8,192
sectors each, measured by ACMD13 on both cards). The layout keeps MBR (sector
0) and the FAT32 partition (`139264..61067263`) unchanged:

| Region | Sectors | Size | Basis |
| --- | --- | --- | --- |
| First stage (composed gate + boot0) | `16..497` | 246,784 B (482 sectors) | Fits ROM `0xa7800` limit; gate is 872 B at `0x83000` |
| Slot A header / payload | `8192` / `40960..81919` | 20 MiB (5 AUs) | Largest current image (`mimus`) is 10.01 MiB flattened (20,507 sectors); 9.99 MiB headroom |
| Slot B header / payload | `16384` / `81920..122879` | 20 MiB (5 AUs) | Existing slot B (`90112..98328`) stays inside this span |
| Monitor TOC1 (stage 2) | `32800..32895` | 48 KiB (96 sectors) | Stopping build `a733-stage2-armed-stop` for `--boot-once-measure stage2` |
| Training record + helper A | `122880..131071` | 4 MiB (1 AU) | Header `122880`, payload `122881..122903` (23 sectors), helper `122944..122965` (22 sectors) |
| Training record + helper B | `131072..139263` | 4 MiB (1 AU) | Standby copy in a separate 4 MiB AU; helper `131136..131157` (22 sectors) |

Policy parameters in the variant manifest:

- **I/O deadline (`--io-budget-ticks`):** default `96,000,000` ticks (4 s at
  24 MHz). Physical single-sector PIO latency under boot0's `0x5db08` is
  unmeasured; single-sector reads on the board measured 0.519–0.540 ms
  (`sd_status_read`) and 0.821 ms (`mbr_read`). Four seconds allows 17.7 ms per
  sector across the 226-sector worst case while keeping worst-case PIO plus
  5.1 s fallback full training plus ~1.4 s boot0/TOC1 overhead at ~10.5 s,
  5.5 s below the gate's 16 s WDT0.
- **Temperature band (`--temp-band-mc`):** default `15,000` m°C (±15 °C), basis
  **not yet measured**. Multi-temperature captures followed by 12 GiB March C-
  will set the production bound. Because `record-3-3-session-27.bin` carries
  unknown capture temperature (`INT32_MIN`), the bench commands below pass
  `--experimental-unknown-temperature`. Omit that flag once a capture carries
  a live THS DDR temperature (`training-record.py from-capture --temperature-mc`).

## Step 1: Back up port 3-3's boot area (read-only)

Build the read-only SD backup probe input covering MBR, first stage, slot
headers, TOC1, and both training-record extents:

```sh
RANGES="0:1 16:496 8192:1 16384:1 32800:96 122880:128 131072:128"
$PY -B apps/sd-backup-probe/input.py input --output "$WORK/backup-in.bin" --ranges $RANGES
```

Configure and build `a733-sd-backup-probe` if not already built, then submit
the read-only capture on port 3-3:

```sh
$PY -B tools/configure.py . "$WORK/probe-build" -DSUNSTONE_A733_SD_BACKUP_PROBE=ON \
    -DPython3_EXECUTABLE="$PY"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build "$WORK/probe-build" --target a733-sd-backup-probe -j4
$BOARD submit --port 3-3 --kind probe \
    --image "$WORK/probe-build/a733-sd-backup-probe.elf" \
    --input "$WORK/backup-in.bin" \
    --reference "docs/board-runbooks/card-dram-restore.md#step-1-back-up-port-3-3s-boot-area-read-only" \
    --hypothesis "Read-only backup of port 3-3 boot area, TOC1, and paired training-record extents before card DRAM restore." \
    --wait
```

Decode the returned report (`$CAPTURE_REPORT` from the entry's `run/` directory)
and extract both the 497-sector `storage_boot_area` backup (`0:1 16:496`) and
the original 482-sector first stage (`16..497`) for restoration:

```sh
$PY -B apps/sd-backup-probe/input.py decode \
    --report "$CAPTURE_REPORT" --ranges $RANGES --backup "$WORK/backup-full.bin"

$PY -B -c "
import hashlib, struct
from pathlib import Path
work = Path('$WORK')
raw = (work / 'backup-full.bin').read_bytes()
recs = {struct.unpack_from('<Q', raw, o)[0]: raw[o+8:o+520] for o in range(0, len(raw), 520)}
# 497-sector storage_boot_area backup: sector 0 and sectors 16..511.
b497 = b''.join(struct.pack('<Q', s) + recs[s] for s in [0, *range(16, 512)])
(work / 'backup-497.bin').write_bytes(b497)
orig_fs = b''.join(recs[s] for s in range(16, 498))
(work / 'original-first-stage.fex').write_bytes(orig_fs)
orig_toc1 = b''.join(recs[s] for s in range(32800, 32896))
(work / 'original-toc1.fex').write_bytes(orig_toc1)
print('mbr_sha256:', hashlib.sha256(recs[0]).hexdigest())
print('backup_497_sha256:', hashlib.sha256(b497).hexdigest())
print('original_first_stage_sha256:', hashlib.sha256(orig_fs).hexdigest())
print('original_toc1_sha256:', hashlib.sha256(orig_toc1).hexdigest())
"
```

Confirm that:
- `mbr_sha256` matches port 3-3's current MBR (FAT32 at sector `139264`).
- `original_first_stage_sha256` matches the installed gate (`15bffc5a…`).
- Note `original_toc1_sha256`. `--boot-once-measure stage2` requires the
  stopping stage 2 (`a733-stage2-armed-stop`, TOC1 `9230a09d…`). If port 3-3
  currently holds the OS-entering TOC1 (`c08f3891…`), write the stopping TOC1
  to `32800..32895` in Step 3 and restore `original-toc1.fex` in Step 7.

## Step 2: Build the restore variant and composed first stage (host-only)

1. Build the FEL gate (`gate.elf`, `gate.bin`) and stage 2 stopping build:

```sh
$PY -B tools/configure.py . "$WORK/fel-build" \
    -DSUNSTONE_A733_CARD_FEL_RECOVERY=ON -DSUNSTONE_A733_STAGE2=ON \
    -DPython3_EXECUTABLE="$PY"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build "$WORK/fel-build" --target a733-card-fel-recovery a733-stage2-armed-stop -j4
```

2. Build a 200,000-sector ordinary card model carrying port 3-3's exact MBR and
   allocate the 20 + 20 + 4 + 4 MiB regions:

```sh
$PY -B -c "
import struct
from pathlib import Path
work = Path('$WORK')
raw = (work / 'backup-497.bin').read_bytes()
mbr = raw[8:520]
model = work / 'card-model.img'
with model.open('wb') as f:
    f.truncate(200000 * 512)
    f.seek(0)
    f.write(mbr)
"
$PY -B tools/boot-slots.py allocate \
    --backup "$WORK/card-model.img" \
    --slot-a 40960:40960 --slot-b 81920:40960 \
    --allocation-unit-sectors 8192 \
    --training-record-a 122880:8192 --training-record-b 131072:8192 \
    --output "$WORK/allocation.json"
```

3. Build the card DRAM restore variant and compose it with the FEL gate:

```sh
$PY -B tools/prepare-card-ddr.py \
    --boot0 "$BOOT0" --restore-set "$RSET" \
    --allocation "$WORK/allocation.json" --backup "$WORK/card-model.img" \
    --experimental-unknown-temperature \
    --output "$WORK/variant"

$PY -B tools/card-fel-image.py \
    --gate-elf "$WORK/fel-build/card-fel-recovery/gate.elf" \
    --gate-bin "$WORK/fel-build/card-fel-recovery/gate.bin" \
    --boot0 "$BOOT0" \
    --restore-variant "$WORK/variant/manifest.json" \
    --output "$WORK/composed"
```

4. Run the Unicorn suite on the exact gate and restore sources before touching
   the board:

```sh
$PY -B checks/card-fel-recovery.py \
    --image "$WORK/fel-build/a733-card-fel-recovery.elf" \
    --output "$WORK/check-gate"
$PY -B checks/card-ddr.py \
    --gate-elf "$WORK/fel-build/card-fel-recovery/gate.elf" \
    --gate-bin "$WORK/fel-build/card-fel-recovery/gate.bin" \
    --restore-set "$RSET" --boot0 "$BOOT0" \
    --output "$WORK/check-card-ddr"
```

5. Prepare the padded sector payloads for copy A and copy B (helper, record
   payload, record header, and composed first stage):

```sh
$PY -B -c "
import hashlib, json, struct, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb

work = Path('$WORK')
helper = (work / 'variant/card-ddr-helper.bin').read_bytes()
helper_pad = helper + bytes(-len(helper) % 512)
rec = Path('$REC33').read_bytes()
rec_hdr = rec[:128] + bytes(384)
rec_pay = rec[128:] + bytes(-len(rec[128:]) % 512)
comp = (work / 'composed/boot0-fel-first-stage.fex').read_bytes()

backup = work / 'backup-497.bin'
bsha = hashlib.sha256(backup.read_bytes()).hexdigest()

def emit(name, first, data):
    assert len(data) % 512 == 0
    sectors = len(data) // 512
    d = work / ('write-' + name)
    d.mkdir(exist_ok=True)
    blob = sb.encode_input([(first, sectors)], [(0, 1), (16, 496)], bsha, '$CID33')
    mode = sb.write_extent_input(first, data)
    (d / 'input-0.bin').write_bytes(blob)
    (d / 'input-1.bin').write_bytes(mode)
    desc = {
        'image_sha256': '$WRITER_SHA',
        'storage_boot_area': {
            'ranges': [[first, sectors]],
            'backup_ranges': [[0, 1], [16, 496]],
            'backup_sha256': bsha,
            'backup': str(backup),
            'card_cid': '$CID33',
            'candidate_sha256': hashlib.sha256(data).hexdigest(),
        },
    }
    (d / 'image.board.json').write_text(json.dumps(desc, indent=2) + '\n')
    print(f'{name}: first={first} sectors={sectors} sha256={desc[\"storage_boot_area\"][\"candidate_sha256\"][:16]}')

emit('helper-a', 122944, helper_pad)
emit('helper-b', 131136, helper_pad)
emit('record-a-payload', 122881, rec_pay)
emit('record-a-header', 122880, rec_hdr)
emit('first-stage', 16, comp)
"
```

## Step 3: Write helpers, training record, and composed first stage

Execute the five writes in order. Every write re-reads `backup-497.bin`
(`0:1 16:496`) before touching the card; because writes 1–4 do not modify
sectors `0` or `16..511`, they share `backup-497.bin`. Write 5 replaces sectors
`16..497` header-last (sector 16 zeroed, sectors `17..497` written and read
back, sector 16 written last and read back).

```sh
for STEP in helper-a helper-b record-a-payload record-a-header first-stage; do
    $BOARD submit --port 3-3 --kind cpu-return --lifetime returning \
        --image "$WRITER" \
        --descriptor "$WORK/write-${STEP}/image.board.json" \
        --input "$WORK/write-${STEP}/input-0.bin" \
        --input "$WORK/write-${STEP}/input-1.bin" \
        --storage-write \
        --reference "docs/board-runbooks/card-dram-restore.md#step-3-write-helpers-training-record-and-composed-first-stage" \
        --hypothesis "Write ${STEP} for card DRAM restore on port 3-3; expected status 0, 0 mismatches, recoveries 0, sector 0 unchanged." \
        --wait
done
```

Expected result for every write: status `0`, `0` mismatches, `recoveries = 0`,
read-back SHA-256 equal to the candidate, sector 0 unchanged, normal return.
Stop immediately if any write fails.

If Step 1 showed the OS-entering TOC1 (`c08f3891…`) instead of the stopping
stage 2 (`a733-stage2-armed-stop`), take a fresh `0:1 16:496` backup first
(since write 5 updated `16..497`), pack `a733-stage2-armed-stop.bin` with
`tools/prepare-microsd-boot.py`, and write its 96-sector `boot_package.fex` at
sector `32800` using the same `storage_boot_area` helper.

Confirm all written bytes with a read-only capture of
`0:1 16:496 32800:96 122880:128 131072:128` before booting the card.

## Step 4: Measuring boot (`--boot-once-measure stage2`)

Run one boot-once card boot to stage 2's stop, using the same slot plan and
runtime ELF as baseline run `1796767622451232592-ba45f3ca` (8.948 s full
training):

```sh
$BOARD submit --port 3-3 --kind cpu-return --lifetime resident \
    --image "$BASE_ENTRY/image.elf" \
    --boot-once-slot "$BASE_ENTRY/boot_once_slot.json" \
    --boot-once-measure stage2 \
    --approved-by coordinator \
    --reference "docs/board-runbooks/card-dram-restore.md#step-4-measuring-boot---boot-once-measure-stage2" \
    --hypothesis "Measuring boot of composed card DRAM restore first stage on port 3-3 against 8.948 s baseline 1796767622451232592-ba45f3ca. Prediction: return in ~4.0-4.3 s with GP2 0x0c024000, TAG 0x53320001, LAST 0x0c030e00, FAULT 0, ESR 0x200." \
    --wait
```

Expected result:
- Return time: **~4.0–4.3 s** (baseline **8.948 s**, saving **~4.6–4.9 s**;
  inferred from 5.094 s full training replaced by 40 ms init-only + 34.1 ms
  quick check + ~10 ms THS + ~60–250 ms PIO reads).
- Contact words: `GP2 = 0x0c024000`, `marker = 0x16aa16aa`, `TAG = 0x53320001`,
  `LAST = 0x0c030e00`, `FAULT = 0`, `ESR = 0x00000200`.
- Stop rule: any `FAULT != 0` (especially `0x0c0600XX`), `LAST != 0x0c030e00`,
  or no return by the 85 s deadline stops the runbook for diagnosis.

## Step 5: Negative case 1 — corrupt record falls back to full training

Capture a fresh 497-sector backup (`$WORK/backup-497-after-install.bin`) of
sectors `0:1 16:496` now that the composed first stage is installed. Then flip
one byte in record A's header (`122880`) so its header CRC fails (copy B at
`131072` is still blank):

```sh
$PY -B -c "
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb
work = Path('$WORK')
backup = work / 'backup-497-after-install.bin'
bsha = hashlib.sha256(backup.read_bytes()).hexdigest()
bad_hdr = bytearray(Path('$REC33').read_bytes()[:128] + bytes(384))
bad_hdr[24] ^= 1
d = work / 'write-corrupt-hdr'; d.mkdir(exist_ok=True)
(d / 'input-0.bin').write_bytes(sb.encode_input([(122880, 1)], [(0, 1), (16, 496)], bsha, '$CID33'))
(d / 'input-1.bin').write_bytes(sb.write_extent_input(122880, bytes(bad_hdr)))
(d / 'image.board.json').write_text(json.dumps({
    'image_sha256': '$WRITER_SHA',
    'storage_boot_area': {
        'ranges': [[122880, 1]], 'backup_ranges': [[0, 1], [16, 496]],
        'backup_sha256': bsha, 'backup': str(backup), 'card_cid': '$CID33',
        'candidate_sha256': hashlib.sha256(bad_hdr).hexdigest(),
    },
}, indent=2) + '\n')
"
$BOARD submit --port 3-3 --kind cpu-return --lifetime returning \
    --image "$WRITER" \
    --descriptor "$WORK/write-corrupt-hdr/image.board.json" \
    --input "$WORK/write-corrupt-hdr/input-0.bin" \
    --input "$WORK/write-corrupt-hdr/input-1.bin" \
    --storage-write \
    --reference "docs/board-runbooks/card-dram-restore.md#step-5-negative-case-1--corrupt-record-falls-back-to-full-training" \
    --hypothesis "Write corrupted record A header at sector 122880 to test pre-admission fallback to full training." \
    --wait
```

Run `--boot-once-measure stage2` again (exact command from Step 4):

- **Expected result:** Pre-admission rejects copy A (header CRC mismatch) and
  copy B (blank), leaves `dram_para` untouched, and runs full four-P-state
  training in the same boot. Return time rises back to **~8.9–9.1 s** (baseline
  8.948 s) with `GP2 = 0x0c024000`, `TAG = 0x53320001`, `LAST = 0x0c030e00`,
  `FAULT = 0`, `ESR = 0x00000200`.

## Step 6: Negative case 2 — forced check failure reaches `card_stop` and returns to FEL

To verify that a post-edit or I/O failure stops cleanly in `card_stop`, writes
its RTC `FAULT` crumb (`0x0c0600XX`), and returns the bench board to FEL
through the gate's 16 s WDT0 without looping:

### Option A (deterministic I/O timeout, zero PHY edits)

Build a variant with `--io-budget-ticks 1` (42 ns, guaranteed to expire on the
first sector read), compose it with the gate, and write sectors `16..497` using
`$WORK/backup-497-after-install.bin`:

```sh
$PY -B tools/prepare-card-ddr.py \
    --boot0 "$BOOT0" --restore-set "$RSET" \
    --allocation "$WORK/allocation.json" --backup "$WORK/card-model.img" \
    --experimental-unknown-temperature --io-budget-ticks 1 \
    --output "$WORK/variant-timeout"
$PY -B tools/card-fel-image.py \
    --gate-elf "$WORK/fel-build/card-fel-recovery/gate.elf" \
    --gate-bin "$WORK/fel-build/card-fel-recovery/gate.bin" \
    --boot0 "$BOOT0" \
    --restore-variant "$WORK/variant-timeout/manifest.json" \
    --output "$WORK/composed-timeout"
```

Write `$WORK/composed-timeout/boot0-fel-first-stage.fex` to sectors `16..497`
via `storage_boot_area` (same pattern as Step 3 with `backup-497-after-install.bin`),
then run `--boot-once-measure stage2` (Step 4 command).

### Option B (forced post-edit memory/size check failure)

Keep the Step 3 composed first stage installed, build a mistuned record (valid
CRCs, all byte-lane delay values XORed with their masks so DRAM fails
`restore_check` or `init_DRAM` size), write its payload (`122881..122903`) and
header (`122880`) via `storage_boot_area`, and run `--boot-once-measure stage2`:

```sh
$PY -B -c "
import copy, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import importlib.util
spec = importlib.util.spec_from_file_location('tr', 'tools/training-record.py')
tr = importlib.util.module_from_spec(spec); spec.loader.exec_module(tr)
p = tr.parse(Path('$REC33').read_bytes())
masks = {m['address']: m['mask'] for m in p['masks']}
for run in p['runs'][1:]:
    if 0x0a920000 <= run['base'] < 0x0a940000:
        run['values'] = [v ^ masks[run['base'] + 2*i] for i, v in enumerate(run['values'])]
Path('$WORK/mistuned-record.bin').write_bytes(tr.build(p))
"
```

### Expected result for Step 6

- `card_stop` writes `FAULT = 0x0c06000c` (Option A, timeout = 12) or
  `0x0c060007` / `0x0c060008` / `0x0c060009` (Option B, readback / size /
  memory), leaves bit 8 (`0x0100`) clear because `ONCE` is set in GP2, leaves
  GP2 at `0x0c029000`, and halts in `wfe`.
- About 17.0 s after gate entry (port 3-3's measured `0xb1` RC interval), WDT0
  resets the board into the gate's warm path and FEL.
- The runner's return contact reads `GP2 = 0x0c02c0b1` (`COLD | WARM | mode 0xb1`),
  `WDT_MODE = 0` (disarmed by the gate), `FAULT = 0x0c0600XX`, and `LAST = 0`.
- `tools/a733-crumbs.py` decodes `FAULT` as `card DRAM restore stopped with
  timeout (12)` (or `readback (7)` / `size (8)` / `memory (9)`), with
  `retrain_pending: false`.

## Step 7: Restore port 3-3's backup

1. Capture a fresh 497-sector backup (`0:1 16:496`) of the card's current state
   into `$WORK/backup-497-pre-restore.bin` (required by `admit_boot_area` so
   the writer verifies the live card before overwriting).
2. Generate `storage_boot_area` inputs to restore:
   - `$WORK/original-first-stage.fex` to sectors `16..497` (482 sectors,
     header-last).
   - One zero sector to `122880` and one zero sector to `131072` (invalidates
     both training-record headers).
   - `$WORK/original-toc1.fex` to `32800..32895` if Step 3 swapped in the
     stopping stage 2.

```sh
$PY -B -c "
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb
work = Path('$WORK')
backup = work / 'backup-497-pre-restore.bin'
bsha = hashlib.sha256(backup.read_bytes()).hexdigest()

def emit(name, first, data):
    sectors = len(data) // 512
    d = work / ('restore-' + name); d.mkdir(exist_ok=True)
    (d / 'input-0.bin').write_bytes(sb.encode_input([(first, sectors)], [(0, 1), (16, 496)], bsha, '$CID33'))
    (d / 'input-1.bin').write_bytes(sb.write_extent_input(first, data))
    (d / 'image.board.json').write_text(json.dumps({
        'image_sha256': '$WRITER_SHA',
        'storage_boot_area': {
            'ranges': [[first, sectors]], 'backup_ranges': [[0, 1], [16, 496]],
            'backup_sha256': bsha, 'backup': str(backup), 'card_cid': '$CID33',
            'candidate_sha256': hashlib.sha256(data).hexdigest(),
        },
    }, indent=2) + '\n')

emit('zero-rec-a', 122880, bytes(512))
emit('zero-rec-b', 131072, bytes(512))
emit('first-stage', 16, (work / 'original-first-stage.fex').read_bytes())
"
```

Submit `restore-zero-rec-a`, `restore-zero-rec-b`, and `restore-first-stage` in
that order (same `$BOARD submit --storage-write` invocation as Step 3; because
the first two do not touch `0` or `16..511`, all three use
`backup-497-pre-restore.bin`). If restoring `original-toc1.fex` after
`restore-first-stage`, capture a fresh 497-sector backup first.

3. Finish with one read-only capture of `0:1 16:496 32800:96 122880:1 131072:1`
   and confirm that sector 0, sectors `16..497`, and sectors `32800..32895`
   match Step 1's SHA-256 hashes and sectors `122880` and `131072` are all zero.
