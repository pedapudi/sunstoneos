#!/usr/bin/env python3
"""The card's write fence (include/a733_storage_fence.h): built from the partition table, it admits writes only inside the
FAT32 partition and never below sector 139264, gives no fence to a card whose table has no such partition, and opens one
boot slot's sectors for a slot update. checks/storage-fence.c holds the cases; this builds it with the sanitizers and runs
it, then checks that the SD0 owner and the SD binding use the fence and nothing else to enable writes."""
import argparse
from pathlib import Path
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import harness

ROOT = Path(__file__).resolve().parents[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', type=Path, required=True)
    a = ap.parse_args()
    out = a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    binary = out / 'storage-fence'
    r = subprocess.run([str(harness.CLANG), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', *harness.SANITIZE,
                        '-I', str(ROOT / 'include'), str(ROOT / 'checks/storage-fence.c'),
                        str(ROOT / 'drivers/storage/a733_storage_fence.c'), str(ROOT / 'drivers/storage/a733_storage_bounds.c'),
                        str(ROOT / 'drivers/storage/storage_digest.c'), '-o', str(binary)], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(binary)], capture_output=True, text=True, env=harness.environment())
    assert r.returncode == 0, r.stdout + r.stderr
    # The one place that binds the write path is the fence built from the card's own sector 0.
    owner = (ROOT / 'apps/os/sd_owner.c').read_text()
    binding = (ROOT / 'apps/os/large_sd.c').read_text()
    assert owner.count('a733_storage_fence_build(') == 1 and 'd->sync.read)(d->sync.context, 0, 1, sector0)' in owner, \
        'the owner does not build the fence from sector 0 of the card'
    assert owner.count('hw->fence)(') == 1 and owner.count('hw->fence_renew)(') == 1, 'the owner binds the fence in more than one place'
    assert binding.count('a733_mmc_platform_native_bind_bounds(') == 1 and binding.count('a733_storage_bounds_parse(') == 1, \
        'the SD binding binds bounds outside hw_fence'
    assert 'a733_storage_bounds_card_is(&bounds, card.cid)' in binding, 'the fence is not tied to the card in the slot'
    for name in ('ss_storage_enable', 'os_sd_writes_enable', 'os_session', 'SS_DEVICE_CARD_WRITE'):
        assert name not in owner and name not in binding, name + ' is still an input to the card write path'
    print(r.stdout.strip())


if __name__ == '__main__':
    main()
