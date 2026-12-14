#!/usr/bin/env python3
"""Check the qualification steps of the storage service's file calls (apps/storage-fs-test/qualify.c) on a host card model.

The model is a RAM copy of a mkfs.fat volume behind the FAT32 service (checks/storage-fs-qualify.c), with the file calls mapped onto
the SDK file service as the OS's volume adapter maps them (checks/storage-file-calls.h). It refuses a write outside the FAT copies,
FSInfo and the data area. The calls have no fsync: a close makes a writer's data durable. This check requires:
  - the functional pass (create, write, close, reopen to append, read back by SHA-256, rename, replace, remove, across an unmount and a
    mount) to pass at every step, and its two SHA-256 values to equal the ones host.py computes from the stream's definition;
  - three throughput steps to read back without a mismatch, and `fsck.fat -n` to find the volume clean afterwards;
  - the power-loss writer, cut after every STEP-th sector write over a whole run, to leave a volume that mounts, in which every byte is
    the stream and the data file is at least as long as the last marker record (a size a close had made durable) - so everything
    closed is intact;
  - a clean `fsck.fat -n` after recovery at sampled cuts;
  - the mutant that writes the marker without the data's durable point to be caught as a lost size, so that the sweep is known to see
    the failure it guards against."""
import argparse
import importlib.util
from pathlib import Path
import re
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / 'apps/storage-fs-test'
spec = importlib.util.spec_from_file_location('storage_fs_host', APP / 'host.py')
host = importlib.util.module_from_spec(spec); spec.loader.exec_module(host)
BASE, PART_SECTORS, AU = 32768, 131072, 128
ODD_SECTORS = 140000          # two sectors a cluster, 33 reserved and no alignment: the data area starts off every cluster boundary of the unit
MIB = 1 << 20


def build(out, qualify_source, name, fat=ROOT / 'drivers/storage/fat32_rw.c'):
    binary = out / name
    subprocess.run([str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE, '-I', str(ROOT / 'include'), '-I', str(APP),
                    '-I', str(ROOT / 'checks'),
                    str(ROOT / 'checks/storage-fs-qualify.c'), str(qualify_source), str(fat),
                    str(ROOT / 'drivers/storage/sunstone_fs.c'), '-Wl,--wrap=calloc,--wrap=malloc,--wrap=realloc',
                    '-o', str(binary)], check=True)
    return binary


def fresh_image(out):
    base = out / 'base.img'
    with open(base, 'wb') as f:
        f.truncate((BASE + PART_SECTORS) * 512)
    subprocess.run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '1', '-n', 'SUNSTONE', '--offset', str(BASE), str(base), str(PART_SECTORS // 2)], check=True, capture_output=True)
    return base


def run(binary, *args):
    r = subprocess.run([str(binary), *map(str, args)], capture_output=True, text=True, env=harness.environment())
    assert r.returncode == 0, f'{args[0]} failed ({r.returncode}): {r.stdout[-800:]}{r.stderr[-800:]}'
    return r.stdout


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, required=True)
    ap.add_argument('--step', type=int, default=13, help='cut after every STEP-th sector write')
    ap.add_argument('--limits-only', action='store_true', help='run the board fixture workload and check its result decoder')
    a = ap.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    base = fresh_image(out)
    binary = build(out, APP / 'qualify.c', 'qualify')

    limits_payload = out / 'limits.bin'
    run(binary, 'limits', base, BASE, PART_SECTORS, AU, limits_payload)
    limits = host.decode(limits_payload.read_bytes())
    assert not host.failures(limits), limits
    assert all(t['max_us'] > 0 for t in limits['limits']['operations'].values()), limits
    print('nine writers and readers pass across remount on the 278-byte path')
    if a.limits_only:
        return

    text = run(binary, 'functional', base, BASE, PART_SECTORS, AU, out / 'functional.img')
    assert 'functional step=0 errno=0' in text and 'remounts=2' in text, text
    want = host.expected_functional()
    assert f"hash {want['func_hash']}" in text and f"repl {want['func_repl_hash']}" in text, text
    started, busy = map(int, re.search(r'runs started=(\d+) busy_polls=(\d+)', text).groups())
    assert started > 50 and busy > 0, 'the write-behind path did not run: ' + text    # the model asserts that no other device call overlaps a run
    for line in re.findall(r'^(?:rate|paced) .*', text, re.M):
        assert 'status=0 mismatches=0' in line, line
    print(text.strip())

    assert 'align_ok=1' in text, text
    # A volume formatted without alignment has no cluster on an allocation unit boundary; the allocator must not search for one (on the board
    # a 29 GB volume of this kind cost every reservation a scan of the whole FAT, 220 ms in the caller).
    odd = out / 'unaligned.img'
    with open(odd, 'wb') as f:
        f.truncate((BASE + ODD_SECTORS) * 512)
    subprocess.run(['/usr/sbin/mkfs.fat', '-F', '32', '-s', '2', '-R', '33', '-a', '-n', 'SUNSTONE', '--offset', str(BASE), str(odd), str(ODD_SECTORS // 2)], check=True, capture_output=True)
    text2 = run(binary, 'functional', odd, BASE, ODD_SECTORS, AU, out / 'unaligned-out.img')
    m = re.search(r'data_start_mod_spc=(\d+) align_ok=(\d)', text2)
    assert m and int(m.group(1)) != 0 and m.group(2) == '0' and 'functional step=0' in text2, text2
    for line in re.findall(r'^(?:rate|paced) .*', text2, re.M):
        assert 'status=0 mismatches=0' in line, line
    # whole-card test of the volume the functional pass left: the host's FAT32 checker
    # (the image has the partition at BASE, so check a copy that starts there)
    part = out / 'functional-part.img'
    with open(out / 'functional.img', 'rb') as f, open(part, 'wb') as g:
        f.seek(BASE * 512); g.write(f.read())
    fsck = subprocess.run(['/usr/sbin/fsck.fat', '-n', str(part)], capture_output=True, text=True)
    assert fsck.returncode == 0, fsck.stdout + fsck.stderr

    cap, sync = 2 * MIB, 128 << 10
    dumps = (101, 1003, 2003)
    text = run(binary, 'sweep', base, BASE, PART_SECTORS, AU, cap, sync, a.step, *dumps)
    print(text.strip().splitlines()[-1])
    m = re.search(r'sweep total_writes=(\d+) trials=(\d+) evidenced=(\d+) early=(\d+) recovered=(\d+) lost=(\d+) torn=(\d+) bad=(\d+)', text)
    assert m, text
    total, trials, evidenced, early, recovered, lost, torn, bad = map(int, m.groups())
    assert lost == torn == bad == 0, text
    assert trials >= 100 and evidenced >= trials // 2, 'the sweep did not reach evidence in half of the cuts: %s' % text.splitlines()[-1]
    assert recovered >= trials // 2, 'most cuts must leave a dirty volume that recovery repairs'
    for k in dumps:
        image = Path(str(base) + f'.{k}')
        if image.exists():
            part = out / f'recovered-{k}.img'
            with open(image, 'rb') as f, open(part, 'wb') as g:
                f.seek(BASE * 512); g.write(f.read())
            r = subprocess.run(['/usr/sbin/fsck.fat', '-n', str(part)], capture_output=True, text=True)
            assert r.returncode == 0, f'cut {k}: {r.stdout}{r.stderr}'

    # the mutant: the marker is written without the data's durable point, so a cut can leave a marker beyond the file
    source = (APP / 'qualify.c').read_text()
    old = 'rc = durable(SFQ_CUT_LOG, &log);'
    assert source.count(old) == 1
    mutant = out / 'qualify-mutant.c'
    mutant.write_text(source.replace(old, 'rc = 0;'))
    mbinary = build(out, mutant, 'qualify-mutant')
    text = run(mbinary, 'sweep', base, BASE, PART_SECTORS, AU, cap, sync, a.step)
    m = re.search(r'lost=(\d+)', text)
    assert m and int(m.group(1)) > 0, 'the sweep did not catch a marker written before its data was durable: ' + text.splitlines()[-1]
    print('mutant caught:', text.strip().splitlines()[-1])
    # the mutant that lets the next device call overlap a write-behind run: the model refuses it
    fat = (ROOT / 'drivers/storage/fat32_rw.c').read_text()
    old = 'int settled = settle(v);\n    if (settled) return settled;\n    while (count) {'
    assert fat.count(old) == 1
    enter = 'int settled = settle(v);                  /* the owner\'s transaction begins only when no write-behind run is in its way */\n    if (settled) return settled;\n'
    assert fat.count(enter) == 1
    (out / 'fat32_rw_mutant.c').write_text(fat.replace(old, 'while (count) {').replace(enter, ''))
    obinary = build(out, APP / 'qualify.c', 'qualify-overlap', out / 'fat32_rw_mutant.c')
    r = subprocess.run([str(obinary), 'functional', str(base), str(BASE), str(PART_SECTORS), str(AU), str(out / 'overlap.img')], capture_output=True, text=True, env=harness.environment())
    assert r.returncode == 5 and 'while a write-behind run is under way' in r.stderr, 'the overlap was not caught: %s %s' % (r.returncode, r.stderr[-300:])
    print('overlap mutant caught')
    print('the file calls pass the functional steps; every cut leaves a mountable volume with the closed bytes intact')


if __name__ == '__main__':
    main()
