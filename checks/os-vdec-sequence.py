#!/usr/bin/env python3
"""Execute the linked finite H.264 and HEVC owners from open through picture retirement."""
import argparse
import functools
import importlib.util
import json
import struct
from pathlib import Path

from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5)

from harness import Image, hook_addresses

GATE_RUNS = [['--h264', '{elf:ret-h264-decode}', '--hevc', '{elf:ret-hevc-decode}']]
CACHE = Path.home()/'.cache/sunstoneos/evidence'
IN, OUT, ARENA = 0x90000000, 0x90200000, 0x90400000


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


base = load('vdec_owner', Path(__file__).with_name('os-vdec-fault-return.py'))
host = load('codec_host', Path(__file__).resolve().parents[1]/'apps/vdec-check/return-host.py')


class Codec(base.Registers):
    """Final trigger, sticky W1C status, completion counts and frame SRAM."""
    def __init__(self, codec):
        super().__init__(base.VE, 0x1000, {0xe0: base.VERSION_E0, 0xe4: base.VERSION_E4})
        self.status, self.trigger, self.count, self.sram_at = ((0x228, 0x224, 0x22c, 0x2e0) if codec == 264
                                                               else (0x538, 0x534, 0x53c, 0x5e0))
        self.triggers = 0
        self.sram = {}
        self.sram_offset = 0

    def write(self, uc, offset, size, value, data):
        self.writes.append((offset, value))
        if offset == self.status:
            self.words[offset] = self.words.get(offset, 0) & ~value
        elif offset == self.trigger and value == 8:
            self.triggers += 1
        elif offset == self.sram_at:
            self.sram_offset = value
        elif offset == self.sram_at + 4:
            self.sram[self.sram_offset] = value
            self.sram_offset += 4
        else:
            self.words[offset] = value


def fixture(codec):
    if codec == 264:
        return ((CACHE/'h264-interframes-20261019/input.h264').read_bytes(),
                (CACHE/'h264-interframes-20261019/reference.yuv').read_bytes())
    directory = CACHE/'hevc-decode-20261020'
    first = int(json.loads((directory/'packets.json').read_text())['packets'][1]['pos'])
    return struct.pack('<I', first) + (directory/'two-pictures.hevc').read_bytes(), None


# The four scenarios of a codec share one walk of the service unit's DWARF; harness.Image memoizes the rest of the parse.
members = functools.lru_cache(base.members)


def run(elf, codec, scenario, reference):
    layout, enums = members(elf)
    image = Image(elf, base.LAYOUTS)
    engine = Codec(codec)
    data, default_ref = fixture(codec)
    pixels = default_ref if default_ref is not None else reference
    picture_bytes = host.REFERENCE[codec][0]

    def exercise(uc, image, layout, enums, state, put, get, ret, call, enter, ccu, others, vd, decoder, unit_field):
        uc.mem_map(IN, 0x200000)
        uc.mem_map(OUT, 0x200000)
        uc.mem_map(ARENA, 0x400000)
        uc.mem_write(IN, data)
        uc.mem_write(OUT, host.HEADER.pack(0x51454456, codec, 0, 0, 1, 0, 0, 0, 0, 0, 0))
        # The stream and the report buffer as vdec_check_sequence records them for the owner (struct sequence_io in
        # apps/os/video_decode.c: stream, stream_bytes, report, report_bytes). The compiler splits the static into one
        # object per member, sequence_io.0 to sequence_io.3.
        for k, value in enumerate((IN, len(data), OUT, host.REPORT_BYTES+2*picture_bytes)):
            put(image.address(f'sequence_io.{k}'), value, 8)
        alloc = ARENA
        next_io = base.IOVA_BASE
        spans = []
        reserved = {}
        state['decode_ranges'] = reserved
        scans = []
        cache = []
        events = []

        def allocate(m):
            nonlocal alloc
            count = m.reg_read(UC_ARM64_REG_X0)
            at = alloc
            alloc += (count+4095)&~4095
            assert alloc < ARENA + 0x400000, hex(alloc)
            ret(m, at)

        def iova(m):
            nonlocal next_io
            size, alignment, result, record, masters, guard = (
                m.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                            UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5))
            assert masters == 0xc0 and guard == alignment and record not in reserved
            at = (next_io + guard + alignment - 1) & -alignment
            next_io = at + size + guard
            reserved[record] = (at, size)
            put(record + image.layouts['os_iommu_iova']['masters'], masters, 2)
            put(result, at, 8)
            ret(m, 1)

        def attach(m):
            masters, address, count = (m.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
            assert masters == 0xc0 and not spans
            spans.extend(struct.unpack('<QQQI4x', uc.mem_read(address+i*32, 32)) for i in range(count))
            apertures = dict(reserved.values())
            assert {span[0] for span in spans} == apertures.keys()
            assert all(0 < span[2] <= apertures[span[0]] for span in spans)
            events.append('attach')
            ret(m, 1)

        def scan(m):
            master = m.reg_read(UC_ARM64_REG_X0)
            uc.mem_write(m.reg_read(UC_ARM64_REG_X1), bytes(40))
            scans.append(master)
            events.append('scan')
            if scenario == 'stale-irq' and len(scans) == 4:
                others['gic'].words[0x208] = 1 << 17
            ret(m, 0 if scenario == 'late-fault' and len(scans) == 7 else 1)

        def maintain(m):
            args = tuple(m.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
            cache.append(args)
            if args[0] == 2:
                assert scans[-2:] == [6, 7]
                events.append('invalidate')
            ret(m, 1)

        for name, fn in (('os_owner_memory_below', allocate), ('os_owner_memory', allocate),
                         ('os_owner_private_memory_release', lambda m: ret(m, 1)),
                         ('os_iommu_iova', iova), ('os_iommu_attach', attach),
                         ('os_iommu_scan', scan), ('aarch64_device_cache', maintain)):
            if name in image.symbols:
                hook_addresses(uc, {image.address(name)}, lambda m, a, s, u, callback=fn: callback(m))

        d = image.layouts['a733_video_decoder']
        for name, value in (('admitted', 1), ('requested', 1), ('cold_step', 5), ('checked', 1)):
            put(decoder+d[name], value)
        put(decoder+d['version'], base.VERSION_E0 << 32 | base.VERSION_E4, 8)
        put(unit_field('token'), base.VD_OWNER, 8)
        for name, value in (('pll_inherited', base.PLL_INHERITED), ('pll_state', 1), ('pll_started', 1),
                            ('pll_locked', 1), ('pll_done', 1)):
            put(unit_field(name), value)
        put(vd+layout['initialized'], 1)
        put(vd+layout['dev.phase'], enums['OS_DEVICE_OPEN'])
        put(vd+layout['op'], enums['DECODE_OP'])
        put(vd+layout['request'], enums['POSTED'])
        task = image.address('os_video_decode_task', base.UNIT)
        call(task, 0)
        gic = others['gic']
        delivered = 0
        while get(vd+layout['request']) != enums['DONE']:
            until, _ = state['waits'][-1]
            if until == 240_000:
                assert engine.triggers == delivered + 1 and gic.words[0x108] & (1 << 17)
                events.append('interrupt-wait')
                if scenario == 'timeout' and delivered == 1:
                    state['time'] = until
                else:
                    pos = delivered * picture_bytes
                    if codec == 264:
                        y, c = spans[1][1]+delivered*4096, spans[2][1]+delivered*4096
                        frame = 0x400+delivered*32
                        assert (engine.sram[frame+12], engine.sram[frame+16]) == (
                            spans[1][0]+delivered*4096, spans[2][0]+delivered*4096)
                        for row in range(32):
                            uc.mem_write(y+row*64,pixels[pos+row*48:pos+(row+1)*48])
                        for plane in range(2):
                            for row in range(16):
                                off = pos+1536+plane*384+row*24
                                uc.mem_write(c+plane*512+row*32,pixels[off:off+24])
                    else:
                        addr = spans[2+delivered][0]
                        assert engine.sram[0x400+delivered*32+16] == addr >> 8
                        uc.mem_write(spans[2+delivered][1],pixels[pos:pos+picture_bytes])
                    engine.words[engine.status] = 1
                    engine.words[engine.count] = 6 if codec == 264 else 80
                    state['time'] += 17
                    context = uc.context_save()
                    call(image.address('os_video_decode_irq'), stack=base.STACKS+0x40000)
                    uc.context_restore(context)
                    delivered += 1
            else:
                state['time'] = max(state['time'], until)
            ret(uc, 0)
            uc.emu_start(uc.reg_read(UC_ARM64_REG_PC), base.SENTINEL, count=5_000_000)

        result = get(vd+layout['result'])
        before_close = len(ccu.writes)
        input_slots = 1 if codec == 264 else 2
        assert spans and all(s[3] == 1 for s in spans[:input_slots]) and all(s[3] == 3 for s in spans[input_slots:])
        expected_irqs = 1 if scenario in ('timeout', 'stale-irq') else 2
        expected_triggers = 1 if scenario == 'stale-irq' else 2
        assert scans == [6,7]*(2*expected_irqs) and delivered == expected_irqs
        assert engine.triggers == expected_triggers and events.count('interrupt-wait') == expected_triggers
        put(vd+layout['op'], enums['CLOSE_OP'])
        put(vd+layout['request'], enums['POSTED'])
        call(task, 0)
        if scenario != 'complete':
            step = {'timeout': 'VD_STEP_DECODE_TIMEOUT', 'late-fault': 'VD_STEP_DECODE_RUN',
                    'stale-irq': 'VD_STEP_DECODE_GIC'}[scenario]
            assert result == 0xffffffff and get(vd+layout['result']) == 0xffffffff
            assert not state['detaches'] and get(unit_field('uncertain')) == 1
            assert get(vd+layout['dev.phase']) == enums['OS_DEVICE_FAULT']
            assert get(vd+layout['dev.fault_step']) == enums[step]
            assert get(OUT+8) == 1
            assert bytes(uc.mem_read(OUT+host.REPORT_BYTES,picture_bytes)) == pixels[:picture_bytes]
        else:
            assert result == 1 and get(vd+layout['result']) == 1
            assert get(vd+layout['dev.phase']) == enums['OS_DEVICE_CLOSED']
            assert state['detaches'] == [(0xc0,len(ccu.writes))] and len(ccu.writes)>before_close
            assert all(get(record + image.layouts['os_iommu_iova']['masters'], 2) == 0 for record in reserved)
            assert scans == [6,7]*5
            assert ccu.words[0xa88] == 0x01000000 and ccu.words[0xa8c] == 0
            put(OUT+20, 1)
            put(OUT+24, 1)
            report = host.decode(bytes(uc.mem_read(OUT, host.REPORT_BYTES+2*picture_bytes)))
            assert not host.failures(report), host.failures(report)
        print(f'PASS {codec} {scenario}: {get(OUT+8)} published pictures, {len(state["detaches"])} detaches')

    base.run_case(image,layout,enums,scenario,codec='h264' if codec==264 else 'hevc',decoder_model=engine,exercise=exercise)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--h264', type=Path, required=True)
    parser.add_argument('--hevc', type=Path, required=True)
    parser.add_argument('--hevc-reference', type=Path)
    args = parser.parse_args()
    if args.hevc_reference:
        reference = args.hevc_reference.read_bytes()
    else:
        import subprocess
        result = subprocess.run(('/usr/bin/ffmpeg','-v','error','-i',str(CACHE/'hevc-decode-20261020/two-pictures.hevc'),
                                 '-pix_fmt','nv12','-f','rawvideo','pipe:1'),check=True,capture_output=True)
        reference = result.stdout
    for codec, elf in ((264,args.h264),(265,args.hevc)):
        for scenario in ('complete','timeout','late-fault','stale-irq'):
            run(elf,codec,scenario,reference)


if __name__ == '__main__':
    main()
