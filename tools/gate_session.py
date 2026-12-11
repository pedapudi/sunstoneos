#!/usr/bin/env python3
"""Write the session bytes the runner would send for a built OS image, for the gate's host checks. No device access.

Usage: gate_session.py IMAGE.elf OUTPUT.bin [--npu BOUNDS]

An image whose application uses the NPU (it links an NPU entry point, tools/sunstone_abi.py NPU_ENTRY_POINTS) takes its NPU extent from
checks/data/npu-session-template (a queue entry's typed session), and the extent is made to state BOUNDS (tools/session.py
--npu; the image's gate recipe names them, tools/gate_images.py 'npu'): the six bounds, the sequences, the graph region and the
flags. The session names no pool, because the image takes it from the ledger when it admits the application.

The session is built by tools/board_images.py exactly as `board.py check` builds it: the same preparation, the same typed
extents, one placeholder byte for each input the recipe names (--inputs). Two inputs stand in for a live read of the board, as in `submit`'s
pre-flight (board_images.offline_words): the captured board words of the evidence cache, and, for an image with the NPU
profile, a modeled NPU-on entry state (the gates open and PCK4 policy and status ON). Neither enters the session bytes beyond the
derived thermal fields and the entry check, which is why a host check can use them. A machine without the evidence capture
cannot build the session and the gate then fails the step, naming it.
"""
import argparse
import importlib.util
from pathlib import Path
import re
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import board
import board_images as images


NPU_MAGIC = 0x415337334f4e5031
FLAGS, SEQUENCES, GRAPH_REGION, DECLARATION = 52, 56, 60, 240     # offsets in struct os_npu_session (apps/os/npu-session.h)


def symbol_bytes(image, name):
    from elftools.elf.elffile import ELFFile
    with Path(image).open('rb') as stream:
        elf = ELFFile(stream)
        for symbol in elf.get_section_by_name('.symtab').iter_symbols():
            if symbol.name == name and symbol['st_shndx'] != 'SHN_UNDEF':
                section = elf.get_section(symbol['st_shndx'])
                offset = symbol['st_value'] - section['sh_addr']
                return section.data()[offset:offset + symbol['st_size']]
    raise SystemExit(f'{image} has no {name}')


def npu_template(image, scratch, bounds):
    """A template directory whose session states BOUNDS (a file or dictionary, tools/session.py npu_bounds)."""
    import struct
    if not images.uses_npu(images.symbols(image)):
        raise SystemExit(f'{image} does not use the NPU ({", ".join(images.ABI.NPU_ENTRY_POINTS)})')
    spec = importlib.util.spec_from_file_location('gate_session_tool', ROOT / 'tools/session.py')
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    n = tool.npu_bounds(bounds)
    raw = bytearray((ROOT / 'checks/data/npu-session-template/session.bin').read_bytes())
    at = raw.find(struct.pack('<Q', NPU_MAGIC))
    if at < 0:
        raise SystemExit('the NPU session template has no NPU extent')
    struct.pack_into('<6I', raw, at + DECLARATION, *(n[k] for k in tool.NPU_BOUNDS))
    struct.pack_into('<I', raw, at + GRAPH_REGION, n['graph_region'])
    struct.pack_into('<I', raw, at + FLAGS, n['flags'])
    struct.pack_into('<I', raw, at + SEQUENCES, n['sequences'])
    directory = Path(scratch) / 'template'
    directory.mkdir()
    (directory / 'session.bin').write_bytes(bytes(raw))
    return directory


def storage_read_session(image, scratch):
    """The modeled session of the supervised SD0 read image (checks/storage-read-fixture.py, profile 2, the profile it runs)."""
    spec = importlib.util.spec_from_file_location('gate_storage_read_fixture', ROOT / 'checks/storage-read-fixture.py')
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    out = Path(scratch) / 'storage-read-fixture'
    # storage-read images named -pN run the fixture at SD profile N (the image directory carries the name); the default is profile 2.
    named = re.search(r'storage-read-p([0-3])', str(image))
    fixture.produce(image, out, False, int(named.group(1)) if named else 2)
    return (out / 'session-template.bin').read_bytes()


def session_for(image, scratch, bounds=None, inputs=0):
    if 'storage_read_consumer' in images.symbols(image):
        return storage_read_session(image, scratch)
    words = images.offline_words()
    if words is None:
        raise SystemExit('the captured board words are not on this machine (board_images.offline_words)')
    words = dict(words)
    for address, mask in images.NPU_ENTRY_GATES.items():
        words[hex(address)] = words.get(hex(address), 0) | mask
    for address in images.NPU_PCK4:
        words[hex(address)] = 8
    parser = argparse.ArgumentParser()
    board.run_options(parser, False)
    parser.add_argument('--evidence', type=Path)
    values = [str(image), '--port', '3-1', '--evidence', str(Path(scratch) / 'run'), '--kind', 'cpu-return', '--preserve-dram']
    if images.uses_npu(images.symbols(image)):
        # The NPU extents come from a typed session template: a session of a queue entry for an NPU image, kept in the repository.
        if bounds is None:
            raise SystemExit(f'{image} uses the NPU: name its session bounds with --npu')
        values += ['--template', str(npu_template(image, scratch, bounds))]
    for number in range(inputs):
        path = Path(scratch) / f'input-{number}.bin'
        path.write_bytes(b'x')
        values += ['--input', str(path)]
    args = parser.parse_args(values)
    # A gate fixture prepares bytes without applying for a physical run. The runner still
    # needs the decoded grants for a typed session when it computes the rail restoration plan.
    records = images.load('gate_session_records', ROOT / 'apps/os/host.py')

    def fixture_grants(info, _args, session=None):
        return records.session_decode(session) if info['generic'] and session is not None else None

    with patch.object(images, 'policy', fixture_grants):
        images.prepare(args, images.inspect(image, 'cpu-return'), {'words': words}, Path(scratch) / 'bundle')
    return (Path(scratch) / 'bundle/session.bin').read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('image', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--npu', type=Path, metavar='BOUNDS', help='the NPU bounds of an image that uses the NPU (tools/session.py --npu)')
    parser.add_argument('--inputs', type=int, default=0, help='the number of run-description inputs the application reads')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gate-session-') as scratch:
        data = session_for(args.image.resolve(), scratch, args.npu, args.inputs)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(data)
    print(f'{args.output}: {len(data)} bytes')


if __name__ == '__main__':
    main()
