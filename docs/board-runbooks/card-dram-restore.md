# Card DRAM Training Restore: Coordinator Runbook (Port 3-3)

Status: **measured on port 3-3 (Steps 1–4); negative paths, card-restore memory qualification and temperature-stamped records remain open.** Every composed-binary path
passes in Unicorn (`checks/card-ddr.py`, 50 cases; `checks/card-fel-recovery.py`,
139 cases; `checks/ddr-restore.py`, 24 cases). On port 3-3, two card boots of
slot A with composed first stage `4aa02256` brought USB0 up in 8.531 and 8.532 s
against 13.355–13.411 s with full training (`1797800432211343491-867e3526`,
`1797800460486258996-f7cd29e1`). Do not leave card restore enabled on a card
without completing full-map 12 GiB March C- after a card restore and
temperature-stamped qualification ([memory qualification](../memory-qualification.md)).

This runbook gives the coordinator commands to back up port 3-3's boot area and
training-record extents, reconcile against the coordinator's card model
(`~/.cache/sunstoneos/build/el1-apps-1214/card33/`), write the paired helper,
training record and composed first stage into unused space with the bench-only
boot-area writer probe (`apps/sd-boot-write-probe/`) without moving either boot
slot, measure the boot-time reduction by comparing `boot_once.usb0_run.os_device_s`
of a normal resident boot-once card boot against the stock first-stage baseline
(`13.355–13.386 s` over five boots of slot A/B on port 3-3), verify both
negative paths (corrupt record fallback to full training, and forced check
failure reaching `card_stop` and returning to FEL), and restore every captured
sector with full slot hash verification.

## Prerequisites and fixed paths

Run from a clean checkout of the tree holding the composed first-stage changes
and `apps/sd-boot-write-probe/`. All generated files stay under `$WORK`. Set
`SLOT_ELF` and `SLOT_MANIFEST` to the runtime ELF and `boot_once_slot.json`
manifest of the live resident slot already installed on port 3-3.

```sh
PY="$HOME/.cache/sunstoneos/venv/bin/python3"
BOARD="$PY -B tools/board.py"
WORK="$HOME/.cache/sunstoneos/build/card-dram-restore-run"
CARD33="$HOME/.cache/sunstoneos/build/el1-apps-1214/card33"
BOOT0="$HOME/.cache/sunstoneos/sources/board-boot/boot0_sdcard_orangepizero3w.fex"
RSET="$HOME/.cache/sunstoneos/evidence/dram-restore-v6-1208/restore-set-v6.json"
REC33="$HOME/.cache/sunstoneos/evidence/dram-restore-v6-1208/records/record-3-3-session-27.bin"
CID33=$($PY -B -c "import json; from pathlib import Path; s=json.loads((Path.home()/'.cache/sunstoneos/coordinator-1031/scratch-cards.json').read_text()); print(next(k for k,v in s.items() if v['port']=='3-3'))")
BACKUP_PROBE="$WORK/backup-probe-build/sunstone-a733-sd-backup-probe.elf"
WRITE_PROBE="$WORK/write-probe-build/sunstone-a733-sd-boot-write-probe.elf"
# Set these two paths to the live resident slot on port 3-3 (for Step 4..6).
SLOT_ELF="${SLOT_ELF:?set SLOT_ELF to port 3-3 live slot runtime ELF}"
SLOT_MANIFEST="${SLOT_MANIFEST:?set SLOT_MANIFEST to port 3-3 live slot boot_once_slot.json}"
mkdir -p "$WORK"
```

`CID33` above selects the expected card from historical records. Before any
write, compare the current read-only identification, capacity and port with
the approved card. Check [storage authority](../goal.md#preserve-recovery-and-storage),
`boot_area: true`, the restore point and the approved extents. Stop on a
mismatch. The coordinator's model describes layout and cannot serve as a backup.

```sh
cat "$HOME/.cache/sunstoneos/coordinator-1031/approvals/storage-card-${CID33}.json"
cat "$HOME/.cache/sunstoneos/coordinator-1031/restore-points.json"
cat "$CARD33/allocation.json"
$PY -B tools/boot-slots.py verify --allocation-unit-sectors 8192 --card-image "$CARD33/model.img"
```

## Card layout and basis of parameters

Port 3-3's allocation (`$CARD33/allocation.json`, 4 MiB SD allocation units of
8,192 sectors) assigns AUs 5–10 (`40960..90111`, 24 MiB) to Slot A and
AUs 11–16 (`90112..139263`, 24 MiB) to Slot B, with FAT32 starting at sector
`139264` (AU 17). In `$CARD33/model.img` (`plan80` / `plan79`), live Slot A
gen 73 occupies `40960..61466` (10.01 MiB, AUs 5–7) and live Slot B gen 72
occupies `90112..110618` (10.01 MiB, AUs 11–13); the largest historical resident
slot on port 3-3 (`1797223908942700433-93010a8e`, compose-measure gen 12:
runtime, inputs, session and application area) occupied `90112..124095`
(16.59 MiB, 33,984 sectors, AUs 11–15). Both **AU 10 (`81920..90111`)** and
**AU 16 (`131072..139263`)** are all zero in `$CARD33/model.img` and lie beyond
both current and historical 16.59 MiB slot payloads.

The **20 + 4 + 20 + 4 MiB** layout keeps both live slot start sectors (`40960`
and `90112`), MBR (sector 0), TOC1 (`32800..32895`) and FAT32
(`139264..61067263`) unchanged without moving either slot:

| Region | Sectors | Size | SD AUs (4 MiB) | Basis |
| --- | --- | --- | --- | --- |
| First stage (composed gate + boot0) | `16..497` | 246,784 B (482 sectors) | AU 0 | Fits ROM `0xa7800` limit; gate is 872 B at `0x83000` |
| Slot A header / payload | `8192` / `40960..81919` | 20 MiB | AU 1 / AUs 5–9 | Keeps live start `40960`; holds current 10.01 MiB (`40960..61466`, 9.99 MiB headroom) and historical 16.59 MiB (3.41 MiB headroom) |
| Training record + helper A | `81920..90111` | 4 MiB | AU 10 | All zero in `$CARD33/model.img`; header `81920`, payload `81921..81943` (23 sectors), helper `81984..82005` (22 sectors) |
| Slot B header / payload | `16384` / `90112..131071` | 20 MiB | AU 2 / AUs 11–15 | Keeps live start `90112`; holds current 10.01 MiB (`90112..110618`, 9.99 MiB headroom) and historical 16.59 MiB (`90112..124095`, 3.41 MiB headroom) |
| Training record + helper B | `131072..139263` | 4 MiB | AU 16 | All zero in `$CARD33/model.img`; standby copy in a separate 4 MiB AU; helper `131136..131157` (22 sectors) |
| Monitor TOC1 (stage 2) | `32800..32895` | 48 KiB (96 sectors) | AU 4 | Existing resident stage-2 monitor; untouched by this runbook |

`tools/boot-slots.py` and `tools/prepare-card-ddr.py` inspect live slot headers
in the card model and refuse any allocation whose slot regions fail to contain
live slot extents or whose training-record extents overlap any live slot extent
in sectors or in the reported 4 MiB allocation unit.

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

## Step 1: Back up port 3-3 and reconcile against `$CARD33/model.img` (read-only)

Build the read-only SD backup probe input covering MBR, first stage, both slot
headers, TOC1 and the full 128-sector extents of both training-record AUs:

```sh
RANGES="0:1 16:496 8192:1 16384:1 32800:96 81920:128 131072:128"
$PY -B apps/sd-backup-probe/input.py input --output "$WORK/backup-in.bin" --ranges $RANGES
```

Configure and build `sunstone-a733-sd-backup-probe` if not already built, then
submit the read-only capture on port 3-3:

```sh
$PY -B tools/configure.py . "$WORK/backup-probe-build" \
    -DCMAKE_PROJECT_sunstoneos_INCLUDE="$PWD/apps/sd-backup-probe/probe.cmake" \
    -DPython3_EXECUTABLE="$PY"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build "$WORK/backup-probe-build" --target sunstone-a733-sd-backup-probe -j4
$BOARD submit --worker coordinator --port 3-3 --kind probe \
    "$BACKUP_PROBE" \
    --input "$WORK/backup-in.bin" \
    --reference "docs/board-runbooks/card-dram-restore.md#step-1-back-up-port-3-3-and-reconcile-against-card33modelimg-read-only" \
    --hypothesis "Read-only backup of port 3-3 boot area, slot headers, TOC1, and paired training-record extents (81920:128, 131072:128) before card DRAM restore." \
    --wait
```

Decode the returned report (`$CAPTURE_REPORT` from the entry's `run/output.bin`),
extract the pre-run images for restoration, and compare every captured region
directly against `$CARD33/model.img` and `$CARD33/allocation.json` (no hard-coded
hashes):

```sh
$PY -B apps/sd-backup-probe/input.py decode \
    --report "$CAPTURE_REPORT" --ranges $RANGES --backup "$WORK/backup-full.bin"

$PY -B -c "
import hashlib, json, struct, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import importlib.util
spec = importlib.util.spec_from_file_location('bs', 'tools/boot-slots.py')
bs = importlib.util.module_from_spec(spec); spec.loader.exec_module(bs)

work = Path('$WORK')
card33 = Path('$CARD33')
alloc = json.loads((card33 / 'allocation.json').read_text())
raw = (work / 'backup-full.bin').read_bytes()
recs = {struct.unpack_from('<Q', raw, o)[0]: raw[o+8:o+520] for o in range(0, len(raw), 520)}

# Save exact pre-run bytes for Step 7 restoration.
b497 = b''.join(struct.pack('<Q', s) + recs[s] for s in [0, *range(16, 512)])
(work / 'backup-497.bin').write_bytes(b497)
(work / 'original-first-stage.fex').write_bytes(b''.join(recs[s] for s in range(16, 498)))
(work / 'original-record-a.bin').write_bytes(b''.join(recs[s] for s in range(81920, 81920 + 128)))
(work / 'original-record-b.bin').write_bytes(b''.join(recs[s] for s in range(131072, 131072 + 128)))

# Compare live card capture against coordinator model.img and allocation.json.
with (card33 / 'model.img').open('rb') as f:
    def mread(first, count):
        f.seek(first * 512); return f.read(count * 512)
    checks = [
        ('mbr', 0, 1), ('first-stage', 16, 482), ('slot-A-hdr', 8192, 1),
        ('slot-B-hdr', 16384, 1), ('toc1-96', 32800, 96),
        ('record-A-128', 81920, 128), ('record-B-128', 131072, 128),
    ]
    diffs = []
    for name, first, count in checks:
        live = b''.join(recs[s] for s in range(first, first + count))
        model = mread(first, count)
        lsha, msha = hashlib.sha256(live).hexdigest(), hashlib.sha256(model).hexdigest()
        same = (live == model)
        print(f'{name:14s}: live={lsha[:16]} model={msha[:16]} match={same}')
        if not same:
            diffs.append(name)
    assert hashlib.sha256(recs[0]).hexdigest() == alloc['mbr_sha256'], 'MBR differs from allocation.json'

# Inspect live slot headers from the physical capture and confirm zero overlap with 81920:8192 and 131072:8192.
for slot, sec in (('A', 8192), ('B', 16384)):
    st, hdr = bs.check_header(recs[sec], slot, alloc['card_sectors'])
    print(f'live slot {slot}: state={st}', ('gen=%d extents=%s' % (hdr['generation'],
          [(e['first_sector'], (e['bytes']+511)//512, e['first_sector']+(e['bytes']+511)//512-1) for e in hdr['extents']])) if hdr else '')
for label, start in (('record-A', 81920), ('record-B', 131072)):
    nz = [s for s in range(start, start + 128) if any(recs[s])]
    print(f'{label} nonzero sectors in capture: {len(nz)}')
if diffs:
    print('RECONCILIATION NEEDED — live card differs from model.img in:', diffs)
"
```

**When the live card differs from `$CARD33/model.img`:**
1. **Stop before any write.** Determine which board-queue install or uncommitted
   change explains each differing region (for example, a newer slot plan after
   `plan80`).
2. If `slot-A-hdr` or `slot-B-hdr` differs, confirm its extents fit inside
   `40960:40960` (Slot A) and `90112:40960` (Slot B) and do not touch
   `81920:8192` or `131072:8192`. Capture the differing slot's payload sectors
   if needed so `$WORK/card-model.img` matches the live card completely.
3. If `record-A-128` or `record-B-128` has nonzero sectors, confirm what wrote
   them before proceeding; `original-record-a.bin` and `original-record-b.bin`
   already preserve their bytes for Step 7 restoration.
4. Do not proceed to Step 3 until the working copy `$WORK/card-model.img`
   matches the live capture and passes `tools/boot-slots.py verify` and
   `tools/boot-slots.py allocate`.

## Step 2: Build the writer probe, restore variant and composed first stage (host-only)

1. Build the FEL gate (`gate.elf`, `gate.bin`) and the bench-only boot-area
   writer probe (`sunstone-a733-sd-boot-write-probe.elf`):

```sh
$PY -B tools/configure.py . "$WORK/fel-build" \
    -DSUNSTONE_A733_CARD_FEL_RECOVERY=ON \
    -DPython3_EXECUTABLE="$PY"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build "$WORK/fel-build" --target a733-card-fel-recovery -j4

$PY -B tools/configure.py . "$WORK/write-probe-build" \
    -DCMAKE_PROJECT_sunstoneos_INCLUDE="$PWD/apps/sd-boot-write-probe/probe.cmake" \
    -DPython3_EXECUTABLE="$PY"
PATH="$HOME/.cache/sunstoneos/host/usr/lib/llvm-21/bin:$PATH" \
    cmake --build "$WORK/write-probe-build" --target sunstone-a733-sd-boot-write-probe -j4
```

2. Make a sparse working copy of the coordinator card model
   (`$CARD33/model.img`, ~22 MiB on disk), patch it with Step 1's captured
   sectors, verify both live slots, and allocate the **20 + 4 + 20 + 4 MiB**
   regions against that card model (hashing the 31.2 GB sparse image takes
   ~12–20 s):

```sh
cp --sparse=always "$CARD33/model.img" "$WORK/card-model.img"
$PY -B -c "
import struct
from pathlib import Path
work = Path('$WORK')
raw = (work / 'backup-full.bin').read_bytes()
with (work / 'card-model.img').open('r+b') as f:
    for o in range(0, len(raw), 520):
        sec = struct.unpack_from('<Q', raw, o)[0]
        f.seek(sec * 512)
        f.write(raw[o+8:o+520])
"
$PY -B tools/boot-slots.py verify --allocation-unit-sectors 8192 --card-image "$WORK/card-model.img"
$PY -B tools/boot-slots.py allocate \
    --backup "$WORK/card-model.img" \
    --slot-a 40960:40960 --slot-b 90112:40960 \
    --allocation-unit-sectors 8192 \
    --training-record-a 81920:8192 --training-record-b 131072:8192 \
    --output "$WORK/allocation.json"
```

Because `boot-slots.py allocate` inspects both live slot headers in
`$WORK/card-model.img`, it refuses the command if either live slot extends
outside its 20 MiB region or overlaps `81920:8192` or `131072:8192`.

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

4. Run the Unicorn suite on the gate and restore sources before touching the
   board:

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

5. Prepare the `storage_boot_area` descriptors and paired inputs for copy A
   (`81920:8192`), copy B (`131072:8192`) and the composed first stage
   (`16..497`), bound to `$WRITE_PROBE`'s SHA-256:

```sh
$PY -B -c "
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb

work = Path('$WORK')
probe_sha = hashlib.sha256(Path('$WRITE_PROBE').read_bytes()).hexdigest()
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
        'image_sha256': probe_sha,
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

emit('helper-a', 81984, helper_pad)
emit('helper-b', 131136, helper_pad)
emit('record-a-payload', 81921, rec_pay)
emit('record-a-header', 81920, rec_hdr)
emit('first-stage', 16, comp)
"
```

## Step 3: Write helpers, training record, and composed first stage

Execute the five writes in order through `$WRITE_PROBE`. Every write re-reads
`backup-497.bin` (`0:1 16:496`) on the card before binding writes; because
writes 1–4 do not modify sectors `0` or `16..511`, they share `backup-497.bin`.
Write 5 replaces sectors `16..497` header-last (sector 16 zeroed and verified,
sectors `17..497` written and read back, sector 16 written last and the full
extent read back).

```sh
for STEP in helper-a helper-b record-a-payload record-a-header first-stage; do
    $BOARD submit --worker coordinator --port 3-3 --kind probe \
        "$WRITE_PROBE" \
        --storage-write \
        --approved-by coordinator \
        --descriptor "$WORK/write-${STEP}/image.board.json" \
        --input "$WORK/write-${STEP}/input-0.bin" \
        --input "$WORK/write-${STEP}/input-1.bin" \
        --reference "docs/board-runbooks/card-dram-restore.md#step-3-write-helpers-training-record-and-composed-first-stage" \
        --hypothesis "Write ${STEP} into free AU 10/16 or boot0 for card DRAM restore on port 3-3 via sd-boot-write-probe; expected status 0, 0 mismatches, first_sector_rezeroed 0, sector0_expected true." \
        --wait
done
```

Decode each completed entry's `run/output.bin` and verify its read-back digest
against the descriptor's `candidate_sha256`:

```sh
$PY -B apps/sd-boot-write-probe/input.py decode \
    --report "$ENTRY_DIR/run/output.bin" \
    --expected-sha256 "$CANDIDATE_SHA256"
```

Expected result for every write: `status = 0` (`ok`), `mismatches = 0`,
`first_sector_rezeroed = 0`, `sector0_expected = true`, `fat_mount_status = 0`,
`readback_sha256 == candidate_sha256`, normal return. Stop immediately if any
write fails.

Confirm all written bytes with a read-only capture of
`0:1 16:496 8192:1 16384:1 32800:96 81920:128 131072:128` before booting the
card, and verify that `8192:1`, `16384:1` and `32800:96` are byte-identical to
Step 1.

## Step 4: Measuring boot

Before this step, confirm that RTC `FAULT` (`0x07090110`) reads 0 in the contact
words of the Step 1 run. `card_stop` leaves a `FAULT` it did not write
untouched so that an OS fault record survives, and nothing clears `FAULT`
before a run. A stale OS fault record would make `card_policy_gate` train fully
instead of restoring. Also hold every other slot install on port 3-3 from
Step 1 until Step 7 has run.

Boot the existing live resident slot on port 3-3 as usual with
`--boot-once-slot` and `--usb0-run info`, and compare
`boot_once.usb0_run.os_device_s` against the stock first-stage baseline
(**13.355–13.386 s** over five boots of slot A/B on port 3-3):

```sh
$BOARD submit --worker coordinator --port 3-3 --kind cpu-return --lifetime resident \
    "$SLOT_ELF" \
    --boot-once-slot "$SLOT_MANIFEST" \
    --usb0-run info \
    --approved-by coordinator \
    --reference "docs/board-runbooks/card-dram-restore.md#step-4-measuring-boot" \
    --hypothesis "Measuring boot of composed card DRAM restore first stage on port 3-3 using the existing live slot; compare boot_once.usb0_run.os_device_s against the 13.355-13.386 s stock first-stage baseline (five boots of slot A/B on 3-3). Prediction: os_device_s drops to ~8.5-8.8 s with GP2 0x0c024800, LAST 0x01116003, FAULT 0." \
    --wait
```

Expected result:
- `boot_once.usb0_run.os_device_s`: **~8.5–8.8 s** (stock baseline
  **13.355–13.386 s**, saving **~4.6–4.9 s**; inferred from 5.094 s full
  training replaced by 40 ms init-only, 34.1 ms quick check, ~10 ms THS and
  ~60–250 ms PIO reads).
- Decision observability (when the resident slot holds an OS image built with
  `apps/os/dram-restore.c`): `info diag/dram-restore` (also included in `info`)
  reports `outcome=restored step=none detail=1 raw=16777217`, and `dmesg`
  prints `dram-restore restored 0x01000001 detail=0x0001`. Any pre-admission
  decline reports `outcome=declined` with its step, detail and raw word
  (decoded in [the design table](../designs/dram-training-restore.md#admission-fallback-and-temperature-limits)).
- Contact words after `reboot usb`: `GP2 = 0x0c024800`, `marker = 0x16aa16aa`,
  `LAST = 0x01116003`, `FAULT = 0`, `expected_reset = true`.
- Stop rule: any `FAULT != 0` (especially `0x0c0600XX`), a failed `usb0_run`
  step, or no return by the boot-once deadline stops the runbook for diagnosis.

## Step 5: Negative case 1 — corrupt record falls back to full training

Capture a fresh 497-sector backup (`$WORK/backup-497-after-install.bin`) of
sectors `0:1 16:496` now that the composed first stage is installed. Then flip
one byte in record A's header (`81920`) so its header CRC fails (copy B at
`131072` is still blank):

```sh
$PY -B -c "
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb
work = Path('$WORK')
probe_sha = hashlib.sha256(Path('$WRITE_PROBE').read_bytes()).hexdigest()
backup = work / 'backup-497-after-install.bin'
bsha = hashlib.sha256(backup.read_bytes()).hexdigest()
bad_hdr = bytearray(Path('$REC33').read_bytes()[:128] + bytes(384))
bad_hdr[24] ^= 1
d = work / 'write-corrupt-hdr'; d.mkdir(exist_ok=True)
(d / 'input-0.bin').write_bytes(sb.encode_input([(81920, 1)], [(0, 1), (16, 496)], bsha, '$CID33'))
(d / 'input-1.bin').write_bytes(sb.write_extent_input(81920, bytes(bad_hdr)))
(d / 'image.board.json').write_text(json.dumps({
    'image_sha256': probe_sha,
    'storage_boot_area': {
        'ranges': [[81920, 1]], 'backup_ranges': [[0, 1], [16, 496]],
        'backup_sha256': bsha, 'backup': str(backup), 'card_cid': '$CID33',
        'candidate_sha256': hashlib.sha256(bad_hdr).hexdigest(),
    },
}, indent=2) + '\n')
"
$BOARD submit --worker coordinator --port 3-3 --kind probe \
    "$WRITE_PROBE" \
    --storage-write \
    --approved-by coordinator \
    --descriptor "$WORK/write-corrupt-hdr/image.board.json" \
    --input "$WORK/write-corrupt-hdr/input-0.bin" \
    --input "$WORK/write-corrupt-hdr/input-1.bin" \
    --reference "docs/board-runbooks/card-dram-restore.md#step-5-negative-case-1--corrupt-record-falls-back-to-full-training" \
    --hypothesis "Write corrupted record A header at sector 81920 via sd-boot-write-probe to test pre-admission fallback to full training." \
    --wait
```

Run Step 4's resident boot-once card boot again:

- **Expected result:** Pre-admission rejects copy A (header CRC mismatch) and
  copy B (blank), leaves `dram_para` untouched, and runs full four-P-state
  training in the same boot. `boot_once.usb0_run.os_device_s` rises back to
  **~13.3–13.5 s** (stock baseline 13.355–13.386 s) with `GP2 = 0x0c024800`,
  `LAST = 0x01116003`, `FAULT = 0`. With an OS image built with
  `apps/os/dram-restore.c`, `info diag/dram-restore` reports
  `outcome=declined step=record_select detail=4354 raw=33952002` and `dmesg`
  prints `dram-restore declined 0x02061102 step=record_select detail=0x1102`.

## Step 6: Negative case 2 — forced check failure reaches `card_stop` and returns to FEL

To verify that a post-edit or I/O failure stops cleanly in `card_stop`, writes
its RTC `FAULT` crumb (`0x0c0600XX`), clears `ESR`/`ELR`/`FAR`, and returns the
bench board to FEL through the gate's 16 s WDT0 without looping:

### Option A (deterministic I/O timeout, zero PHY edits)

Build a variant with `--io-budget-ticks 1` (42 ns, guaranteed to expire on the
first sector read), compose it with the gate, and write sectors `16..497` using
`$WRITE_PROBE` and `$WORK/backup-497-after-install.bin`:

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
via `$WRITE_PROBE` and `storage_boot_area` (same pattern as Step 3 with
`backup-497-after-install.bin`), then run Step 4's resident boot-once card boot
command.

### Option B (forced post-edit memory/size check failure)

Keep the Step 3 composed first stage installed, build a mistuned record (valid
CRCs, all byte-lane delay values XORed with their masks so DRAM fails
`restore_check` or `init_DRAM` size), write its payload (`81921..81943`) and
header (`81920`) via `$WRITE_PROBE` and `storage_boot_area`, and run Step 4's
resident boot-once card boot command:

```sh
$PY -B -c "
import importlib.util
from pathlib import Path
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
  memory), zeroes `ESR`/`ELR`/`FAR`, leaves bit 8 (`0x0100`) clear because
  `ONCE` is set in GP2, leaves GP2 at `0x0c029000`, and halts in `wfe`.
- About 17.0 s after gate entry (port 3-3's measured `0xb1` RC interval), WDT0
  resets the board into the gate's warm path and FEL without starting stage 2
  or the OS USB0 device.
- The runner's return contact reads `GP2 = 0x0c02c0b1` (`COLD | WARM | mode 0xb1`),
  `WDT_MODE = 0` (disarmed by the gate), `FAULT = 0x0c0600XX`, `ESR = ELR = FAR = 0`,
  and `LAST = 0`.
- `tools/a733-crumbs.py` decodes `FAULT` as `card DRAM restore stopped with
  timeout (12)` (or `readback (7)` / `size (8)` / `memory (9)`), with
  `retrain_pending: false`.

## Step 7: Restore every captured sector and verify both slots' hashes

1. Capture a fresh 497-sector backup (`0:1 16:496`) of the card's current state
   into `$WORK/backup-497-pre-restore.bin` (required by `admit_boot_area` so
   the probe verifies the live card before overwriting).
2. Generate `storage_boot_area` descriptors and inputs to put back every
   captured sector written during this run (all 128 sectors of both
   training-record extents, not only their header sectors):
   - `$WORK/original-record-a.bin` to `81920:128` (128 sectors).
   - `$WORK/original-record-b.bin` to `131072:128` (128 sectors).
   - `$WORK/original-first-stage.fex` to `16:482` (482 sectors, header-last,
     written last so earlier writes keep sharing `backup-497-pre-restore.bin`).

```sh
$PY -B -c "
import hashlib, json, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import storage_bounds as sb
work = Path('$WORK')
probe_sha = hashlib.sha256(Path('$WRITE_PROBE').read_bytes()).hexdigest()
backup = work / 'backup-497-pre-restore.bin'
bsha = hashlib.sha256(backup.read_bytes()).hexdigest()

def emit(name, first, data):
    assert len(data) % 512 == 0
    sectors = len(data) // 512
    d = work / ('restore-' + name); d.mkdir(exist_ok=True)
    (d / 'input-0.bin').write_bytes(sb.encode_input([(first, sectors)], [(0, 1), (16, 496)], bsha, '$CID33'))
    (d / 'input-1.bin').write_bytes(sb.write_extent_input(first, data))
    (d / 'image.board.json').write_text(json.dumps({
        'image_sha256': probe_sha,
        'storage_boot_area': {
            'ranges': [[first, sectors]], 'backup_ranges': [[0, 1], [16, 496]],
            'backup_sha256': bsha, 'backup': str(backup), 'card_cid': '$CID33',
            'candidate_sha256': hashlib.sha256(data).hexdigest(),
        },
    }, indent=2) + '\n')

emit('record-a', 81920, (work / 'original-record-a.bin').read_bytes())
emit('record-b', 131072, (work / 'original-record-b.bin').read_bytes())
emit('first-stage', 16, (work / 'original-first-stage.fex').read_bytes())
"
```

3. Submit each restore write in order (`record-a`, `record-b`, then
   `first-stage` last) through `$WRITE_PROBE`:

```sh
for STEP in record-a record-b first-stage; do
    $BOARD submit --worker coordinator --port 3-3 --kind probe \
        "$WRITE_PROBE" \
        --storage-write \
        --approved-by coordinator \
        --descriptor "$WORK/restore-${STEP}/image.board.json" \
        --input "$WORK/restore-${STEP}/input-0.bin" \
        --input "$WORK/restore-${STEP}/input-1.bin" \
        --reference "docs/board-runbooks/card-dram-restore.md#step-7-restore-every-captured-sector-and-verify-both-slots-hashes" \
        --hypothesis "Restore pre-run ${STEP} on port 3-3 via sd-boot-write-probe; expected status 0, 0 mismatches, first_sector_rezeroed 0, sector0_expected true." \
        --wait
done
```

Decode each restore entry's `run/output.bin` with
`apps/sd-boot-write-probe/input.py decode --report ... --expected-sha256 ...`.

4. Run a read-only verification capture of `0:1 16:496 8192:1 16384:1 32800:96
   81920:128 131072:128` and confirm byte-for-byte equality with Step 1's
   `$WORK/backup-full.bin`.
5. **Verify both live slots' payload hashes on the card:** capture both Slot A's
   and Slot B's payload extents (as named by the live headers at `8192` and
   `16384`, in <= 10,252-sector chunks per `apps/sd-backup-probe/input.py`),
   verify every extent's SHA-256 equals its header digest for both Slot A and
   Slot B, and run `tools/boot-slots.py verify` on the re-captured card image:

```sh
# Print the capture ranges required for every live extent of Slot A and Slot B:
$PY -B -c "
import json, struct, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import importlib.util
spec = importlib.util.spec_from_file_location('bs', 'tools/boot-slots.py')
bs = importlib.util.module_from_spec(spec); spec.loader.exec_module(bs)

work = Path('$WORK')
alloc = json.loads((Path('$CARD33') / 'allocation.json').read_text())
raw = (work / 'backup-full.bin').read_bytes()
recs = {struct.unpack_from('<Q', raw, o)[0]: raw[o+8:o+520] for o in range(0, len(raw), 520)}
for slot, sec in (('A', 8192), ('B', 16384)):
    st, hdr = bs.check_header(recs[sec], slot, alloc['card_sectors'])
    print(f'Slot {slot} ({st}, gen={hdr[\"generation\"] if hdr else 0}):')
    for idx, e in enumerate(hdr['extents'] if hdr else []):
        nsecs = (e['bytes'] + 511) // 512
        print(f'  ext {idx}: {e[\"first_sector\"]}:{nsecs} bytes={e[\"bytes\"]} sha256={e[\"sha256\"]}')
"
```

After decoding the post-restore slot-extent captures into `$WORK/post-restore-*.bin`,
verify byte-for-byte restoration of the boot area and training-record extents
and SHA-256 match of every extent in both Slot A and Slot B:

```sh
$PY -B -c "
import hashlib, json, struct, sys
from pathlib import Path
sys.path.insert(0, 'tools')
import importlib.util
spec = importlib.util.spec_from_file_location('bs', 'tools/boot-slots.py')
bs = importlib.util.module_from_spec(spec); spec.loader.exec_module(bs)

work = Path('$WORK')
alloc = json.loads((Path('$CARD33') / 'allocation.json').read_text())
pre = (work / 'backup-full.bin').read_bytes()
post_boot = (work / 'post-restore-boot.bin').read_bytes()
assert post_boot == pre, 'Boot/header/record sectors differ from Step 1 capture!'

recs = {}
for p in sorted(work.glob('post-restore-*.bin')):
    raw = p.read_bytes()
    for o in range(0, len(raw), 520):
        recs[struct.unpack_from('<Q', raw, o)[0]] = raw[o+8:o+520]

for slot, sec in (('A', 8192), ('B', 16384)):
    st, hdr = bs.check_header(recs[sec], slot, alloc['card_sectors'])
    assert st == 'valid', f'Slot {slot} header invalid: {st}'
    for idx, e in enumerate(hdr['extents']):
        nsecs = (e['bytes'] + 511) // 512
        data = b''.join(recs[s] for s in range(e['first_sector'], e['first_sector'] + nsecs))[:e['bytes']]
        actual = hashlib.sha256(data).hexdigest()
        assert actual == e['sha256'], f'Slot {slot} ext {idx} mismatch: {actual} != {e[\"sha256\"]}'
    print(f'VERIFIED Slot {slot} gen {hdr[\"generation\"]}: all {len(hdr[\"extents\"])} extents match header SHA-256')
"
```

6. Record each board run's evidence in `docs/evidence/dram-training-restore.jsonl`
   (card boots) and `docs/evidence/storage.jsonl` (captures and writes) with
   `tools/evidence.py add`, then run `tools/evidence.py validate`.
