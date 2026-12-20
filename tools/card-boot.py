#!/usr/bin/env python3
"""Plan a card's boot bundle from ordinary files; no command here opens a block device.

The bundle holds the runtime and application area extents of the OS image, the stage-2 monitor package, a slot plan for
the standby slot (tools/boot-slots.py) whose header names the image's build ID. The slot holds only the image: its
configuration, firmware and inputs are files in the card's FAT32 partition, which `apps/os/card.py files` writes.

The card takes the slot plan through apps/card-install (`apps/os/card.py install`), with coordinator approval. Only a complete
bundle is published at --output; failed staging remains in a private hidden sibling. A helper plan's output_directory
is an informational creation path; artifact names resolve beside the plan after relocation.
"""
import argparse
import importlib.util
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('card_boot_producer', ROOT / 'apps/os/card.py')
card = importlib.util.module_from_spec(spec)
spec.loader.exec_module(card)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('image', 'link-check', 'stage2', 'stage2-elf', 'boot0',
                 'allocation', 'backup', 'card-image', 'card', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--packer', type=Path, help='Optional pinned vendor packer cross-check.')
    args = parser.parse_args(argv)
    try:
        result = card.prepare(args)
    except (ValueError, OSError, KeyError, TypeError, AssertionError, struct.error) as error:
        parser.exit(1, 'card-boot: %s\n' % error)
    print(json.dumps(result, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
