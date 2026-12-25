#!/usr/bin/env python3
"""Execute the linked G2D operation path of the OS image (apps/os/g2d.c, docs/g2d-os.md#operations) under AArch64 emulation.

The owner task's serve and do_run code runs as linked in the image, with the RCQ command builder
(a733_g2d_commands_at) and the CPU cache maintenance (aarch64_device_cache_rect, whose argument checks run as on the board; its CurrentEL, SCTLR_EL1 and CTR_EL0 reads return
the board's values).
The application's two memory extents, as os_large_hold reports them (region 0, the output's, at SURFACE and region 1,
the source's, at SOURCE, each 2 MiB, readable and writable), the IOMMU owner calls, the clocks, the G2D registers and
the engine are modeled. A surface names its extent by base address; the plans below name it by region. A launch
(0x28 = 1) sets task end and cfg_finish in 0x24, and the owner's wait runs the image's own interrupt handler,
os_g2d_irq. Writing one to 0x24 clears task end (bit 0) only: cfg_finish (bit 2) stays set once a job has set it.
Board run 1794722460072814405-2b77c3eb (port 3-1, stage 3) measured that: after the first copy 0x24 read 0x4 through
the handler's acknowledgment, the mixer reset pulse and a write of 5, and the second copy's launch check read 0x4. On
that run the update bit (0x28 bit 0) read 0 after the job.

Cases:
- surfaces: every surface byte size and start the stage 2, 3 and 4 plans draw. The plans' rows are a whole number of
  4-byte words (stride = width times bytes per pixel, rounded up to 4, plus 64), so the cases take every start offset
  0, 4, ..., 60 within a 64-byte line and every row-total size class modulo 64, at the widths and heights the plans
  use (320 to 640 by 180 to 360), with the stage-2 surface, 420 by 271 at stride 1744, first. Each must complete with
  result 1, one interrupt, the vendor launch sequence, and two clean-and-invalidate calls over whole 64-byte lines
  that cover the surface and stay inside its region.
- cache-refusal: the first cache maintenance refuses. The operation fails at step 59 (RUN_CACHE) with no launch write,
  and the service stays open, so the application's close can run (this check does not run the close).
- timeout: the engine never sets task end. The operation fails at step 62 (RUN_TIMEOUT); outside a stop the owner
  closes the faulted service at once, so it ends CLOSED with step 62 kept.
- Close after a fault (docs/g2d-os.md#operations): the owner's own close of the FAULT service, in the operation's
  request, runs through the image's close with the CCU and PCK1 registers modeled; the application's close then finds
  the service CLOSED. The close must stop the engine (0x28 update off, the 0x08 AHB reset pulse) and read it idle
  before master 10 is detached, and then gate and reset the engine.
  - timeout-close: after the timeout the engine is still running (0x28 bit 0 and 0x100 bit 31 set) until the reset
    pulse. The close returns 1, the service is CLOSED, and the fault record keeps step 62.
  - timeout-stuck-close: the engine still reads running after the reset pulse. The close fails, the service stays
    FAULT with step 62 kept, master 10 is not detached and the bus gate stays open.
  - launch-fault-close: 0x24 bit 0 (task end) does not clear, so the launch fails at step 61 (RUN_LAUNCH); the close
    succeeds.
  - attach-fault-close: the first attach faults after the IOMMU owner recorded master 10 attached. The operation
    fails at step 57 (RUN_ATTACH) and the close detaches master 10, although the service never saw the attach
    complete.
  An image built before the close of a faulted service fails the four close cases: its close refuses a FAULT service.
- Stage 3 (blits-update-sticks, blits-update-clears): the two copies of the stage-3 plan in one session, from region
  1 to region 0, the first converting ARGB8888 to BGRA8888. One attach maps the output read-write, the source
  read-only and the command page, in that order; the second operation maps nothing. Each operation writes 0x28 = 0
  before its idle check (the vendor order), its command page equals the image's own builder's page for the plan and
  the expected device addresses, the output's lines are cleaned and invalidated and the source's cleaned in whole
  lines, and the record holds the prefetch words once, the 0x24 word before each launch (0 for the first, 4 with
  cfg_finish left set for the second) and the after-operation 0x24, 0x28 and 0x100 words. The engine model leaves the
  update bit set after a job in the first case and clears it in the second, as the board did. The stage-2 image fails
  both cases (it refuses a blit) and every surface case (it reads 0x28 before writing it). The first stage-3 image
  (04f243dbf) fails both cases at the second copy's launch, step 61 with value 4, as on the board.
- fill-larger-extent: the application releases the output's extent and acquires a larger one at the same address between
  two fills. The second fill maps the new size.
- fills-update-sticks: two stage-2 fills in one session with an engine that leaves 0x28 bit 0 set after a job. Both
  must complete. The stage-2 image fails the second at step 60 (RUN_BUSY), because it reads 0x28 before writing it.
- The rotate module (docs/g2d-os.md#rotate-module), at G2D + 0x28000. The model's ROT_INT keeps its finish status in
  bit 0, cleared by writing one, and its enable in bit 16; a write of ROT_CTL with bit 31 sets the status. The shared
  line is high while the mixer's task end has its enable (0x20 bit 4) or the rotator's status has its enable, and the
  owner's wait enters the image's handler while it is high; more than 64 entries is a storm. All rotates use a
  256 by 160 ARGB8888 surface at stride 1088 in both regions and a 96 by 40 source rectangle at (12, 8).
  - rotate-degrees: 0, 180, 90 and 270 degrees into disjoint rectangles, as the first rotate board stage draws them.
    rotate-flips: each flip setting at a degree. Each rotate must complete with one handler entry; its rotate-module
    writes must be the status clear (ROT_INT = 1), then exactly the vendor's words for the job at the service's
    device addresses (vendor_words of checks/g2d-rotate-words.py), then the handler's write-back of the finish word;
    it must write no mixer register (no reset pulse, no 0x24 write); its record must hold ROT_CTL, the finish word
    and ROT_INT reading only the enable after the handler.
  - rotate-mixed: a fill, a rotate, a blit and a rotate in one session, each completing.
  - rotate-mixer-stray: the mixer raises task end with its enable during each rotate, and the rotator finishes after
    it. fill-rotator-stray: the rotator raises its finish during a fill. The stray must be masked at its block (0x20
    bit 4 off, or ROT_INT written without its enable and status bits), counted once with its word, and the operation
    must complete on its own finish in a second entry. An image that leaves the stray's enable on fails both by storm;
    one that does not write the rotator's finish back fails every rotate at step 64 (RUN_FINISH); one that arms a
    rotate as a mixer operation fails every rotate.
  - rotate-timeout-close: the rotator never finishes. The operation fails at step 62 with the ROT_INT word (enable
    only), and the close, whose reset pulse clears the rotate module, returns 1.
  - Refusals: degrees on a fill, a flip on a blit, a rotate that changes format, has a colour, a degree other than
    0, 90, 180 and 270 or a flip above 3, and a rotate whose rotated rectangle leaves the output. Each fails with its
    step and value and touches no register, mapping or cache line.
  - convert-session: the camera-frame conversions of docs/g2d-os.md#camera-frame-conversion in one session, an NV16
    640 by 480 frame converted unscaled with the BT.601 limited table, scaled to 224 by 224 with the BT.709 full
    table, and a 320 by 240 window at (64, 37) scaled 2:1 into a BGRA output at (8, 4). Each completes on the mixer's
    launch sequence, and each command page carries the vendor's words for the job at the device addresses the service
    used (checks/g2d-convert-words.py: g2d_bsp_bitblt's YUV path with g2d_bsp_bld's csc0 conversion and the
    generated tables). One attach maps the output read-write, the source read-only and the command page. Each convert
    cleans and invalidates the output's lines, cleans the luma and the chroma plane's, and invalidates the output's
    again after the finish, in whole lines.
  - convert-packed-session: the same three jobs from a packed 640 by 480 frame (docs/g2d-os.md#packed-conversion-stage)
    in the YUYV, UYVY and YVYU orders, and a 2048 by 64 VYUY frame scaled to 224 by 64, with the same checks; a packed
    source has no chroma plane to clean.
  - convert-yu12-session checks a JPEG output at its original size and scaled to 224 by 224, then a crop
    of a padded frame. Check both chroma addresses and all three source planes' cache lines.
  - Convert refusals: a table outside 1 to 4, an odd sx, an RGB source, a degree or a colour, scale fields on a blit,
    chroma fields on an RGB surface, an NV16 output, a chroma plane outside its region or narrower than the frame, a
    zero output width, an output rectangle that leaves the surface, and a nonzero reserved word on a convert or a
    blit. For a packed source: an odd width or sx, a width above 2048, a nonzero reserved word,
    a chroma plane, a stride narrower than 2 bytes a pixel, and a packed output. Each fails with its step
    and value and touches nothing.

Usage: os-g2d-operation.py --image ELF --output DIR"""
import argparse
import hashlib
import json
import struct
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_MEM_UNMAPPED
from unicorn.arm64_const import (UC_ARM64_REG_PC, UC_ARM64_REG_LR, UC_ARM64_REG_SP, UC_ARM64_REG_X0,
                                 UC_ARM64_REG_X1, UC_ARM64_REG_X2)
from unicorn import arm64_const
from harness import machine as harness_machine, flat_members, Image, hook_addresses, instruction_sites, map_segments, save, skip_crumbs

GATE_RUNS = [['--image', '{elf:ret-g2d}', '--output', '{output}']]
UNIT = '/apps/os/g2d.c'
SURFACE, SOURCE, REGION_BYTES = 0x60000000, 0x60200000, 0x200000
RCQ, OWNER, STACK = 0x60400000, 0x60500000, 0x60800000
REGIONS = (SURFACE, SOURCE)        # a plan's region number to its extent's base address
# The value of a surface refusal (step 49, G2D_STEP_RUN_SURFACE): the surface's base in 2 MiB units, with bit 31 set for
# the source.
OUTPUT_REFUSED, SOURCE_REFUSED = SURFACE >> 21, SOURCE >> 21 | 0x80000000
ARGS = RCQ + 0x200000          # the call's argument structure, the job and the caller's done record
JOB, DONE_OUT = ARGS + 0x100, ARGS + 0x800
SENTINEL = STACK + 0x100        # the owner's dispatch returns here
BUILT = RCQ + 0x100000          # the builder's own page for the expected arguments
OPERATION = RCQ + 0x101000      # the operation record that page is built from
IOVA_BASE = 0x10000000
LINE = 64
# System registers that the cache maintenance reads, as the image's EL1 tasks see them on the board: CurrentEL 1, the
# MMU and data cache on, and CTR_EL0 with DminLine and CWG 4 (64-byte lines). The emulated core reports none of these.
MRS = {0xd5384240: 4, 0xd5381000: 0x30d01805, 0xd53b0020: (4 << 24) | (4 << 16)}   # CurrentEL, SCTLR_EL1, CTR_EL0
# apps/os/g2d.c: the observed phases (0 closed, 2 open, 4 faulted and not yet closed), the owner's calls and the step
# numbers. The calls are made as the owner's dispatch makes them, with the argument structures of the application's
# calls (struct open_args: info, deadline; struct run_args: job, done, deadline).
CLOSED, OPEN, FAULT = 0, 2, 4
CALL_OPEN, CALL_RUN, CALL_CLOSE = 0, 1, 2
STEP_RUN_ATTACH, STEP_RUN_CACHE, STEP_RUN_LAUNCH, STEP_RUN_TIMEOUT = 57, 59, 61, 62
STEP_CLOSE_BUS_GATE = 34       # G2D_STEP_CLOSE + 2: the close's write that opens no more of the bus gate
CACHE_CLEAN, CACHE_CLEAN_INVALIDATE = 0, 1     # enum aarch64_cache_op
CMO = {0xd50b7a20: CACHE_CLEAN, 0xd50b7e20: CACHE_CLEAN_INVALIDATE}
IOMMU_READ, IOMMU_WRITE = 1, 2
PREFETCH = [0x30079, 0x3007f]   # the owner's bank words (docs/iommu.md)
CCU, PCK1, G2D = 0x02002000, 0x07061000, 0x05440000
GICD, IRQ_BIT = 0x03400000, 1 << 19
# The rotate module (include/a733_g2d_rotate.h), at G2D + 0x28000.
ROT_CTL, ROT_INT, ROT_TIMEOUT, ROT_START, ROT_INT_ENABLE = 0x28000, 0x28004, 0x28008, 1 << 31, 0x10000
STORM = 64      # handler entries in one wait that count as an interrupt storm
IOMMU_OWNER_FAULT, G2D_MASTER = 2, 10
# The CCU words of an open engine: module clock on, bus gate open and G2D reset deasserted, DE_SYS reset deasserted;
# the DE and DI gates closed, so the close also asserts the DE_SYS reset.
DE_SYS_LEASE = 0x5eed                                 # the users' lease token id, any nonzero
OPENED_CCU = {0xa40: 0x80000000, 0xa44: 0x00010001, 0xa74: 0x00010000}
# g2d_mixer_apply: the update bit off first, then the interrupt enables, the RCQ header and the update bit on. The
# owner reads 0x28 and 0x100 idle between the first two writes.
LAUNCH = [(0x28, 0), (0x20, 0), (0x24, 1), (0x2c, None), (0x30, 0), (0x34, 128), (0x20, 0x10), (0x28, 1)]
# The stage-3 plan (apps/g2d-check/host.py, seed 0xbb67ae85): 395 by 257 at stride 1644, operation 1 a 282 by 114 copy
# from (108, 13) to (8, 44) converting ARGB8888 to BGRA8888, operation 2 a 172 by 48 copy from (222, 206) to
# (108, 131) unconverted.
STAGE3 = (395, 257, 1644)
# The command pages of the board-qualified image 916988f84c39 (runs 1794725199336568290-5c9e9da6 and
# 1794714427314630502-a44050c7), by SHA-256: both stage-3 copies, and a stage-2-shaped fill. The image's pages must
# stay byte-identical to them.
QUALIFIED_PAGES = {'blit1': '9199b2f7878a615c78fc40cbc61fb8adc76fc10861aff902e26ee90b0236ac21',
                   'blit2': '9e77ad4dfe814f5ef2e1dc32b018d51ae80326abc359a89a5da8d296499fab2d',
                   'fill': 'e4ed360e8c298dbd9977aa45d92a9298a8ad6092ddeb5e3d8c38051942fd94ce'}
STAGE3_OPS = [dict(w=282, h=114, sx=108, sy=13, dx=8, dy=44, format=0, output_format=3),
              dict(w=172, h=48, sx=222, sy=206, dx=108, dy=131, format=0, output_format=0)]
# The rotate plan: one ARGB8888 surface shape for both regions, 256 by 160 at stride 1088 (a multiple of 8, as the
# rotate module's output pitch must be), and a 96 by 40 source rectangle at (12, 8) rotated by 0, 180, 90 and 270
# degrees into disjoint output rectangles, as the first rotate board stage draws it (apps/g2d-rotate). The flip
# session takes each flip setting at a degree.
ROTATE_SURFACE = (256, 160, 1088)
ROTATE_OPS = [dict(sx=12, sy=8, w=96, h=40, dx=0, dy=0, degrees=0),
              dict(sx=12, sy=8, w=96, h=40, dx=100, dy=0, degrees=180),
              dict(sx=12, sy=8, w=96, h=40, dx=0, dy=48, degrees=90),
              dict(sx=12, sy=8, w=96, h=40, dx=48, dy=48, degrees=270)]
FLIP_OPS = [dict(sx=12, sy=8, w=96, h=40, dx=0, dy=0, degrees=0, flip=1),
            dict(sx=12, sy=8, w=96, h=40, dx=100, dy=0, degrees=180, flip=2),
            dict(sx=12, sy=8, w=96, h=40, dx=0, dy=48, degrees=90, flip=3),
            dict(sx=12, sy=8, w=96, h=40, dx=48, dy=48, degrees=270, flip=1)]
FILL_OP = dict(op='fill', dx=200, dy=100, w=40, h=40, color=0x83b0ce22)
BLIT_OP = dict(op='blit', sx=0, sy=100, dx=150, dy=120, w=64, h=32)
# The convert plan (apps/g2d-convert): an NV16 640 by 480 frame in region 1, its chroma plane at 0x50000, converted
# into RGB outputs in region 0. SS_G2D_FORMAT_NV16 and the tables: include/sunstone_g2d.h.
NV16 = 0x24
NV16_FRAME = dict(region=1, format=NV16, width=640, height=480, stride=640, offset=0, chroma_offset=0x50000,
                  chroma_stride=640)
CONVERT_OPS = [dict(op='convert', source=NV16_FRAME, output=dict(region=0, format=0, width=640, height=480, stride=2624),
                    sx=0, sy=0, w=640, h=480, dx=0, dy=0, ow=640, oh=480, csc=1),
               dict(op='convert', source=NV16_FRAME,
                    output=dict(region=0, format=0, width=224, height=224, stride=960, offset=0x140000),
                    sx=0, sy=0, w=640, h=480, dx=0, dy=0, ow=224, oh=224, csc=4),
               dict(op='convert', source=NV16_FRAME,
                    output=dict(region=0, format=3, width=200, height=130, stride=800, offset=0x180000),
                    sx=64, sy=37, w=320, h=240, dx=8, dy=4, ow=160, oh=120, csc=2)]
# The packed plan (stage 10): a 640 by 480 frame of 2 bytes a pixel in region 1, in each of the four packed orders
# (include/sunstone_g2d.h), with no chroma plane.
YUYV = 0x20
YUYV_FRAME = dict(region=1, format=YUYV, width=640, height=480, stride=1280, offset=0)
PACKED_OPS = [dict(CONVERT_OPS[0], source=YUYV_FRAME),
              dict(CONVERT_OPS[1], source=dict(YUYV_FRAME, format=0x21, offset=0x100000), csc=1),
              dict(CONVERT_OPS[2], source=dict(YUYV_FRAME, format=0x22)),
              dict(op='convert', source=dict(YUYV_FRAME, format=0x23, width=2048, height=64, stride=4096),
                   output=dict(region=0, format=5, width=224, height=64, stride=896, offset=0x180000),
                   sx=0, sy=0, w=2048, h=64, dx=0, dy=0, ow=224, oh=64, csc=3)]
# The JPEG application's active rows, then an odd-sized crop in a padded allocation.
YU12_FRAME = dict(region=1, format=0x2a, width=640, height=480, stride=640, offset=4,
                  chroma_offset=4 + 640 * 480, chroma_stride=320)
YU12_OPS = [dict(op, source=YU12_FRAME, csc=2) for op in CONVERT_OPS[:2]]
YU12_OPS.append(dict(CONVERT_OPS[2], source=dict(YU12_FRAME, height=512, stride=704, chroma_stride=352,
                                               chroma_offset=0x60000), sx=2, sy=38, w=319, h=239))
# Packed HEVC output and a cropped NV12 frame whose last UV row ends at the region boundary.
NV12_FRAME = dict(NV16_FRAME, format=0x28, chroma_offset=640 * 480)
NV12_OPS = [dict(CONVERT_OPS[0], source=NV12_FRAME),
            dict(CONVERT_OPS[2], source=dict(NV12_FRAME, chroma_offset=REGION_BYTES - 640 * 240),
                 sx=2, sy=240, w=319, h=239)]
RGB_FRAME = dict(region=1, format=0, width=256, height=160, stride=1024)


def rotate_vendor():
    """vendor_words and vendor_inputs of checks/g2d-rotate-words.py, the transcription of g2d_rotate_set_para."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('g2d_rotate_words', Path(__file__).with_name('g2d-rotate-words.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def convert_vendor():
    """vendor_blocks, check_page and generated_tables of checks/g2d-convert-words.py, the transcription of the
    vendor's YUV path."""
    import importlib.util
    spec = importlib.util.spec_from_file_location('g2d_convert_words', Path(__file__).with_name('g2d-convert-words.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def stage2():
    return 420, 271, 1744, 0


def shapes():
    """The stage-2 surface, then one surface per (start offset within a line, size modulo 64) class."""
    out, seen = [stage2()], set()
    for offset in range(0, LINE, 4):
        for want in range(0, LINE, 4):
            found = None
            for width in range(320, 641):
                stride = width * 4 + 64
                for height in range(180, 361):
                    if (offset + stride * height) % LINE == (offset + want) % LINE:
                        found = (width, height, stride, offset)
                        break
                if found:
                    break
            assert found, (offset, want)
            key = (offset % LINE, (found[2] * found[1]) % LINE)
            if key not in seen:
                seen.add(key)
                out.append(found)
    return out


class G2d:
    """The engine's registers as the operation path sees them, and the writes it made.

    An engine that does not complete keeps running after the launch: the mixer's start (0x100 bit 31) stays set until
    the mixer AHB reset (0x08 bit 0) is asserted, or for good when the engine is stuck. A write of one to 0x24 clears
    task end (bit 0) and leaves cfg_finish (bit 2) set, as board run 1794722460072814405-2b77c3eb measured. A stuck
    0x24 bit (launch_fault) never clears."""
    def __init__(self, completes, stuck=False, status_stuck=0, update_sticks=False, stray=None):
        self.regs = {0x08: 3, 0x20: 0, 0x24: status_stuck, 0x28: 0, 0x100: 0, ROT_CTL: 0, ROT_INT: 0, ROT_TIMEOUT: 0}
        self.writes, self.completes, self.launched, self.interrupts = [], completes, False, 0
        self.stuck, self.status_stuck, self.running, self.update_sticks = stuck, status_stuck, False, update_sticks
        # stray names the block that raises its finish at the launch of the other block's operation, with its enable
        # on; the launched operation's own finish then waits for the next wait with the line low (deferred).
        self.stray, self.deferred = stray, []

    def line(self):
        """The shared interrupt line (INTID 83): the mixer's task end with its enable, or the rotator's finish with
        its enable (docs/g2d-os.md#rotate-module)."""
        mixer = self.regs[0x24] & 1 and self.regs[0x20] & 0x10
        rotate = self.regs[ROT_INT] & 1 and self.regs[ROT_INT] & ROT_INT_ENABLE
        return bool(mixer or rotate)

    def raise_stray(self, block):
        if block == 'mixer':
            self.regs[0x24] |= 5; self.regs[0x20] |= 0x10
        else:
            self.regs[ROT_INT] |= 1 | ROT_INT_ENABLE

    def launch(self, block, complete):
        """A launch of block: its finish now, or after the stray of the other block when one is modeled."""
        other = 'rotate' if block == 'mixer' else 'mixer'
        if self.stray == other:
            self.raise_stray(other)
            if complete:
                self.deferred.append(complete)
        elif complete:
            complete()

    def read(self, off):
        return self.regs.get(off, 0)

    def write(self, off, value):
        self.writes.append((off, value))
        if off == 0x24:
            # Task end is write-one-to-clear; cfg_finish stays set (board run 1794722460072814405-2b77c3eb).
            self.regs[0x24] = (self.regs[0x24] & ~(value & 1) & 0xffffffff) | self.status_stuck
            return
        if off == ROT_INT:
            # The finish status (bit 0) is write-one-to-clear; the enable (bit 16) is written (g2d_rotate.c 327, and
            # the vendor handler's write-back of the word it read, g2d.c 802-832).
            self.regs[ROT_INT] = (value & ~1 & 0xffffffff) | (self.regs[ROT_INT] & 1 & ~value)
            return
        self.regs[off] = value
        if off == ROT_CTL and value & ROT_START:
            self.launched = True
            def complete():
                self.regs[ROT_INT] |= 1
                self.regs[ROT_CTL] &= ~ROT_START & 0xffffffff
            self.launch('rotate', complete if self.completes else None)
        if off == 0x28 and value & 1:
            self.launched = True
            if self.completes:
                def complete():
                    self.regs[0x24] |= 5               # task end and cfg_finish
                    if not self.update_sticks:
                        self.regs[0x28] = 0
                self.launch('mixer', complete)
            else:
                self.running = True
                self.regs[0x100] = 0x80000000
                self.launch('mixer', None)
        if off == 0x08 and not value & 1 and self.running and not self.stuck:
            self.running = False                       # the mixer reset stops the engine and clears its registers
            self.regs[0x100] = 0
        if off == 0x08 and not value & 2:
            self.regs[ROT_CTL] = self.regs[ROT_INT] = 0      # the rotate module's reset clears its registers
            self.deferred.clear()


class Registers:
    """Plain 32-bit registers of one page."""
    def __init__(self, base, words, stuck=None):
        self.base, self.words, self.writes, self.stuck = base, dict(words), [], stuck or {}

    def read(self, uc, offset, size, data):
        return self.words.get(offset, 0)

    def write(self, uc, offset, size, value, data):
        self.writes.append((offset, value))
        self.words[offset] = self.stuck.get(offset, value)


def run_case(image, fields, name, width, height, stride, offset, refuse_cache=False, completes=True,
             stuck=False, launch_fault=False, attach_fault=False, close=False, blits=(), update_sticks=False,
             fills=1, rotates=(), stray=None, converts=(), irq_delay=0, early_return=False, idle_stray=False, grow=False, close_fails=False):
    uc = harness_machine()
    map_segments(uc, image.segments)
    uc.mem_map(SURFACE, 2 * REGION_BYTES)
    uc.mem_map(RCQ, 0x300000)
    skip_crumbs(uc, image)
    engine = G2d(completes, stuck, 1 if launch_fault else 0, update_sticks, stray)
    ccu, pck = Registers(CCU, OPENED_CCU, {0xa44: 0x10001} if close_fails else None), Registers(PCK1, {0x8: 8})
    state = {'time': 1000, 'ticks': 24000, 'iova': IOVA_BASE, 'cache': [], 'stopped': False, 'irq_entered': 0,
             'unmapped': None, 'detach': [], 'events': [], 'attach': [], 'map': [], 'unmap': [], 'prefetch': 0,
             'ranges': {}, 'gic_enabled': True, 'gic_pending': False, 'lines': [], 'stop': False, 'faults': []}
    ol = image.layouts['a733_iommu_owner']
    g2d = image.address('g2d', UNIT)

    def put(address, value, n=4): uc.mem_write(address, int(value).to_bytes(n, 'little'))
    def get(address, n=4): return int.from_bytes(uc.mem_read(address, n), 'little')
    def field(name): return g2d + fields['g2d'][name]

    # The open service. Its open took a use of DE_SYS and is its one user, so the users' lease is held
    # (apps/os/de-sys.c); the close's put is then the last and asserts the shared reset.
    put(field('open'), 1)
    put(field('de_sys'), 1)
    put(image.address('users', '/apps/os/de-sys.c'), 1)
    put(image.address('lease', '/apps/os/de-sys.c') + image.layouts['a733_clock_token']['id'], DE_SYS_LEASE, 8)
    deadline = 20_000_000 if early_return else 240_000 if completes else 140_000
    job = JOB
    jl, sl = image.layouts['ss_g2d_job'], image.layouts['ss_g2d_surface']
    job_bytes = max(jl.values()) + 4                   # the job's last member is a 32-bit word
    w, h = 1 + width // 3, 1 + height // 5
    dx, dy = width - w, height - h
    put(job + jl['op'], 1); put(job + jl['color'], 0x83b0ce22)
    out = job + jl['output']
    put(out + sl['base'], REGIONS[0], 8); put(out + sl['format'], 0); put(out + sl['offset'], offset, 8)
    put(out + sl['width'], width); put(out + sl['height'], height); put(out + sl['stride'], stride)
    put(job + jl['dx'], dx); put(job + jl['dy'], dy); put(job + jl['w'], w); put(job + jl['h'], h)

    def post_blit(op):
        # A blit from region 1 (the source) to region 0 (the output), both of the shape's geometry.
        uc.mem_write(job, bytes(job_bytes))
        put(job + jl['op'], 2)
        for surface, region, fmt in ((job + jl['source'], 1, op['format']), (job + jl['output'], 0, op['output_format'])):
            put(surface + sl['base'], REGIONS[region], 8); put(surface + sl['format'], fmt); put(surface + sl['offset'], offset, 8)
            put(surface + sl['width'], width); put(surface + sl['height'], height); put(surface + sl['stride'], stride)
        for k in ('sx', 'sy', 'dx', 'dy', 'w', 'h'):
            put(job + jl[k], op[k])
    if blits:
        post_blit(blits[0])

    def post_rotate(op):
        # A job of the ROTATE plan (see ROTATE_SURFACE): op names its kind ('fill', 'blit' or 'rotate') and fields.
        uc.mem_write(job, bytes(job_bytes))
        kind = op.get('op', 'rotate')
        put(job + jl['op'], {'fill': 1, 'blit': 2, 'rotate': 3}[kind])
        rw, rh, rs = ROTATE_SURFACE
        surfaces = [(job + jl['output'], 0, op.get('output_format', op.get('format', 0)))]
        if kind != 'fill':
            surfaces.append((job + jl['source'], 1, op.get('format', 0)))
        for surface, region, fmt in surfaces:
            put(surface + sl['base'], REGIONS[region], 8); put(surface + sl['format'], fmt); put(surface + sl['offset'], 0, 8)
            put(surface + sl['width'], rw); put(surface + sl['height'], rh); put(surface + sl['stride'], rs)
        for k in ('sx', 'sy', 'dx', 'dy', 'w', 'h', 'degrees', 'flip', 'color'):
            put(job + jl[k], op.get(k, 0))
    if rotates:
        post_rotate(rotates[0])

    def post_convert(op):
        # A job with its own surfaces (see CONVERT_OPS): op names its kind and fields; a surface field left out is 0.
        uc.mem_write(job, bytes(job_bytes))
        put(job + jl['op'], {'fill': 1, 'blit': 2, 'rotate': 3, 'convert': 4}[op['op']])
        for key in ('output', 'source'):
            for k, v in op.get(key, {}).items():
                if k == 'region':
                    put(job + jl[key] + sl['base'], REGIONS[v], 8)
                else:
                    put(job + jl[key] + sl[k], v, 8 if k in ('offset', 'chroma_offset') else 4)
        for k in ('sx', 'sy', 'dx', 'dy', 'w', 'h', 'degrees', 'flip', 'color', 'ow', 'oh', 'csc', 'reserved'):
            put(job + jl[k], op.get(k, 0))
    if converts:
        post_convert(converts[0])

    def ret(m, value=None):
        if value is not None:
            m.reg_write(UC_ARM64_REG_X0, value & 0xffffffffffffffff)
        m.reg_write(UC_ARM64_REG_PC, m.reg_read(UC_ARM64_REG_LR))

    def now(m):
        state['time'] += 1
        ret(m, state['time'])

    def critical(m, enter, value=None):
        # One emulated core: the kernel critical section only has to be entered and left in pairs, unnested. The
        # handler and the owner's timeout disarm take it (the owner may run on another core than the handler).
        assert state.get('critical', 0) == (0 if enter else 1), 'the kernel critical section is not entered and left in pairs'
        state['critical'] = 1 if enter else 0
        ret(m, value)

    def counter_now(m):
        state['time'] += 1
        put(m.reg_read(UC_ARM64_REG_X1), state['time'], 8)
        ret(m, 1)

    def ticks(m):
        state['ticks'] += 24
        ret(m, state['ticks'])

    def iova(m):
        bytes_, align, at = (m.reg_read(r) for r in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
        value = (state['iova'] + align - 1) & ~(align - 1)
        state['iova'] = value + bytes_
        state['ranges'][m.reg_read(arm64_const.UC_ARM64_REG_X3)] = value
        put(at, value, 8)
        ret(m, 1)

    def scan(m):
        uc.mem_write(m.reg_read(UC_ARM64_REG_X1), bytes(40))
        ret(m, 1)

    def wait(m):
        target = m.reg_read(UC_ARM64_REG_X0)
        if early_return and engine.launched and not state['stop']:
            # The supervisor requests the stop while the job sleeps.
            state['stop'] = True
            ret(m, 0)
            return
        if not engine.line() and engine.deferred:
            engine.deferred.pop(0)()                   # the launched operation's own finish, after the stray
            state['time'] += 5
        if engine.launched and engine.line() and get(field('armed')) and state['gic_enabled']:
            if irq_delay and not state['irq_entered']:
                if state['time'] + irq_delay >= target:
                    state['time'] = target
                    ret(m, 1)
                    return
                state['time'] += irq_delay
                state['ticks'] += irq_delay * 24
            # The interrupt: the image's handler runs and returns to the waiter's caller.
            state['irq_entered'] += 1
            if state['irq_entered'] > STORM:
                state['storm'] = True                  # the line stayed high through the handler
                m.emu_stop()
                return
            m.reg_write(UC_ARM64_REG_PC, image.address('os_g2d_irq'))
            return
        state['time'] = max(state['time'], target)
        ret(m, 1)

    hold_layout = image.layouts['os_large_hold']
    buf_layout = image.layouts['umem_buf']
    held = {}

    def hold(m):
        address, required, token = (m.reg_read(r) for r in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
        if address not in REGIONS or required & ~3:
            return ret(m, 0)
        assert token not in held
        held[token] = address
        buf = token + hold_layout['buffer']
        put(buf + buf_layout['base'], address, 8)
        put(buf + buf_layout['bytes'], REGION_BYTES * (2 if state.get('grown') else 1), 8)
        put(buf + buf_layout['generation'], 1)
        put(buf + buf_layout['cell'], token, 8)
        put(token + hold_layout['access'], 3)
        ret(m, 1)

    def drop(m):
        token = m.reg_read(UC_ARM64_REG_X0)
        if token in held:
            assert not engine.running, 'memory released while the device can still access it'
            del held[token]
            uc.mem_write(token, bytes(image.sizes['os_large_hold']))
        ret(m, 1)

    def translate(m):
        address, out = m.reg_read(UC_ARM64_REG_X0), m.reg_read(UC_ARM64_REG_X2)
        uc.mem_write(out, address.to_bytes(8, 'little') + bytes(8))      # physical, Device-nGnRnE, shareability 0
        ret(m, 1)

    def span_list(at, count):
        sp = image.layouts['a733_iommu_span']
        return [{'iova': get(at + i * 32 + sp['iova'], 8), 'physical': get(at + i * 32 + sp['physical'], 8),
                 'bytes': get(at + i * 32 + sp['bytes'], 8), 'access': get(at + i * 32 + sp['access'])}
                for i in range(count)]

    def attach(m):
        state['attach'].append(span_list(m.reg_read(UC_ARM64_REG_X1), m.reg_read(UC_ARM64_REG_X2)))
        if not attach_fault:
            put(OWNER + ol['state'], 1); put(OWNER + ol['attached'], 1 << G2D_MASTER, 2)
            ret(m, 1)
            return
        # The owner took its clock lease, recorded master 10 attached, then failed a register write.
        put(OWNER + ol['state'], IOMMU_OWNER_FAULT); put(OWNER + ol['attached'], 1 << G2D_MASTER, 2)
        put(OWNER + ol['fault_step'], 1); put(OWNER + ol['fault_word'], 0x1004)
        ret(m, -1)

    def release(m):
        iova = state['ranges'].pop(m.reg_read(UC_ARM64_REG_X0), None)
        published = [span for batch in state['attach'] + state['map'] for span in batch if span['iova'] == iova]
        if published:
            state['unmap'].append([published[-1]])
        ret(m, 1)

    def detach(m):
        state['detach'].append((m.reg_read(UC_ARM64_REG_X0) & 0xffff, engine.running))
        state['events'].append('detach')
        put(OWNER + ol['attached'], 0, 2)
        ret(m, 1)

    def cache(m):
        op, at, n = (m.reg_read(r) for r in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
        state['cache'].append((op, at, n))
        state['lines'].append([])
        if refuse_cache and len(state['cache']) == 1:
            ret(m, 0)                                   # otherwise the image's own function runs

    def prefetch(m):
        state['prefetch'] += 1
        put(m.reg_read(UC_ARM64_REG_X0), PREFETCH[0]); put(m.reg_read(UC_ARM64_REG_X0) + 4, PREFETCH[1])
        ret(m, 1)

    def mmio_read(m, offset, size, data):
        return engine.read(offset)

    def mmio_write(m, offset, size, value, data):
        if offset == 0x08:
            state['events'].append('reset-%d' % (value & 3))
        engine.write(offset, value)

    def de_sys_release(m):
        # The registry's release of the DE_SYS users' lease: the one token this run holds.
        token = m.reg_read(UC_ARM64_REG_X1)
        assert get(token + image.layouts['a733_clock_token']['id'], 8) == DE_SYS_LEASE, 'only the DE_SYS lease is released'
        assert state.get('mutex') == 1, 'the lease is returned under the users\' mutex'
        state['events'].append('de-sys-lease')
        ret(m, 0)                                       # A733_CLOCK_OK

    def ccu_write(m, offset, size, value, data):
        state['events'].append('ccu-%x' % offset)
        ccu.write(m, offset, size, value, data)

    def gic_mask(m):
        state['gic_enabled'] = False
        ret(m, 1)

    def gic_rearm(m):
        assert not state['gic_pending'], 'interrupt rearmed with a stale pending bit'
        state['gic_enabled'] = True
        ret(m, 1)

    def gic_read(m, offset, size, data):
        return IRQ_BIT if offset == 0x208 and state['gic_pending'] else 0

    def gic_write(m, offset, size, value, data):
        assert (offset, size, value) == (0x288, 4, IRQ_BIT)
        state['gic_pending'] = False

    uc.mmio_map(G2D, 0x1000, mmio_read, None, mmio_write, None)
    uc.mmio_map(G2D + ROT_CTL, 0x1000, lambda m, o, s, d: engine.read(ROT_CTL + o), None,
                lambda m, o, s, v, d: engine.write(ROT_CTL + o, v), None)
    uc.mmio_map(CCU, 0x2000, ccu.read, None, ccu_write, None)
    uc.mmio_map(PCK1, 0x1000, pck.read, None, pck.write, None)
    uc.mmio_map(GICD, 0x1000, gic_read, None, gic_write, None)
    hooks = {
        'sunstone_deadline_register': lambda m: ret(m, 1),
        'sunstone_deadline_now_us': now,
        'sunstone_deadline_wait_until': wait,
        'a733_counter_clock_now': counter_now,
        'ss_counter_ticks': ticks,
        'os_large_hold': hold,
        'os_large_drop': drop,
        'os_owner_memory': lambda m: ret(m, RCQ),
        'os_iommu_iova': iova,
        'os_iommu_attach': attach,
        'os_iommu_detach': detach,
        'aarch64_device_translate': translate,
        'a733_platform_lock_enter': lambda m: ret(m, 1),
        'a733_platform_lock_leave': lambda m: ret(m),
        'a733_clock_release': de_sys_release,
        # The DE_SYS users' mutex (apps/os/de-sys.c): created on first use, taken and given by the one owner task.
        'os_space_lock_count': ret,
        'xQueueCreateMutexStatic': lambda m: ret(m, m.reg_read(UC_ARM64_REG_X1)),
        'xQueueSemaphoreTake': lambda m: (state.__setitem__('mutex', state.get('mutex', 0) + 1), ret(m, 1)),
        'xQueueGenericSend': lambda m: (state.__setitem__('mutex', state.get('mutex', 0) - 1), ret(m, 1)),
        'os_quiesce_requested': lambda m: ret(m, int(state['stop'])),
        'os_quiesce_stopping': lambda m: ret(m, int(state['stop'])),
        # What the OS is told: the owner's failure record (site, value).
        'os_quiesce_fault': lambda m: (state['faults'].append((m.reg_read(UC_ARM64_REG_X1), m.reg_read(UC_ARM64_REG_X2))), ret(m, 1)),
        'gicv3_spi_masked': lambda m: ret(m, 1),
        'os_iommu_map': lambda m: (state['map'].append(span_list(m.reg_read(UC_ARM64_REG_X0), m.reg_read(UC_ARM64_REG_X1))), ret(m, 1)),
        'os_iommu_release': release,
        'os_iommu_prefetch': prefetch,
        'os_iommu_owner': lambda m: ret(m, OWNER),
        'os_iommu_scan': scan,
        ('aarch64_device_cache_rect' if image.symbols.get('aarch64_device_cache_rect') else
         'aarch64_device_cache'): cache,
        'gicv3_spi_mask': gic_mask,
        'gicv3_spi_rearm': gic_rearm,
        'vTaskGenericNotifyGiveFromISR': lambda m: ret(m),
        'ucPortGetCoreID': lambda m: ret(m, 0),
        'vTaskEnterCritical': lambda m: critical(m, True),
        'vTaskExitCritical': lambda m: critical(m, False),
        'vTaskEnterCriticalFromISR': lambda m: critical(m, True, 0),
        'vTaskExitCriticalFromISR': lambda m: critical(m, False),
    }
    for symbol, callback in hooks.items():
        if symbol == 'os_iommu_prefetch' and not image.symbols.get(symbol):
            continue                                    # an image before the stage-3 record
        hook_addresses(uc, {image.address(symbol)}, lambda m, a, s, u, c=callback: c(m))

    def mrs(m, address, size, unused):
        if m.reg_read(UC_ARM64_REG_PC) != address:
            return                                      # the entry hook already returned from the function
        word = int.from_bytes(m.mem_read(address, 4), 'little')
        if word & 31 != 31:
            m.reg_write(getattr(arm64_const, f'UC_ARM64_REG_X{word & 31}'), MRS[word & 0xffffffe0])
        m.reg_write(UC_ARM64_REG_PC, address + 4)
    def maintenance(m, address, size, unused):
        word = int.from_bytes(m.mem_read(address, 4), 'little')
        reg = getattr(arm64_const, f'UC_ARM64_REG_X{word & 31}')
        state['lines'][-1].append((CMO[word & 0xffffffe0], m.reg_read(reg)))
        m.reg_write(UC_ARM64_REG_PC, address + 4)

    cache_starts = [image.address(symbol) for symbol in
                    ('aarch64_device_cache_stride', 'aarch64_device_cache', 'aarch64_device_cache_rect')
                    if image.symbols.get(symbol)]
    # Only the first 0x200 bytes of the cache maintenance functions are hooked, so only those are scanned (the whole image
    # is 2.8 million words, and this runs for every case).
    windows = [(start, data[start - base:start - base + 0x200]) for start in cache_starts
               for base, data in image.parts if base <= start < base + len(data)]
    for address in sorted(set(instruction_sites(windows, lambda w: w & 0xffffffe0 in MRS or w & 0xffffffe0 in CMO))):
        word = int.from_bytes(uc.mem_read(address, 4), 'little')
        hook_addresses(uc, [address], mrs if word & 0xffffffe0 in MRS else maintenance)

    def unmapped(m, access, address, size, value, data):
        state['unmapped'] = (access, hex(address), hex(m.reg_read(UC_ARM64_REG_PC)))
        return False
    uc.hook_add(UC_HOOK_MEM_UNMAPPED, unmapped)
    uc.mem_map(STACK - 0x10000, 0x10000)

    uc.mem_map(STACK, 0x1000)
    hook_addresses(uc, {SENTINEL}, lambda m, a, s, u: m.emu_stop())
    dispatch = image.address('dispatch', UNIT)

    def serve(what, call=CALL_RUN):
        """The owner's dispatch of one call, as its task makes it: the application's argument structure at ARGS."""
        state['stopped'] = False
        if call == CALL_RUN:
            put(ARGS, JOB, 8); put(ARGS + 8, DONE_OUT, 8); put(ARGS + 16, deadline, 8)
        elif call == CALL_CLOSE:
            put(ARGS, 0, 8)                               # no record wanted
        uc.reg_write(UC_ARM64_REG_X0, call)
        uc.reg_write(UC_ARM64_REG_X1, ARGS)
        uc.reg_write(UC_ARM64_REG_SP, STACK - 0x100)
        uc.reg_write(UC_ARM64_REG_LR, SENTINEL)
        try:
            uc.emu_start(dispatch, SENTINEL, count=60_000_000)
        except Exception as error:
            raise AssertionError(f'{name}: {what}: emulation stopped at {hex(uc.reg_read(UC_ARM64_REG_PC))}: {error}; '
                                 f'unmapped access {state["unmapped"]}')
        assert not state.get('storm'), (name, what, 'interrupt storm: %d handler entries' % state['irq_entered'])
        assert uc.reg_read(UC_ARM64_REG_PC) == SENTINEL, (name, what, 'the call did not return', hex(uc.reg_read(UC_ARM64_REG_PC)))
        state['result'] = struct.unpack('<i', int(uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff).to_bytes(4, 'little'))[0]

    def phase():
        return CLOSED if not get(field('open')) else FAULT if get(field('faulted')) else OPEN

    def fault():
        word = get(field('fault'), 8)
        return word >> 32, word & 0xffffffff
    serve('operation')
    ops = []

    def op_record():
        dl = image.layouts['ss_g2d_done']
        done = field('done')
        record = {'result': state['result'], 'fault_step': fault()[0], 'fault_value': fault()[1],
                  'page': bytes(uc.mem_read(RCQ, 4096)), 'writes': list(engine.writes)}
        for k in ('irq_count', 'status_after', 'rcq_status', 'iommu_attached', 'output_iova'):
            record[k] = get(done + dl[k])
        for k in ('rot_ctl', 'rot_ctl_after', 'rot_int', 'rot_int_after', 'rot_timeout', 'stray_finishes',
                  'stray_word', 'stray_interrupts'):
            record[k] = get(done + dl[k]) if k in dl else None
        record['entries'] = state['irq_entered']
        for k in ('update_after', 'mixer_after', 'source_iova', 'status_launch'):
            record[k] = get(done + dl[k]) if k in dl else None
        record['iommu_prefetch'] = [get(done + dl['iommu_prefetch'] + 4 * b) for b in (0, 1)] if 'iommu_prefetch' in dl else None
        return record
    if fills > 1:
        ops.append(op_record())
        for _ in range(fills - 1):
            engine.writes.clear()
            state['grown'] = grow
            if idle_stray:
                state['gic_pending'] = True
                uc.reg_write(UC_ARM64_REG_SP, STACK - 0x100)
                uc.reg_write(UC_ARM64_REG_LR, 0)
                uc.emu_start(image.address('os_g2d_irq'), 0, count=10000)
                assert not state['gic_enabled'], 'the idle handler must mask the unexpected interrupt'
            serve('fill %d' % (len(ops) + 1))
            ops.append(op_record())
    if blits:
        ops.append(op_record())
        for op in blits[1:]:
            engine.writes.clear()
            post_blit(op)
            serve('operation %d' % (len(ops) + 1))
            ops.append(op_record())
    if rotates:
        ops.append(op_record())
        for op in rotates[1:]:
            if ops[-1]['result'] != 1:
                break
            engine.writes.clear()
            state['irq_entered'] = 0
            post_rotate(op)
            serve('operation %d' % (len(ops) + 1))
            ops.append(op_record())
    if converts:
        ops.append(op_record())
        for op in converts[1:]:
            if ops[-1]['result'] != 1:
                break
            engine.writes.clear()
            state['irq_entered'] = 0
            post_convert(op)
            serve('operation %d' % (len(ops) + 1))
            ops.append(op_record())
    # The operation's events include the owner's own close of a fault outside a stop (apps/os/g2d.c contain).
    run = {'result': state['result'], 'phase': phase(), 'fault_step': fault()[0], 'events': list(state['events'])}
    if early_return:
        # The stop's own close, after the job the stop ended: the owner closes whatever state is left.
        uc.reg_write(UC_ARM64_REG_SP, STACK - 0x100)
        uc.reg_write(UC_ARM64_REG_LR, SENTINEL)
        uc.emu_start(image.address('stop_close', UNIT), 0, count=60_000_000)
        state['stop_close'] = struct.unpack('<i', int(uc.reg_read(UC_ARM64_REG_X0) & 0xffffffff).to_bytes(4, 'little'))[0]
    if close:
        # The application takes the operation's result, then posts its close.
        state['events'].clear()
        serve('close', CALL_CLOSE)
    done = field('done')
    dl = image.layouts['ss_g2d_done']
    record = {
        'case': name, 'width': width, 'height': height, 'stride': stride, 'offset': offset,
        'result': state['result'], 'phase': phase(), 'fault_step': fault()[0], 'fault_value': fault()[1],
        'irq_count': get(done + dl['irq_count']), 'stray': get(done + dl['stray_interrupts']),
        'rcq_status': get(done + dl['rcq_status']), 'status_after': get(done + dl['status_after']),
        'cache': [(op, hex(at), n) for op, at, n in state['cache']],
        'writes': [(hex(o), hex(v)) for o, v in engine.writes], 'interrupts': state['irq_entered'],
        'run': run, 'detach': state['detach'], 'events': state['events'], 'running': engine.running,
        'ccu': {hex(k): hex(v) for k, v in sorted(ccu.words.items())},
        'ops': ops,
    }
    if phase() != FAULT:
        assert not held, (name, 'a retired operation still holds application memory')
    if blits:
        record['built'] = [built(uc, image, op, width, height, stride, offset, o) for op, o in zip(blits, ops)]
    return record, state, engine


def saved(record):
    """The record as result.json keeps it: the command pages by digest and the register writes in hex."""
    for o in record.get('ops', []):
        o['page'] = hashlib.sha256(o['page']).hexdigest()
        o['writes'] = [(hex(a), hex(v)) for a, v in o['writes']]
    return record


def built(uc, image, op, width, height, stride, offset, record):
    """The image's own builder, a733_g2d_commands_at, run on the operation record of the blit op names, with the device addresses
    the operation must use: the output region at IOVA_BASE, the source region at IOVA_BASE + 2 MiB and the command
    page after them. Returns whether the service's command page equals it."""
    sl = image.layouts['a733_g2d_operation']
    uc.mem_write(OPERATION, bytes(4096))
    def put(at, value): uc.mem_write(at, int(value).to_bytes(4, 'little'))
    for k, v in (('width', width), ('height', height), ('stride', stride), ('op', 2), ('format', op['format']),
                 ('source_width', width), ('source_height', height), ('source_stride', stride),
                 ('output_format', op['output_format']), ('sx', op['sx']), ('sy', op['sy']), ('dx', op['dx']),
                 ('dy', op['dy']), ('w', op['w']), ('h', op['h'])):
        put(OPERATION + sl[k], v)
    rcq_iova = IOVA_BASE + 2 * REGION_BYTES
    for register, value in zip((UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, arm64_const.UC_ARM64_REG_X3,
                                arm64_const.UC_ARM64_REG_X4, arm64_const.UC_ARM64_REG_X5),
                               (BUILT, 4096, OPERATION, IOVA_BASE + REGION_BYTES + offset, IOVA_BASE + offset, rcq_iova)):
        uc.reg_write(register, value)
    uc.reg_write(UC_ARM64_REG_SP, STACK - 0x100)
    uc.reg_write(UC_ARM64_REG_LR, 0)
    uc.emu_start(image.address('a733_g2d_commands_at'), 0, count=2_000_000)
    return uc.reg_read(UC_ARM64_REG_X0) == 1 and bytes(uc.mem_read(BUILT, 4096)) == record['page']


def rectangle(op, base, stride, x_bytes, y, row_bytes, rows):
    first = base + y * stride + x_bytes
    lines = set()
    for row in range(rows):
        start = first + row * stride
        lines.update(range(start // LINE * LINE, (start + row_bytes + LINE - 1) // LINE * LINE, LINE))
    return [(op, line) for line in sorted(lines)]


def check_cache(name, state, expected):
    assert len(state['lines']) == len(expected), (name, 'cache passes', len(state['lines']), len(expected))
    for i, (actual, wanted) in enumerate(zip(state['lines'], expected)):
        assert actual == wanted, (name, 'cache pass', i + 1, len(actual), len(wanted), actual[:3], wanted[:3])


def rgb_cache(job, stride, offset=0):
    w, h = job['w'], job['h']
    ow, oh = (h, w) if job.get('degrees') in (90, 270) else (w, h)
    out = rectangle(CACHE_CLEAN_INVALIDATE, SURFACE + offset, stride, job['dx'] * 4, job['dy'], ow * 4, oh)
    if job.get('op') == 'fill':
        return [out, out]
    src = rectangle(CACHE_CLEAN, SOURCE + offset, stride, job['sx'] * 4, job['sy'], w * 4, h)
    return [out, src, out]


def check_surface(record, state, engine):
    name = record['case']
    assert record['result'] == 1 and record['phase'] == OPEN, record
    assert record['irq_count'] == 1 and record['stray'] == 0 and state['irq_entered'] == 1, record
    assert record['rcq_status'] & 1 and not record['status_after'] & 1, record
    launch = [(o, v) for o, v in engine.writes if o in (0x20, 0x24, 0x28, 0x2c, 0x30, 0x34)][:len(LAUNCH)]
    assert [o for o, _ in launch] == [o for o, _ in LAUNCH], (name, launch)
    assert all(want is None or v == want for (_, v), (_, want) in zip(launch, LAUNCH)), (name, launch)
    w, h = 1 + record['width'] // 3, 1 + record['height'] // 5
    job = dict(op='fill', dx=record['width'] - w, dy=record['height'] - h, w=w, h=h)
    check_cache(name, state, rgb_cache(job, record['stride'], record['offset']))


def check_blits(record, state, engine, update_sticks):
    """Both stage-3 copies in one session: one attach of the output read-write, the source read-only and the command
    page; the vendor launch order and command page for each copy, and the exact cache lines of each rectangle."""
    name, ops = record['case'], record['ops']
    assert len(ops) == 2 and all(o['result'] == 1 for o in ops) and record['phase'] == OPEN, \
        (name, [(o['result'], o['fault_step'], hex(o['fault_value'])) for o in ops])
    spans = state['attach']
    assert len(spans) == 1 and len(spans[0]) == 3, (name, 'one attach of three spans', spans)
    out, src, rcq = spans[0]
    assert (out['iova'], out['physical'], out['bytes'], out['access']) == \
        (IOVA_BASE, SURFACE, REGION_BYTES, IOMMU_READ | IOMMU_WRITE), (name, 'output span', out)
    assert (src['iova'], src['physical'], src['bytes'], src['access']) == \
        (IOVA_BASE + REGION_BYTES, SOURCE, REGION_BYTES, IOMMU_READ), (name, 'the source must be mapped read-only', src)
    assert (rcq['iova'], rcq['physical'], rcq['bytes'], rcq['access']) == \
        (IOVA_BASE + 2 * REGION_BYTES, RCQ, 4096, IOMMU_READ), (name, 'command page span', rcq)
    assert not state['map'] and not state['unmap'], (name, 'the second operation must reuse the mappings', state)
    assert state['prefetch'] == 1 and ops[0]['iommu_prefetch'] == PREFETCH and ops[1]['iommu_prefetch'] == [0, 0], \
        (name, 'prefetch words recorded once, after the attach', [o['iommu_prefetch'] for o in ops])
    assert [o['iommu_attached'] for o in ops] == [1, 0] and [o['irq_count'] for o in ops] == [1, 2], (name, ops)
    assert [o['status_launch'] for o in ops] == [0, 4], \
        (name, '0x24 before each launch: clear, then cfg_finish left set by the first job', [o['status_launch'] for o in ops])
    for o in ops:
        assert o['output_iova'] == IOVA_BASE + record['offset'], (name, hex(o['output_iova']))
        assert o['source_iova'] == IOVA_BASE + REGION_BYTES + record['offset'], (name, hex(o['source_iova']))
        launch = [(a, v) for a, v in o['writes'] if a in (0x20, 0x24, 0x28, 0x2c, 0x30, 0x34)][:len(LAUNCH)]
        assert [a for a, _ in launch] == [a for a, _ in LAUNCH] and \
            all(want is None or v == want for (_, v), (_, want) in zip(launch, LAUNCH)), (name, 'launch order', launch)
        assert launch[3][1] == IOVA_BASE + 2 * REGION_BYTES, (name, 'RCQ header address', launch)
        assert o['status_after'] == 4 and o['update_after'] == (1 if update_sticks else 0) and o['mixer_after'] == 0, \
            (name, 'after-operation words', hex(o['status_after']), hex(o['update_after']), hex(o['mixer_after']))
    assert record['built'] == [True, True], (name, 'the command page differs from the builder\'s for the plan')
    pages = [hashlib.sha256(o['page']).hexdigest() for o in ops]
    assert pages == [QUALIFIED_PAGES['blit1'], QUALIFIED_PAGES['blit2']], \
        (name, 'the copy pages must equal the board-qualified image\'s', pages)
    expected = [lines for job in STAGE3_OPS for lines in rgb_cache(job, record['stride'], record['offset'])]
    check_cache(name, state, expected)


def check_rotate_op(name, op, o, vendor, stray=None):
    """One rotate: result 1, the rotator's writes are the status clear and then the vendor's words for the job at the
    device addresses the service used, the handler writes the finish word back, and the mixer is not touched (no
    reset pulse, no 0x24 write), except for masking a mixer stray's enable."""
    rs = ROTATE_SURFACE[2]
    assert o['result'] == 1 and o['fault_step'] == 0, (name, op, o['result'], o['fault_step'], hex(o['fault_value']))
    job = dict(source=o['source_iova'], output=o['output_iova'], source_stride=rs, output_stride=rs, format=0,
               flip=op.get('flip', 0), **{k: op[k] for k in ('sx', 'sy', 'dx', 'dy', 'w', 'h', 'degrees')})
    words, starts = vendor.vendor_words(*vendor.vendor_inputs(job))
    assert starts, (name, op, 'the vendor refuses the job')
    finish = 1 | ROT_INT_ENABLE
    rot = [(a, v) for a, v in o['writes'] if a >= ROT_CTL]
    assert rot == [(ROT_INT, 1)] + words + [(ROT_INT, finish)], \
        (name, op, 'rotator writes', [(hex(a), hex(v)) for a, v in rot])
    mixer = [(a, v) for a, v in o['writes'] if a < ROT_CTL]
    assert mixer == ([(0x20, 0)] if stray == 'mixer' else []), (name, op, 'mixer writes in a rotate', mixer)
    assert o['rot_ctl'] == words[0][1] and o['rot_int'] == finish and o['rot_int_after'] == ROT_INT_ENABLE, \
        (name, op, hex(o['rot_ctl']), hex(o['rot_int']), hex(o['rot_int_after']))
    assert o['rot_ctl_after'] == words[0][1], (name, op, 'the model clears the start bit', hex(o['rot_ctl_after']))
    want = (1, 5) if stray == 'mixer' else (0, 0)
    assert (o['stray_finishes'], o['stray_word']) == want and o['entries'] == 1 + want[0], \
        (name, op, 'stray finishes, word and handler entries', o['stray_finishes'], hex(o['stray_word']), o['entries'])


def check_rotates(record, state, ops, vendor, stray=None):
    name, records = record['case'], record['ops']
    assert len(records) == len(ops) and record['phase'] == OPEN, \
        (name, [(o['result'], o['fault_step'], hex(o['fault_value'])) for o in records])
    for n, (op, o) in enumerate(zip(ops, records)):
        if op.get('op', 'rotate') == 'rotate':
            check_rotate_op(name, op, o, vendor, stray)
        else:
            assert o['result'] == 1 and not any(a >= ROT_CTL for a, _ in o['writes']), \
                (name, op, o['result'], o['fault_step'], hex(o['fault_value']), o['writes'])
            assert o['stray_finishes'] == 0 and o['entries'] == 1, (name, op, o['stray_finishes'], o['entries'])
        assert o['irq_count'] == sum(r['entries'] for r in records[:n + 1]) and o['stray_interrupts'] == 0, \
            (name, n, 'every handler entry counted, none unarmed', o['irq_count'], o['stray_interrupts'])
    first = records[0]
    if ops[0].get('op', 'rotate') == 'rotate':
        spans = state['attach'][0]
        assert (spans[0]['iova'], spans[0]['physical'], spans[0]['access']) == \
            (IOVA_BASE, SURFACE, IOMMU_READ | IOMMU_WRITE), (name, 'output span', spans)
        assert (spans[1]['iova'], spans[1]['physical'], spans[1]['access']) == \
            (IOVA_BASE + REGION_BYTES, SOURCE, IOMMU_READ), (name, 'the source must be mapped read-only', spans)
        assert (first['output_iova'], first['source_iova']) == (IOVA_BASE, IOVA_BASE + REGION_BYTES), \
            (name, hex(first['output_iova']), hex(first['source_iova']))
    expected = [lines for job in ops for lines in rgb_cache(job, ROTATE_SURFACE[2])]
    check_cache(name, state, expected)


def check_converts(record, state, ops, words):
    """Every convert completes on the mixer's launch sequence with the vendor's command page for the job at the device
    addresses the service used; one attach of the output read-write, the source read-only and the command page; each
    convert maintains the output, luma and chroma lines (a packed source has no chroma plane), then the output's again
    after the finish."""
    name, records = record['case'], record['ops']
    assert len(records) == len(ops) and record['phase'] == OPEN, \
        (name, [(o['result'], o['fault_step'], hex(o['fault_value'])) for o in records])
    spans = state['attach']
    assert len(spans) == 1 and len(spans[0]) == 3, (name, 'one attach of three spans', spans)
    out, src, rcq = spans[0]
    assert (out['iova'], out['physical'], out['bytes'], out['access']) == \
        (IOVA_BASE, SURFACE, REGION_BYTES, IOMMU_READ | IOMMU_WRITE), (name, 'output span', out)
    assert (src['iova'], src['physical'], src['bytes'], src['access']) == \
        (IOVA_BASE + REGION_BYTES, SOURCE, REGION_BYTES, IOMMU_READ), (name, 'the source must be mapped read-only', src)
    rcq_iova = IOVA_BASE + 2 * REGION_BYTES
    assert (rcq['iova'], rcq['physical'], rcq['bytes'], rcq['access']) == (rcq_iova, RCQ, 4096, IOMMU_READ), \
        (name, 'command page span', rcq)
    assert not state['map'] and not state['unmap'], (name, 'later converts must reuse the mappings', state)
    lan2 = words.lan2_bank(Path(__file__).resolve().parents[1] / 'drivers/g2d/a733_g2d.c')
    tables = words.generated_tables()
    for n, (op, o) in enumerate(zip(ops, records)):
        s, d = op['source'], op['output']
        assert o['result'] == 1 and o['fault_step'] == 0 and o['entries'] == 1 and o['irq_count'] == n + 1, \
            (name, n, o['result'], o['fault_step'], hex(o['fault_value']), o['entries'], o['irq_count'])
        packed = s['format'] in words.PACKED
        luma = IOVA_BASE + REGION_BYTES + s.get('offset', 0)
        chroma = 0 if packed else IOVA_BASE + REGION_BYTES + s['chroma_offset']
        cr = chroma + s['chroma_stride'] * (s['height'] // 2) if s['format'] == words.YU12 else 0
        output = IOVA_BASE + d.get('offset', 0)
        assert (o['output_iova'], o['source_iova']) == (output, luma), \
            (name, n, hex(o['output_iova']), hex(o['source_iova']))
        launch = [(a, v) for a, v in o['writes'] if a in (0x20, 0x24, 0x28, 0x2c, 0x30, 0x34)][:len(LAUNCH)]
        assert [a for a, _ in launch] == [a for a, _ in LAUNCH] and \
            all(want is None or v == want for (_, v), (_, want) in zip(launch, LAUNCH)), (name, n, 'launch order', launch)
        assert launch[3][1] == rcq_iova, (name, n, 'RCQ header address', launch)
        assert not any(a >= ROT_CTL for a, _ in o['writes']), (name, n, 'rotator writes in a convert', o['writes'])
        # The vendor's images: the source pitch is its width (align 0; twice it for a packed source) and the output's
        # is four times its width.
        src_image = words.image(s['format'], s['stride'] // (2 if packed else 1), op['sx'], op['sy'], op['w'], op['h'],
                                (luma, chroma, cr))
        dst_image = words.image(d['format'], d['stride'] // 4, op['dx'], op['dy'], op['ow'], op['oh'], (output, 0, 0))
        problems = words.check_page(f'{name} operation {n + 1}', o['page'],
                                    words.vendor_blocks(src_image, dst_image, tables[op['csc']], lan2), rcq_iova)
        assert not problems, (name, n, 'the command page differs from the vendor\'s words', problems[:6])
    expected = []
    for op in ops:
        s, d = op['source'], op['output']
        bpp = 2 if s['format'] in words.PACKED else 1
        out = rectangle(CACHE_CLEAN_INVALIDATE, SURFACE + d.get('offset', 0), d['stride'],
                        op['dx'] * 4, op['dy'], op['ow'] * 4, op['oh'])
        luma = rectangle(CACHE_CLEAN, SOURCE + s.get('offset', 0), s['stride'],
                         op['sx'] * bpp, op['sy'], op['w'] * bpp, op['h'])
        expected.extend((out, luma))
        if s['format'] == words.YU12:
            cb = SOURCE + s['chroma_offset']
            for start in (cb, cb + s['chroma_stride'] * (s['height'] // 2)):
                expected.append(rectangle(CACHE_CLEAN, start, s['chroma_stride'], op['sx'] // 2, op['sy'] // 2,
                                          (op['w'] + 1) // 2, (op['h'] + 1) // 2))
        elif bpp == 1:
            rows = 2 if s['format'] == words.NV12 else 1
            expected.append(rectangle(CACHE_CLEAN, SOURCE + s['chroma_offset'], s['chroma_stride'],
                                      op['sx'], op['sy'] // rows, (op['w'] + 1) & ~1, (op['h'] + rows - 1) // rows))
        expected.append(out)
    check_cache(name, state, expected)


def check_stray_in_mixer(record, vendor):
    """A rotator stray during an armed fill: masked at the rotate module (ROT_INT written with its enable and status
    off), counted with its word, and the fill completes on its own finish in a second handler entry."""
    name, o = record['case'], record['ops'][0]
    assert o['result'] == 1 and record['phase'] == OPEN, (name, o['result'], o['fault_step'], hex(o['fault_value']))
    finish = 1 | ROT_INT_ENABLE
    assert (o['stray_finishes'], o['stray_word'], o['entries']) == (1, finish, 2), \
        (name, o['stray_finishes'], hex(o['stray_word']), o['entries'])
    assert [(a, v) for a, v in o['writes'] if a >= ROT_CTL] == [(ROT_INT, 0)], (name, 'masked word', o['writes'])
    assert o['irq_count'] == 2 and o['stray_interrupts'] == 0, (name, o['irq_count'], o['stray_interrupts'])


def check_fills(record):
    """Two fills in one session with an engine that leaves the update bit set: the second one launches."""
    name, ops = record['case'], record['ops']
    assert [(o['result'], o['fault_step']) for o in ops] == [(1, 0), (1, 0)] and record['phase'] == OPEN, \
        (name, 'the second operation must launch although 0x28 read 1 after the first',
         [(o['result'], o['fault_step'], hex(o['fault_value'])) for o in ops])
    assert [o['irq_count'] for o in ops] == [1, 2], (name, ops)
    pages = [hashlib.sha256(o['page']).hexdigest() for o in ops]
    assert pages == [QUALIFIED_PAGES['fill']] * 2, (name, 'the fill pages must equal the board-qualified image\'s', pages)


def check_close(record, step, closes):
    # Outside a stop the owner closes a faulted service at once (apps/os/g2d.c contain), in the
    # operation's own request; the application's later close finds it CLOSED, or FAULT when that close failed.
    name, run, events = record['case'], record['run'], record['run']['events']
    assert run['result'] == -1 and run['phase'] == (CLOSED if closes else FAULT) and run['fault_step'] == step, \
        (name, 'operation', {k: v for k, v in run.items() if k != 'events'})
    assert record['fault_step'] == step, (name, 'the close must keep the first fault', record['fault_step'])
    stop = [e for e in events if e.startswith('reset-')]
    assert stop[:2] == ['reset-0', 'reset-3'], (name, 'the close must pulse the mixer and rotator resets', events)
    ccu = {int(k, 16): int(v, 16) for k, v in record['ccu'].items()}
    if not closes:
        assert record['result'] == -1 and record['phase'] == FAULT, (name, 'a running engine must leave FAULT', record)
        assert not record['detach'], (name, 'master 10 detached while the engine runs', record['detach'])
        assert ccu[0xa44] & 0x10001 == 0x10001, (name, 'the bus gate and reset must stay open', record['ccu'])
        return
    assert record['result'] == 1 and record['phase'] == CLOSED, (name, record)
    assert record['detach'] == [(1 << G2D_MASTER, False)], (name, 'one detach of master 10, engine stopped', record['detach'])
    assert events.index('reset-3') < events.index('detach') < events.index('ccu-a40'), (name, 'order', events)
    assert not ccu[0xa40] & 0x80000000 and not ccu[0xa44] & 0x10001 and not ccu[0xa74] & 0x10000, (name, record['ccu'])
    # The last DE_SYS user's put: the shared reset after the G2D's own gates and reset, then the users' lease.
    assert events.index('ccu-a44') < events.index('ccu-a74') < events.index('de-sys-lease'), (name, 'DE_SYS order', events)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    a.output.mkdir(parents=True, exist_ok=False)
    image = Image(a.image, {'ss_g2d_job', 'ss_g2d_surface',
                            'ss_g2d_done', 'a733_iommu_owner', 'a733_iommu_span', 'a733_g2d_operation',
                            'a733_clock_token', 'os_large_hold', 'umem_buf'})
    with a.image.open('rb') as stream:
        elf = ELFFile(stream)
        fields = {}
        for cu in elf.get_dwarf_info().iter_CUs():
            if not cu.get_top_DIE().attributes['DW_AT_name'].value.decode().endswith(UNIT):
                continue
            for die in cu.iter_DIEs():
                if die.tag == 'DW_TAG_variable' and die.attributes.get('DW_AT_name') and \
                        die.attributes['DW_AT_name'].value == b'g2d' and 'DW_AT_type' in die.attributes:
                    typ = die.get_DIE_from_attribute('DW_AT_type')
                    fields['g2d'] = flat_members(typ)
                if die.tag == 'DW_TAG_enumerator':
                    n, v = die.attributes['DW_AT_name'].value.decode(), die.attributes['DW_AT_const_value'].value
                    want = {'G2D_STEP_RUN_ATTACH': STEP_RUN_ATTACH,
                            'G2D_STEP_RUN_CACHE': STEP_RUN_CACHE, 'G2D_STEP_RUN_LAUNCH': STEP_RUN_LAUNCH,
                            'G2D_STEP_RUN_TIMEOUT': STEP_RUN_TIMEOUT, 'A733_IOMMU_OWNER_FAULT': IOMMU_OWNER_FAULT}.get(n)
                    assert want is None or want == v, (n, v)
    assert 'g2d' in fields, 'no g2d state in ' + UNIT
    rows, failures = [], []
    cases = [('surface-%dx%d-stride%d-offset%d' % s, s, {}) for s in shapes()]
    cases += [('cache-refusal', stage2(), {'refuse_cache': True}), ('timeout', stage2(), {'completes': False}),
              ('surface-late-irq', stage2(), {'irq_delay': 130_000}),
              ('early-return-active', stage2(), {'completes': False, 'early_return': True}),
              ('early-return-close-fails', stage2(), {'completes': False, 'early_return': True, 'close_fails': True})]
    closes = {'timeout-close': ({'completes': False}, STEP_RUN_TIMEOUT, True),
              'timeout-stuck-close': ({'completes': False, 'stuck': True}, STEP_RUN_TIMEOUT, False),
              'launch-fault-close': ({'launch_fault': True}, STEP_RUN_LAUNCH, True),
              'attach-fault-close': ({'attach_fault': True}, STEP_RUN_ATTACH, True)}
    cases += [(n, stage2(), dict(o, close=True)) for n, (o, _, _) in closes.items()]
    # Stage 3: both copies in one session, with the update bit left set by the engine and cleared by it (the board's
    # behaviour on run 1794722460072814405-2b77c3eb).
    blits = {'blits-update-sticks': True, 'blits-update-clears': False}
    cases += [(n, STAGE3 + (0,), {'blits': STAGE3_OPS, 'update_sticks': v}) for n, v in blits.items()]
    cases += [('fills-update-sticks', stage2(), {'fills': 2, 'update_sticks': True})]
    cases += [('idle-stray-then-fill', stage2(), {'fills': 2, 'idle_stray': True})]
    cases += [('fill-larger-extent', stage2(), {'fills': 2, 'grow': True})]
    # The rotate module (docs/g2d-os.md#rotate-module): the board stage's four degrees, the flips, rotates between
    # mixer jobs in one session, a stray of each block during the other's operation, a timeout and its close, and
    # the refusals.
    rotate_shape = ROTATE_SURFACE + (0,)
    rotations = {'rotate-degrees': (ROTATE_OPS, None), 'rotate-flips': (FLIP_OPS, None),
                 'rotate-mixed': ([FILL_OP, ROTATE_OPS[2], BLIT_OP, ROTATE_OPS[3]], None),
                 'rotate-mixer-stray': (ROTATE_OPS[:2], 'mixer')}
    cases += [(n, rotate_shape, {'rotates': o, 'stray': k}) for n, (o, k) in rotations.items()]
    cases += [('fill-rotator-stray', rotate_shape, {'rotates': [FILL_OP], 'stray': 'rotate'}),
              ('rotate-timeout-close', rotate_shape, {'rotates': [ROTATE_OPS[2]], 'completes': False, 'close': True})]
    refusals = {'refuse-fill-degrees': (dict(FILL_OP, degrees=90), 48, 1),
                'refuse-blit-flip': (dict(BLIT_OP, flip=1), 48, 2),
                'refuse-rotate-format': (dict(ROTATE_OPS[0], output_format=3), 48, 3),
                'refuse-rotate-color': (dict(ROTATE_OPS[0], color=1), 48, 3),
                'refuse-rotate-degree': (dict(ROTATE_OPS[0], degrees=45), 48, 3),
                'refuse-rotate-flip': (dict(ROTATE_OPS[0], flip=4), 48, 3),
                'refuse-rotate-fit': (dict(ROTATE_OPS[2], dy=100), 50, 2)}
    cases += [(n, rotate_shape, {'rotates': [o]}) for n, (o, _, _) in refusals.items()]
    # The camera-frame conversion (docs/g2d-os.md#camera-frame-conversion): the plan in one session, and refusals.
    convert, frame = CONVERT_OPS[0], NV16_FRAME
    rgb_output = dict(region=0, format=0, width=256, height=160, stride=1024)
    refusals.update({
        'refuse-convert-csc-0': (dict(convert, csc=0), 48, 4),
        'refuse-convert-csc-5': (dict(convert, csc=5), 48, 4),
        'refuse-convert-odd-sx': (dict(convert, sx=1, w=638), 48, 4),
        'refuse-convert-rgb-source': (dict(convert, source=RGB_FRAME, w=256, h=160, ow=256, oh=160), 48, 4),
        'refuse-convert-degrees': (dict(convert, degrees=90), 48, 4),
        'refuse-convert-color': (dict(convert, color=1), 48, 4),
        # A nonzero reserved word is refused on every operation.
        'refuse-convert-variant': (dict(convert, reserved=1), 48, 4),
        'refuse-blit-reserved': (dict(op='blit', source=RGB_FRAME, output=rgb_output, w=64, h=32, reserved=8), 48, 2),
        'refuse-blit-scale': (dict(op='blit', source=RGB_FRAME, output=rgb_output, w=64, h=32, ow=64), 48, 2),
        'refuse-rgb-chroma': (dict(convert, output=dict(convert['output'], chroma_stride=2624)), 49, OUTPUT_REFUSED),
        'refuse-nv16-chroma-overlap': (dict(convert, output=dict(convert['output'], region=1, offset=0x50000)), 50, 2),
        'refuse-nv16-output': (dict(convert, output=dict(frame, region=0)), 49, OUTPUT_REFUSED),
        'refuse-chroma-outside': (dict(convert, source=dict(frame, chroma_offset=REGION_BYTES - 0x40000)), 49,
                                  SOURCE_REFUSED),
        'refuse-chroma-stride': (dict(convert, source=dict(frame, chroma_stride=636)), 49, SOURCE_REFUSED),
        'refuse-convert-ow-0': (dict(convert, ow=0), 50, 2),
        'refuse-convert-fit': (dict(convert, dx=2), 50, 2)})
    packed = PACKED_OPS[0]
    refusals.update({
        'refuse-packed-odd-w': (dict(packed, w=639, ow=320), 48, 4),
        'refuse-packed-odd-sx': (dict(packed, sx=1, w=638), 48, 4),
        'refuse-packed-wide': (dict(packed, source=dict(YUYV_FRAME, width=2050, height=64, stride=4100), w=2050, h=64,
                                    ow=224, oh=64), 48, 4),
        'refuse-packed-variant': (dict(packed, reserved=1), 48, 4),
        'refuse-packed-chroma': (dict(packed, source=dict(YUYV_FRAME, chroma_offset=0x50000, chroma_stride=640)), 49,
                                 SOURCE_REFUSED),
        'refuse-packed-stride': (dict(packed, source=dict(YUYV_FRAME, stride=1276)), 49, SOURCE_REFUSED),
        'refuse-packed-overlap': (dict(packed, output=dict(packed['output'], region=1, offset=1280 * 480 - 4)), 50, 2),
        'refuse-packed-output': (dict(packed, output=dict(YUYV_FRAME, region=0)), 49, OUTPUT_REFUSED)})
    planar = YU12_OPS[0]
    refusals.update({
        'refuse-yu12-odd-sy': (dict(planar, sy=1, h=479), 48, 4),
        'refuse-yu12-output': (dict(planar, output=dict(YU12_FRAME, region=0)), 49, OUTPUT_REFUSED),
        'refuse-yu12-overlap': (dict(planar, output=dict(planar['output'], region=1, offset=400000)), 50, 2)})
    for name, fields_changed in [('width', dict(width=639)), ('height', dict(height=479)),
                                 ('pitch', dict(chroma_stride=316)), ('overlap-y', dict(chroma_offset=640 * 480)),
                                 ('short-cr', dict(chroma_offset=REGION_BYTES - 320 * 480 + 4)),
                                 ('wrap', dict(chroma_offset=(1 << 64) - 4))]:
        refusals['refuse-yu12-' + name] = (dict(planar, source=dict(YU12_FRAME, **fields_changed)), 49, SOURCE_REFUSED)
    nv12 = NV12_OPS[0]
    refusals.update({
        'refuse-nv12-y-uv': (dict(nv12, source=dict(NV12_FRAME, chroma_offset=640 * 480 - 4)), 49, SOURCE_REFUSED),
        'refuse-nv12-short': (dict(nv12, source=dict(NV12_FRAME, chroma_offset=REGION_BYTES - 640 * 240 + 4)),
                              49, SOURCE_REFUSED),
        'refuse-nv12-overlap': (dict(nv12, output=dict(nv12['output'], region=1, offset=640 * 720 - 4)), 50, 2)})
    converts = {'convert-session': CONVERT_OPS, 'convert-nv12-session': NV12_OPS,
                'convert-packed-session': PACKED_OPS, 'convert-yu12-session': YU12_OPS}
    cases += [(n, rotate_shape, {'converts': o}) for n, o in converts.items()]
    cases += [(n, rotate_shape, {'converts': [o]}) for n, (o, _, _) in refusals.items() if 'source' in o]
    vendor, words = rotate_vendor(), convert_vendor()
    for name, shape, options in cases:
        try:
            record, state, engine = run_case(image, fields, name, *shape, **options)
            if name.startswith('surface'):
                check_surface(record, state, engine)
            elif name in converts:
                check_converts(record, state, converts[name], words)
            elif name in rotations:
                check_rotates(record, state, rotations[name][0], vendor, rotations[name][1])
            elif name == 'fill-rotator-stray':
                check_stray_in_mixer(record, vendor)
            elif name == 'rotate-timeout-close':
                o, run = record['ops'][0], record['run']
                assert (run['result'], run['phase'], run['fault_step']) == (-1, CLOSED, STEP_RUN_TIMEOUT), (name, run)
                assert o['fault_value'] == ROT_INT_ENABLE, (name, 'the fault keeps the ROT_INT word', hex(o['fault_value']))
                assert record['result'] == 1 and record['phase'] == CLOSED and record['fault_step'] == STEP_RUN_TIMEOUT, \
                    (name, 'close', record['result'], record['phase'], record['fault_step'])
                assert record['detach'] == [(1 << G2D_MASTER, False)] and 'reset-0' in run['events'], (name, record)
            elif name in refusals:
                _, step, value = refusals[name]
                o = record['ops'][0]
                assert (o['result'], record['phase'], o['fault_step'], o['fault_value']) == (-1, OPEN, step, value), \
                    (name, o['result'], record['phase'], o['fault_step'], o['fault_value'])
                assert not o['writes'] and not state['attach'] and not state['cache'], \
                    (name, 'a refused job must touch nothing', o['writes'], state['attach'], state['cache'])
            elif name == 'early-return-active':
                # A stop ends a job: the job fails, the owner's close settles it, and the OS is told of nothing (the
                # stop is DONE: stop_close returns 1 and the OS got no failure record).
                assert (record['result'], record['phase'], record['fault_step']) == (-1, CLOSED, STEP_RUN_TIMEOUT), record
                assert record['detach'] == [(1 << G2D_MASTER, False)] and 'reset-0' in record['events'], record
                assert state['time'] < 3_000_000, state['time']
                assert state['stop_close'] == 1 and not state['faults'], (name, state['stop_close'], state['faults'])
                assert not engine.running and not engine.regs[0x100] & 0x80000000, (name, 'the engine must be stopped')
                ccu = {int(k, 16): int(v, 16) for k, v in record['ccu'].items()}
                assert not ccu[0xa40] & 0x80000000 and not ccu[0xa44] & 0x10001, (name, record['ccu'])
            elif name == 'early-return-close-fails':
                # The close cannot settle it: the stop reports it once, at site 0x931, with the step of the close.
                assert (record['result'], record['phase']) == (-1, FAULT), record
                assert state['stop_close'] != 1 and len(state['faults']) == 1, (name, state['stop_close'], state['faults'])
                site, value = state['faults'][0]
                assert site & 0xfff == 0x931 and value >> 24 == STEP_CLOSE_BUS_GATE, (name, hex(site), hex(value))
            elif name == 'fills-update-sticks':
                check_fills(record)
            elif name == 'fill-larger-extent':
                assert [o['result'] for o in record['ops']] == [1, 1], record
                assert [(m['physical'], m['bytes']) for batch in state['map'] for m in batch] == [(SURFACE, 2 * REGION_BYTES)], \
                    (name, 'the extent acquired again at the address is mapped with its own size', state['map'])
                assert len(state['unmap']) == 1, (name, state['unmap'])
            elif name == 'idle-stray-then-fill':
                first, second = record['ops']
                assert (first['result'], second['result'], second['stray_interrupts']) == (1, 1, 1), second
                assert state['gic_enabled'] and not state['gic_pending'], state
            elif name in blits:
                check_blits(record, state, engine, blits[name])
            elif name in closes:
                check_close(record, *closes[name][1:])
            elif name == 'cache-refusal':
                assert record['result'] == -1 and record['fault_step'] == STEP_RUN_CACHE, record
                assert record['phase'] == OPEN, (record, 'a refused cache maintenance must leave the service open')
                assert not any(o == 0x28 and v & 1 for o, v in engine.writes), (record, 'launched')
            else:
                assert record['result'] == -1 and record['fault_step'] == STEP_RUN_TIMEOUT, record
                assert record['phase'] == CLOSED, record  # closed by its owner at once: a contained fault
            record['passed'] = True
            saved(record)
        except AssertionError as error:
            record = {'case': name, 'passed': False, 'error': str(error)}
            failures.append(name)
        rows.append(record)
    save(a.output / 'result.json', {
        'passed': not failures, 'physical_access': False, 'image': str(a.image),
        'image_sha256': hashlib.sha256(a.image.read_bytes()).hexdigest(), 'cases': rows,
        'sources_sha256': {n: hashlib.sha256((Path(__file__).resolve().parents[1] / n).read_bytes()).hexdigest()
                           for n in ('apps/os/g2d.c', 'apps/os/iommu.c', 'drivers/g2d/a733_g2d.c',
                                     'drivers/g2d/a733_g2d_rotate.c', 'checks/os-g2d-operation.py',
                                     'checks/g2d-rotate-words.py', 'drivers/g2d/a733_g2d_convert.c',
                                     'checks/g2d-convert-words.py')}})
    if failures:
        for row in rows:
            if not row['passed']:
                print('FAIL', row['case'], row['error'][:600])
        raise SystemExit(f'{len(failures)} of {len(rows)} cases failed')
    surfaces = sum(r['case'].startswith('surface') for r in rows)
    print(f'PASS G2D operation path: {surfaces} surfaces, cache refusal leaves the '
          f'service open, timeout faults, {len(closes)} closes after a fault, both stage-3 copies in one session, two '
          f'fills with the update bit left set, and every copy and fill page equal to the qualified image\'s; '
          f'{len(rotations)} rotate sessions with the vendor\'s words, a rotator stray masked during a fill, a rotate '
          f'timeout and its close; {len(NV12_OPS)} NV12, {len(YU12_OPS)} YU12, {len(converts["convert-session"])} NV16 and '
          f'{len(converts["convert-packed-session"])} packed camera-frame converts, each set in one session, with the '
          f'vendor\'s command pages and plane maintenance; and {len(refusals)} refusals that touch nothing')


if __name__ == '__main__':
    main()
