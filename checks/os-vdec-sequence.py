#!/usr/bin/env python3
"""Execute the linked finite H.264 and HEVC owners from open through picture retirement."""
import argparse
import functools
import hashlib
import importlib.util
import json
import re
import struct
import subprocess
from pathlib import Path

from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
                                 UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5)

from elf_image import Image
from harness import hook_addresses

CHECK_INPUTS = ('apps/os/video_decode_h264.c', 'apps/os/video_decode_hevc.c', 'apps/vdec-check/return-check.c',
                'drivers/video/a733_video_h264.c', 'drivers/video/a733_video_hevc.c', 'drivers/video/hevc')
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
        self.status, self.trigger, self.count, self.sram_at = ((0x228, 0x224, 0x22c, 0x2e0) if codec != 265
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
    if codec == 'vga':
        # Recreate the first group from the six-frame reference, including
        # the encoder's lookahead. Keep only the parameter sets and slices.
        clip = subprocess.check_output(('/usr/bin/ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
            'testsrc2=size=640x480:rate=6', '-frames:v', '6', '-c:v', 'libx264', '-profile:v', 'baseline',
            '-threads', '15', '-x264-params', 'ref=1:keyint=3:scenecut=0', '-f', 'h264', 'pipe:1'))
        nals = re.split(b'\0\0\0?\1', clip)[1:]
        sps, pps, idr, p1, p2 = [n for n in nals if n[0] & 31 in (7, 8, 5, 1)][:5]
        start = b'\0\0\0\1'
        group = b''.join(start+sps+start+pps+start+n for n in (idr, p1, p2))
        pixels = subprocess.check_output(('/usr/bin/ffmpeg', '-v', 'error', '-f', 'h264', '-i', 'pipe:0',
                                          '-pix_fmt', 'yuv420p', '-f', 'rawvideo', 'pipe:1'), input=group)
        return group, pixels
    directory = CACHE/'hevc-decode-20261020'
    first = int(json.loads((directory/'packets.json').read_text())['packets'][1]['pos'])
    return struct.pack('<I', first) + (directory/'two-pictures.hevc').read_bytes(), None


# The four scenarios of a codec share one walk of the service unit's DWARF; elf_image.Image memoizes the rest of the parse.
members = functools.lru_cache(base.members)


def run(elf, codec, scenario, reference):
    layout, enums = members(elf)
    image = Image(elf, base.LAYOUTS | {'ss_video_decode_sequence', 'ss_video_decode_sequence_done'})
    engine = Codec(codec)
    data, default_ref = fixture(codec)
    pixels = default_ref if default_ref is not None else reference
    picture_bytes, digest = host.REFERENCE[codec]
    pictures = 3 if codec == 'vga' else 2
    assert len(pixels) == pictures * picture_bytes and hashlib.sha256(pixels).hexdigest() == digest

    def exercise(uc, image, layout, enums, state, put, get, ret, call, enter, ccu, others, vd, decoder, unit_field, post, answer):
        uc.mem_map(IN, 0x200000)
        uc.mem_map(OUT, 0x200000)
        uc.mem_map(ARENA, 0x600000)
        prefix = 4 if codec == 265 else 0
        reply = IN + 0x100000
        size = image.sizes['ss_video_decode_sequence_done']
        sentinel = b'\xa5' * size
        done = image.layouts['ss_video_decode_sequence_done']
        job = image.layouts['ss_video_decode_sequence']
        uc.mem_write(IN, data)
        for field, value in dict(input_base=IN, output_base=OUT, input_offset=prefix, output_offset=64,
                                 input_bytes=len(data)-prefix, output_bytes=len(pixels), codec=264 if codec == 'vga' else codec,
                                 first_picture_bytes=int.from_bytes(data[:prefix], 'little')).items():
            put(base.JOB + job[field], value, 8 if field.endswith(('base', 'offset')) else 4)

        base.application_buffers(uc, image, call, put, ret, IN, [1, 3])

        alloc = ARENA
        next_io = base.IOVA_BASE
        spans = []
        reserved = {}
        state['decode_ranges'] = reserved
        scans = []
        events = []

        def allocate(m):
            nonlocal alloc
            count = m.reg_read(UC_ARM64_REG_X0)
            at = alloc
            alloc += (count+4095)&~4095
            assert alloc < ARENA + 0x600000, hex(alloc)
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
            ret(m, -1 if refuse_attach else 1)

        def scan(m):
            scans.append(m.reg_read(UC_ARM64_REG_X0))
            events.append('scan')
            if scenario == 'stale-irq' and len(scans) == 2:
                others['gic'].words[0x208] = 1 << 17
            # The final group scan finds a fault after the second picture's copy.
            ret(m, 0 if scenario == 'late-fault' and len(scans) == 4 else 1)

        def maintain(m):
            assert not (m.reg_read(UC_ARM64_REG_X1) | m.reg_read(UC_ARM64_REG_X2)) & 63
            if m.reg_read(UC_ARM64_REG_X0) == 2:
                assert scans[-1] == 0xc0
                events.append('invalidate')
            else:
                events.append(tuple(m.reg_read(reg) for reg in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2)))
            ret(m, 1)

        for name, fn in (('os_owner_memory_below', allocate), ('os_owner_memory', allocate),
                         ('os_owner_private_memory_release', lambda m: ret(m, 1)),
                         ('os_iommu_iova', iova), ('os_iommu_attach', attach),
                         ('os_iommu_scan_group', scan), ('aarch64_device_cache', maintain)):
            if name in image.symbols:
                hook_addresses(uc, {image.address(name)}, lambda m, a, s, u, callback=fn: callback(m))

        d = image.layouts['a733_video_decoder']

        def started():
            ccu.words.update(base.HOLD_B)
            put(unit_field('requested'), 1)
            put(unit_field('cold_step'), 5)
            for name in ('admitted', 'checked'):
                put(decoder+d[name], 1)
            put(decoder+d['version'], base.VERSION_E0 << 32 | base.VERSION_E4, 8)
            put(unit_field('token'), base.VD_OWNER, 8)
            for name, value in (('pll_inherited', base.PLL_INHERITED), ('pll_state', 1), ('pll_started', 1),
                                ('pll_locked', 1), ('pll_done', 1)):
                put(unit_field(name), value)

        started()
        selected = 265 if codec == 265 else 264
        put(vd+layout['codec'], selected)
        put(vd+layout['initialized'], 1)
        put(vd+layout['u.phase'], enums['VU_OPEN'])
        task = image.address('os_video_decode_task', base.UNIT)
        deadline = 240_000
        refuse_attach = False

        def submit():
            scans.clear()
            events.clear()
            engine.triggers = 0
            uc.mem_write(reply, sentinel)
            uc.mem_write(OUT+64, bytes(len(pixels)))
            post('CALL_SEQUENCE', deadline, base.JOB, reply)
            call(task, 0)

        if codec == 'vga':
            # A different SPS in the last picture must refuse the entire group.
            last = data.rindex(b'\0\0\0\1\x67') + 7
            uc.mem_write(IN+last, bytes([data[last]+1]))
            submit()
            assert answer() == (1, -1) and not reserved and not engine.triggers and uc.mem_read(reply, size) == sentinel
            uc.mem_write(IN, data)
        elif scenario == 'complete':
            put(base.JOB + job['output_bytes'], len(pixels)-1)
            submit()
            assert answer() == (1, -1) and not reserved and uc.mem_read(reply, size) == sentinel
            put(base.JOB + job['output_bytes'], len(pixels))

        def decode(close=True, pictures=pictures, first=0):
            reuse = bool(spans)
            writes = len(engine.writes)
            clocks = len(ccu.writes)
            submit()
            gic = others['gic']
            delivered = 0
            while not answer()[0]:
                until, _ = state['waits'][-1]
                if until == deadline:
                    assert engine.triggers == delivered + 1 and gic.words[0x108] & (1 << 17)
                    if first and not delivered and codec == 265:
                        assert events == [(0, *spans[0][1:3])], events
                    events.append('interrupt-wait')
                    if scenario == 'timeout' and delivered == 1:
                        state['time'] = until
                    else:
                        pos = (first + delivered) * picture_bytes
                        if codec == 'vga':
                            slot = (first + delivered) & 1
                            y, c = slot*307200, slot*155648
                            frame = 0x400+slot*32
                            assert (engine.sram[frame+12], engine.sram[frame+16]) == (spans[1][0]+y, spans[2][0]+c)
                            if first + delivered:
                                assert engine.sram[0x640] == (slot^1)*2
                                ref = pos - picture_bytes
                                assert uc.mem_read(spans[1][1] + (slot^1)*307200, 307200) == pixels[ref:ref+307200]
                            index = first + delivered
                            nal = slices[index]
                            at, capacity = spans[0][1:3]
                            clean = (max(len(nal), len(slices[index-1])) + 63) & ~63 if index else capacity
                            assert engine.words[0x238] == len(nal)*8
                            assert uc.mem_read(at, capacity) == nal.ljust(capacity, b'\0')
                            if first and not delivered:
                                assert events == [(0, at, clean), 'interrupt-wait'] and clean < capacity
                            elif index:
                                assert events[-2] == (0, at, clean)
                            else:
                                assert (0, at, capacity) in events
                            uc.mem_write(spans[1][1]+y, pixels[pos:pos+307200])
                            uc.mem_write(spans[2][1]+c, pixels[pos+307200:pos+picture_bytes])
                        elif codec == 264:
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
                            slot = first + delivered
                            addr = spans[2+slot][0]
                            assert engine.sram[0x400+slot*32+16] == addr >> 8
                            uc.mem_write(spans[2+slot][1],pixels[pos:pos+picture_bytes])
                        engine.words[engine.status] = 1
                        engine.words[engine.count] = {264: 6, 'vga': 1200, 265: 80}[codec]
                        state['time'] += 17
                        context = uc.context_save()
                        for address in (IN, OUT):
                            status = call(image.address('os_large_release'), address, 0, stack=base.STACKS+0x40000)
                            assert status & 0xffffffff == 0xfffffffc  # UMEM_BUSY
                        call(image.address('os_video_decode_irq'), stack=base.STACKS+0x40000)
                        uc.context_restore(context)
                        delivered += 1
                else:
                    state['time'] = max(state['time'], until)
                ret(uc, 0)
                uc.emu_start(uc.reg_read(UC_ARM64_REG_PC), base.SENTINEL, count=5_000_000)

            result = answer()[1]
            before_close = len(ccu.writes)
            input_slots = 2 if codec == 265 else 1
            assert spans and all(s[3] == 1 for s in spans[:input_slots]) and all(s[3] == 3 for s in spans[input_slots:])
            expected_irqs = 1 if scenario in ('timeout', 'stale-irq') else pictures
            expected_triggers = 1 if scenario == 'stale-irq' else pictures
            assert scans == [0xc0]*(2*expected_irqs) and delivered == expected_irqs
            assert events.count('invalidate') == expected_irqs * (1 if codec == 265 else 2)
            assert engine.triggers == expected_triggers and events.count('interrupt-wait') == expected_triggers
            if reuse:
                assert not state['detaches'] and before_close == clocks
                assert all(off != 4 for off, _ in engine.writes[writes:])  # VE0 local reset
            if close:
                post('CALL_CLOSE')
                call(task, 0)
            if scenario != 'complete':
                step = {'timeout': 'VD_STEP_DECODE_TIMEOUT', 'late-fault': 'VD_STEP_DECODE_RUN',
                        'stale-irq': 'VD_STEP_DECODE_GIC'}[scenario]
                assert result == -1 and answer()[1] == -1
                assert not state['detaches'] and get(unit_field('uncertain')) == 1
                assert get(vd+layout['u.phase']) == enums['VU_FAULT']
                assert get(vd+layout['u.fault'], 8) >> 32 == enums[step]
                assert uc.mem_read(reply, size) == sentinel
                assert bytes(uc.mem_read(OUT+64,picture_bytes)) == pixels[:picture_bytes]
            else:
                assert result == 1
                assert get(reply + done['pictures']) == pictures and get(reply + done['picture_bytes']) == picture_bytes
                copied_bytes = pictures * picture_bytes
                assert not get(reply + done['stray'])
                if codec == 'vga':
                    assert (get(reply + done['width']), get(reply + done['height'])) == (640, 480)
                offset = first * picture_bytes
                assert uc.mem_read(OUT+64, len(pixels)) == pixels[offset:offset+copied_bytes].ljust(len(pixels), b'\0')
                begin = get(reply + done['requested'], 8)
                for frame in range(pictures):
                    at = reply + done['frame'] + frame * host.FRAME.size
                    trigger, irq, copied, status, unused = host.FRAME.unpack(uc.mem_read(at, host.FRAME.size))
                    assert begin < trigger < irq < copied and status & 15 == 1 and not unused
                    begin = copied
                if not close:
                    assert get(vd+layout['u.phase']) == enums['VU_OPEN']
                    return
                assert answer()[1] == 1
                assert get(vd+layout['u.phase']) == enums['VU_CLOSED']
                assert state['detaches'][-1] == (0xc0, len(ccu.writes)) and len(ccu.writes)>before_close
                assert all(get(record + image.layouts['os_iommu_iova']['masters'], 2) == 0 for record in reserved)
                assert scans == [0xc0]*(2*pictures+1)
                assert ccu.words[0xa88] == 0x01000000 and ccu.words[0xa8c] == 0

        if scenario == 'complete' and codec != 'vga':
            if codec == 265:
                # Continue an IDR in the other slot before restarting with the pair.
                split = int.from_bytes(data[:prefix], 'little')
                put(base.JOB + job['input_bytes'], split)
                put(base.JOB + job['output_bytes'], picture_bytes)
                decode(close=False, pictures=1)
                put(base.JOB + job['input_offset'], prefix+split, 8)
                put(base.JOB + job['input_bytes'], len(data)-prefix-split)
                put(base.JOB + job['first_picture_bytes'], 0)
                deadline = state['time'] + 240_000
                decode(close=False, pictures=1, first=1)
                put(base.JOB + job['first_picture_bytes'], split)
                put(base.JOB + job['input_bytes'], len(data)-prefix)
                put(base.JOB + job['output_bytes'], len(pixels))
            else:
                decode(close=False)
            # Change both the caller's input address and the job deadline.
            # The fixed spans stay attached and VE0 stays prepared.
            uc.mem_write(IN+32, data)
            put(base.JOB + job['input_offset'], 32+prefix, 8)
            deadline = state['time'] + 240_000
        if codec == 'vga':
            # Continue with raw P slices. The IDR reference must survive the call boundary.
            start = b'\0\0\0\1'
            units = data.split(start)
            slices = units[3::3]
            assert len(slices[0]) > len(slices[1])
            # Check the same pixels, padding and clean lengths within and across calls.
            decode(close=False)
            deadline = state['time'] + 240_000
            put(base.JOB + job['input_bytes'], len(start.join(units[:4])))
            decode(close=False, pictures=1)
            tail = start + units[6] + start + units[9]
            uc.mem_write(IN, tail)
            put(base.JOB + job['input_bytes'], len(tail))
            deadline = state['time'] + 240_000
            decode(pictures=2, first=1)
        else:
            decode()
        if scenario == 'complete' and codec != 'vga':
            # Model the cold start only. The real close and open must retire
            # the job and require a fresh attachment, even at the same IOVAs.
            def restart(m):
                started()
                ret(m, 1)

            hook_addresses(uc, {image.address('video_unit_leases')}, lambda m, a, s, u: ret(m, 1))
            hook_addresses(uc, {image.address('video_unit_open_pass')}, lambda m, a, s, u: restart(m))
            if 'buffer' in layout:
                # In a combined image, cross a JPEG session before decoding again.
                post('CALL_OPEN', state['time'] + base.OPEN_ALLOWANCE_US, selected=1)
                call(task, 0)
                assert answer() == (1, 1) and get(vd+layout['codec']) == 1
                post('CALL_OPEN', state['time'] + base.OPEN_ALLOWANCE_US, selected=selected)
                call(task, 0)
                assert answer() == (1, -1) and get(vd+layout['codec']) == 1
                post('CALL_CLOSE')
                call(task, 0)
                assert answer() == (1, 1)
            for refuse_attach in (False, True):
                spans.clear()
                reserved.clear()
                next_io = base.IOVA_BASE
                deadline = state['time'] + 240_000
                post('CALL_OPEN', state['time'] + base.OPEN_ALLOWANCE_US, selected=selected)
                call(task, 0)
                assert answer() == (1, 1)
                if refuse_attach:
                    submit()
                    assert answer() == (1, -1) and 'attach' in events and not engine.triggers
                    assert uc.mem_read(reply, size) == sentinel
                else:
                    uc.mem_write(IN+16, data)
                    put(base.JOB + job['input_offset'], 16+prefix, 8)
                    decode()
        for address in (IN, OUT):
            assert call(image.address('os_large_release'), address, 0) == 0
        print(f'PASS {codec} {scenario}: {len(state["detaches"])} detaches')

    base.run_case(image,layout,enums,scenario,codec='hevc' if codec==265 else 'h264',decoder_model=engine,exercise=exercise)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--h264', type=Path, required=True)
    parser.add_argument('--hevc', type=Path, required=True)
    parser.add_argument('--hevc-reference', type=Path)
    args = parser.parse_args()
    if args.hevc_reference:
        reference = args.hevc_reference.read_bytes()
    else:
        result = subprocess.run(('/usr/bin/ffmpeg','-v','error','-i',str(CACHE/'hevc-decode-20261020/two-pictures.hevc'),
                                 '-pix_fmt','nv12','-f','rawvideo','pipe:1'),check=True,capture_output=True)
        reference = result.stdout
    run(args.h264,'vga','complete',reference)
    for codec, elf in ((264,args.h264),(265,args.hevc)):
        for scenario in ('complete','timeout','late-fault','stale-irq'):
            run(elf,codec,scenario,reference)


if __name__ == '__main__':
    main()
