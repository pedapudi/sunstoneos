#!/usr/bin/env python3
"""Exercise tools/board.py with a fake FEL and board; no USB access.

The model covers ownership, transfers, WDT recovery and the durable queue.
Optional --hello prepares a real OS ELF for the bench without a board (the offline group).
"""
import argparse
import contextlib
import errno
import fcntl
import hashlib
import importlib.util
import io
import json
import re
import os
import signal
from pathlib import Path
import struct
import subprocess
import sys
import threading
import types
import time
from unittest.mock import patch

if not __debug__:
    raise RuntimeError('Checks require assertions.')
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
import board
import board_images as images
import usb0_console

CHECK_INPUTS = ['tools/board_revisions.py', 'tools/board-policy-paths.txt']
rows = []
CARD_GATE = bytes.fromhex('00f020e3') * 6 + bytes(8)
STALE_REQUESTS = {'card-boot-once-stale':board.crumbs.BOOT_ONCE, 'card-running-stale':board.crumbs.RUNNING,
                  'card-trial-a-stale':0x7a1a0c02, 'card-trial-b-stale':0x7a1b0c02, 'card-retrain-stale':0x7e7a0c02}


# Where the modeled OS published the result record: ledger DRAM below 4 GiB (apps/os/application.c os_result_memory).
PUBLISHED_AT = 0x50000000


def published_fixed(address, size, epoch, generation):
    """The image's fixed result record naming a published record of size bytes at address (status SS_RESULT_PUBLISHED)."""
    return struct.pack('<7Q2Q', 0x31544c5553455241, 1, 104, epoch, generation, 3, 16, address, size) + bytes(32)


def passed(name):
    rows.append({'name':name,'passed':True})
    print('PASS',name)


def arguments_for(root):
    return arguments(root)


def arguments(root, *extra, submit=False, development=False):
    parser = argparse.ArgumentParser()
    board.run_options(parser,submit)
    parser.add_argument('--evidence',type=Path)
    if submit:
        parser.add_argument('--worker',default='worker')
        parser.add_argument('--hypothesis',default='the changed input reaches completion')
    image = root/'source.bin'
    if not image.exists():
        image.write_bytes(b'MODEL ONLY - never launch')
    values = [str(image),'--port','3-1','--evidence',str(root/'run')]
    if submit:
        values += ['--kind','probe','--reference','docs/board-runner.md#submit-a-frozen-image-and-hypothesis']
    # Existing cases exercise the qualification behavior; development cases opt in.
    return parser.parse_args(values+([] if development else ['--preserve-dram'])+list(extra))


class Model:
    """Sparse fake memory and metadata, independent of production class state."""
    def __init__(self, variant):
        self.variant = variant
        self.number = 1
        self.pending = False
        self.lock = False
        self.memory = {}
        self.registers = {board.crumbs.WDT_MODE:0,board.crumbs.WDT_CONFIG:1,board.crumbs.WDT_OUTPUT:2,
                          **dict(zip((0x20,0x24,0x28,0x3c,0x40),(0xeb00008f,0xe3a00911,0xe3a0193d,0xe3a0605c,0xea00004d)))}
        if variant in STALE_REQUESTS:
            self.registers.update({board.crumbs.RESET_WORDS['flag']:STALE_REQUESTS[variant],
                                   board.crumbs.MARKER:board.crumbs.MARKER_KEYED})
        if variant=='card-cold-record':
            # A cold power-on ran the card gate and boot0, which found no package and entered FEL.
            # WDT0 mode reads its reset value 0 at a power-on gate entry.
            self.registers.update({board.crumbs.RESET_WORDS['flag']:0x0c028000,board.crumbs.MARKER:board.crumbs.MARKER_KEYED})
        if variant=='card-cold-record':
            # Words a stopped boot left in the RTC domain, and a pending WDT0 interval interrupt: the first contact
            # records them before it writes anything.
            self.registers.update({0x07090100:0x5c0dc5f9,0x07090104:0x0c030007,0x0709010c:0x19cf2,0x07090110:0xfa030001,
                                   0x07090114:0x96000010,0x07090118:0x41019db8,0x0709011c:0x47008000,0x02050004:1})
        if variant=='card-cold-record':
            # The RTC clock source after boot0's unkeyed gain write, and the ROM redirect words, which must read clear.
            self.registers.update({0x07090000:0x401c})
        if variant=='card-once-loop-kept':
            # The card gate recorded one hang reset earlier in this power epoch (include/a733_card_fel_gate.h).
            self.registers[0x07090100]=0xb0000729
        self.replay_writes = []  # (address, value) of each register store the arming replay made
        self.calls = []
        self.writes = []    # (address, bytes) of every write, in order: the sealed source is gone after the call
        self.programs = []
        self.quarantined = []
        self.launched = False
        self.clock = 0
        self.arm_failed = False
        self.permissions_waited = False

    def card_reset(self):
        """A reset of a board whose card holds the first stage, with the marker set: the gate takes its warm path,
        records the WDT0 mode it reads at entry (the mode armed before the reset; the board sets mode 1 only
        later, measured 2026-11-12), disarms WDT0 and enters FEL."""
        if not self.variant.startswith('card-') or self.registers.get(board.crumbs.MARKER,0)&0xffff!=board.crumbs.MARKER_SET:
            return
        flag=board.crumbs.RESET_WORDS['flag']
        if self.registers.get(flag)==board.crumbs.BOOT_ONCE:
            # The gate took its cold path once and consumed the value. The image ran its test, stopped renewing and WDT0 reset
            # the board through the warm path (card-once-other: boot0 found no package and entered FEL with the cold record).
            if self.variant=='card-once-other':
                self.registers[flag]=0x0c029041
            elif self.variant.startswith('card-once-stop'):
                # The stopping stage 2 marked step 0x0e and reset the system through WDT_SRST_REG: the warm record reads WDT0
                # mode 0. In -fallback neither that reset nor the gate's 0xb1 came, and the build returned through ROM 0x20
                # after its 26 s wait (step 0x0f, FAULT finish with status 8), with the gate's 0xb1 still armed.
                fallback=self.variant=='card-once-stop-fallback'
                self.registers[flag]=0x0c0240b1 if fallback else 0x0c024000
                self.registers[board.crumbs.RTC+0x100]=board.crumbs.STAGE2_TAG
                self.registers[board.crumbs.RTC+0x104]=0x0c030f00 if fallback else 0x0c030e00
                if fallback:
                    self.registers[board.crumbs.RTC+0x110]=0x0c040008
            elif self.variant.startswith('card-once-expiry'):
                # The expiry build stopped restarting WDT0 at step 0x0e: the gate's 0xb1 expired (warm record mode 0xb1), or,
                # in -fallback, no expiry came and the build reset the system at step 0x0e03 with WDT0 disarmed.
                fallback=self.variant=='card-once-expiry-fallback'
                self.registers[flag]=0x0c024000 if fallback else 0x0c0240b1
                self.registers[board.crumbs.RTC+0x100]=board.crumbs.STAGE2_TAG
                self.registers[board.crumbs.RTC+0x104]=0x0c030e03 if fallback else 0x0c030e00
            elif self.variant.startswith('card-once-measure'):
                # The diagnostic stage 2 parked after its 0x41 arming (step 0x0f), or, in -early, at the card open (step 5)
                # under the gate's 0xb1 after a finish that parked with the CPU policy retained.
                early=self.variant=='card-once-measure-early'
                self.registers[flag]=0x0c0240b1 if early else 0x0c024041
                self.registers[board.crumbs.RTC+0x100]=board.crumbs.STAGE2_TAG
                self.registers[board.crumbs.RTC+0x104]=0x0c030500 if early else 0x0c030f00
                if early:
                    self.registers[board.crumbs.RTC+0x110]=0x0c040c02
            else:
                # The OS's stop on `reboot usb` (over --usb0-run, or the runner's at its limit) reset the system through EL3
                # with WDT0 disarmed and the FEL request in GP2; the gate kept LAST and stored its request record (D2, D3).
                self.registers[flag]=0x0c024800
                # A resident OS keeps a TAG with the gate's boot-loop times; card-once-loop-reset: the image hung once
                # during the run, and the gate recorded that reset's time before it booted the card again.
                tag=self.registers.get(board.crumbs.RTC+0x100,0)
                self.registers[board.crumbs.RTC+0x100]=(0xb0000905 if self.variant=='card-once-loop-reset' else
                                                        tag if tag>>25==0x58 else 0x5c0d0001)
                self.registers[board.crumbs.RTC+0x104]=board.crumbs.EL3_STOP<<16|0x6000|getattr(self,'stop_target',3)
            self.registers[board.crumbs.WDT_MODE]=0
            return
        self.registers[flag]=0x0c024000|self.registers[board.crumbs.WDT_MODE]&0xff
        self.registers[board.crumbs.WDT_MODE]=0

    @property
    def node(self):
        return Path(f'/MODEL/003/{self.number:03}')

    ROM_REVISION,OS_REVISION='02b3','0100'
    def discover(self, port, revision='02b3'):
        assert port=='3-1'
        if revision!=self.ROM_REVISION:raise ValueError('found 0')   # no OS device unless a case models one
        if self.pending and self.variant not in ('no-return','card-once-no-return') and not (self.variant in ('recovery-no-return','recovery-stale') and self.launched) \
                and self.clock>=getattr(self,'reset_at',0):
            self.number += 1
            self.pending = False
            if not self.launched:self.card_reset()  # the run's WDT0 reset reaches the new instance
            if getattr(self,'second_reset_at',None) is not None:
                # The warm proof re-entered FEL with WDT0 re-armed at 0xb1; its expiry is the next reset.
                self.pending,self.reset_at,self.second_reset_at=True,self.second_reset_at,None
        return self.node

    @contextlib.contextmanager
    def board_lock(self,node):
        assert not self.lock
        self.lock = True
        try:
            yield node
        finally:
            self.lock = False

    def target(self,node):
        assert self.lock
        return Path('/MODEL/3-1')

    def identity(self,node):
        assert self.lock
        assert node==self.node
        if self.variant=='recovery-precommand' and not self.launched and self.registers.get(0x07090108)==0x5aa5a55a:
            raise board.TransportFailure('injected identity failure before command start')
        return [1,self.number,3,4,5]

    def require_session(self,node):
        assert self.lock

    def require_rom(self,node):
        assert self.lock

    def quarantine_instance(self,node,reason,identity):
        assert self.lock
        self.quarantined.append((node,reason,identity))

    def now(self):
        return self.clock

    def sleep(self,seconds):
        self.clock += seconds

    def process(self,command,**kw):
        assert self.lock and command[1]=='-d'
        self.programs.append(command[0])
        assert command[2]==f'3:{self.number}'
        assert self.number != getattr(self,'failed_launch_instance',None),'Request sent to the disconnected instance'
        args = command[3:]
        if self.variant == 'fel-after-return' and self.launched and args == ['readl', '0x20']:
            return types.SimpleNamespace(returncode=1, stdout='', stderr='injected post-return transport failure')
        self.calls.append(args)
        out = []
        i = 0
        while i<len(args):
            op = args[i]
            if op=='version':
                out.append('soc=00001903(A733)');i+=1
            elif op=='readl':
                out.append(hex(self.registers.get(int(args[i+1],0),0)));i+=2
            elif op=='writel':
                address,value=int(args[i+1],0),int(args[i+2],0)
                if self.variant=='stuck-disarm' and self.launched and address==board.crumbs.WDT_MODE and value==board.crumbs.KEY:
                    self.pending=True;i+=3;continue
                if address==board.crumbs.RESET_WORDS['flag'] and value==board.crumbs.BOOT_ONCE and self.variant=='card-once-gp2-stuck':
                    i+=3;continue
                if address==board.crumbs.MARKER:
                    # A733 manual 9.1.7.20: only a keyed write takes effect.
                    if value>>16!=0x16aa or self.variant=='marker-stuck':i+=3;continue
                    if self.variant=='recovery-warm-unmarked':i+=3;continue
                    # Two outcomes the marker clear test separates: a keyed write of zero is ignored, or it clears
                    # the marker and (marker-clear-sticks) the restore then fails.
                    if self.variant=='marker-unclearable' and value&0xffff!=board.crumbs.MARKER_SET:i+=3;continue
                    if self.variant=='marker-clear-sticks' and self.registers.get(address,0)==board.crumbs.MARKER_CLEAR:i+=3;continue
                if self.variant=='rearm-ignored' and address==board.crumbs.WDT_MODE and value&0xffff==0xb1:i+=3;continue
                if address==board.WDT_SRST and self.variant.startswith('card-once') and \
                        self.registers.get(board.crumbs.RESET_WORDS['flag'])==board.crumbs.BOOT_ONCE:
                    # The software reset starts the card boot: the gate, boot0 (DRAM training 5.1 s measured), stage 2's open and
                    # slot load (about 1 s). The stopping stage 2 then resets the system itself; -fallback adds the 26 s wait and
                    # ROM 0x20. A full card boot adds the runner's 1 s limit and the gate's 16 s 0xb1 interval.
                    if self.variant.startswith('card-once-expiry'):
                        # The 0xb1 expiry 16.97 s after the last restart (port 3-3), or the build's own reset after its 26 s wait.
                        self.pending,self.reset_at=True,self.clock+0.6+0.1+5.1+1+(26.6 if self.variant.endswith('fallback') else 16.97)
                    elif self.variant.startswith('card-once-stop'):
                        self.pending,self.reset_at=True,self.clock+(0.6+0.1+5.1+1+(26 if self.variant.endswith('fallback') else 0)+0.1)
                    else:
                        self.pending,self.reset_at=True,self.clock+0.6+0.1+5.1+1+1+16
                        if self.variant=='card-once-late':self.reset_at=self.clock+board.boot_once_deadline(1)['total_s']+5
                    return types.SimpleNamespace(returncode=1,stdout='',stderr='injected: the device left during the request')
                if address==board.WDT_SRST and self.variant.startswith('srst-'):
                    # The software reset test: the register resets the board at once, so the request loses its device (srst-resets),
                    # or it has no effect and the board stays in FEL on the same instance (srst-ignored).
                    if self.variant=='srst-resets':
                        self.pending,self.reset_at=True,self.clock+2
                        return types.SimpleNamespace(returncode=1,stdout='',stderr='injected: the device left during the request')
                    i+=3;continue
                self.registers[address] = value&0xffff if address in (board.crumbs.WDT_MODE,board.crumbs.WDT_CONFIG,board.crumbs.WDT_OUTPUT) else value
                if address==board.crumbs.WDT_RESTART and self.variant.startswith('rearm-'):
                    # The re-arm test: the runner's 0x41 would reset in 4 s; the 0xb1 written over it resets 16 s after its
                    # restart (rearm-expires) or never (rearm-stops, the board stays in FEL on the same instance).
                    if self.registers[board.crumbs.WDT_MODE]==0x41:self.pending,self.reset_at=True,self.clock+4
                    elif self.variant=='rearm-stops':self.pending=False
                    else:self.pending,self.reset_at=True,self.clock+16
                    i+=3;continue
                if address==board.crumbs.WDT_RESTART and self.registers[board.crumbs.WDT_MODE]==0x41:
                    self.pending=True
                    if self.registers.get(board.crumbs.RESET_WORDS['flag'])==board.crumbs.BOOT_ONCE:
                        # The card boots: the 4 s WDT0 interval, the gate and boot0 (DRAM training 5.1 s measured), the slot load
                        # (a few seconds), the runner's 1 s limit and the 4 s final interval, with no FEL instance meanwhile.
                        self.reset_at=self.clock+4+5.1+3+1+4
                        if self.variant=='card-once-late':self.reset_at=self.clock+board.boot_once_deadline(1)['total_s']+5
                if address==board.crumbs.WDT_MODE and value&1 and self.variant=='partial-arm' and not self.arm_failed:
                    self.arm_failed=True
                    self.pending=True
                    return types.SimpleNamespace(returncode=1,stdout='',stderr='injected failure after mode write')
                i+=3
            elif op=='write':
                address=int(args[i+1],0)
                data=Path(args[i+2]).read_bytes()
                if self.launched is False and address==0x41000000:
                    # A transfer fault: one flipped byte, or a write that ends early and leaves the old bytes.
                    if self.variant=='upload-flip':data=data[:5]+bytes([data[5]^0x10])+data[6:]
                    if self.variant=='upload-short':data=data[:-3]
                self.writes.append((address,data))
                for n,b in enumerate(data):self.memory[address+n]=b
                i+=3
            elif op=='read':
                address,size=int(args[i+1],0),int(args[i+2],0)
                data=bytes(self.memory.get(address+n,0) for n in range(size))
                if self.variant=='readback' and self.launched is False and address==0x41000000:
                    data=bytes([data[0]^1])+data[1:]
                Path(args[i+3]).write_bytes(data)
                i+=4
            elif op=='exe' and self.variant.startswith('card-stage2-rearm'):
                self.rearm_replay(int(args[i+1],0))
                i+=2
            elif op=='exe' and self.digest_helper_loaded(int(args[i+1],0)):
                self.digest_helper()
                i+=2
            elif op in ('exe','reset64'):
                entry_mode=self.registers.get(board.crumbs.WDT_MODE,0)
                last_before=self.registers.get(board.crumbs.RTC+0x104,0)
                self.launched=True
                self.pending=True
                self.registers[board.crumbs.RTC+0x100]=0x5c0d0001
                self.registers[board.crumbs.RTC+0x104]=(0x0410 if self.variant=='watchdog' else board.crumbs.RETURN_ROM)<<16
                if self.variant not in ('watchdog','stuck-disarm'):self.registers[board.crumbs.WDT_MODE]=0
                if self.variant.startswith('card-watchdog-'):
                    # The image armed WDT0 in this mode and stopped renewing it; the reset passes through the card gate.
                    self.registers[board.crumbs.WDT_MODE] = int(self.variant.rsplit('-',1)[1],16)
                    self.registers[board.crumbs.RTC+0x104] = 0x0410 << 16
                    self.card_reset()
                if self.variant == 'watchdog-before-entry':
                    self.registers[board.crumbs.RTC+0x100] = 0
                    self.registers[board.crumbs.WDT_MODE] = 0xb1
                elif self.variant == 'missing-return':
                    self.registers[board.crumbs.RTC+0x104] = 0
                elif self.variant == 'wrong-return-epoch':
                    self.registers[board.crumbs.RTC+0x100] ^= 1
                if self.variant.startswith('resident-'):
                    # The REBOOT_USB stop's ending (the runner's reclaim): EL3 disarmed WDT0 and reset with the FEL request;
                    # the card gate kept LAST and stored its request record (D2, D3). resident-watchdog is the old ending, a
                    # WDT0 expiry.
                    old = self.variant == 'resident-watchdog'
                    self.registers[board.crumbs.WDT_MODE] = 1 if old else 0
                    self.registers[board.crumbs.RESET_WORDS['flag']] = 0 if old else 0x0c024800
                    self.registers[board.crumbs.RTC+0x104] = board.crumbs.EL3_STOP << 16 | (0x5000 if old else 0x6003)
                    if self.variant == 'resident-overrun':self.registers[board.crumbs.RTC+0x104] |= 0x8
                    if self.variant == 'resident-stale':self.registers[board.crumbs.RTC+0x100] ^= 1
                    if self.variant == 'resident-wrong-status':self.registers[board.crumbs.RTC+0x104] ^= 0x1000
                    if self.variant == 'resident-wrong-stage':self.registers[board.crumbs.RTC+0x104] ^= 1 << 16
                    if self.variant == 'resident-secondary':self.registers[board.crumbs.RTC+0x10c] = 1 << 29
                    if self.variant in ('resident-fault', 'resident-failure'):
                        defines, _ = board.crumbs.header()
                        level = 3 if self.variant == 'resident-fault' else board.crumbs.FAIL_LEVEL
                        self.registers[board.crumbs.RTC+0x110] = defines['FAULT_MAGIC'] << 24 | level << 16
                    if self.variant == 'resident-malformed-fault':self.registers[board.crumbs.RTC+0x110] = 1
                    if self.variant == 'resident-normal':
                        self.registers[board.crumbs.WDT_MODE] = 0
                        self.registers[board.crumbs.RESET_WORDS['flag']] = 0
                        self.registers[board.crumbs.RTC+0x104] = board.crumbs.RETURN_ROM << 16
                if self.variant.startswith('recovery-'):
                    recovery=images.load('model_card_recovery',ROOT/'tools/card_recovery.py')
                    assert args[i]=='exe' and kw['timeout']==recovery.EXE_SECONDS
                    self.registers[board.crumbs.RTC+0x104]=last_before  # the gate keeps LAST (D3)
                    if self.variant.startswith('recovery-warm'):
                        # No request: the gate reads the marker and stores its warm record with the mode it read.
                        requested=self.registers.get(recovery.RTC_FLAG)==recovery.FEL_FLAG or self.variant=='recovery-warm-as-request'
                        self.registers[recovery.RTC_FLAG]=0x0c024000|(0x800 if requested else 0)|entry_mode
                        if self.variant=='recovery-warm-record':self.registers[recovery.RTC_FLAG]^=0x8000
                    else:
                        # The request: the gate's record with the request flag; LAST stays as the runner cleared it (D3).
                        self.registers[recovery.RTC_FLAG]=0x0c024800|entry_mode
                    # The gate re-arms WDT0 at 16 s instead of disarming it.
                    self.registers[board.crumbs.WDT_MODE]=recovery.GATE_WATCHDOG
                    if self.variant=='recovery-warm-rearm-expires':self.second_reset_at=self.clock+recovery.INTERVAL_SECONDS
                    if self.variant=='recovery-no-reenumerate':
                        # The ROM never re-enumerates; WDT0 expires and resets to FEL, leaving mode 1.
                        self.registers[board.crumbs.WDT_MODE]=1
                        self.reset_at=self.clock+recovery.INTERVAL_SECONDS
                    if self.variant=='recovery-late':self.reset_at=self.clock+recovery.INTERVAL_SECONDS
                    if self.variant=='recovery-progress':self.registers[board.crumbs.RTC+0x104]=0x0c020004
                    if self.variant=='recovery-tag':self.registers[board.crumbs.RTC+0x100]^=1
                    if self.variant=='recovery-flag':self.registers[recovery.RTC_FLAG]=recovery.FEL_FLAG
                    if self.variant=='recovery-watchdog':
                        self.registers[board.crumbs.WDT_MODE]=1
                        self.registers[board.crumbs.RTC+0x104]=0x0c020081
                        self.registers[recovery.RTC_FLAG]=recovery.FEL_FLAG
                    if self.variant=='recovery-fault':
                        defines,_=board.crumbs.header()
                        self.registers[board.crumbs.RTC+0x110]=defines['FAULT_MAGIC']<<24|3<<16
                    if self.variant=='recovery-malformed-fault':self.registers[board.crumbs.RTC+0x110]=1
                    if self.variant in ('recovery-disconnect','recovery-timeout','recovery-no-return','recovery-stale',
                                        'recovery-no-reenumerate','recovery-late'):
                        self.failed_launch_instance=self.number
                        if self.variant in ('recovery-timeout','recovery-no-reenumerate','recovery-late'):
                            self.clock+=kw['timeout']
                            raise subprocess.TimeoutExpired(command,kw['timeout'])
                        return types.SimpleNamespace(returncode=1,stdout='',stderr='injected execute disconnect')
                i+=2
            else:
                raise AssertionError(op)
        return types.SimpleNamespace(returncode=0,stdout='\n'.join(out),stderr='')


    def rearm_replay(self,entry):
        """--rearm-expiry stage2: run the uploaded replay's own bytes (boot/a733/rearm-stage2.S) under Unicorn against the
        modeled registers, with the keyed WDT0 words holding their low half. A 0xb1 arming resets 16 s after it; the 0x41
        arming resets 4 s after it (card-stage2-rearm-expires) or never (-stops). -refused sets the alternate redirect
        flag first, so the replayed arm() refuses before any WDT0 write."""
        from unicorn import Uc,UC_ARCH_ARM,UC_MODE_ARM
        from unicorn.arm_const import UC_CPU_ARM_MAX,UC_ARM_REG_SP,UC_ARM_REG_LR
        assert entry in (images.REARM_GATE,images.REARM_STAGE2),hex(entry)
        if self.variant=='card-stage2-rearm-refused' and entry==images.REARM_STAGE2:self.registers[0x070501d4]=1
        keyed=(board.crumbs.WDT_MODE,board.crumbs.WDT_CONFIG,board.crumbs.WDT_OUTPUT)
        uc=Uc(UC_ARCH_ARM,UC_MODE_ARM);uc.ctl_set_cpu_model(UC_CPU_ARM_MAX)
        low,high=images.LAUNCHER_SRAM
        uc.mem_map(0x50000,0x10000);uc.mem_map(0x40000000,0x100000)
        uc.mem_write(low,bytes(self.memory.get(a,0) for a in range(low,high)))
        def read(uc,offset,size,base):return self.registers.get(base+offset,0)
        def write(uc,offset,size,value,base):
            self.replay_writes.append((base+offset,value))
            self.registers[base+offset]=value&0xffff if base+offset in keyed else value
        for base in (0x02050000,0x07050000,0x07090000):uc.mmio_map(base,0x1000,read,base,write,base)
        uc.reg_write(UC_ARM_REG_SP,0x40080000);uc.reg_write(UC_ARM_REG_LR,0x40000000)
        uc.emu_start(entry,0x40000000,count=100000)
        for a in range(low,high):self.memory[a]=uc.mem_read(a,1)[0]
        mode=self.registers.get(board.crumbs.WDT_MODE,0)
        if mode==0xb1:self.pending,self.reset_at=True,self.clock+16
        elif mode==0x41 and self.variant=='card-stage2-rearm-expires':self.pending,self.reset_at=True,self.clock+4
        elif mode==0x41:self.pending=False

    # The digest helper's contract (boot/a733/upload-digest.S), which checks/upload-digest.py tests on the helper's own
    # bytes against hashlib: SHA-256 of each requested range, the status word and ID_ISAR5 written into the request block.
    helper = None
    digest_rate = 20e6        # bytes per second the modeled helper hashes; it advances the model clock

    def digest_helper_loaded(self,address):
        helper=self.helper
        return (helper is not None and address==images.LAUNCHER_SRAM[0] and
                bytes(self.memory.get(address+n,0) for n in range(len(helper)))==helper)

    def digest_helper(self):
        block=images.LAUNCHER_SRAM[0]+images.DIGEST_PARAMS
        word=lambda offset:int.from_bytes(bytes(self.memory.get(block+offset+n,0) for n in range(4)),'little')
        assert self.registers[board.crumbs.WDT_MODE]&1,'The digest helper runs only under an armed WDT0.'
        assert word(0)==images.DIGEST_MAGIC
        count=word(4);hashed=0
        status=0xe0000002 if self.variant=='digest-no-sha2' else images.DIGEST_DONE
        for index in range(count if status==images.DIGEST_DONE else 0):
            address,size=word(16+8*index),word(20+8*index)
            assert address%4==0,'The helper refuses an address that is not a multiple of 4.'
            digest=images.hashlib.sha256(bytes(self.memory.get(address+n,0) for n in range(size))).digest()
            for n,b in enumerate(digest):self.memory[block+16+8*count+32*index+n]=b
            hashed+=size
        for n,b in enumerate(struct.pack('<2I',status,0x11011120 if status==images.DIGEST_DONE else 0x01011120)):
            self.memory[block+8+n]=b
        self.digest_calls=getattr(self,'digest_calls',0)+1
        self.clock+=hashed/(0.2e6 if self.variant=='digest-slow' else self.digest_rate)


def lifecycle(root,variant,dirty=None,resident=False,recovery=False,entry=1,configure=None,
              verify=None,uploads=None,setup=None,helper=False,bench=None):
    """BENCH, a geometry, makes the plan an OS bench run's (format generic); setup installs the modeled OS (bench_board).
    A bench run preserves no DRAM."""
    root.mkdir()
    args=arguments(root, development=resident or recovery or bench is not None)
    if configure:configure(args)
    if helper:args.kind='rail-helper';args.approved_by='coordinator'
    if resident:args.lifetime='resident'
    if recovery:args.kind='probe';args.approved_by='coordinator'
    if verify:args.verify=verify
    model=Model(variant)
    if setup:setup(model)
    owners=[]
    class Backend(board.Live):
        def __init__(self,*values):
            super().__init__(*values,access=model,process=model.process,now=model.now,sleep=model.sleep)
            owners.append(self)
        def dram(self):
            if recovery:raise AssertionError('SRAM recovery initialized DRAM')
            if variant=='dram-failure':raise board.DramFailure('training rejected')
        def clear_stale_residue(self,*values):
            if recovery:raise AssertionError('SRAM recovery accessed credential DRAM')
            return super().clear_stale_residue(*values)
        rail_phases = None
        def rails(self, phase='rails'):
            if self.rail_phases is None:self.rail_phases=[]
            self.rail_phases.append(phase)
            if variant=='rail-refusal':raise ValueError('Rail helper refused CPU supplies')
            if helper:self.record['rails']={'outcome':'restored','dcdc3_uv':800000,'dcdc5_uv':800000}
        def live_state(self):
            words={hex(0x8871000+0x1000*d+o):v for d in range(3)
                   for o,v in ((0,board.state.BOOT_PLL[d]),(0x1c,board.state.BOOT_MUX[d]))}
            return {'words':words}
        def observe_return_power(self,phase):
            super().observe_return_power(phase)
            if variant=='resident-cleanup':
                self.record['cleanup_failure']='injected returned USB source cleanup failure'
        def prepare(self,info):
            if dirty:self.record[dirty]=True
            if callable(uploads):
                return uploads(self)
            plan={'epoch':1,'generation':2,'watchdog':{'mode':0xb1},'run_seconds':1,
                  'uploads':uploads or [(0x41000000,args.image)],'launch':['exe','0x52000']}
            if resident:
                plan['lifetime']='resident'
                plan['watchdog']['mode']=0x41
            if recovery:
                del plan['run_seconds']    # the probe's compiled length (its watchdog marker) bounds it (run_limit)
                plan.update(format='card-fel-recovery',nonce=1,launch=['exe','0x52000'],launch_seconds=2,uploads=[(0x52000,args.image)],
                    profile={'version':5,'gate_address':0x52000,'gate_bytes':len(CARD_GATE),'gate_watchdog':0xb1,'rtc_stage':0x0c02,
                             'request_record':0x4800,'entry':entry,'gate_sha256':images.hashlib.sha256(CARD_GATE).hexdigest()},
                    watchdog={'mode':0x41,'gate_mode':0xb1,'seconds':60})
            if bench is not None:
                plan['watchdog']['mode']=0x41   # bench_plan arms WDT0 for four seconds
                host=images.load('checked_return_host',ROOT/'apps/os/cpu-return-host.py')
                plan.update(format='generic',return_host=host,image_ram=host.IMAGE_RAM,input_regions=[],
                            geometry=dict(bench,cached_writable=[host.RAM[0],host.RAM[0]+0x100000],application_regions=[]))
                plan['preserve_regions']=images.preservation_regions(plan)
            return plan
        def capture(self,plan):
            if recovery or bench is not None:return super().capture(plan)
            if variant=='fel-after-return':self.tx('readl','0x20')
            if variant=='host-error':raise TypeError('injected decoder bug after normal return')
            if variant=='invalid-report':
                with patch.object(images,'capture',side_effect=ValueError('Application result belongs to another run')):
                    return super().capture(plan)
            if variant=='journal-error':
                self.journal_error=OSError('journal full after return')
            return {'valid':True,'payload':b'complete','report':{'state':4}}
    if variant in ('decoder-failure', 'decoder-invalid', 'decoder-bytes'):
        args.decoder=root/'application-decoder.py'
        args.decoder.write_text('def decode(payload):\n    return {"failed": True}\ndef failures(decoded):\n    return ["native job failed"]\n' if variant=='decoder-failure' else
                                # An answer that JSON cannot hold: the decoded pixels as bytes.
                                'def decode(payload):\n    return {"pixels": payload}\ndef failures(decoded):\n    return []\n' if variant=='decoder-bytes' else
                                'def decode(payload):\n    raise ValueError("malformed payload")\n')
    # A modelled OS image (generic), whose launch the pinned rail helper precedes; its inputs are not the subject here.
    info={'generic':not recovery,'descriptor':{},'watchdog':{'mode':0xb1}}
    if recovery:info['card_fel_recovery']=True
    with patch.object(images,'inspect',return_value=info),patch.object(images,'policy'),patch.object(board,'application_inputs'), \
         patch.object(board.state,'RAIL_HELPER_SHA256',images.sha(args.image) if helper else board.state.RAIL_HELPER_SHA256), \
         patch.object(board.os,'access',return_value=True),contextlib.redirect_stdout(io.StringIO()), \
         (patch.object(board.crumbs,'parse_return',side_effect=ValueError('injected return decoder bug')) if variant=='return-decoder' else contextlib.nullcontext()):
        result=board.run_image(args,Backend)
    assert not model.lock
    assert json.loads(Path(result['result_path']).read_text())['outcome']==result['outcome']
    return result,model,owners[0]


def card_recovery_fixture(root, legacy=False, entry=1):
    """A structural ELF fixture; executing gate checks live separately."""
    root.mkdir()
    recovery=images.load('fixture_card_recovery',ROOT/'tools/card_recovery.py')
    digest=images.hashlib.sha256(CARD_GATE).digest()
    source=root/'fixture.S'
    source.write_text('.syntax unified\n.arm\n.section .card_gate,"ax"\n.global a733_card_fel_gate_image\n'
        '.type a733_card_fel_gate_image,%object\na733_card_fel_gate_image:\n.byte '+','.join(map(str,CARD_GATE))+
        '\n.size a733_card_fel_gate_image,.-a733_card_fel_gate_image\n'
        '.global a733_card_fel_gate_watchdog\n.type a733_card_fel_gate_watchdog,%object\n'
        'a733_card_fel_gate_watchdog: .word '+str(recovery.GATE_WATCHDOG)+'\n.size a733_card_fel_gate_watchdog,4\n'
        '.section .profile,"a"\n.balign 8\n.global a733_card_fel_profile\n.type a733_card_fel_profile,%object\n'
        'a733_card_fel_profile:\n.quad '+','.join(map(str,(recovery.PROFILE_MAGIC,recovery.PROFILE_VERSION,104,recovery.GATE,len(CARD_GATE),0x0c02,recovery.REQUEST_RECORD,
                                                         recovery.GATE_WATCHDOG,entry)))+
        '\n.byte '+','.join(map(str,digest))+'\n.size a733_card_fel_profile,104\n')
    script=root/'fixture.ld'
    script.write_text('ENTRY(a733_card_fel_gate_image)\nPHDRS { gate PT_LOAD FLAGS(5); profile PT_LOAD FLAGS(4); }\n'
        'SECTIONS { .card_gate 0x52000 : { *(.card_gate) } :gate '
        '.profile 0x52400 : { *(.profile) } :profile /DISCARD/ : { *(.comment) *(.note*) *(.ARM.attributes) } }\n')
    if legacy:
        source.write_text(source.read_text().replace('.syntax unified\n.arm\n',''))
        script.write_text(script.read_text().replace('0x52000','0x41000000').replace('0x52400','0x41001000'))
    subprocess.run([str(images.CLANG),'--target='+('aarch64-none-elf' if legacy else 'arm-none-eabi'),
                    '-c',str(source),'-o',str(root/'fixture.o')],check=True)
    subprocess.run([str(images.LLD),'-T',str(script),str(root/'fixture.o'),'-o',str(root/'fixture.elf')],check=True)
    return root/'fixture.elf'


def card_recovery_cases(out,image=None):
    recovery=images.load('check_card_recovery',ROOT/'tools/card_recovery.py')
    fixture=card_recovery_fixture(out/'card-recovery-fixture')
    info=images.inspect(fixture,'probe')
    assert info.get('card_fel_recovery') and not info.get('native_probe') and not info['generic']
    args=arguments(fixture.parent,'--kind','probe','--approved-by','coordinator',development=True);args.image=fixture
    images.policy(info,args)
    unreviewed=fixture.parent/'unreviewed-fel';unreviewed.write_bytes(b'unreviewed host tool')
    saved=args.fel;args.fel=unreviewed
    try:images.policy(info,args)
    except ValueError:pass
    else:raise AssertionError('An unreviewed FEL binary was admitted')
    args.fel=saved
    passed('card-recovery-refuses-unreviewed-FEL-binary')
    for name,value in (('approved_by',None),('storage_write',True),('preserve_dram',True),
                       ('input',[fixture]),('decoder',fixture)):
        saved=getattr(args,name);setattr(args,name,value)
        try:images.policy(info,args)
        except ValueError:pass
        else:raise AssertionError(('card recovery policy accepted',name))
        setattr(args,name,saved)
    args.marker_clear_test=True
    images.policy(info,args)
    args.approved_by=None
    try:images.policy(info,args)
    except ValueError as error:assert '--marker-clear-test' in str(error),error
    else:raise AssertionError('--marker-clear-test admitted without approval')
    args.marker_clear_test=False;args.approved_by='coordinator'
    passed('marker-clear-test-requires-coordinator-approval')
    with patch.object(images,'load',return_value=types.SimpleNamespace(OS_CARD_OPEN='ss_card_open',OS_CARD_BOOT='ss_card_boot_begin',classify=lambda _: 'write-capable')):
        try:images.policy(info,args)
        except ValueError:pass
        else:raise AssertionError('Card recovery SD core accepted')
    try:images.inspect(fixture,'cpu-return')
    except ValueError:pass
    else:raise AssertionError('Recovery profile accepted under another kind')
    plan=images.prepare(args,info,{},fixture.parent/'prepared')
    assert plan['epoch'] and plan['epoch']==plan['nonce']==plan['generation']
    assert plan['format']=='card-fel-recovery' and plan['launch']==['exe','0x52000']
    assert len(plan['uploads'])==2 and all(recovery.GATE<=a<recovery.SRAM_END for a,_ in plan['uploads'])
    assert not (fixture.parent/'prepared/request.bin').exists() and not (fixture.parent/'prepared/report-zero.bin').exists()
    policy = (ROOT/'tools/board-policy-paths.txt').read_text().splitlines()
    assert 'tools/card_recovery.py' in policy and recovery.FEL_ICACHE_PATCH in policy
    args.evidence=fixture.parent/'check';args.queue=fixture.parent/'offline-queue';args.state=None
    with contextlib.redirect_stdout(io.StringIO()):assert board.check_image(args)==0
    passed('card-recovery-ARM32-ELF-policy-nonce-offline-check-and-daemon-closure')
    legacy=card_recovery_fixture(out/'card-recovery-old-A64',legacy=True)
    try:images.inspect(legacy,'probe')
    except ValueError:pass
    else:raise AssertionError('The old AArch64 recovery executable was admitted')
    passed('card-recovery-refuses-ELF64-DRAM-executable')
    # Mutate real ELF marker, sections, loads and symbols rather than inspect booleans.
    from elftools.elf.elffile import ELFFile
    original=fixture.read_bytes();elf=ELFFile(io.BytesIO(original));table=elf.get_section_by_name('.symtab')
    symbol=next(s for s in table.iter_symbols() if s.name=='a733_card_fel_profile')
    section=elf.get_section(symbol['st_shndx']);offset=section['sh_offset']+symbol['st_value']-section['sh_addr']
    mutations=[('old-profile-version',offset+8,'Q',3),('marker-size',offset+16,'Q',96),
               ('gate-address',offset+24,'Q',recovery.GATE+4),('gate-size',offset+32,'Q',1024),
               ('rtc-stage',offset+40,'Q',0x0c01),('final-value',offset+48,'Q',4),
               ('profile-disarm-policy',offset+56,'Q',0),('profile-4s-policy',offset+56,'Q',0x41),
               ('unknown-entry',offset+64,'Q',3),('no-entry',offset+64,'Q',0),
               ('gate-hash',offset+72,'B',original[offset+72]^1),('wrong-ELF-entry',24,'I',recovery.ENTRY+4),
               ('A64-machine',18,'H',183)]
    gate=elf.get_section_by_name('.card_gate')
    mutations.append(('gate-bytes',gate['sh_offset'],'B',original[gate['sh_offset']]^1))
    mutations.append(('gate-disarm-policy-word',gate['sh_offset']+len(CARD_GATE),'I',0))
    for index,symbol in enumerate(table.iter_symbols()):
        if symbol.name=='a733_card_fel_gate_image':mutations.append(('gate-object-size',table['sh_offset']+index*table['sh_entsize']+8,'I',len(CARD_GATE)+4))
        if symbol.name=='a733_card_fel_profile':mutations.append(('profile-address',table['sh_offset']+index*table['sh_entsize']+4,'I',recovery.PROFILE_ADDRESS+8))
    for index,section in enumerate(elf.iter_sections()):
        if section.name=='.card_gate':mutations.append(('writable-gate',elf['e_shoff']+index*elf['e_shentsize']+8,'I',7))
        if section.name=='.profile':mutations.append(('uninitialized-profile',elf['e_shoff']+index*elf['e_shentsize']+4,'I',8))
    load=next((index,p) for index,p in enumerate(elf.iter_segments()) if p['p_type']=='PT_LOAD')
    ph=elf['e_phoff']+load[0]*elf['e_phentsize']
    mutations.extend([('writable-load',ph+24,'I',7),('NOLOAD-tail',ph+20,'I',load[1]['p_memsz']+4),
                      ('DRAM-load',ph+8,'I',0x41000000)])
    for name,position,fmt,value in mutations:
        bad=bytearray(original);struct.pack_into('<'+fmt,bad,position,value)
        target=fixture.parent/(name+'.elf');target.write_bytes(bad)
        try:images.inspect(target,'probe')
        except ValueError:pass
        else:raise AssertionError('Recovery ELF mutation admitted: '+name)
        passed('card-recovery-refuses-'+name)
    for failure in ('ordinary-nonzero','ordinary-timeout','recovery-oserror','recovery-unrelated-command','recovery-precommand-timeout'):
        root=out/failure;root.mkdir();model=Model('normal');record={};called=[]
        def failed_process(command,**kwargs):
            called.append(command)
            if failure.endswith('timeout'):raise subprocess.TimeoutExpired(command,kwargs['timeout'])
            if failure.endswith('oserror'):raise OSError('injected failure to start the FEL program')
            return types.SimpleNamespace(returncode=1,stdout='',stderr='injected nonzero FEL result')
        owner=board.Live(arguments(root,development=True),root,record,access=model,process=failed_process,now=model.now,sleep=model.sleep)
        with owner.locked():
            owner.armed=True;record['card_recovery_flag']={'armed':True}
            with (patch.object(model,'require_rom',side_effect=subprocess.TimeoutExpired(['precommand'],30))
                  if failure=='recovery-precommand-timeout' else contextlib.nullcontext()):
                try:
                    owner.tx(*(['readl','0x7090108'] if failure.endswith('command') else ['exe','0x52000']),
                             recovery_launch=failure.startswith('recovery-'))
                except (board.TransportFailure,ValueError):pass
                else:raise AssertionError('An unrelated or unstarted command was accepted provisionally')
            assert not any(t.get('provisional_disconnect') for t in record.get('transactions',[]))
            assert bool(called)==(failure not in ('recovery-unrelated-command','recovery-precommand-timeout'))
            owner.armed=False
        passed('card-recovery-transport-scope-'+failure)
    successful=('recovery-success','recovery-disconnect','recovery-timeout','recovery-warm')
    for variant in (*successful,'recovery-watchdog','recovery-progress','recovery-tag','recovery-flag','recovery-fault',
                    'recovery-malformed-fault','recovery-no-return','recovery-stale','recovery-precommand',
                    'recovery-no-reenumerate','recovery-late','recovery-warm-record','recovery-warm-unmarked',
                    'recovery-warm-as-request'):
        # A warm-entry proof sets no request; the gate stores its record instead.
        entry=2 if variant.startswith('recovery-warm') else 1
        result,model,owner=lifecycle(out/variant,variant,recovery=True,entry=entry)
        expected=variant in successful
        if variant=='recovery-warm-unmarked':
            # A marker that does not read back refuses at first contact, before any reset or upload.
            assert not board.result_passed(result) and 'cold-boot marker' in result['first_failure']['detail']
            assert not any(c[0] in ('exe','reset64') or hex(board.crumbs.WDT_MODE) in c for c in model.calls)
            passed('card-'+variant);continue
        assert bool(result.get('card_recovery_validated'))==expected,(variant,result)
        assert board.result_passed(result)==expected,(variant,result)
        assert owner.rail_phases is None,'The recovery proof changes no PMIC rail.'
        frozen=Path(result['evidence_path'])/'sunxi-fel'
        assert images.sha(frozen)==recovery.FEL_SHA256 and all(Path(p)==frozen for p in model.programs)
        assert result['recovery_fel']['sha256']==recovery.FEL_SHA256
        assert result['dram_mode']=='sram-only' and not result.get('dram_dirty') and not result.get('dram_restored')
        assert not result.get('expected_reset'),'A recovery proof cannot relabel watchdog failure.'
        assert not any(c[0] in ('read','write') and int(c[1],0)>=0x40000000 for c in model.calls)
        if variant=='recovery-precommand':
            assert not any(c[0]=='exe' for c in model.calls)
            assert not any(t.get('provisional_disconnect') for t in owner.record['transactions'])
        else:
            launch=model.calls.index(['exe','0x52000'])
            assert not any(c[0] in ('read','write') for c in model.calls[launch+1:]),'Returned ROM owns all SRAM; no RAM reads/restores'
            flag_write=['writel',hex(recovery.RTC_TAG),'0x5c0d0001','writel',hex(recovery.RTC_FLAG),
                        hex(recovery.FEL_FLAG if entry==1 else 0),'readl',hex(recovery.RTC_TAG),'readl',hex(recovery.RTC_FLAG),
                        'readl',hex(recovery.RTC_MARKER)]
            armed=[i for i,c in enumerate(model.calls[:launch]) if hex(board.crumbs.KEY|0x41) in c][-1]
            assert armed<model.calls.index(flag_write)<launch
            # The reviewed tool runs its I-cache disable helper before each MMIO
            # command, so the RTC arm command after the last upload is the
            # instruction-fetch predecessor of exe (checks/card-fel-recovery.py).
            uploads=[i for i,c in enumerate(model.calls[:launch]) if c[0]=='write']
            assert uploads and model.calls[launch-1]==flag_write and uploads[-1]<launch-1
        if expected:
            assert result['outcome']=='returned'
            assert result['return_report']['rtc_flag']==(0x0c024841 if entry==1 else 0x0c024041)
            assert model.registers[recovery.RTC_FLAG]==0  # the runner cleared the gate record after reading it
            assert len(result['instances'])>=3 and not owner.failed
            # The gate left WDT0 re-armed; the runner read it, then disarmed it over FEL.
            returned=owner.record['watchdog_return']
            assert (returned['before'],returned['after'])==(recovery.GATE_WATCHDOG,0)
            assert model.registers[board.crumbs.WDT_MODE]==0
            assert result['return_report']['seconds_after_exe']<recovery.INTERVAL_SECONDS
        if variant in ('recovery-no-reenumerate','recovery-late'):
            # Without re-enumeration WDT0 resets to FEL; the crumbs still show the gate's last step.
            assert result['outcome']=='watchdog-reset' and not owner.failed
            back=result['card_recovery_return']
            assert back['rtc_flag']==0x0c024841 and back['seconds_after_exe']>=recovery.INTERVAL_SECONDS
            assert owner.record['watchdog_return']['words']['last']==0
            assert owner.record['watchdog_return']['before']==(1 if variant=='recovery-no-reenumerate' else recovery.GATE_WATCHDOG)
            assert model.registers[board.crumbs.WDT_MODE]==0
        if variant in ('recovery-disconnect','recovery-timeout'):
            assert any(t.get('provisional_disconnect') and t.get('command_started') for t in owner.record['transactions'])
        if variant=='recovery-watchdog':
            assert result['outcome']=='watchdog-reset' and result['card_recovery_return']['rtc_flag']==recovery.FEL_FLAG
        if variant in ('recovery-progress','recovery-tag','recovery-flag','recovery-fault','recovery-malformed-fault','recovery-no-return','recovery-stale',
                       'recovery-warm-record','recovery-warm-as-request'):
            assert result['quarantined'],(variant,result)
        passed('card-'+variant)
    if image is not None:
        actual=images.inspect(image,'probe');args.image=image
        images.policy(actual,args)
        prepared=images.prepare(args,actual,{},fixture.parent/'actual-image')
        assert prepared['format']=='card-fel-recovery' and prepared['launch']==['exe','0x52000']
        board.save(fixture.parent/'actual-admission.json',{'physical_access':False,'image_sha256':images.sha(image),
            'profile':prepared['profile'],'nonce':prepared['nonce'],'watchdog':prepared['watchdog']})
        passed('card-recovery-actual-frozen-image-admission')


def resident_cases(out):
    """A resident test succeeds only at its declared retained stop, never by reading DRAM."""
    for variant in ('resident-stop', 'resident-stale', 'resident-wrong-status', 'resident-wrong-stage',
                    'resident-secondary', 'resident-fault', 'resident-failure', 'resident-malformed-fault',
                    'resident-cleanup', 'resident-normal', 'resident-watchdog', 'resident-overrun'):
        result, model, owner = lifecycle(out/variant, variant, resident=True)
        expected = variant == 'resident-stop'
        assert board.result_passed(result) == expected, (variant, result)
        if variant != 'resident-normal':
            assert result['outcome'] == 'watchdog-reset' and result['dram_lost'] and result['rom_returned']
        assert bool(result.get('expected_reset')) == expected, (variant, result)
        assert not any(c[0] == 'read' and int(c[1], 0) >= 0x41000000
                       for c in model.calls[model.calls.index(['exe', '0x52000'])+1:])
        if expected:
            assert result['first_failure'] is None and not owner.armed and not model.quarantined
            assert 'RTC EL3_STOP 0x6003' in ' '.join(board.result_summary(result))
        if variant=='resident-cleanup':
            assert result['breadcrumbs']['last']['stage']==board.crumbs.EL3_STOP
            assert result['breadcrumbs']['last']['value']==0x6003 and result['cleanup_failure']
        passed(variant)
    # The same retained stop under another lifetime remains a failed watchdog run.
    result, _, _ = lifecycle(out/'returning-resident-stop', 'resident-stop')
    assert not result.get('expected_reset') and not board.result_passed(result)
    passed('returning-stop-is-not-a-resident-success')
    root=out/'resident-policy';root.mkdir()
    args=arguments(root, '--lifetime', 'resident', development=True)
    info={'generic':True,'symbols':{},'descriptor':{}}
    args.kind='cpu-return'
    bounds=types.SimpleNamespace(OS_CARD_OPEN='ss_card_open',OS_CARD_BOOT='ss_card_boot_begin',classify=lambda _: 'read-only')
    with patch.object(images, 'load', return_value=bounds):
        images.policy(info,args)
        assert args.approved_by is None
        for name, value in (('preserve_dram',True),('kind','probe')):
            saved=getattr(args,name);setattr(args,name,value)
            try:images.policy(info,args)
            except ValueError:pass
            else:raise AssertionError(('resident policy accepted',name))
            setattr(args,name,saved)
    assert 'lifetime' in board.FROZEN_OPTIONS
    job={'image':str(args.image),'directory':str(root),'options':{'lifetime':'resident'}}
    command=board.Queue.runner_command(job,'3-1')
    assert command[command.index('--lifetime')+1]=='resident'
    passed('resident-policy-without-power-approval-development-and-frozen-selection')


def bench_launcher_cases(out):
    """Run the real OS bench launcher (apps/os/bench-launch.c with platform/a733-smp-observe/launch.S) on the contract
    the runner uploads (tools/board_images.py contract_bytes), under the WDT0 the runner armed."""
    import sram_launcher
    header=(ROOT/'include/a733_board_application.h').read_text()
    magic=int(re.search(r'#define A733_OS_CONTRACT_MAGIC UINT64_C\((0x[0-9a-f]+)\)',header).group(1),16)
    startup=int(re.search(r'#define A733_BOARD_STARTUP_SECONDS (\d+)u',header).group(1))
    root=out/'bench-launcher';root.mkdir()
    code=images.launcher(root).read_bytes()
    identity=bytes(range(32))
    contract=images.contract_bytes(identity,5,7,9,0x44000000,34<<20)
    assert struct.unpack_from('<4Q',contract,176)==(2,0x44000000,34<<20,0),'boot_source and the volume in reserved[0..2]'
    def run(name,page=contract,watchdog=(0x41,1,2),registers=None):
        return sram_launcher.execute([],code,b'',page,magic,224,name,watchdog=watchdog,resident=True,registers=registers)
    launch=run('bench')
    assert launch.stop==['handoff'] and launch.report[0]==9 and launch.canary_intact,(launch.stop,launch.report[:2])
    start=launch.ticks[0]
    assert launch.restart_ticks==[start] and len(launch.ticks)==2
    assert launch.writes==[(0x0205000c,0x14af),(sram_launcher.RVBAR,0x41000000),(sram_launcher.RVBAR+4,0)],launch.writes
    restarted=launch.events.index(('write',0x0205000c))
    assert launch.events[restarted+1:restarted+4]==[('read',sram_launcher.MODE),('read',sram_launcher.CONFIG),('read',0x02050018)]
    hz=sram_launcher.COUNTER_HZ
    expected=bytearray(contract[:224])
    struct.pack_into('<Q',expected,0,magic)
    struct.pack_into('<4Q',expected,80,start,start+startup*hz,(1<<64)-1,start+4*hz)
    struct.pack_into('<3Q',expected,120,0x41,1,2)
    assert launch.published==bytes(expected),(launch.published.hex(),bytes(expected).hex())
    passed('bench-launcher-publishes-the-contract-and-restarts-wdt0')
    proof = (0x12345678, 0x90abcdef, 0x11223344, 0x55667788, 1 << 32)
    page = images.contract_bytes(identity, 5, 7, 9, 0x44000000, 34 << 20, proof)
    assert struct.unpack_from('<4IQ', page, 200) == proof
    with_card = run('bench-card-approval', page)
    assert with_card.published[200:224] == page[200:224]
    passed('bench-launcher-preserves-the-approved-card-identity')
    refusals=[('wdt-'+hex(w[0])+'-'+hex(w[1])+'-'+hex(w[2]),contract,w,None) for w in ((0xb1,1,2),(0x41,0x101,2),(0x41,1,0),(0,0,0))]
    refusals+=[('flag-'+hex(f),contract,(0x41,1,2),{f:1}) for f in (sram_launcher.FLAG,0x070501c4,sram_launcher.ALT,0x07090108)]
    for name,offset,value in (('published',0,magic),('version',8,2),('bytes',16,232),('epoch',24,0),('generation',32,0),
                              ('inverse',40,0),('armed',80,1),('mode',120,0x41),('fel',144,1),('card',176,1)):
        page=bytearray(contract);struct.pack_into('<Q',page,offset,value)
        refusals.append(('contract-'+name,bytes(page),(0x41,1,2),None))
    for name,page,watchdog,registers in refusals:
        try:run(name,page,watchdog,registers)
        except AssertionError as error:assert 'unexpectedly parked' in str(error),(name,str(error))
        else:raise AssertionError(('the bench launcher started the image',name))
    passed('bench-launcher-parks-on-a-wrong-contract-watchdog-or-fel-word')


def marker_clear_cases(out):
    """--marker-clear-test: at first contact, with WDT0 read disarmed, one keyed write of zero, a read, the keyed set and a
    read. Both outcomes are recorded; a marker that does not read set again stops the run before launch."""
    marker=board.crumbs.MARKER
    for variant,expected,cleared in (('marker-clearable','returned',True),('marker-unclearable','returned',False),
                                     ('marker-clear-sticks','refused-before-launch',True)):
        root=out/variant
        def run(args):
            args.marker_clear_test=True;args.approved_by='coordinator'
        result,model,owner=lifecycle(root,variant,configure=run)
        assert result['outcome']==expected,(variant,result)
        test=owner.record['marker_clear_test']
        assert test['wdt_mode']==0 and test['clearable']==cleared,(variant,test)
        # 0x16aa0000 is also WDT0's disarm word (the same key), so the clear is found by its marker address.
        clears=[i for i,c in enumerate(model.calls) if any(c[j:j+3]==['writel',hex(marker),hex(board.crumbs.MARKER_CLEAR)]
                                                          for j in range(len(c)))]
        assert len(clears)==1,'The clear is tried once, at first contact.'
        clear=clears[0]
        assert model.calls[clear]==['writel',hex(marker),hex(board.crumbs.MARKER_CLEAR),'readl',hex(marker),
                                    'writel',hex(marker),hex(board.crumbs.MARKER_KEYED),'readl',hex(marker)]
        reset=[i for i,c in enumerate(model.calls) if '0x16aa0041' in c or c[0]=='exe']
        assert all(clear<i for i in reset),'The clear precedes every arm and launch.'
        if variant=='marker-clear-sticks':
            assert 'clear test restored' in result['first_failure']['detail'] and not reset
        else:
            assert test['after_restore']&0xffff==board.crumbs.MARKER_SET
        passed(variant)
    job={'image':'/image.elf','directory':str(out),'options':{'marker_clear_test':True,'approved_by':'coordinator'}}
    command=board.Queue.runner_command(job,'3-1')
    assert 'marker_clear_test' in board.FROZEN_OPTIONS and '--marker-clear-test' in command
    passed('marker-clear-test-is-frozen-into-the-runner-command')


def rearm_expiry_cases(out):
    """--rearm-expiry: WDT0 is re-armed over an enabled watchdog with no disarm and left armed; the runner times the reset, and
    a board that stays in FEL is disarmed on the same instance instead of being reported as a no-return."""
    def configure(variant):
        def apply(args):args.rearm_expiry='gate' if variant.startswith('recovery-') else 'runner'
        return apply
    for variant in ('rearm-expires','rearm-stops','rearm-ignored','recovery-warm-rearm-expires','recovery-warm-rearm-stops'):
        result,model,owner=lifecycle(out/variant,variant,recovery=True,entry=2,configure=configure(variant))
        test=result.get('rearm_expiry')
        assert not model.quarantined,(variant,result)
        if variant=='rearm-ignored':
            assert 'readback differs' in result['first_failure']['detail'] and not owner.armed,(variant,result)
            passed('rearm-expiry-'+variant);continue
        if variant.startswith('rearm-'):
            # FEL register writes only, from a disarmed WDT0: 0x41, then 0xb1 and a restart with no disarm between.
            assert not any(c[0] in ('exe','reset64','write') for c in model.calls[1:]) or all(
                int(c[1],0)==0x71000 for c in model.calls if c[0]=='write'),variant
            writes=[c for c in model.calls if hex(board.crumbs.WDT_MODE) in c and 'writel' in c]
            arm=next(i for i,c in enumerate(model.calls) if hex(board.crumbs.KEY|0x41) in c)
            rearm=next(i for i,c in enumerate(model.calls) if hex(board.crumbs.KEY|0xb1) in c)
            assert arm<rearm and not any(hex(board.crumbs.KEY) in c[c.index(hex(board.crumbs.WDT_MODE))+1:c.index(hex(board.crumbs.WDT_MODE))+2]
                                         for c in model.calls[arm+1:rearm] if hex(board.crumbs.WDT_MODE) in c and 'writel' in c),writes
            assert result['rearm_writes']['readback']==[0xb1,1,2] and result['dram_mode']=='sram-only'
        else:
            assert model.calls.count(['exe','0x52000'])==1 and test['variant']=='gate'
        assert test['mode']==0xb1 and test['interval_s']==16 and test['deadline_s']==26,(variant,test)
        if variant.endswith('expires'):
            assert result['outcome']=='watchdog-reset' and result['expected_reset'] and test['matched'],(variant,result)
            assert 16<=test['seconds_after_arm']<=21 and not result.get('first_failure') and board.result_passed(result,decoded=False)
        else:
            # WDT0 never fired: the runner disarmed it on the instance it was on; the port stays usable.
            assert result['outcome']=='failure-return' and not test['reset'] and not result['expected_reset'],(variant,result)
            assert 'No reset within 26 s' in result['first_failure']['detail'] and not owner.armed and model.registers[board.crumbs.WDT_MODE]==0
            assert not board.result_passed(result,decoded=False)
        passed('rearm-expiry-'+variant)
    rearm_stage2_cases(out)
    srst_cases(out)
    # Admission: coordinator approval and the warm-entry proof image; frozen in the queue entry.
    args=arguments(out,'--kind','probe',development=True);args.rearm_expiry='runner'
    info={'card_fel_recovery':{'profile':{'entry':2}},'descriptor':{}}
    for approved,entry,word in ((None,2,'coordinator'),('coordinator',1,'warm-entry')):
        args.approved_by=approved;info['card_fel_recovery']['profile']['entry']=entry
        try:images.policy(info,args)
        except ValueError as error:assert word in str(error),error
        else:raise AssertionError(('--rearm-expiry admitted',approved,entry))
    job={'image':'/image.elf','directory':str(out),'options':{'rearm_expiry':'gate','approved_by':'coordinator'}}
    command=board.Queue.runner_command(job,'3-1')
    assert 'rearm_expiry' in board.FROZEN_OPTIONS and command[command.index('--rearm-expiry')+1]=='gate',command
    passed('rearm-expiry-requires-approval-and-the-warm-proof')


def srst_cases(out):
    """--rearm-expiry srst: one FEL write of WDT_SRST from a disarmed WDT0. A reset that loses the request's device and returns through
    the gate's warm path matches; a write with no effect leaves the board in FEL on the same instance, which stays usable."""
    def configure(args):args.rearm_expiry='srst'
    for variant in ('srst-resets','srst-ignored'):
        result,model,owner=lifecycle(out/variant,variant,recovery=True,entry=2,configure=configure)
        test=result['rearm_expiry']
        assert not model.quarantined,(variant,result)
        sent=[c for c in model.calls if hex(board.WDT_SRST) in c and 'writel' in c]
        assert sent==[['writel',hex(board.WDT_SRST),hex(board.WDT_SRST_RESET)]],sent
        assert not any(c[0] in ('exe','reset64') for c in model.calls) and result['dram_mode']=='sram-only',variant
        assert test['variant']=='srst' and test['mode']==0 and test['deadline_s']==board.SRST_WAIT_S,test
        if variant=='srst-resets':
            assert test['request'].startswith('transport failure') and test['reset'] and test['matched'],test
            assert result['outcome']=='watchdog-reset' and result['expected_reset'] and not result.get('first_failure'),result
            assert board.result_passed(result,decoded=False)
        else:
            assert test['request']=='completed' and test['reset'] is False and not test['matched'],test
            assert result['outcome']=='failure-return' and 'software reset request' in result['first_failure']['detail'],result
            assert not board.result_passed(result,decoded=False) and not owner.armed
        passed('rearm-expiry-'+variant)


def rearm_stage2_cases(out):
    """--rearm-expiry stage2: the runner's 0x41 resets the board through the card gate; on the new instance the replay's own
    bytes run the gate's cold-path arming and, REARM_STAGE2_GAP_S later, stage 2's arm(); the runner times the 0x41 reset,
    or disarms a 0x41 that never fires on the same instance. A refused replay is the result, whatever reset follows."""
    def configure(args):args.rearm_expiry='stage2'
    key=board.crumbs.KEY
    mode,cfg,ocfg,restart=board.crumbs.WDT_MODE,board.crumbs.WDT_CONFIG,board.crumbs.WDT_OUTPUT,board.crumbs.WDT_RESTART
    gate=[(mode,key),(ocfg,key|2),(cfg,key|1),(mode,key|0xb1),(restart,0x14af)]
    stage2=[(mode,key),(ocfg,key|2),(cfg,key|1),(mode,key|0x41),(restart,0x14af),(board.crumbs.RTC+0x104,0x0c030e00)]
    for variant,register,value in (('card-stage2-rearm-crystal',0x07090000,0x4011),('card-stage2-rearm-redirect',0x070501c4,0x20)):
        # A first contact that shows the crystal selected or a redirect word set refuses the run before any WDT0 write.
        result,model,owner=lifecycle(out/variant,variant,recovery=True,entry=2,configure=configure,
                                     setup=lambda m,r=register,v=value:m.registers.__setitem__(r,v))
        assert result['outcome']=='refused-before-launch' and not model.quarantined,(variant,result)
        assert 'first contact' in result['first_failure']['detail'] and not owner.armed,result['first_failure']
        assert not any(c[0]=='exe' or hex(key|0x41) in c for c in model.calls),model.calls
        passed('rearm-expiry-'+variant+'-refused-at-contact')
    for variant in ('card-stage2-rearm-expires','card-stage2-rearm-stops','card-stage2-rearm-refused'):
        result,model,owner=lifecycle(out/variant,variant,recovery=True,entry=2,configure=configure)
        test,writes=result['rearm_expiry'],result['rearm_writes']
        assert not model.quarantined and result['dram_mode']=='sram-only',(variant,result)
        # The run's reset went through the gate's warm path: its record at the second contact holds mode 0x41.
        second=result['power_epoch'][1]
        assert second['gate']['warm'] and second['gate']['mode']==0x41 and writes['power_epoch']==2,(variant,second)
        # One replay upload, then the gate entry, the gap and the stage-2 entry, each once and in that order.
        exes=[c for c in model.calls if c[0]=='exe']
        assert exes==[['exe',hex(images.REARM_GATE)],['exe',hex(images.REARM_STAGE2)]],exes
        assert board.REARM_STAGE2_GAP_S<=writes['gap_s']<board.REARM_STAGE2_GAP_S+1,writes
        assert writes['gate']=={'mode_at_entry':0,'mode':0xb1,'configuration':1,'output':2,'done':True},writes
        if variant=='card-stage2-rearm-refused':
            assert model.replay_writes==gate,model.replay_writes
            assert writes['stage2']['status']==0x11 and writes['stage2']['redirect']==[0,0,1]
            assert test['mode']==0xb1 and test['reset'] and not test['matched'] and not result['expected_reset']
            assert 'status 0x11' in result['first_failure']['detail'] and not board.result_passed(result,decoded=False)
            passed('rearm-expiry-'+variant);continue
        assert model.replay_writes==gate+stage2,model.replay_writes
        s2=writes['stage2']
        assert s2['status']==1 and s2['state']==[0xb1,1,2] and s2['mode_after_disarm']==0 and s2['final']==[0x41,1,2],s2
        assert test['variant']=='stage2' and test['mode']==0x41 and test['interval_s']==4 and test['deadline_s']==14,test
        if variant.endswith('expires'):
            assert result['outcome']=='watchdog-reset' and result['expected_reset'] and test['matched'],(variant,result)
            assert 4<=test['seconds_after_arm']<=9 and not result.get('first_failure') and board.result_passed(result,decoded=False)
        else:
            assert result['outcome']=='failure-return' and not test['reset'] and not result['expected_reset'],(variant,result)
            assert 'No reset within 14 s' in result['first_failure']['detail'] and not owner.armed and model.registers[mode]==0
            assert not board.result_passed(result,decoded=False)
        passed('rearm-expiry-'+variant)
    job={'image':'/image.elf','directory':str(out),'options':{'rearm_expiry':'stage2','approved_by':'coordinator'}}
    command=board.Queue.runner_command(job,'3-1')
    assert command[command.index('--rearm-expiry')+1]=='stage2',command
    passed('rearm-expiry-stage2-is-frozen-into-the-runner-command')


def boot_once_cases(out):
    """--boot-once-slot: GP2 gets the boot-once value and reads back, WDT0 resets the board, nothing is launched or uploaded, and the
    runner waits with no FEL session for the card boot to end in the image's watchdog reset."""
    flag,slot=board.crumbs.RESET_WORDS['flag'],{'extents_sha256':'0'*64,'slot':'A','generation':1}
    # The modeled boot runs 1 s: the runner's limit (--run-seconds) is 1 s here.
    terms=board.boot_once_deadline(1)
    assert terms=={'start_s':3,'gate_watchdog_s':16,'slot_load_s':30,'run_s':1,'stop_s':23,'reset_fallback_s':16,
                   'margin_s':10,'total_s':99},terms
    def run(variant,record=slot,name=None):
        def configure(args):args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.run_seconds=1
        with patch.object(images,'boot_once_slot',return_value=record):
            return lifecycle(out/(name or variant),variant,resident=True,configure=configure)
    def assert_no_launch(model):
        assert not any(c[0] in ('exe','reset64') for c in model.calls),'The card boot launches nothing.'
        first=next(i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(flag),hex(board.crumbs.BOOT_ONCE)])
        assert not any(c[0]=='write' for c in model.calls[first:]),'The card boot uploads nothing after the first contact.'
    # Gates hold their step for the runner's FEL work only: not while the runner waits for the port lock (the hold begins inside it),
    # and not while the card boots with no FEL session (the hold ends at the reset and begins again at the return).
    events=[]
    def note(name,method):
        def wrapped(self,*a,**k):
            events.append((name,getattr(getattr(self,'fel',None),'handle',None) is not None))
            return method(self,*a,**k)
        return wrapped
    with patch.object(board.Live,'wait',note('wait',board.Live.wait)),patch.object(board.Live,'returned',note('returned',board.Live.returned)),\
         patch.object(board.gate_slots.BoardFel,'acquire',lambda self,_a=board.gate_slots.BoardFel.acquire:(events.append(('acquire',True)),_a(self))[1]),\
         patch.object(Model,'board_lock',lambda self,node,_l=Model.board_lock:(events.append(('lock',False)),_l(self,node))[1]):
        result,model,owner=run('card-once-pass')
    first=[e for e in events if e[0] in ('lock','acquire')][:2]
    assert first==[('lock',False),('acquire',True)],events
    assert ('wait',False) in events and ('wait',True) not in events,events        # the board is away: the lock is not held
    assert ('returned',True) in events,events                                       # the return's FEL reads are under it
    boot=result['boot_once']
    assert result['outcome']=='watchdog-reset' and board.result_passed(result,decoded=False) and result['expected_reset'],result
    assert boot['gp2_written']==board.crumbs.BOOT_ONCE==boot['gp2_readback'] and boot['passed'],boot
    assert boot['reset_words']['flag']==0x0c024800 and boot['reset_words']['marker']==board.crumbs.MARKER_KEYED,boot
    assert boot['gate']=={'cold':False,'warm':True,'unmarked':False,'once':False,'requested':True,'refused_step':0,'mode':0},boot['gate']
    assert boot['last']==board.crumbs.EL3_STOP<<16|0x6003 and boot['stop_value']==0x6003 and boot['decoded']['last']['stage']==0x0111,boot
    assert boot['decoded']['last']['stop']=={'target':'reboot usb','overrun':False,'faulted':False,'unparked':False},boot
    assert boot['deadline']==terms and 13<boot['seconds_to_return']<terms['total_s'],boot
    assert result['boot_once_slot']==slot and result['dram_mode']=='sram-only' and not result['launch_attempted']
    assert_no_launch(model)
    write=next(i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(flag),hex(board.crumbs.BOOT_ONCE)])
    srst=[i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(board.WDT_SRST),hex(board.WDT_SRST_RESET)]]
    assert len(srst)==1 and write<srst[0] and not any('0x16aa0041' in c for c in model.calls),'One software reset, after the value is written and read back.'
    assert model.registers[flag]==0 and not model.quarantined,'The gate record is cleared at the return.'
    assert [c for c in model.calls if c[:1]==['version']].__len__()==1,'No second FEL contact before the card boot ends.'
    passed('boot-once-pass')
    # A TAG with boot-loop times from earlier in the power epoch, kept by the OS, still names this boot's words; a time
    # the gate recorded during the run means the card booted again, and the run does not pass.
    result,model,owner=run('card-once-loop-kept')
    boot=result['boot_once']
    assert boot['passed'] and boot['decoded']['this_run'] and not boot['card_loop_resets'],boot
    assert boot['decoded']['card_loop']['newer_units']==0x729 and boot['tag_before']==0xb0000729,boot
    result,model,owner=run('card-once-loop-reset')
    boot=result['boot_once']
    assert not boot['passed'] and boot['card_loop_resets'] and boot['decoded']['this_run'],boot
    assert not board.result_passed(result,decoded=False),result
    passed('boot-once-card-loop-times')
    # The runner's own limit sizes the wait: a longer --run-seconds lengthens the run term alone.
    def longer(args):args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.run_seconds=4
    with patch.object(images,'boot_once_slot',return_value=slot):
        result,model,owner=lifecycle(out/'card-once-limit','card-once-pass',resident=True,configure=longer)
    assert result['boot_once']['passed'] and result['boot_once']['deadline']==board.boot_once_deadline(4),result['boot_once']
    passed('boot-once-deadline-takes-the-runner-limit')
    # --usb0-run: the commands run over USB0 while the image's OS device is on the port (bcdDevice 0100, during the modeled
    # 1 s limit that ends 16 s before the gate's reset), then a refused request and the first command again. The wait,
    # its deadline and the reset checks are those of the same boot without the option.
    def usb0(failing=None,commands=('info','log'),record=slot,serving=None,statuses=None,stall_state=1,observe=False):
        calls=[];boots=[200]
        def setup(model):
            fel=model.discover
            model.ROM_REVISION,model.OS_REVISION='02b3','0100'
            # SERVING models a run with no end: the OS serves until `reboot usb`, from the card boot (after the
            # gate, boot0 and the slot load) or, with 'before', already when the run starts (a card that booted its slot
            # after a host power loss).
            model.serving=serving=='before'
            if model.serving:model.registers[board.crumbs.MARKER]=board.crumbs.MARKER_KEYED
            model.serve_next=serving=='boot'   # the pending card boot reaches the serving OS
            def running():
                if model.serving or serving=='boot':return model.serving
                return model.pending and model.reset_at-17<=model.clock<model.reset_at-16
            def discover(port,revision='02b3'):
                if revision=='0100':
                    if running():return Path('/MODEL/003/%d'%boots[-1])
                    raise ValueError('found 0')
                if model.serving:raise ValueError('found 0')
                if model.pending and model.clock<model.reset_at:
                    if model.serve_next and model.clock>=model.reset_at-17:
                        model.serving,model.pending,model.serve_next=True,False,False   # the OS serves on
                    raise ValueError('found 0')
                return fel(port)
            model.discover=discover
            def run(node,line,seconds):
                assert node==Path('/MODEL/003/%d'%boots[-1]) and running() and 0<seconds,(node,seconds)
                calls.append(line)
                if line==failing:raise usb0_console.Gone('injected: the device left')
                if observe and line=='info diag/boot-timeline':
                    return 0,b'diag/boot-timeline slot=A generation=1 os_ready_ticks=123 app_main_ticks=1234 app_finished=false'
                if observe and line=='info app':return 0,b'app/demo sample_ticks=1235'
                if line=='io-error':
                    # Exercise the real transfer boundary. The device is still present when the write fails.
                    core=types.SimpleNamespace(USBError=OSError,USBTimeoutError=TimeoutError)
                    channel=types.SimpleNamespace(dead=None,identity=node,node_identity=lambda:node,usb=types.SimpleNamespace(core=core))
                    def write():raise OSError(errno.EIO,'injected: device stopped answering')
                    usb0_console.Channel.transfer(channel,write)
                if line=='reboot':boots.append(boots[-1]+1)   # the card boots again: a new device node
                if line=='reboot usb':
                    model.stop_target=3                         # the boot ends with the REBOOT_USB stop
                    if serving:
                        # The stop resets the system through EL3 into the gate's FEL path a moment later.
                        model.serving=model.serve_next=False;model.pending,model.reset_at=True,model.clock+2
                        model.registers[board.crumbs.RESET_WORDS['flag']]=board.crumbs.BOOT_ONCE
                return (statuses or {}).get(line,0),('output of '+line).encode()
            def refused(node,seconds):
                calls.append('refused');return 'unknown operation 0xff'
            def request(node,op,seconds):
                # usb0-hold's stall: the image replies, stops reporting, and WDT0 resets the board 17 s later; the gate
                # boots the card again (GP2's running value) and the next boot's OS serves after the slot load.
                assert op==board.USB0_HOLD_STALL and running(),op
                calls.append('stall')
                if stall_state!=1:return stall_state,b''
                boots.append(boots[-1]+1)
                if serving:
                    model.serving,model.serve_next=False,True
                    model.pending,model.reset_at=True,model.clock+17+0.6+0.1+5.1+1+17
                    model.registers[board.crumbs.RESET_WORDS['flag']]=board.crumbs.BOOT_ONCE
                return 1,b''
            console=types.SimpleNamespace(run=run,refused=refused,request=request,Gone=usb0_console.Gone,
                                          Unresponsive=usb0_console.Unresponsive)
            model.console=console
        def configure(args):
            args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.usb0_run=list(commands);args.run_seconds=1
            if observe:args.observe_boot=True;args.usb0_run=None
        real_load=images.load
        name='card-once-usb0'+('-'+failing if failing else '')+('-'+'-'.join(commands).replace(' ','_') if commands!=('info','log') else '')
        name+=('-serving-'+serving if serving else '')
        if observe:name+='-observe-'+str(record['generation'])
        if stall_state!=1:name+='-stall-state-'+str(stall_state)
        with patch.object(images,'boot_once_slot',return_value=record),\
             patch.object(images,'load',lambda n,path:console_of[0] if n=='board_usb0_console' else real_load(n,path)):
            console_of=[None]
            def setup_and_bind(model):setup(model);console_of[0]=model.console
            return lifecycle(out/name,'card-once-pass',resident=True,configure=configure,setup=setup_and_bind)+(calls,)
    result,model,owner,calls=usb0()
    boot=result['boot_once'];hooked=boot['usb0_run']
    assert boot['passed'] and boot['deadline']==terms and board.result_passed(result,decoded=False),boot
    assert calls==['info','log','refused','info'] and hooked['ended']=='complete' and hooked['commands']==['info','log'],hooked
    assert [s.get('output') for s in hooked['steps']]==['output of info','output of log',None,'output of info'],hooked
    assert hooked['steps'][2]['reason']=='unknown operation 0xff' and all(s.get('status')==0 for s in hooked['steps'] if s['kind']=='run'),hooked
    assert_no_launch(model)
    passed('boot-once-usb0-run-records-commands-refusal-and-rerun')
    result,model,owner,calls=usb0('log')
    boot=result['boot_once'];hooked=boot['usb0_run']
    assert boot['passed'] and calls==['info','log'] and hooked['ended']=='step failed' and 'injected' in hooked['steps'][1]['error'],hooked
    assert result['expected_reset'] and not board.result_passed(result) and not hooked['passed'],result
    assert result['first_failure']['site']=='usb0-run' and 'expected card boot reset' in board.result_summary(result)
    passed('boot-once-usb0-transport-failure-survives-expected-reset')
    # sysfs still lists the OS after a failed transfer. Neither an immediate stop nor a deadline reclaim may use it.
    for command in ('log','io-error'):
        result,model,owner,calls=usb0('log' if command=='log' else None,commands=('info',command),serving='boot')
        assert calls==['info',command] and model.serving and 'reclaimed' not in result,calls
        assert result['outcome']=='no-return' and result['quarantined'] and model.quarantined,result
        boot=result['boot_once']
        assert not boot['usb0_run']['passed'] and 'error' in boot['usb0_run']['steps'][1],boot
        if command=='log':
            assert result['usb0_gone_epoch']==owner.epoch and 'usb_unresponsive' not in result,result
        else:
            assert result['usb_unresponsive'] and owner.now()<boot['deadline']['total_s'],result
    passed('boot-once-does-not-reclaim-a-failed-usb0-instance')
    # The stop commands: after reboot the steps go on with the next boot's device; after reboot usb they end.
    result,model,owner,calls=usb0(commands=('info','reboot'))
    hooked=result['boot_once']['usb0_run']
    assert calls==['info','reboot','refused','info'] and hooked['ended']=='complete' and len(hooked['rebooted_s'])==1,hooked
    passed('boot-once-usb0-run-follows-a-reboot-to-the-next-boot')
    result,model,owner,calls=usb0(commands=('reboot usb','info'))
    hooked=result['boot_once']['usb0_run']
    assert calls==['reboot usb'] and hooked['ended']=='reboot usb' and 'rebooted_s' not in hooked,hooked
    assert result['boot_once']['passed'] and result['boot_once']['expected']['last']==board.crumbs.EL3_STOP<<16|0x6003,result['boot_once']
    assert not board.result_passed(result) and 'before all' in result['first_failure']['detail'],result
    result,model,owner,calls=usb0(commands=('info','reboot usb'))
    assert board.result_passed(result) and calls==['info','reboot usb'],result
    passed('boot-once-usb0-reboot-usb-must-complete-the-requested-sequence')
    # The slot's OS has no end of its own (docs/designs/card-boot.md, rule 3) and still serves at the deadline: the wait
    # reclaims it once with `reboot usb`, and the boot passes with the REBOOT_USB stop. @stall hangs the image; the steps go
    # on with the OS of the boot after the reset.
    result,model,owner,calls=usb0(commands=('info','@stall','info'),serving='boot')
    boot=result['boot_once'];hooked=boot['usb0_run']
    assert calls[:4]==['info','stall','info','refused'] and calls[-1]=='reboot usb' and len(hooked['recovered_s'])==1,(calls,hooked)
    assert [e['phase'] for e in result['reclaimed']]==['deadline'] and result['reclaimed'][0]['fel_s'] is not None,result['reclaimed']
    assert boot['passed'] and boot['expected']['last']==board.crumbs.EL3_STOP<<16|0x6003,boot
    assert hooked['steps'][1]['state']==1 and hooked['passed'] and board.result_passed(result),hooked
    passed('boot-once-unbounded-run-stalls-recovers-and-is-reclaimed-at-the-deadline')
    for state in (0,2):
        result,model,owner,calls=usb0(commands=('info','@stall','info'),stall_state=state)
        hooked=result['boot_once']['usb0_run']
        assert calls==['info','stall'] and 'recovered_s' not in hooked and hooked['ended']=='step failed',hooked
        step=hooked['steps'][1]
        assert step['state']==state and 'error' in step and 'status' not in step,step
        assert result['expected_reset'] and not hooked['passed'] and not board.result_passed(result),result
    passed('boot-once-stall-requires-ready-before-waiting-for-recovery')
    # @leave ends the run with the OS serving: nothing is sent to stop it, and no FEL contact follows.
    result,model,owner,calls=usb0(commands=('info','@leave'),serving='boot')
    assert calls==['info','refused','info'] and model.serving and 'reclaimed' not in result,(calls,result.get('reclaimed'))
    assert result['outcome']=='left-running' and 'rom_returned' not in result and board.result_passed(result,decoded=False),result
    assert not board.result_passed(dict(result,boot_once={'passed':True})),result
    passed('boot-once-leaves-the-card-serving')
    # A bad setup argument can be an intentional refusal. It must return the specified status on both calls.
    result,model,owner,calls=usb0(commands=('info','bad-argument','@leave'),serving='boot',statuses={'bad-argument':1})
    saved=json.loads(Path(result['result_path']).read_text())
    assert calls==['info','bad-argument','refused','info'] and model.serving and 'reclaimed' not in saved,calls
    assert saved['outcome']=='left-running' and saved['boot_once']['passed'] and not saved['boot_once']['usb0_run']['passed']
    assert not board.result_passed(saved) and not board.result_passed(saved,decoded=False)
    assert 'step 2 returned 1, expected 0' in saved['first_failure']['detail'] and 'bad-argument' not in str(board.result_summary(saved))
    passed('boot-once-leave-retains-the-first-mismatch-after-successful-rerun')
    result,model,owner,calls=usb0(commands=('@expect 1 bad-argument','@leave'),serving='boot',statuses={'bad-argument':1})
    hooked=result['boot_once']['usb0_run']
    assert calls==['bad-argument','refused','bad-argument'] and hooked['passed'] and board.result_passed(result),result
    assert all(step['status']==step['expected_status']==1 for step in hooked['steps'] if step['kind']=='run'),hooked
    result,model,owner,calls=usb0(commands=('@expect 1 info',))
    assert result['expected_reset'] and not board.result_passed(result) and 'returned 0, expected 1' in result['first_failure']['detail']
    result,model,owner,calls=usb0(commands=('@expect 1 missing',),statuses={'missing':127})
    assert not board.result_passed(result) and 'returned 127, expected 1' in result['first_failure']['detail']
    result,model,owner,calls=usb0('log',commands=('@expect 1 log',))
    assert calls==['log'] and result['expected_reset'] and not board.result_passed(result),result
    passed('boot-once-usb0-negative-test-needs-the-exact-exit-status')
    # A card that booted its slot without the host (a host power loss) serves when the run starts: the runner reclaims
    # it before taking the FEL device, then runs as usual.
    result,model,owner,calls=usb0(commands=('reboot usb',),serving='before')
    assert calls[0]=='reboot usb' and result['reclaimed'][0]['phase']=='contact' and result['boot_once']['passed'],(calls,result.get('reclaimed'))
    passed('run-start-reclaims-a-serving-os-before-taking-fel')
    # A power-on check must never issue a second boot to stand in for a missing or wrong one.
    for serving,generation in (('before',1),('before',2),(None,1)):
        result,model,owner,calls=usb0(serving=serving,observe=True,record=dict(slot,generation=generation))
        assert calls==(['info diag/boot-timeline','info app','df','reboot usb'] if serving else []),calls
        assert not result['launch_attempted'] and 'boot_once' not in result
        assert not any(hex(board.WDT_SRST) in c or hex(board.crumbs.BOOT_ONCE) in c for c in model.calls)
        assert board.result_passed(result)==bool(serving and generation==1),result
        if board.result_passed(result):
            replies=result['boot_console']
            replies['info app']['output']='app/demo sample=busy'
            assert 'sample' in board.observed_boot_failure(result,slot)
            timeline=replies['info diag/boot-timeline']
            timeline['output']=timeline['output'].replace('finished=false','finished=true')
            assert 'running' in board.observed_boot_failure(result,slot)
    result,model,owner,calls=usb0('df',serving='before',observe=True)
    assert 'reboot usb' not in calls and 'reclaimed' not in result and result['outcome']=='no-return',result
    assert 'observe_boot' in board.FROZEN_OPTIONS
    passed('observe-a-serving-os-and-verify-its-stop-without-starting-a-boot')
    job={'image':'/image.elf','directory':str(out),'options':{'boot_once_slot':'/slot.json','usb0_run':['info','@expect 1 bad-argument']}}
    command=board.Queue.runner_command(job,'3-1')
    assert 'usb0_run' in board.FROZEN_OPTIONS and command[-4:]==['--usb0-run','info','--usb0-run','@expect 1 bad-argument'],command
    passed('boot-once-usb0-run-is-frozen-into-the-runner-command')
    # The runner's own limit: a positive whole number of seconds, RUN_SECONDS by default, frozen with the submission.
    job={'image':'/image.elf','directory':str(out),'options':{'run_seconds':600}}
    command=board.Queue.runner_command(job,'3-1')
    assert 'run_seconds' in board.FROZEN_OPTIONS and command[command.index('--run-seconds')+1]=='600',command
    assert arguments(out,'--run-seconds','600').run_seconds==600 and arguments(out).run_seconds==board.RUN_SECONDS
    for bad in ('0','-5','1.5'):
        try:
            with contextlib.redirect_stderr(io.StringIO()):arguments(out,'--run-seconds',bad)
        except SystemExit:pass
        else:raise AssertionError(('--run-seconds admitted',bad))
    passed('run-seconds-is-the-runner-limit-and-is-frozen-into-the-runner-command')
    result,model,owner=run('card-once-gp2-stuck')
    assert result['outcome']=='refused-before-launch' and 'read back' in result['first_failure']['detail'],result
    assert result['boot_once']['gp2_readback']==0 and not any(hex(board.WDT_SRST) in c for c in model.calls) and model.registers[flag]==0
    assert_no_launch(model)
    passed('boot-once-gp2-not-read-back-refused-before-reset')
    for variant in ('card-once-no-return','card-once-late'):
        result,model,owner=run(variant)
        assert result['outcome']=='no-return' and model.quarantined and not board.result_passed(result,decoded=False),(variant,result)
        assert sum(hex(board.WDT_SRST) in c for c in model.calls)==1,'A board that has not returned is never reset again.'
        assert model.clock>=board.boot_once_deadline(1)['total_s'],(variant,model.clock)
        assert result['boot_once']['gp2_readback']==board.crumbs.BOOT_ONCE and 'watchdog_return' not in owner.record
        assert_no_launch(model)
        passed('boot-once-'+variant[len('card-once-'):])
    result,model,owner=run('card-once-other')
    boot=result['boot_once']
    assert result['outcome']=='watchdog-reset' and not board.result_passed(result,decoded=False) and not result['expected_reset'],result
    assert result['first_failure']['site']=='boot-once' and '0x0c029041'.lower() in result['first_failure']['detail'].lower(),result['first_failure']
    assert boot['gate']['cold'] and boot['gate']['once'] and boot['observed']['last']==0 and not boot['passed']
    assert_no_launch(model)
    passed('boot-once-different-record-fails-and-reports-it')
    # Admission: coordinator approval, --lifetime resident, and the frozen queue option.
    info={'generic':True,'dma':False,'symbols':{},'descriptor':{}}
    args=arguments(out,'--kind','cpu-return',development=True);args.boot_once_slot=out/'slot.json'
    with patch.object(images,'boot_once_slot',return_value=slot):
        for lifetime,approved,word in (('resident',None,'coordinator'),('returning','coordinator','resident')):
            args.lifetime,args.approved_by=lifetime,approved
            try:images.policy(info,args)
            except ValueError as error:assert word in str(error) and ('--boot-once-slot' in str(error) or lifetime=='returning'),error
            else:raise AssertionError(('--boot-once-slot admitted',lifetime,approved))
        args.lifetime,args.approved_by='resident','coordinator'
        real_load=images.load
        with patch.object(images,'load',lambda name,path:types.SimpleNamespace(OS_CARD_OPEN='ss_card_open',OS_CARD_BOOT='ss_card_boot_begin',classify=lambda _:'no-core') if name=='storage_bounds' else real_load(name,path)):
            images.policy(info,args)
            for invalid in ('@expect', '@expect -1 info', '@expect 2147483648 info', '@expect 1', '@expect 1 @leave'):
                args.usb0_run=[invalid]
                try:images.policy(info,args)
                except ValueError as error:assert '@expect' in str(error),error
                else:raise AssertionError(('bad expectation admitted',invalid))
    for slot_path,measured in ((None,None),(out/'slot.json','os')):
        args.boot_once_slot,args.boot_once_measure,args.usb0_run=slot_path,measured,['info']
        with patch.object(images,'boot_once_slot',return_value=slot),\
             patch.object(images,'load',lambda name,path:types.SimpleNamespace(OS_CARD_OPEN='ss_card_open',OS_CARD_BOOT='ss_card_boot_begin',classify=lambda _:'no-core') if name=='storage_bounds' else real_load(name,path)):
            try:images.policy(info,args)
            except ValueError as error:assert '--usb0-run' in str(error),error
            else:raise AssertionError(('--usb0-run admitted',slot_path,measured))
    args.boot_once_slot,args.boot_once_measure,args.usb0_run=out/'slot.json',None,None
    passed('usb0-run-applies-only-to-a-boot-once-slot-that-enters-the-image')
    job={'image':'/image.elf','directory':str(out),'options':{'boot_once_slot':'/slot.json','approved_by':'coordinator','lifetime':'resident'}}
    command=board.Queue.runner_command(job,'3-1')
    assert 'boot_once_slot' in board.FROZEN_OPTIONS and command[command.index('--boot-once-slot')+1]=='/slot.json',command
    passed('boot-once-requires-coordinator-approval-and-is-frozen')
    # --boot-once-measure os: the diagnostic stage 2 parks after its 0x41 arming; the pass is step 0x0f with the stage-2 tag
    # and the warm record of a 0x41 expiry, and the wait has no term from the image.
    def measure(variant):
        def configure(args):
            args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.boot_once_measure='os'
        with patch.object(images,'boot_once_slot',return_value=slot):
            return lifecycle(out/variant,variant,resident=True,configure=configure)
    result,model,owner=measure('card-once-measure')
    boot=result['boot_once']
    assert boot['passed'] and result['expected_reset'] and boot['measure']=='os',boot
    assert boot['deadline']['run_s']==0 and boot['deadline']['total_s']==64,boot['deadline']
    assert boot['expected']=={'gp2':0x0c024041,'marker':board.crumbs.MARKER_KEYED,'last':0x0c030f00,'fault':0,
                              'tag':board.crumbs.STAGE2_TAG},boot['expected']
    assert boot['decoded']['stage2']['last']['step']==0x0f,boot['decoded']
    assert_no_launch(model)
    passed('boot-once-measure-os-pass-is-step-0f')
    result,model,owner=measure('card-once-measure-early')
    boot=result['boot_once']
    assert not boot['passed'] and result['first_failure']['site']=='boot-once',result
    stage2=boot['decoded']['stage2']
    assert stage2['last']['step']==5 and stage2['finish']=={'status':2,'parked':'CPU policy retained','detail':'0x0',
                                                            'mmc_error':'0x0','mmc_interrupts':'0x0'},stage2
    passed('boot-once-measure-earlier-stop-is-named-by-the-words')
    # --boot-once-measure stage2: the epoch starts with the software reset, never the 0x41 expiry; the stopping stage 2 resets
    # the system at step 0x0e, so the warm record reads WDT0 mode 0. The deadline's stop term is the build's own wait.
    loader=(ROOT/'boot/a733/stage2/loader.c').read_text()
    assert re.search(r'#define STOP_WAIT_S (\d+)u',loader).group(1)==str(board.BOOT_ONCE_MEASURES['stage2']['stop_s'])
    terms=board.boot_once_deadline(0,'stage2')
    assert terms=={'start_s':board.SRST_REQUEST_S,'gate_watchdog_s':16,'slot_load_s':30,'stop_wait_s':26,'margin_s':10,'total_s':85},terms
    def stop(variant):
        def configure(args):
            args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.boot_once_measure='stage2'
        with patch.object(images,'boot_once_slot',return_value=slot):
            return lifecycle(out/variant,variant,resident=True,configure=configure)
    result,model,owner=stop('card-once-stop')
    boot=result['boot_once']
    assert boot['passed'] and result['expected_reset'] and boot['start'].startswith('srst transport failure'),boot
    assert boot['deadline']==terms and boot['seconds_to_return']<terms['total_s'],boot
    assert boot['expected']=={'gp2':0x0c024000,'marker':board.crumbs.MARKER_KEYED,'last':0x0c030e00,'fault':0,
                              'tag':board.crumbs.STAGE2_TAG},boot['expected']
    write=next(i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(flag),hex(board.crumbs.BOOT_ONCE)])
    reset=[i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(board.WDT_SRST),hex(board.WDT_SRST_RESET)]]
    assert len(reset)==1 and write<reset[0] and not any('0x16aa0041' in c for c in model.calls),'One software reset and no 0x41 arming.'
    assert_no_launch(model)
    passed('boot-once-stage2-starts-with-the-software-reset-and-passes-at-step-0e')
    result,model,owner=stop('card-once-stop-fallback')
    boot=result['boot_once']
    assert not boot['passed'] and result['first_failure']['site']=='boot-once' and boot['observed']['last']==0x0c030f00,boot
    assert boot['seconds_to_return']<terms['total_s'],boot
    passed('boot-once-stage2-fallback-return-is-reported')
    # --boot-once-measure stage2-expiry: the same start; the pass is the gate's 0xb1 expiry at step 0x0e00 (failure mode F5),
    # and the build's own reset after its wait (step 0x0e03, warm record mode 0) is reported with its words.
    terms=board.boot_once_deadline(0,'stage2-expiry')
    assert terms=={'start_s':board.SRST_REQUEST_S,'gate_watchdog_s':16,'slot_load_s':30,'stop_wait_s':26,'fallback_wait_s':26,
                   'margin_s':10,'total_s':111},terms
    def expiry(variant):
        def configure(args):
            args.boot_once_slot=out/'slot.json';args.approved_by='coordinator';args.boot_once_measure='stage2-expiry'
        with patch.object(images,'boot_once_slot',return_value=slot):
            return lifecycle(out/variant,variant,resident=True,configure=configure)
    result,model,owner=expiry('card-once-expiry')
    boot=result['boot_once']
    assert boot['passed'] and result['expected_reset'] and boot['deadline']==terms and 23<boot['seconds_to_return']<terms['total_s'],boot
    assert boot['expected']=={'gp2':0x0c0240b1,'marker':board.crumbs.MARKER_KEYED,'last':0x0c030e00,'fault':0,
                              'tag':board.crumbs.STAGE2_TAG},boot['expected']
    assert sum(c[:3]==['writel',hex(board.WDT_SRST),hex(board.WDT_SRST_RESET)] for c in model.calls)==1
    assert_no_launch(model)
    passed('boot-once-stage2-expiry-passes-on-the-gate-expiry')
    result,model,owner=expiry('card-once-expiry-fallback')
    boot=result['boot_once']
    assert not boot['passed'] and result['first_failure']['site']=='boot-once' and boot['observed']['last']==0x0c030e03,boot
    assert boot['observed']['gp2']==0x0c024000 and boot['seconds_to_return']<terms['total_s'],boot
    passed('boot-once-stage2-expiry-fallback-reset-is-reported')


def boot_once_slot_cases(out):
    """The submitted ELF must carry the extents the slot manifest names, one by one: the slot is sparse and no flat hash stands for it."""
    digest=lambda data:images.hashlib.sha256(data).hexdigest()
    real_card=images.load('boot_once_real_card',ROOT/'apps/os/card.py')
    # The image's extents: the image, a second runtime extent past a gap, and (below) an application area extent.
    held=[{'kind':1,'load':0x41000000,'data':b'flat runtime'},{'kind':2,'load':0x41f00000,'data':b'asset'}]
    area=[{'kind':3,'load':0x80000000,'data':b'application area'}]
    def card_of(extents):
        return types.SimpleNamespace(slot_extents=lambda image:extents,extents_sha256=real_card.extents_sha256,unproven=lambda:[])
    manifest=out/'plan.json';args=types.SimpleNamespace(image=out/'image.elf',boot_once_slot=manifest)
    def write(extents=held,**extra):
        manifest.write_text(json.dumps({'kind':'a733-boot-slot-plan','slot':'A','generation':3,'entry':0x41000000,
            'extents':[{'name':'e%d.bin'%i,'kind':e['kind'],'load':e['load'],'bytes':len(e['data']),'sha256':digest(e['data'])}
                       for i,e in enumerate(extents)],**extra}))
    # A chain with an OS row that lacks a measured recovery (stage 2's former 0x41 arming, tools/boot_chain.py): refused
    # before the manifest is read.
    write()
    chain=images.load('runner_boot_chain',ROOT/'tools/boot_chain.py')
    armed_os=chain.STAGES[:2]+(dict(chain.STAGES[2],mode=0x41),)
    real_load=images.load
    with patch.object(images,'load',lambda name,path:types.SimpleNamespace(unproven=lambda:chain.unproven(armed_os))
                      if path.name=='boot_chain.py' else real_load(name,path)):
        try:images.boot_once_slot(args)
        except ValueError as error:assert 'no measured watchdog recovery' in str(error) and 'after boot0' in str(error),error
        else:raise AssertionError('A boot-once run was admitted while a chain stage has no measured recovery')
    # A measuring run of the OS row needs the coordinator and is otherwise judged by tools/boot_chain.py measurable().
    args.boot_once_measure='os'
    try:images.boot_once_slot(args)
    except ValueError as error:assert '--approved-by coordinator' in str(error),error
    else:raise AssertionError('A measuring boot-once run was admitted without the coordinator')
    args.approved_by='coordinator'
    for stage,word in (('gate','no stage'),):
        args.boot_once_measure=stage
        try:images.boot_once_slot(args)
        except ValueError as error:assert word in str(error),error
        else:raise AssertionError(('measuring admitted for',stage))
    args.boot_once_measure='os'
    try:images.boot_once_slot(args)
    except ValueError as error:assert 'boot0, stage2' in str(error),error
    else:raise AssertionError('Unproven WDT0 start admitted')
    for measure in ('stage2','stage2-expiry'):
        args.boot_once_measure,args.approved_by=measure,'coordinator'
        with patch.object(images,'load',lambda name,path:card_of(held)
                          if name=='boot_once_runtime' else real_load(name,path)):
            assert images.boot_once_slot(args)['slot']=='A'
    args.boot_once_measure=args.approved_by=None
    passed('boot-once-measure-admitted-by-the-chain')
    with patch.object(images,'load',return_value=card_of(held)):
        write()
        record=images.boot_once_slot(args)
        assert record['slot']=='A' and record['generation']==3 and record['extents_sha256']==real_card.extents_sha256(held)
        assert record['payload_bytes']==len(b'flat runtime')+len(b'asset') and 'runtime_sha256' not in record,record
        write(fallback={'slot':'B','generation':2})
        try:images.boot_once_slot(args)
        except ValueError as error:assert 'pending trial' in str(error),error
        else:raise AssertionError('An ordinary card boot cannot request a trial')
        # Any extent that differs, is missing, is added or sits in another order is another image.
        other=lambda data:[dict(held[0],data=data),held[1]]
        for name,wrong in (('digest',other(b'another one')),('load',[held[0],dict(held[1],load=0x41e00000)]),
                           ('missing',held[:1]),('reordered',held[::-1]),('added',held+area),
                           ('kind',[held[0],dict(held[1],kind=3)])):
            write(wrong)
            try:images.boot_once_slot(args)
            except ValueError as error:assert 'another image' in str(error),error
            else:raise AssertionError(('A slot manifest with a differing extent was accepted',name))
        # The one hash a flat image would have is no longer what the manifest is compared with.
        write([dict(held[0],data=b'flat runtime')])
        try:images.boot_once_slot(args)
        except ValueError as error:assert 'another image' in str(error),error
        else:raise AssertionError('A manifest of the first extent alone was accepted')
        manifest.write_text('{}')
        try:images.boot_once_slot(args)
        except ValueError:pass
        else:raise AssertionError('A manifest without extents was accepted')
    # An image with application image area extents: the manifest must name each, by load and digest, and a slot that names
    # an area for an image without one is refused as well.
    with patch.object(images,'load',return_value=card_of(held+area)):
        write(held)
        try:images.boot_once_slot(args)
        except ValueError as error:assert 'another image' in str(error),error
        else:raise AssertionError('A slot without the image\'s application area was accepted')
        write(held+area)
        assert images.boot_once_slot(args)['slot']=='A'
        for load,data in ((area[0]['load']+0x200000,area[0]['data']),(area[0]['load'],b'other area')):
            write(held+[dict(area[0],load=load,data=data)])
            try:images.boot_once_slot(args)
            except ValueError as error:assert 'another image' in str(error),error
            else:raise AssertionError(('A differing area extent was accepted',hex(load),data))
    with patch.object(images,'load',return_value=card_of(held)):
        write(held+area)
        try:images.boot_once_slot(args)
        except ValueError as error:assert 'another image' in str(error),error
        else:raise AssertionError('A slot with an area extent was accepted for an image without the area')
    passed('boot-once-slot-manifest-names-the-submitted-image')


def transport_cases(out):
    for variant in ('normal','watchdog','no-return','host-error','dram-failure','rail-refusal','readback','partial-arm','journal-error','invalid-report','stuck-disarm','return-decoder',
                    'card-watchdog-41','card-watchdog-b1','card-cold-record',*STALE_REQUESTS,'marker-stuck'):
        result,model,owner=lifecycle(out/variant,variant)
        expected={'normal':'returned','watchdog':'watchdog-reset','no-return':'no-return','card-watchdog-41':'watchdog-reset','card-watchdog-b1':'watchdog-reset',
                  'card-cold-record':'returned',**dict.fromkeys(STALE_REQUESTS,'returned'),'marker-stuck':'refused-before-launch',
                  'host-error':'host-error','dram-failure':'refused-before-launch','rail-refusal':'refused-before-launch',
                  'readback':'upload-fault','partial-arm':'host-error','journal-error':'host-error','invalid-report':'host-error','stuck-disarm':'host-error','return-decoder':'host-error'}[variant]
        assert result['outcome']==expected,(variant,result)
        assert bool(model.quarantined)==(variant in ('no-return','stuck-disarm')),(variant,model.quarantined)
        if variant=='stuck-disarm':
            assert 'disarm readback stayed enabled' in result['first_failure']['detail']
        if variant in ('host-error','journal-error'):
            assert result['normal_return'] and not owner.armed
        if variant=='watchdog':
            assert result['dram_lost'] and result['breadcrumbs']['last']['name']!='RETURN_ROM'
            assert result['first_failure']['site']==result['breadcrumbs']['last']['name']
            assert not any(c[0]=='read' and int(c[1],0)>=0x41000000 for c in model.calls[model.calls.index(['exe','0x52000'])+1:])
        if variant=='partial-arm':
            assert result['transport_recovered'] and not owner.armed
        flag,marker=board.crumbs.RESET_WORDS['flag'],board.crumbs.MARKER
        if variant=='normal':
            # The first contact sets the cold-boot marker; the instance after the run's reset finds it retained.
            epochs=result['power_epoch']
            assert epochs[0]['words']['marker']==0 and epochs[0]['marker_after']==board.crumbs.MARKER_KEYED
            assert all(e['words']['marker']==board.crumbs.MARKER_KEYED and 'marker_after' not in e for e in epochs[1:])
            first=next(i for i,c in enumerate(model.calls) if hex(marker) in c and 'writel' in c)
            reset=next(i for i,c in enumerate(model.calls) if '0x16aa0041' in c)
            assert first<reset,'The marker is set before the run\'s reset can reach a card.'
        if variant.startswith('card-'):
            # The run's own WDT0 reset (mode 0x41) passed through the card gate; the runner cleared its record.
            epoch=result['power_epoch'][1]
            assert epoch['words']['flag']==0x0c024041 and epoch['flag_after']==0,(variant,epoch)
            assert epoch['gate']=={'cold':False,'warm':True,'unmarked':False,'once':False,'requested':False,'refused_step':0,'mode':0x41}
        if variant.startswith('card-watchdog-'):
            # The gate disarmed WDT0; the record's low byte is the mode the image armed, so the return is a watchdog reset.
            armed=int(variant.rsplit('-',1)[1],16)
            back=owner.record['watchdog_return']
            assert back['reset_words']['flag']==0x0c024000|armed,(variant,back)
            assert back['before']==0 and back['mode_at_reset']==armed and back['gate']['mode']==armed and back['gate']['warm']
            assert result['dram_lost'] and model.registers[flag]==0
        if variant in STALE_REQUESTS:
            # First contact clears it before the run's reset, so that reset takes the warm path.
            first=result['power_epoch'][0]
            assert first['words']['flag']==STALE_REQUESTS[variant] and first['gate'] is None and first['flag_after']==0,first
            clear=next(i for i,c in enumerate(model.calls) if c[:3]==['writel',hex(flag),'0x0'])
            reset=next(i for i,c in enumerate(model.calls) if '0x16aa0041' in c)
            assert clear<reset
        if variant=='card-cold-record':
            assert result['power_epoch'][0]['gate']=={'cold':True,'warm':False,'unmarked':False,'once':False,'requested':False,'refused_step':0,'mode':0}
            contact=result['power_epoch'][0]['contact']
            assert contact=={'rtc_100':0x5c0dc5f9,'rtc_104':0x0c030007,'rtc_108':0x0c028000,'rtc_10c':0x19cf2,'rtc_110':0xfa030001,
                             'rtc_114':0x96000010,'rtc_118':0x41019db8,'rtc_11c':0x47008000,'wdt_status':1,
                             'losc_ctrl':0x401c,'losc_auto_swt_sta':0,'redirect_flag':0,'redirect_entry':0,'alternate_flag':0,
                             'rom_boot_config':0,'sid_boot_config':0},contact
            # One read-only transaction, and the first register access after the ROM checks.
            read=next(i for i,c in enumerate(model.calls) if hex(0x0709011c) in c)
            assert 'writel' not in model.calls[read] and not any(c[0]=='writel' for c in model.calls[:read]),model.calls[:read+1]
            # The clock-source and redirect words are read in that same transaction.
            assert all(hex(a) in model.calls[read] for a in (0x07090000,0x07090004,0x070501c0,0x070501c4,0x070501d4)),model.calls[read]
            assert result['power_epoch'][0]['flag_after']==0 and 'marker_after' in result['power_epoch'][0]
        if variant=='marker-stuck':
            assert 'cold-boot marker' in result['first_failure']['detail']
            assert not any('0x16aa0041' in c or c[0]=='exe' for c in model.calls)
        if variant=='no-return':
            # One fresh-instance wait, never an automatic second reset.
            assert sum('0x16aa0041' in c for c in model.calls)==1
        passed(variant)
    marker_clear_cases(out)
    boot_once_cases(out)
    boot_once_slot_cases(out)
    rearm_expiry_cases(out)
    for variant,expected in (
            ('watchdog-before-entry','watchdog-reset'),('missing-return','host-error'),
            ('wrong-return-epoch','host-error'),('fel-after-return','host-error'),
            ('decoder-failure','returned'),('decoder-invalid','host-error'),('decoder-bytes','returned'),
            ('normal','returned'),('watchdog','watchdog-reset')):
        result,model,owner=lifecycle(out/('restore-'+variant),variant)
        assert result['outcome']==expected,(variant,result)
        assert bool(model.quarantined)==(variant in ('fel-after-return','missing-return','wrong-return-epoch')),(variant,model.quarantined)
        # The pinned rail helper runs once, before the launch; nothing runs it after the return.
        assert owner.rail_phases==['rails'],(variant,owner.rail_phases)
        if variant=='decoder-bytes':
            # result.json was saved (lifecycle reads it back) with the error in place of the answer, and the run does not pass.
            saved=json.loads(Path(result['result_path']).read_text())
            assert 'decoded' not in saved and saved['decoder_failures']==[] and 'bytes' in saved['decode_error']['decoded'],saved
            assert not board.result_passed(saved) and any(l.startswith('decode error: ') for l in board.result_summary(saved))
        if variant=='watchdog-before-entry':
            assert result['dram_lost'] and not result['breadcrumbs']['this_run']
        if variant in ('missing-return','wrong-return-epoch','watchdog-before-entry'):
            assert not any(c[0]=='read' and int(c[1],0)>=0x41000000 for c in model.calls[model.calls.index(['exe','0x52000'])+1:])
        passed('restore-and-classification-'+variant)
    root=out/'journal-armed';root.mkdir()
    args=arguments(root);model=Model('normal');record={}
    owner=board.Live(args,root,record,access=model,process=model.process,now=model.now,sleep=model.sleep)
    with patch.object(board.os,'access',return_value=True),owner.locked():
        owner.arm(0x41)
        with patch.object(board,'save',side_effect=OSError('disk full')):
            owner.journal()
            owner.finish_pending()
        assert not owner.armed and owner.journal_error
    assert not model.quarantined
    passed('journal-failure-while-armed-recovers-without-quarantine')
    # A transport error before any native launch makes this instance unknown.
    root=out/'transport-error';root.mkdir();args=arguments(root);model=Model('normal');record={}
    owner=board.Live(args,root,record,access=model,process=lambda *a,**k:types.SimpleNamespace(returncode=1,stdout='',stderr='failed'),now=model.now,sleep=model.sleep)
    try:
        with owner.locked():owner.tx('version')
    except board.TransportFailure:pass
    else:raise AssertionError('transport error accepted')
    assert model.quarantined and len(model.calls)==0
    passed('transport-error-quarantines-unknown-instance')


def journal_cases(out):
    """The write-ahead journal syncs only before a transaction whose effect recovery must know (board.fel_effects), and a gate holds its
    next step while a runner is in its FEL work.

    Classification: reads, SRAM staging and the later DRAM writes of an epoch are saved without sync; the first DRAM write of an epoch,
    every register write and every execute are synced before they reach the board. The counts: the same transactions with the old
    behaviour (every journal entry before and after each transaction synced, and a sync per readback) and with the new."""
    import gate_slots
    root=out/'journal';root.mkdir()
    file=root/'payload.bin';file.write_bytes(bytes(range(64)))
    table=[(['version'],[]),(['read','0x71000','64',str(root/'r0.bin')],[]),(['readl','0x20'],[]),
           (['write','0x71000',str(file)],['sram']),(['write','0x41000000',str(file)],['dram']),(['write','0x41000100',str(file)],['dram']),
           (['read','0x41000000','64',str(root/'r1.bin')],[]),(['writel','0x2050018','0x16aa0002'],['register']),
           (['write','0x41000200',str(file)],['dram']),(['readl','0x2050014'],[]),(['exe','0x71000'],['execute']),
           (['reset64','0x41000000'],['execute'])]
    for arguments,expected in table:
        assert sorted(board.fel_effects(arguments))==sorted(expected),(arguments,board.fel_effects(arguments))
    big=root/'big.bin';big.write_bytes(bytes(128))
    assert board.fel_effects(['write','0x02050000',str(file)])=={'register'}              # an MMIO bulk write (the WDT block) is journaled
    assert board.fel_effects(['write','0x07090100',str(file)])=={'register'}              # RTC
    assert board.fel_effects(['write','0xf3fc0',str(big)])=={'register'}                  # straddles the end of shared SRAM at 0xf4000
    assert board.fel_effects(['write','0x52d40',str(big)])=={'register'}                  # straddles the end of the launcher at 0x52d80
    assert board.fel_effects(['write','0x73fc0',str(big)])=={'register'}                  # straddles the start of shared SRAM
    assert board.fel_effects(['write','0xf3f80',str(big)])=={'sram'}                      # ends exactly at 0xf4000
    assert board.fel_effects(['write','0x52c00',str(file)])=={'sram'}
    assert board.fel_effects(['write','0x71000',str(root/'missing.bin')])=={'register'}  # a size that cannot be read is journaled
    assert board.fel_effects(['frob','1'])=={'register'}                  # an unknown request is always journaled synchronously
    assert board.fel_effects(['write','0x41000000',str(file),'read','0x41000000','64','x','writel','0x1','0x2'])=={'dram','register'}
    def sequence(label,old):
        base=root/label;base.mkdir();args=arguments_for(base)
        model=Model('normal');owner=board.Live(args,base,{},access=model,process=model.process,now=model.now,sleep=model.sleep)
        calls=[];real=board.os.fsync
        original_journal=board.Live.journal
        def counting(descriptor):
            calls.append(descriptor);return real(descriptor)
        def forced(self,durable=True):return original_journal(self,True)
        patches=[patch.object(board.os,'fsync',counting),patch.object(board.os,'access',return_value=True)]
        if old:patches+=[patch.object(board,'fel_effects',lambda a:{'register'}),patch.object(board.Live,'journal',forced)]
        with contextlib.ExitStack() as stack:
            for item in patches:stack.enter_context(item)
            with owner.locked():
                for arguments,_ in table[:-2]:
                    if arguments[0] in ('read',):owner.read(int(arguments[1],0),int(arguments[2]),arguments[3])
                    else:owner.tx(*arguments)
                if old:calls.extend([None]*2)                              # the readback syncs of the old code: two reads above
                owner.sync_evidence()
        return len(calls),owner
    before,_=sequence('before',True)
    after,owner=sequence('after',False)
    print(f'journal fsyncs for {len(table)-2} transactions: before {before}, after {after}')
    assert after*3<=before,(before,after)
    # The synced entries are the ones that matter: with the DRAM epoch bumped by an execute, the next DRAM write syncs again.
    base=root/'epoch';base.mkdir();args=arguments_for(base);model=Model('normal')
    owner=board.Live(args,base,{},access=model,process=model.process,now=model.now,sleep=model.sleep);flags=[]
    original=board.Live.journal
    def watch(self,durable=True):
        flags.append(durable);return original(self,durable)
    with patch.object(board.Live,'journal',watch),patch.object(board.os,'access',return_value=True),owner.locked():
        owner.tx('write','0x41000000',str(file));owner.tx('write','0x41000100',str(file))
        owner.epoch+=1;owner.tx('write','0x41000200',str(file))
    assert flags[1:]==[True,False,False,False,True,False],flags   # flags[0] is adopt()                 # pre/post for each: only the first of an epoch is synced before
    # A gate waits while a runner holds the lock and goes on when the runner releases it; the kernel ends a dead runner's hold
    # (checks/gate-slots.py), so there is no deadline to wait for.
    cache=root/'cache';cache.mkdir()
    assert gate_slots.wait_for_board(cache,announce=None)==0.0
    blocked,done=threading.Event(),threading.Event()
    def wait_for_fel():
        gate_slots.wait_for_board(cache,announce=lambda _:blocked.set())
        done.set()
    with gate_slots.BoardFel(cache):
        threading.Thread(target=wait_for_fel,daemon=True).start()
        assert blocked.wait(60),'the gate never observed the FEL lock'
        assert not done.is_set(),'a gate started beside a runner in its FEL work'
    assert done.wait(60),'a gate stayed held after the runner released the lock'
    passed('journal-sync-classes-and-gate-hold')


def upload_verify_cases(out):
    """Uploads verified by reading back and by the on-board digest helper: a flipped byte and a short write are upload
    faults in both modes, no image runs, and the instance stays usable. The digest path reads no uploaded DRAM byte back."""
    Model.helper=images.build_upload_digest(out/'upload-helper').read_bytes()
    def plan_files(root):
        root.mkdir(parents=True,exist_ok=True)
        image=images.write(root/'image.bin',bytes(range(256))*40)               # 10240 bytes
        data=images.write(root/'input.bin',bytes((7*n)&255 for n in range(70001)))
        launcher=images.write(root/'launch.bin',b'\x1e\xff\x2f\xe1'*64)         # not the helper's bytes
        return [(0x41000000,image),(0x44000000,data),(0x52000,launcher)]
    reads=lambda model,low,high:[c for c in model.calls if c[0]=='read' and low<=int(c[1],0)<high]
    for verify in ('readback','digest'):
        for variant in ('upload-flip','upload-short'):
            name=f'{verify}-{variant}'
            result,model,owner=lifecycle(out/name,variant,verify=verify,uploads=plan_files(out/(name+'-files')))
            assert result['outcome']=='upload-fault' and not result['launch_attempted'],(name,result)
            failure=result['first_failure']
            assert failure['site']==f'upload-{verify}' and failure['address']=='0x41000000' and failure['bytes']==10240,(name,failure)
            assert failure['stage']=='launch' and 'image.bin' in failure['detail'],(name,failure)
            if verify=='digest':
                assert failure['observed_sha256']!=failure['expected_sha256']
            else:
                assert failure['first_difference']==(5 if variant=='upload-flip' else 10237),(name,failure)
            # Nothing ran: the launcher never reached SRAM and no execute command started the image.
            assert not model.launched and not model.quarantined and not owner.armed,(name,model.quarantined)
            assert (0x52000,b'\x1e\xff\x2f\xe1'*64) not in model.writes
            passed(f'upload-fault-{verify}-{variant}')
    # The digest path: DRAM uploads written once and verified in batches; the launcher SRAM is written after the helper.
    with patch.object(board,'DIGEST_CALL_SECONDS',0.01):
        result,model,owner=lifecycle(out/'digest-normal','normal',verify='digest',uploads=plan_files(out/'digest-normal-files'))
    assert result['outcome']=='returned',result
    assert owner.unsynced_readbacks==[],'a finished run leaves its evidence unsynced'
    record=result['upload_verify']
    assert record['mode']=='digest' and record['digest_bytes']==80241 and record['helper_sha256']==images.hashlib.sha256(Model.helper).hexdigest()
    batches=record['batches']
    # The first call assumes the readback rate (5.5 kB at 0.01 s, rounded to 4 KiB); later calls use the modeled 20 MB/s.
    assert batches[0]['bytes']==4096 and sum(b['bytes'] for b in batches)==80241 and all(b['status']==hex(images.DIGEST_DONE) for b in batches),batches
    assert len(batches)==model.digest_calls>=2
    assert not reads(model,0x41000000,0x80000000),'The digest path read uploaded DRAM back.'
    calls=[' '.join(c) for c in model.calls]
    first_exe=next(i for i,c in enumerate(calls) if c.startswith('write 0x52800') and ' exe 0x52000 ' in c)
    order=[address for address,_ in model.writes]
    launcher=model.writes.index((0x52000,b'\x1e\xff\x2f\xe1'*64))
    assert order.index(0x52000)<order.index(0x52800)<max(i for i,a in enumerate(order) if a==0x52800)<launcher,\
        'The helper reaches SRAM before its first call and the launcher only after the last one.'
    assert first_exe>0
    # arm() writes the mode and reads it back in two calls before the helper; disarm() follows it.
    assert all('0x16aa00b1' in calls[i-2] and calls[i+1].startswith('writel 0x2050014 0x16aa0000')
               for i,c in enumerate(calls) if c.startswith('write 0x52800')),'Each helper call runs under an armed WDT0.'
    passed('upload-digest-batches-without-dram-readback')
    for variant,reason in (('digest-no-sha2','no SHA-256 instructions'),('digest-slow','no faster than reading back')):
        with patch.object(board,'DIGEST_CALL_SECONDS',0.01):
            result,model,owner=lifecycle(out/variant,variant,verify='digest',uploads=plan_files(out/(variant+'-files')))
        assert result['outcome']=='returned',(variant,result)
        assert reason in result['upload_verify']['fallback'] and len(result['upload_verify']['batches'])==1,(variant,result['upload_verify'])
        # Every byte the helper did not verify is read back.
        verified=4096 if variant=='digest-slow' else 0
        assert sum(int(c[2]) for c in reads(model,0x41000000,0x80000000))==80241-verified,variant
        passed('upload-digest-fallback-'+variant)
    # A plan that does not own the launcher SRAM keeps the readback; so do unaligned and overlapped uploads.
    result,model,owner=lifecycle(out/'digest-no-launcher','normal',verify='digest')
    assert result['outcome']=='returned' and result['upload_verify']['mode']=='readback'
    assert 'launcher SRAM' in result['upload_verify']['reason'] and not getattr(model,'digest_calls',0)
    files=plan_files(out/'split-files')
    odd=images.write(out/'split-files/odd.bin',b'x'*9)
    split=images.upload_verification({'launch':['exe','0x52000'],
        'uploads':[files[0],(0x41100002,odd),(0x44000000,files[1][1]),(0x44000010,odd),files[2]]},'digest')
    assert split['digest']==[files[0],(0x44000010,odd)] and split['readback']==[(0x41100002,odd),(0x44000000,files[1][1]),files[2]],split
    assert images.upload_verification({'launch':['exe','0x52000'],'uploads':files},'readback')['digest']==[]
    passed('upload-digest-plan-split')
    # Digest is the default; the mode is frozen in the queue entry and reaches the runner command, so an entry
    # submitted with --verify readback keeps it after the default changes.
    root=out/'verify-queue';root.mkdir()
    queue=board.Queue(root/'q')
    for extra,mode in (((),'digest'),(('--verify','readback','--keep-transfers'),'readback')):
        job=queue.submit(arguments(root,*extra,submit=True,development=True))
        assert job['options']['verify']==mode,(extra,job['options'])
        command=board.Queue.runner_command(job,'3-1')
        assert command[command.index('--verify')+1]==mode,command
        assert ('--keep-transfers' in command)==('--keep-transfers' in extra)
    passed('upload-verify-default-digest-frozen-in-queue-entry')
    # A run without --verify takes the digest path on a plan that uploads into the launcher's reservation.
    result,model,owner=lifecycle(out/'digest-default','normal',uploads=plan_files(out/'digest-default-files'))
    assert result['outcome']=='returned' and result['upload_verify']['mode']=='digest',result['upload_verify']
    assert model.digest_calls>=1 and not reads(model,0x41000000,0x50000000),reads(model,0x41000000,0x50000000)
    passed('upload-verify-default-digest-run')

    def queued(args):
        args.image_store=root/'queue-images'
        args.preserve_dram=False

    def prepared(owner):
        bundle=owner.transfer_dir/'bundle'
        bundle.mkdir(exist_ok=True)
        segment=images.write(bundle/'segment-0.bin',b'launch bytes')
        return {'epoch':1,'watchdog':{'mode':0xb1},'run_seconds':1,
                'uploads':[(0x41000000,segment)],'launch':['exe','0x52000']}

    for variant in ('normal','upload-flip','decoder-failure'):
        result,model,owner=lifecycle(out/('queued-'+variant),variant,configure=queued,uploads=prepared)
        run=owner.evidence
        assert not Path(owner.scratch.name).exists()
        if variant=='normal':
            assert result['outcome']=='returned' and (run/'output.bin').read_bytes()==b'complete'
            receipt=json.loads((run/'transfers.json').read_text())
            expected={'bytes':12,'sha256':images.hashlib.sha256(b'launch bytes').hexdigest(),'address':0x41000000}
            assert receipt['bundle/segment-0.bin']==expected and len(receipt)==2
            assert all(not (run/name).exists() and value==expected for name,value in receipt.items())
        else:
            assert not (run/'transfers.json').exists() and (run/'bundle/segment-0.bin').read_bytes()==b'launch bytes'
            if variant=='upload-flip':
                assert result['outcome']=='upload-fault' and Path(result['first_failure']['source']).exists()
                assert any(p.read_bytes()==b'launcx bytes' for p in run.glob('readback-*.bin'))
            else:
                assert result['decoder_failures'] and any(run.glob('readback-*.bin'))
    with patch.object(board.shutil,'copytree',side_effect=OSError('copy-back failed')):
        result,_,owner=lifecycle(out/'copy-failure','upload-flip',configure=queued,uploads=prepared)
    try:
        assert result['outcome']=='upload-fault' and result['first_failure']['first_difference']==5
        assert Path(result['transfer_error']['scratch'],'bundle/segment-0.bin').read_bytes()==b'launch bytes'
    finally:
        owner.scratch.cleanup()
    passed('queued-transfer-receipt-and-failure-evidence')


def development_dram_cases(out):
    """A development run transfers no DRAM; --preserve-dram keeps the save, restore and DRAM quarantine."""
    normal={'this_run':True,'last':{'stage':board.crumbs.RETURN_ROM,'value':0}}
    for preserve in (False,True):
        root=out/('dram-mode-'+('preserve' if preserve else 'development'));root.mkdir()
        args=arguments(root,development=not preserve)
        assert images.preserving(args)==preserve
        model=Model('normal')
        owner=board.Live(args,root,{},access=model,process=model.process,now=model.now,sleep=model.sleep)
        owner.node,owner.identity=Path('/MODEL/003/009'),[1]
        owner.tx=lambda *values:'';owner.wait=lambda *values:None;owner.arm=lambda *values,**keywords:None
        owner.returned=lambda:(0,0,{});owner.usb_source_off=lambda *values,**keywords:None
        # The record a launch leaves in each mode. An OS bench run (format generic) never preserves DRAM: it ends with a
        # system reset, and the policy refuses --preserve-dram for it (below); an NPU probe's preservation is its own.
        saved=[{'address':0x41000000,'bytes':4096,'file':'x','sha256':'0'}]
        if preserve:owner.record.update(dram_backups=saved,dram_dirty=True,dram_restored=False)
        else:owner.record.update(dram_unsaved=True,dram_restored=False)
        plan={'format':'generic','uploads':[],'epoch':1,'watchdog':{'mode':0xb1},'run_seconds':1,'launch':['exe','0x52000']}
        # A failure after validated retirement: development keeps the instance, preserve quarantines it.
        for validated in (True,False):
            owner.quarantined=False;owner.record['quarantined']=False
            owner.record['native_retirement_validated']=validated
            with patch.object(images,'capture',side_effect=ValueError('modeled decode failure')),\
                 patch.object(owner.access,'quarantine_instance') as quarantine:
                try:owner.capture(plan)
                except board.Mismatch:pass
                else:raise AssertionError('capture failure accepted')
            expected=True if preserve else not validated
            assert bool(quarantine.called)==expected,(preserve,validated)
            if quarantine.called:
                reason=quarantine.call_args.args[1]
                assert ('DRAM restoration' in reason)==preserve and 'retirement' in reason
        # Settling ownership: only a run that saved DRAM can leave it unresolved.
        owner.quarantined=False;owner.record.pop('quarantined',None)
        with patch.object(owner.access,'quarantine_instance') as quarantine:
            owner.settle_dram_ownership()
        assert bool(quarantine.called)==preserve
        passed('dram-mode-'+('preserve-keeps-save-restore-and-quarantine' if preserve else 'development-skips-transfers-and-never-quarantines-for-dram'))
    # An OS bench run ends with the stop's system reset: the policy refuses to preserve its DRAM.
    root=out/'dram-mode-bench';root.mkdir()
    args=arguments(root)
    assert images.preserving(args)
    try:images.policy({'generic':True,'symbols':{},'descriptor':{}},args)
    except ValueError as error:assert 'preserve-dram' in str(error),error
    else:raise AssertionError('an OS bench run preserved DRAM')
    passed('dram-mode-bench-run-refuses-preservation')
    # The mode is recorded in the result and travels through the queue as a frozen option.
    root=out/'dram-mode-queue';root.mkdir()
    for flag in (False,True):
        queue=board.Queue(root/('q-'+str(flag)));args=arguments(root,submit=True,development=not flag)
        job=queue.submit(args)
        assert job['options']['preserve_dram']==flag
    passed('dram-mode-frozen-in-queue-entry')


def reference_cases(out):
    """A submission cites a tracked docs heading before anything is queued; only the coordinator exempts one."""
    tree = out/'reference-tree';(tree/'docs').mkdir(parents=True)
    (tree/'docs/known.md').write_text('# Vendor sequence\n\n```\n# not a heading\n```\n\n## Step `one`, with: punctuation?\n## Repeat\n## Repeat\n')
    (tree/'docs/untracked.md').write_text('# Untracked\n')
    (tree/'outside.md').write_text('# Outside\n')
    for command in (['init','-q'],['add','docs/known.md','outside.md'],
                    ['-c','user.name=t','-c','user.email=t@example.invalid','commit','-q','-m','fixture']):
        subprocess.run(['git','-C',str(tree),*command],check=True,capture_output=True)
    assert board.heading_anchors((tree/'docs/known.md').read_text())==[
        'vendor-sequence','step-one-with-punctuation','repeat','repeat-1']
    def attempt(name,*extra,reference=True):
        root=out/('reference-'+name);root.mkdir()
        args=arguments(root,submit=True,development=True)
        args.host_tree=tree
        args.reference=None
        queue=board.Queue(root/'queue')
        before=list((queue.root/'entries').glob('*')) if (queue.root/'entries').exists() else []
        for key,value in zip(extra[::2],extra[1::2]):setattr(args,key,value)
        try:job=queue.submit(args)
        except ValueError as error:
            entries=list((queue.root/'entries').glob('*')) if (queue.root/'entries').exists() else []
            assert entries==before and not (queue.root/'state.json').exists(),(name,entries)
            return str(error)
        return job
    for name,reference,message in (
            ('missing',None,'requires --reference PATH#ANCHOR'),
            ('no-anchor','docs/known.md','must read PATH#ANCHOR'),
            ('absent-file','docs/absent.md#vendor-sequence','does not exist'),
            ('outside-docs','outside.md#outside','not under docs/'),
            ('untracked','docs/untracked.md#untracked','not tracked'),
            ('unknown-anchor','docs/known.md#vendor','matches no heading'),
            ('fenced-heading','docs/known.md#not-a-heading','matches no heading')):
        error=attempt(name,'reference',reference)
        assert isinstance(error,str) and message in error,(name,error)
        passed('reference-refused-before-queue-'+name)
    job=attempt('valid','reference','docs/known.md#repeat-1')
    assert job['reference']['path']=='docs/known.md' and job['reference']['anchor']=='repeat-1'
    assert job['options']['reference']=='docs/known.md#repeat-1' and len(job['reference']['sha256'])==64
    assert json.loads((Path(job['directory'])/'entry.json').read_text())['reference']==job['reference']
    # The same entry reaches the runner as a flag and lands in the result.
    parsed=argparse.ArgumentParser();board.run_options(parsed)
    run=parsed.parse_args([job['image'],'--port','3-1','--reference',job['options']['reference']])
    assert board.run_reference(run)=={'path':'docs/known.md','anchor':'repeat-1'}
    passed('reference-stored-in-entry-and-passed-to-the-run')
    absolute=attempt('absolute','reference',str(tree/'docs/known.md')+'#step-one-with-punctuation')
    assert absolute['reference']['path']=='docs/known.md'
    passed('reference-accepts-absolute-path-and-github-anchor-rules')
    for name,fields,message in (
            ('none-alone',('reference','none'),'requires --approved-by coordinator'),
            ('none-no-reason',('reference','none','approved_by','coordinator'),'nonempty --reference-reason'),
            ('none-blank-reason',('reference','none','approved_by','coordinator','reference_reason','  '),'nonempty --reference-reason'),
            ('none-reason-only',('reference','none','reference_reason','reads hardware facts'),'requires --approved-by coordinator')):
        error=attempt(name,*fields)
        assert isinstance(error,str) and message in error,(name,error)
        passed('reference-'+name+'-refused')
    exempt=attempt('exempt','reference','none','approved_by','coordinator','reference_reason','reads hardware facts')
    assert exempt['reference']=={'none':True,'approved_by':'coordinator','reason':'reads hardware facts'}
    assert exempt['options']['reference']=='none' and exempt['options']['reference_reason']=='reads hardware facts'
    run=parsed.parse_args([exempt['image'],'--port','3-1','--reference','none','--approved-by','coordinator',
                           '--reference-reason','reads hardware facts'])
    assert board.run_reference(run)['reason']=='reads hardware facts'
    passed('reference-none-accepted-only-with-coordinator-and-reason')
    # A queue-level refusal keeps the reference in its result; evidence records copy it.
    queue=board.Queue(out/'reference-valid'/'queue')
    with queue.locked() as state:
        entry=next(j for j in state['jobs'] if j['id']==job['id'])
        queue.refused(state,entry,'modeled refusal')
    assert entry['result']['reference']==job['reference']
    evidence=images.load('runner_evidence',ROOT/'tools/evidence.py')
    record=evidence.queue_record(queue.root,job['id'],'cpu')
    assert record['reference']=='docs/known.md#repeat-1'
    problems=[];evidence.check_value(record,evidence.load_schema(),'record',problems);assert not problems,problems
    record=evidence.queue_record(board.Queue(out/"reference-exempt"/"queue").root,exempt['id'],'cpu')
    assert record['reference']=='none: reads hardware facts'
    problems=[];evidence.check_value(record,evidence.load_schema(),'record',problems);assert not problems,problems
    passed('reference-copied-into-evidence-record-and-schema')


def reset_release_cases(out):
    """A verified fresh instance after a watchdog reset is released; every other unresolved state stays quarantined."""
    for dirty in ('dram_dirty','npu_dirty'):
        for variant,quarantined in (('watchdog',False),('no-return',True),('missing-return',True),('fel-after-return',True)):
            result,model,owner=lifecycle(out/f'reset-{dirty}-{variant}',variant,dirty=dirty)
            assert bool(model.quarantined)==quarantined and result['quarantined']==quarantined,(dirty,variant,result)
            if variant=='watchdog':
                assert result['outcome']=='watchdog-reset' and result['dram_lost'] and result['rom_returned']
                assert result['dram_released_by_reset'] and owner.identity!=[1,1,3,4,5]
            q=board.Queue(out/f'reset-queue-{dirty}-{variant}');args=arguments(out/f'reset-{dirty}-{variant}',submit=True)
            job=q.submit(args);assert q.claim('3-1')
            q.complete(job['id'],result)
            assert bool(q.status()['boards']['3-1']['pause'])==quarantined,(dirty,variant)
            passed(f'reset-{dirty}-{variant}-'+('quarantined' if quarantined else 'released-and-unpaused'))
    # A transport failure before any return leaves the instance unknown.
    root=out/'reset-transport';root.mkdir();args=arguments(root);model=Model('normal')
    owner=board.Live(args,root,{'dram_dirty':True,'dram_lost':True},access=model,
                     process=lambda *a,**k:types.SimpleNamespace(returncode=1,stdout='',stderr='failed'),now=model.now,sleep=model.sleep)
    try:
        with owner.locked():owner.tx('version')
    except board.TransportFailure:pass
    assert model.quarantined
    passed('reset-transport-failure-quarantines-even-with-dram-lost')

    class Access:
        def __init__(self,root,identity):
            self.RECOVERY_REQUIRED=root/'recovery-required.json';self.current=identity
        def discover(self,port):return Path('/MODEL/003/009')
        def identity(self,node):return self.current
        def target(self,node):return Path('/MODEL/3-1')
    def finish(root,**fields):
        root.mkdir()
        q=board.Queue(root/'state');args=arguments(root,submit=True)
        job=q.submit(args);assert q.claim('3-1')
        result={'first_failure':None,'instances':[{'identity':[7,1,1,0,0]},{'identity':[7,2,1,0,0]}],
                'outcome':'watchdog-reset','rom_returned':True,'dram_lost':True,'quarantined':True,**fields}
        q.complete(job['id'],result)
        return q
    def attempt(name,reason=board.DRAM_UNRESOLVED,current=(7,2,1,0,0),**fields):
        root=out/('release-'+name);q=finish(root,**fields);access=Access(root,list(current))
        record=access.RECOVERY_REQUIRED.with_name('recovery-required-3-1-7-2-1-0-0.json')
        record.write_text(json.dumps({'identity':[7,2,1,0,0],'reason':reason}))
        with patch.object(board,'CACHE',root/'cache'):
            try:released=q.release('3-1','fresh instance after watchdog reset',access)
            except ValueError as error:return record,q,str(error),root
        return record,q,None,root
    record,q,error,root=attempt('accepted')
    assert error is None and not record.exists()
    assert len(list((root/'cache/trash/recovery-required-released').glob('*recovery-required-3-1-7-2-1-0-0.json')))==1
    events=[json.loads(l) for l in (q.root/'ledger.jsonl').read_text().splitlines()]
    assert [e['reason'] for e in events if e['event']=='released']==['fresh instance after watchdog reset']
    passed('release-accepts-fresh-instance-after-watchdog-reset')
    for name,kwargs in (('no-return',dict(outcome='no-return',rom_returned=False,dram_lost=False)),
                        ('transport-failure',dict(reason='FEL transaction failed: boom')),
                        ('unresolved-return',dict(outcome='host-error',dram_lost=False)),
                        ('cleanup-failure',dict(cleanup_failure='vbus')),
                        ('other-instance',dict(current=(7,3,1,0,0)))):
        record,q,error,root=attempt(name,**kwargs)
        assert error and record.exists(),(name,error)
        assert not (root/'cache/trash').exists()
        passed('release-refuses-'+name)
    try:board.Queue(out/'release-accepted/state').release('3-1','  ',Access(out,[7,2,1,0,0]))
    except ValueError:pass
    else:raise AssertionError('empty reason accepted')
    passed('release-requires-reason')


def queue_cases(out):
    root=out/'queue';root.mkdir();queue=board.Queue(root/'state')
    args=arguments(root,submit=True)
    jobs=[]
    for n in range(3):
        args.hypothesis=f'input {n} reaches completion'
        jobs.append(queue.submit(args))
    first=queue.claim('3-1');assert first['id']==jobs[0]['id']
    assert queue.claim('3-1') is None
    queue.complete(first['id'],{'outcome':'returned','first_failure':None})
    second=queue.claim('3-1');assert second['id']==jobs[1]['id']
    queue.complete(second['id'],{'outcome':'no-return','first_failure':{'site':'wait'}})
    assert queue.claim('3-1') is None and (queue.root/'paused-3-1.json').exists()
    queue.resume('3-1');assert not (queue.root/'paused-3-1.json').exists()
    third=queue.claim('3-1');assert third['id']==jobs[2]['id']
    queue.complete(third['id'],{'outcome':'returned','first_failure':None})
    ledger=[json.loads(line) for line in (queue.root/'ledger.jsonl').read_text().splitlines()]
    assert len([e for e in ledger if e['event']=='entry'])==3
    assert len([e for e in ledger if e['event']=='result'])==3
    passed('queue-order-exclusion-no-return-pause-resume-ledger')
    for rule in ('dram','quarantine'):
        q=board.Queue(root/rule)
        for n in range(2):
            args.image.write_bytes(f'MODEL {rule} {n}'.encode())
            args.hypothesis='same hypothesis'
            job=q.submit(args);assert q.claim('3-1')
            result={'outcome':'host-error','stage':'dram' if rule=='dram' else 'capture',
                    'first_failure':{'site':'0x41012340'},'quarantined':rule=='quarantine'}
            q.complete(job['id'],result)
            if rule=='quarantine':break
        assert q.status()['boards']['3-1']['pause'],rule
        passed('queue-pause-'+rule)
    q=board.Queue(root/'freeze');args.hypothesis='freeze input';job=q.submit(args)
    stored=q.root/'images'/(job['image_sha256']+Path(job['image']).suffix)
    assert os.path.samefile(job['image'],stored) and stored.stat().st_mode&0o777==0o444
    again=q.submit(args)
    assert os.path.samefile(again['image'],stored) and len(list((q.root/'images').iterdir()))==1
    passed('submitted-images-are-links-to-one-stored-file')
    q.withdraw(again['id'],'a second submission, only to show the shared stored image')
    replace_image(job['image'],b'mutated')
    assert q.claim('3-1') is None
    assert json.loads(Path(job['result_path']).read_text())['first_failure']['detail'].startswith('Queued input bytes changed')
    passed('queued-image-changes-refused')
    q=board.Queue(root/'any');args.port='any';args.hypothesis='any board';job=q.submit(args)
    assert q.claim('3-3')['id']==job['id'] and q.claim('3-1') is None
    passed('any-port-is-assigned-once')


def queue_integrity_cases(out):
    """A queue claim checks the frozen image and input bytes before launch; the runner uses the host code the daemon started with."""
    for target in ('image', 'host-helper'):
        for mutation in ('unchanged', 'changed', 'missing'):
            root=out/f'integrity-{target}-{mutation}';root.mkdir()
            args=arguments(root,submit=True)
            args.fel=root/'model-fel';args.fel.write_bytes(b'MODEL ONLY - never execute')
            queue=board.Queue(root/'state')
            job=queue.submit(args)
            path=Path(job['image']) if target=='image' else args.fel
            if mutation=='changed':
                replace_image(path,b'changed after submission') if target=='image' else path.write_bytes(b'changed after submission')
            elif mutation=='missing':
                path.rename(root/'saved-input')
            claimed=queue.claim('3-1')
            if mutation=='unchanged' or target=='host-helper':
                # A host helper that changed after submission is not frozen: the run uses the code the daemon started with.
                assert claimed and claimed['id']==job['id']
                continue
            assert claimed is None
            result=json.loads(Path(job['result_path']).read_text())
            assert result['outcome']=='refused-before-launch' and not result['launch_attempted']
            assert result['first_failure']['site']=='queue'
            assert result['first_failure']['detail'].startswith('Queued input bytes changed')
            assert not queue.status()['boards']['3-1']['running']
        passed('queued-'+target+'-integrity-before-launch')


def policy_cases(out):
    root=out/'policy';root.mkdir();args=arguments(root)
    info={'generic':False,'descriptor':{}}
    args.storage_write=True
    try:images.policy(info,args)
    except ValueError as e:assert 'Storage write requires descriptor storage_bounds' in str(e) or 'port 3-1' in str(e),str(e)
    else:raise AssertionError('storage write accepted')
    passed('unapproved-storage-write-refused')
    args.storage_write=False
    # Classification is default-deny (tools/storage_bounds.py): the raw stand-in counts as write-capable,
    # so the operating-point case uses an ELF with no SD core.
    elf=root/'no-core.o';src=root/'no-core.c';src.write_text('int stand_in(void) { return 1; }\n')
    subprocess.run(['/usr/bin/clang-21','--target=aarch64-none-elf','-c','-O1',str(src),'-o',str(elf)],check=True)
    args.image=elf
    info['descriptor']={'operating_points':[{'block':'gpu','mhz':1200,'mv':960}]}
    try:images.policy(info,args)
    except ValueError as e:assert 'requires --approved-by coordinator' in str(e)
    else:raise AssertionError('unreviewed point accepted')
    args.approved_by='coordinator';images.policy(info,args)
    passed('unreviewed-operating-point-requires-coordinator')


def withdraw_cases(out):
    root=out/'withdraw';root.mkdir();queue=board.Queue(root/'state')
    args=arguments(root,submit=True)
    jobs=[]
    for n in range(3):
        args.hypothesis=f'withdraw input {n}'
        args.image.write_bytes(f'MODEL withdraw {n}'.encode())
        jobs.append(queue.submit(args))
    running=queue.claim('3-1');assert running['id']==jobs[0]['id']
    def cli(*extra):
        err=io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(err):
            try:
                return board.main(['--queue',str(queue.root),'withdraw',*extra]),err.getvalue()
            except ValueError as error:
                return 2,str(error)
    # Only a queued entry can be withdrawn, and the reason is required.
    code,message=cli(running['id'],'--reason','not allowed');assert code==2 and 'only a queued entry' in message
    code,message=cli(jobs[1]['id'],'--reason','   ');assert code==2 and 'reason' in message
    code,message=cli('not-an-id','--reason','x');assert code==2 and 'Invalid entry ID' in message
    code,message=cli('1-deadbeef','--reason','x');assert code==2 and 'No queue entry' in message
    with queue.locked() as state:
        states={j['id']:j['state'] for j in state['jobs']}
    assert states=={jobs[0]['id']:'running',jobs[1]['id']:'queued',jobs[2]['id']:'queued'}
    code,message=cli(jobs[1]['id'],'--reason','superseded by a newer image');assert code==0
    result=json.loads(Path(jobs[1]['result_path']).read_text())
    assert result['outcome']=='refused-before-launch' and result['launch_attempted'] is False
    assert 'superseded by a newer image' in result['first_failure']['detail']
    # The daemon skips the withdrawn entry, a second withdrawal is refused, and no pause results.
    queue.complete(running['id'],{'outcome':'returned','first_failure':None})
    third=queue.claim('3-1');assert third['id']==jobs[2]['id']
    code,message=cli(jobs[1]['id'],'--reason','again');assert code==2 and 'is done' in message
    assert queue.status()['boards']['3-1']['pause'] is None
    ledger=[json.loads(line) for line in (queue.root/'ledger.jsonl').read_text().splitlines()]
    withdrawn=[e for e in ledger if e['event']=='withdrawn']
    assert len(withdrawn)==1 and withdrawn[0]['job']==jobs[1]['id'] and withdrawn[0]['reason']=='superseded by a newer image'
    assert any(e['event']=='result' and e['job']==jobs[1]['id'] for e in ledger)
    passed('withdraw-refuses-only-a-queued-entry-with-reason-and-ledger')


def daemon_cases(out):
    # A host process that exits between the open and the read of /proc/PID/stat
    # gives ESRCH; the daemon's session scan must treat it as gone, not stop.
    def vanished(self,*a,**k):raise ProcessLookupError(3,'No such process')
    with patch.object(Path,'read_text',vanished):
        assert board.process_identity(os.getpid()) is None
        assert board.session_members(os.getpid()) == []
    passed('daemon-session-scan-tolerates-exiting-processes')
    root=out/'daemon';root.mkdir()
    args=arguments(root,submit=True)
    q=board.Queue(root/'recover');job=q.submit(args);assert q.claim('3-1')
    run=Path(job['directory'])/'run';run.mkdir()
    board.save(run/'result.json',{'outcome':'returned','first_failure':None})
    lease=Path(job['directory'])/'runner-process.json'
    identity=board.process_identity(os.getpid());board.save(lease,identity)
    with q.locked() as state:
        q.pause(state,'3-3','Fixture pause on the other board.')
    with contextlib.redirect_stdout(io.StringIO()):
        assert board.main(['--queue',str(q.root),'resume','3-3']) == 0
    boards=q.status()['boards']
    assert boards['3-1']['pause'] is None and len(boards['3-1']['running']) == 1
    assert boards['3-3']['pause'] is None
    passed('cli-resume-other-port-does-not-collect-or-pause-live-run')
    q.recover()
    boards=q.status()['boards']
    assert boards['3-1']['running'], 'A live child keeps its claim even after writing a result.'
    assert boards['3-1']['pause'] is None, 'Daemon recovery skips live children without pausing them.'
    with patch.object(board,'process_alive',return_value=False),patch.object(board,'session_members',return_value=[]):
        with contextlib.redirect_stdout(io.StringIO()):
            assert board.main(['--queue',str(q.root),'resume','3-3']) == 0
        assert q.status()['boards']['3-1']['running'], 'Only the daemon collects stopped orphans.'
        q.recover()
    assert not q.status()['boards']['3-1']['running']
    assert json.loads(Path(job['result_path']).read_text())['outcome']=='returned'
    passed('daemon-recovery-waits-for-child-and-collects-run-result')
    q=board.Queue(root/'reversed')
    jobs=[]
    for port in ('3-3','3-1'):
        args.port=port;args.hypothesis='reversed '+port;jobs.append(q.submit(args))
    active=[q.claim(port) for port in ('3-1','3-3')]
    q.recover(j['id'] for j in active)
    assert not any(v['pause'] for v in q.status()['boards'].values())
    args.port='3-1'
    passed('daemon-excludes-both-active-children-in-reversed-order')
    q=board.Queue(root/'serve')
    (root/'greeting').write_bytes(b'MODEL input');args.input=[board.input_argument(str(root/'greeting'))]
    for n in range(3):
        args.image.write_bytes(f'MODEL daemon {n}'.encode());args.hypothesis=f'daemon preparation {n}'
        job=q.submit(args)
        if n==0:replace_image(job['image'],b'mutated queued image')
    # Real runner child processes refuse these non-image fixtures in preflight.
    # Even an attempted discovery is a defect; these have no watchdog marker.
    stored=q.root/'images'/hashlib.sha256(b'MODEL input').hexdigest()
    for p in (q.root/'entries').glob('*/input-0/greeting'):assert p.read_bytes()==b'MODEL input' and os.path.samefile(p,stored)
    assert stored.stat().st_nlink==4                       # the stored file and three submissions
    passed('submissions-hold-one-input-as-links-to-one-stored-file')
    args.input=[]
    held={j:Path(j).read_bytes() for j in (json.loads(p.read_text())['image'] for p in (q.root/'entries').glob('*/entry.json'))}
    q.serve(once=True)
    state=json.loads((q.root/'state.json').read_text())
    assert not state['jobs'] and state['history'],state
    # After each run the daemon holds the entry's image as a hard link to QUEUE/images/SHA256 (tools/board_image_store.py). The
    # entry refused at claim (its queued bytes changed) never ran; the queue-wide fold holds it too. Every path keeps its bytes.
    folded=[json.loads(line) for line in (q.root/'ledger.jsonl').read_text().splitlines() if '"images-folded"' in line]
    assert len(folded)==2 and all(e['copies']>=1 for e in folded),folded
    ran={e['job'] for e in folded}
    store=images.load('board_image_store',ROOT/'tools/board_image_store.py')
    for path,data in held.items():
        stored=q.root/'images'/(hashlib.sha256(data).hexdigest()+Path(path).suffix)
        assert Path(path).read_bytes()==data and os.path.exists(stored)==(Path(path).parent.name in ran),path
    assert not store.fold_queue(q.root,apply=True)['mismatches']
    for path,data in held.items():
        stored=q.root/'images'/(hashlib.sha256(data).hexdigest()+Path(path).suffix)
        assert Path(path).read_bytes()==data and os.path.samefile(path,stored),path
    passed('daemon-folds-finished-entry-images-into-the-store-with-bytes-unchanged')
    finished=[json.loads((Path(j['directory'])/'entry.json').read_text()) for j in state['history']]
    assert all(j['state']=='done' and j['result']['outcome']=='refused-before-launch' for j in finished)
    assert all(not j['result'].get('launch_attempted') for j in finished)
    assert all(j['outcome']=='refused-before-launch' for j in state['history'])
    passed('daemon-drains-after-input-refusal-and-records-child-results')


def stop_cases(out):
    """Real host-only isolated runners hold fake locks; no USB or FEL process exists."""
    root=out/'stop';root.mkdir()
    queue=board.Queue(root/'queue')
    children=[]
    locks={port:root/(port+'.lock') for port in board.PORTS}
    def idle(port):
        with locks[port].open('a') as stream:
            try:fcntl.flock(stream,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except BlockingIOError:return False
            return True
    def submit(port, label):
        args=arguments(root,submit=True);args.port=port;args.hypothesis=label
        return queue.submit(args)
    code='''import fcntl,os,subprocess,sys,time
from pathlib import Path
lock=open(sys.argv[1],'a')
fcntl.flock(lock,fcntl.LOCK_EX)
child=subprocess.Popen([sys.executable,'-c','import time; time.sleep(600)'],pass_fds=(lock.fileno(),))
ready=Path(sys.argv[2])
pending=ready.with_suffix('.pending')
pending.write_text(str(child.pid))
pending.rename(ready)
time.sleep(600)
'''
    # Shutdown cases replace time.sleep while waiting for process registration.
    original_sleep=time.sleep
    def wait_until(observe):
        deadline=time.monotonic()+60
        while not observe():
            assert time.monotonic()<deadline,'fake runner did not reach the expected state'
            original_sleep(.01)
    def launch(job,port):
        claimed=queue.claim(port);assert claimed and claimed['id']==job['id']
        ready=root/(job['id']+'.ready')
        child=subprocess.Popen([sys.executable,'-c',code,str(locks[port]),str(ready)],start_new_session=True)
        children.append(child)
        wait_until(lambda: ready.exists() or child.poll() is not None)
        assert child.poll() is None
        identity=board.process_identity(child.pid)
        with queue.locked() as state:
            next(j for j in state['jobs'] if j['id']==job['id'])['process']=identity
        return child,identity,board.process_identity(int(ready.read_text()))
    # The board half of a stop (Queue.stop_board) is modeled here: these fake runners have no board, and the real one
    # would reach a real port. stop_board_cases checks it against a modeled board.
    board_stops=[]
    def fake_stop_board(self,port,evidence):
        board_stops.append(port)
        return {'state':'fel'}
    try:
        with (patch.object(board,'port_idle',side_effect=idle),
              patch.object(board.Queue,'stop_board',autospec=True,side_effect=fake_stop_board)):
            a=submit('3-1','cancel fake A');a_process,a_identity,a_helper=launch(a,'3-1')
            b=submit('3-3','preserve fake B');b_process,b_identity,b_helper=launch(b,'3-3')
            queued=submit('3-1','queued A stays queued')
            assert not idle('3-1') and not idle('3-3')
            # Even a prewritten result cannot archive a claim while stop owns it.
            with queue.locked() as state:
                next(j for j in state['jobs'] if j['id']==a['id'])['stop_requested']={'reason':'fixture'}
            queue.complete(a['id'],{'outcome':'returned'})
            assert queue.job(a['id'])['state']=='running'
            with contextlib.redirect_stdout(io.StringIO()):
                assert board.main(['--queue',str(queue.root),'stop','3-1','--entry',a['id'],'--reason','cancel fake run'])==0
            result=json.loads(Path(a['result_path']).read_text())
            assert result['outcome']=='host-error' and result['quarantined'] and result['host_stop']['host_retired']
            assert result['host_stop']['board']=={'state':'fel'} and board_stops==['3-1']
            assert idle('3-1') and not board.process_alive(a_identity) and not board.process_alive(a_helper)
            assert board.process_alive(b_identity) and board.process_alive(b_helper) and not idle('3-3')
            assert queue.claim('3-1') is None and queue.job(queued['id'])['state']=='queued'
            assert queue.status()['boards']['3-1']['pause'] and queue.status()['boards']['3-3']['pause'] is None
            passed('host-stop-retires-selected-runner-and-helper-releases-lock-and-preserves-other-port')
            # A stale PID must not signal the real live process bearing that PID.
            with queue.locked() as state:
                next(j for j in state['jobs'] if j['id']==b['id'])['process']=dict(b_identity,start_ticks='stale')
            try:queue.stop('3-3','stale identity fixture',b['id'])
            except ValueError as error:assert 'reused' in str(error)
            else:raise AssertionError('a stale PID was accepted')
            assert board.process_alive(b_identity) and queue.job(b['id'])['state']=='running'
            assert queue.status()['boards']['3-3']['pause']
            passed('host-stop-refuses-stale-identity-and-retains-paused-claim')
            # A real failure and its hardware quarantine survive host retirement.
            with queue.locked() as state:
                next(j for j in state['jobs'] if j['id']==b['id'])['process']=b_identity
            run=Path(b['directory'])/'run';run.mkdir()
            failure={'outcome':'no-return','quarantined':True,'first_failure':{'site':'transport','detail':'fixture failure'}}
            board.save(run/'result.json',failure)
            queue.stop('3-3','retire failed fake runner',b['id'])
            result=json.loads(Path(b['result_path']).read_text())
            assert all(result[key]==value for key,value in failure.items()) and result['host_stop']['host_retired']
            assert idle('3-3') and not board.process_alive(b_helper)
            assert queue.status()['boards']['3-3']['pause']
            passed('host-stop-preserves-failure-quarantine-and-pause')
            # Existing live runners without a dedicated session require inspection.
            queue.resume('3-1')
            assert queue.claim('3-1')['id']==queued['id']
            with queue.locked() as state:
                legacy=board.process_identity(os.getpid())
                next(j for j in state['jobs'] if j['id']==queued['id'])['process']={key:legacy[key] for key in ('pid','start_ticks','state')}
            try:queue.stop('3-1','legacy fixture')
            except ValueError as error:assert 'isolated' in str(error)
            else:raise AssertionError('a legacy ungrouped process was signalled')
            assert queue.job(queued['id'])['state']=='running' and queue.status()['boards']['3-1']['pause']
            passed('host-stop-refuses-live-legacy-process-without-isolated-session')
            # SIGTERM enters the daemon's bounded retirement path, including helpers.
            shutdown=board.Queue(root/'shutdown')
            args=arguments(root,submit=True);args.port='3-3';args.hypothesis='daemon shutdown fixture'
            job=shutdown.submit(args)
            ready=root/'shutdown.ready'
            command=[sys.executable,'-c',code,str(locks['3-3']),str(ready)]
            original_identity=board.process_identity
            interrupted=False
            def interrupt_registration(pid):
                nonlocal interrupted
                current=original_identity(pid)
                if not interrupted and current and current['session']==pid and pid!=os.getpid():
                    interrupted=True
                    wait_until(ready.exists)
                    os.kill(os.getpid(),signal.SIGTERM)
                return current
            with (patch.object(board.Queue, 'serve_pinned', board.Queue.serve),
                  patch.object(board.Queue, 'runner_command', return_value=command),
                  patch.object(board,'process_identity',side_effect=interrupt_registration)):
                try:board.main(['--queue',str(shutdown.root),'serve'])
                except SystemExit as error:assert error.code==143
                else:raise AssertionError('daemon SIGTERM did not exit')
            finished=shutdown.job(job['id'])
            assert finished['state']=='done' and finished['result']['host_stop']['host_retired']
            assert not board.process_alive(finished['process']) and idle('3-3')
            assert shutdown.status()['boards']['3-3']['pause']
            passed('daemon-sigterm-during-child-registration-retires-owned-host-session')
            # A departed leader cannot authorize signalling surviving helpers.
            orphan=board.Queue(root/'orphan')
            args.hypothesis='exited leader fixture';job=orphan.submit(args)
            ready=root/'orphan.ready';go=root/'orphan.exit'
            orphan_code=code.rsplit('time.sleep(600)',1)[0]+'\nwhile not Path(sys.argv[3]).exists():time.sleep(.01)\n'
            command=[sys.executable,'-c',orphan_code,str(locks['3-3']),str(ready),str(go)]
            interrupted=False
            def orphan_shutdown(seconds):
                nonlocal interrupted
                if not interrupted:
                    interrupted=True
                    wait_until(ready.exists)
                    leader=orphan.job(job['id'])['process']
                    go.write_text('exit')
                    wait_until(lambda: not board.process_alive(leader))
                    os.kill(os.getpid(),signal.SIGTERM)
                original_sleep(seconds)
            helper=None
            try:
                with (patch.object(board.Queue, 'serve_pinned', board.Queue.serve),
                      patch.object(board.Queue, 'runner_command', return_value=command),
                      patch.object(board.time,'sleep',side_effect=orphan_shutdown)):
                    try:board.main(['--queue',str(orphan.root),'serve'])
                    except SystemExit as error:assert error.code==143
                    else:raise AssertionError('daemon SIGTERM did not exit')
                helper=board.process_identity(int(ready.read_text()))
                assert helper and board.process_alive(helper) and not idle('3-3')
                assert orphan.job(job['id'])['state']=='running' and orphan.status()['boards']['3-3']['pause']
                orphan.recover()
                assert orphan.job(job['id'])['state']=='running'
                passed('daemon-shutdown-and-recovery-retain-claim-for-exited-leader-with-live-helper')
            finally:
                if helper and board.process_alive(helper):
                    fd=os.pidfd_open(helper['pid'])
                    try:
                        assert board.process_alive(helper)
                        signal.pidfd_send_signal(fd,signal.SIGKILL)
                    finally:os.close(fd)
    finally:
        for child in children:
            if child.poll() is None:
                identity=board.process_identity(child.pid)
                if identity and identity['session']==child.pid:board.retire_process_group(identity)
            child.wait(timeout=3)


def stop_board_cases(out):
    """Queue.stop_board against a modeled port: an OS serving USB0 gets `reboot usb` and the board reaches FEL; a board
    already in FEL gets nothing; an OS that does not answer is recorded as no-return."""
    root=out/'stop-board';root.mkdir()
    queue=board.Queue(root/'queue')
    def model(os_node, fel, answers):
        calls=[]
        class Port:
            def __init__(self,args,evidence,record,guard=None):
                self.args,self.evidence,self.record=args,evidence,record
                self.access=types.SimpleNamespace(discover=self.discover,board_lock=self.board_lock)
            def discover(self,port):
                calls.append(('discover',port))
                if not fel:raise ValueError('no FEL device')
                return '/dev/fel'
            @contextlib.contextmanager
            def board_lock(self,node):
                calls.append(('lock',node))
                try:yield node
                finally:calls.append(('unlock',node))
            def os_node(self):return os_node
            def reclaim_os(self,node,phase):
                calls.append(('reboot usb',node,phase))
                entry={'phase':phase,'node':node};self.record.setdefault('reclaimed',[]).append(entry)
                if not answers:raise board.NoReturn('The OS did not answer `reboot usb`')
                entry['fel_s']=0.7;return '/dev/fel'
            def journal(self):board.save(self.evidence/'run.json',self.record)
        return Port,calls
    backend,calls=model('/dev/os',False,True)
    state=queue.stop_board('3-3',root/'served',backend=backend)
    assert state['state']=='fel' and state['reclaimed']['phase']=='host-stop',state
    assert calls==[('lock','/dev/os'),('reboot usb','/dev/os','host-stop'),('unlock','/dev/os')],calls
    assert json.loads((root/'served/run.json').read_text())['board_stop']==state
    passed('host-stop-sends-reboot-usb-to-a-serving-os-and-waits-for-fel')
    backend,calls=model(None,True,True)
    assert queue.stop_board('3-3',root/'fel',backend=backend)=={'state':'fel'} and calls==[('discover','3-3')]
    passed('host-stop-leaves-a-board-in-fel-alone')
    backend,calls=model('/dev/os',False,False)
    state=queue.stop_board('3-3',root/'silent',backend=backend)
    assert state['state']=='no-return' and 'did not answer' in state['detail'] and ('unlock','/dev/os') in calls,state
    passed('host-stop-records-an-os-that-does-not-answer')


def artifacts(out):
    root=out/'qualification';root.mkdir()
    source=ROOT/'checks/board-runner-probe.S'
    subprocess.run(['/usr/bin/clang-21','--target=aarch64-none-elf','-c',str(source),'-o',str(root/'watchdog-probe.o')],check=True)
    subprocess.run([str(images.CACHE/'host/usr/bin/ld.lld-21'),'-Ttext=0x41000000','--oformat=binary',
                    str(root/'watchdog-probe.o'),'-o',str(root/'watchdog-probe.bin')],check=True)
    image=root/'watchdog-probe.bin'
    board.save(Path(str(image)+'.board.json'),{'schema':'sunstone-board-probe-v1','purpose':'watchdog-reset-diagnostic','image_sha256':images.sha(image),
        'entry':0x41000000,'report_address':0x42000000,'storage_write':False,'operating_points':[],
        'watchdog':{'mode':0x41,'seconds':1}})
    from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
    uc=Uc(UC_ARCH_ARM64,UC_MODE_ARM)
    uc.mem_map(0x41000000,4096);uc.mem_write(0x41000000,image.read_bytes())
    uc.mem_map(board.crumbs.RTC,4096)
    uc.emu_start(0x41000000,0x41000000+len(image.read_bytes()),count=20)
    tag,last=struct.unpack('<2I',uc.mem_read(board.crumbs.RTC+0x100,8))
    assert tag==0x5c0d0001 and last==0x01010000
    decoded=board.crumbs.decode(dict(tag=tag,last=last,time=0,fault=0,esr=0,elr=0,far=0),1)
    assert decoded['this_run'] and decoded['last']['name']=='EL3_ENTRY'
    import zlib
    (root/'hello-expected.bin').write_bytes(struct.pack('<IIQ',zlib.adler32(b'SunstoneOS board control\n'),0,len(b'SunstoneOS board control\n')))
    passed('watchdog-probe-real-instructions-and-control-expectation')


def offline(out,hello):
    """Prepare the real hello ELF for the bench as `check` does: its segments, the FAT32 volume with the named input,
    the version-3 contract with boot_source 2 and the volume, and the launcher."""
    words=images.offline_words()
    assert words,'The state check needs captured board words.'
    root=out/'offline';root.mkdir()
    args=arguments(root,development=True);args.image=hello
    data=root/'data.bin';data.write_bytes(b'SunstoneOS board control\n')
    args.input=[board.input_argument('greeting.txt=%s'%data)]
    plan=images.prepare(args,images.inspect(hello,'cpu-return'),{'words':words},root/'hello')
    assert plan['format']=='generic' and plan['launch']==['exe','0x52000'] and plan['watchdog']['mode']==0x41
    volume=plan['volume'];base,size=volume['base'],volume['bytes']
    assert base%(2<<20)==0 and size%(2<<20)==0 and base+size<=1<<32 and '/input/greeting.txt' in volume['files']
    taken=[(a,a+Path(p).stat().st_size) for a,p in plan['uploads'] if Path(p).name.startswith('segment-')]
    for low,high in taken+[(0x42000000,0x42200000),(0x47000000,0x47400000)]:
        assert high<=base or low>=base+size,('the volume overlaps',hex(low),hex(high))
    uploads={Path(p).name:a for a,p in plan['uploads']}
    assert uploads['volume.bin']==base and uploads['contract.bin']==0x42004000 and uploads['launch.bin']==0x52000
    contract=(root/'hello/contract.bin').read_bytes()
    assert struct.unpack_from('<3Q',contract,8)==(3,224,plan['epoch']) and struct.unpack_from('<3Q',contract,176)==(2,base,size)
    assert not any(contract[80:112]) and not any(contract[120:176]),'the launcher writes the timing and watchdog words'
    # tools/sunstone_ssh.py and tools/lan_peer.py find this run's board by the identity in this file.
    assert json.loads((root/'hello/prepared.json').read_text())=={'epoch':plan['epoch']}
    assert (root/'hello/launch.bin').stat().st_size<=0xc00 and 'credential' not in plan
    passed('real-hello-bench-volume-contract-and-launcher')


def bench_board(model, output_address, ending, status=1, run_seconds=1):
    """The OS side of a bench run (tools/board.py Live.bench, docs/board-runner.md) on MODEL's FEL. From the launch the ROM's
    FEL device is gone. ENDING 'result': the OS serves USB0 (bcdDevice 0100), reports the application's result STATUS and
    keeps running; on the runner's `halt` it halts and then serves its memory, until `reboot usb`: the EL3 stop (status 6, target REBOOT_USB) resets the system 2 s later
    with WDT0 disarmed and GP2 asking for FEL (no card gate). 'late': the OS serves, but no result is ready by the runner's
    limit (the plan's run_seconds). 'silent': the OS never serves USB0 and only the OS's sixteen-second backup watchdog returns it
    after the last renewal at the limit;
    Model('watchdog') leaves that expiry's registers. Returns the USB0 console the runner loads and the list of its
    operations in order. Install it before the runner's owner takes MODEL's process."""
    assert (ending=='silent')==(model.variant=='watchdog'),(ending,model.variant)
    calls=[]
    model.serving=model.halted=False
    fel,process=model.discover,model.process
    node=Path('/MODEL/003/os')
    def discover(port,revision='02b3'):
        if revision==model.OS_REVISION:
            if model.serving:return node
            raise ValueError('found 0')
        if model.serving or model.launched and model.clock<model.reset_at:raise ValueError('found 0')
        return fel(port,revision)
    def launch(command,**kw):
        launched=model.launched
        result=process(command,**kw)
        if model.launched and not launched:
            model.run_end=model.clock+run_seconds
            model.serving=ending!='silent'
            model.reset_at=float('inf') if model.serving else model.run_end+board.crumbs.interval(0xb1)
        return result
    def channel(at):
        assert at==node and model.serving
        calls.append('open')
        return types.SimpleNamespace(close=lambda:calls.append('close'))
    def result_status(channel,deadline):
        if ending=='late':
            model.clock=max(model.clock,model.run_end)    # polled until the run's end
            calls.append('no result')
            return None
        calls.append('result')
        if ending=='unresponsive':raise usb0_console.Unresponsive('injected USB transfer error')
        return status
    def await_halt(channel,address,deadline):
        assert address==output_address and model.halted,'the OS halts only on the runner\'s halt'
        calls.append('halted')
    def read_memory(channel,address,size,deadline):
        assert model.serving and model.halted,'the OS serves memory only once halted'
        calls.append(('read',address,size))
        return bytes(model.memory.get(address+n,0) for n in range(size))
    def run(at,line,seconds):
        assert at==node and model.serving and line in ('halt','reboot usb'),line
        calls.append(line)
        if line=='halt':
            assert 'result' in calls,'the runner halts the OS once its result is ready'
            model.halted=True
            return 0,b''
        model.serving=False
        model.reset_at=model.clock+2
        model.registers.update({board.crumbs.RESET_WORDS['flag']:board.crumbs.FEL_REQUEST,board.crumbs.WDT_MODE:0,
                                board.crumbs.RTC+0x104:board.crumbs.EL3_STOP<<16|board.resident_stop_value(board.OS_STOP_REBOOT_USB)})
        return 0,b''
    model.discover,model.process=discover,launch
    return types.SimpleNamespace(Channel=channel,result_status=result_status,await_halt=await_halt,read_memory=read_memory,
                                 run=run,RESULT_FINISHED=1,RESULT_FAILED=2,Gone=usb0_console.Gone,
                                 Unresponsive=usb0_console.Unresponsive),calls


@contextlib.contextmanager
def bench_console(console):
    """The runner loads the USB0 console by name (images.load); CONSOLE is a list whose first item is the modeled one."""
    real=images.load
    with patch.object(images,'load',lambda name,path:console[0] if name=='board_usb0_console' else real(name,path)):
        yield


def gpu_capture_cases(out, gpu_images):
    """Run the real generic capture over the modeled bench USB0 (bench_board) with exact ELF layouts."""
    require_images = bool(gpu_images)
    return_host=images.load('generic_capture_return_host',ROOT/'apps/os/cpu-return-host.py')
    assert require_images, 'gpu-capture requires --gpu-image for each real ELF under test'
    for index,image in enumerate(gpu_images):
        info=images.inspect(image,'gpu-return')
        geo=info['report_geometry'];gpu=geo['gpu_receipt']
        assert info['generic']
        thermal=geo.get('thermal')
        diagnostic=gpu.get('bisect')
        host=images.load('capture_fixture_host',ROOT/'apps/os/host.py')
        limit=host.FAILURE.size        # the result size of a run that states none (apps/os/host.py run_description)
        variants=['normal','foreign-output','foreign-gpu','short-gpu']
        if thermal:variants+=['foreign-thermal','thermal-unknown','thermal-incomplete']
        if diagnostic:
            variants+=['wrong-diagnostic','normal-for-diagnostic']
        else:
            variants+=['zero-jobs','diagnostic-for-normal']
        for variant in variants:
            root=out/f'gpu-{index}-{variant}';root.mkdir()
            args=arguments(root,development=True);args.image=image;args.kind='gpu-return'
            epoch,generation=1,2
            output=bytearray(56+limit);payload=b'complete'
            struct.pack_into('<7Q',output,0,0x31544c5553455241,1,len(output),epoch,generation,1,len(payload))
            output[56:56+len(payload)]=payload
            if variant=='foreign-output':struct.pack_into('<Q',output,24,epoch+1)
            # The image's fixed record names the record the OS published at admission (apps/os/application.c).
            fixed=published_fixed(PUBLISHED_AT,len(output),epoch,generation)
            version=3 if diagnostic else 1
            jobs=0 if diagnostic else 7
            flags=0 if diagnostic and diagnostic['stage']==1 else 63
            final=(diagnostic['stage']<<32)|diagnostic['limit'] if diagnostic else 960000
            if variant=='wrong-diagnostic':final^=1
            if variant=='normal-for-diagnostic':version,final=1,960000
            if variant=='diagnostic-for-normal':version,final=3,2<<32
            if variant=='zero-jobs':jobs=0
            receipt=struct.pack('<8Q',0x3152475033333741,version,64,
                                epoch+1 if variant=='foreign-gpu' else epoch,generation,jobs,flags,final)
            objects=[(geo['output_address'],fixed),(PUBLISHED_AT,output),(gpu['address'],receipt)]
            if thermal:
                w=bytearray(thermal['window']['bytes']);r=bytearray(thermal['readings']['bytes'])
                # The image holds a table head pointing to the thermal rows in ledger DRAM.
                report=return_host.thermal_capture.report
                head=thermal['window']['members']['first']
                version=2 if head==report.HEADER_BYTES else 1
                struct.pack_into('<4I5Q4I',w,0,report.MAGIC,version,head+report.ROW_BYTES,1,
                                 epoch+1 if variant=='foreign-thermal' else epoch,generation,1,100,200,0,100000,report.ROW_BYTES,1)
                if version==2:struct.pack_into('<Q',w,report.LEGACY_HEADER_BYTES,100)
                for field,value in [('first',0),('collecting',1),('ready',1)]:
                    struct.pack_into('<I',w,thermal['window']['members'][field],value)
                rows=0x70200000
                struct.pack_into('<Q',r,thermal['readings']['members']['rows'],rows)
                for field,value in [('capacity',report.RING_ROWS),('count',1)]:
                    struct.pack_into('<I',r,thermal['readings']['members'][field],value)
                sample=101 if variant=='thermal-incomplete' else 100
                row=struct.pack('<Q5i6I4B',sample,*([50000]*5),*([0]*5),1,31,0,0,0)
                if variant=='thermal-unknown':struct.pack_into('<I',w,thermal['window']['members']['ready'],0)
                objects.extend([(thermal['window']['address'],w),(thermal['readings']['address'],r),(rows,row)])
            model=Model('normal')
            for address,data in objects:model.memory.update({address+n:b for n,b in enumerate(data)})
            console=[bench_board(model,geo['output_address'],'result')[0]]
            class Backend(board.Live):
                def __init__(self,*values):
                    super().__init__(*values,access=model,process=model.process,now=model.now,sleep=model.sleep)
                def dram(self):pass
                def rails(self,phase='rails'):pass
                def prepare(self,info):
                    plan={'epoch':epoch,'generation':generation,'watchdog':{'mode':0xb1},'run_seconds':1,
                            'uploads':[],'launch':['exe','0x52000'],'format':'generic','geometry':geo,'return_host':return_host,
                            'image_ram':return_host.IMAGE_RAM,'input_regions':[]}
                    plan['preserve_regions']=images.preservation_regions(plan)
                    return plan
                def read(self,address,size,path):
                    data=super().read(address,size,path)
                    if variant=='short-gpu' and address==gpu['address']:
                        data=data[:-1];path.write_bytes(data)
                    return data
            with patch.object(board.os,'access',return_value=True),bench_console(console),contextlib.redirect_stdout(io.StringIO()):
                result=board.run_image(args,Backend)
            invalid=variant != 'normal'
            assert result['outcome']==('failure-return' if invalid else 'returned'),(variant,result)
            report=result['return_report']
            assert 'qualification_passed' not in report
            assert result['normal_return'] and not model.lock and not model.quarantined
            assert (root/'run/output-record.bin').read_bytes()==fixed
            assert (root/'run/result-record.bin').read_bytes()==output
            assert (root/'run/gpu-report.bin').exists()
            if thermal:
                assert (root/'run/thermal-window.bin').read_bytes()==w
                assert (root/'run/thermal-readings.bin').read_bytes()==r
            if variant=='foreign-output':
                assert report['output_capture_status']=='malformed' and report['gpu_capture_status']=='decoded'
                assert (root/'run/output.bin').read_bytes()==b''
            else:assert (root/'run/output.bin').read_bytes()==payload
            if not thermal:
                assert report['thermal_capture_status']=='absent'
            elif variant in ('foreign-thermal','thermal-unknown'):
                assert report['thermal_capture_status']=='malformed' and 'thermal_error' in report
            elif variant=='thermal-incomplete':
                assert report['thermal_capture_status']=='decoded' and report['thermal']['classification']=='incomplete'
                assert report['output_capture_status']==report['gpu_capture_status']=='decoded'
                assert report['thermal_error']=='Thermal window is incomplete'
                assert result['first_failure']=={'site':'capture','detail':report['thermal_error']}
            else:
                assert report['thermal']['classification']=='complete'
                assert 'qualification_passed' not in report['thermal']
            if variant=='normal':
                assert report['gpu_capture_status']=='decoded' and 'qualification_passed' not in report['gpu']
                if diagnostic:assert report['gpu']['jobs']==0 and not report['gpu']['completed_gpu_work']
                else:assert report['gpu']['jobs']==7 and report['gpu']['completed_gpu_work']
            passed(f'generic-gpu-{index}-{variant}-bench-captures-raw-records-over-usb0')


def report_cases(out,hello):
    """The three endings of a bench run (tools/board.py Live.bench) on bench_board; with --hello, the real CPU image's kind
    refusals and its capture over the modeled USB0."""
    root=out/'reports';root.mkdir()
    host=images.load('checked_application_host',ROOT/'apps/os/host.py')
    limit=host.FAILURE.size   # the result size of an application that states none (apps/os/host.py run_description)
    output=struct.pack('<7Q',0x31544c5553455241,1,56+limit,1,2,1,8)+b'complete'+bytes(limit-8)
    fixed=published_fixed(PUBLISHED_AT,len(output),1,2)
    address=0x40100000      # the image's fixed result record; the modeled OS serves any address
    def bench(name,ending):
        console=[]
        def setup(model):
            for at,data in ((address,fixed),(PUBLISHED_AT,output)):model.memory.update({at+n:b for n,b in enumerate(data)})
            console[:]=bench_board(model,address,ending)
        with bench_console(console):
            result,model,owner=lifecycle(root/name,'watchdog' if ending=='silent' else 'normal',setup=setup,
                                         bench={'output_address':address,'output_bytes':len(fixed)})
        return result,model,console[1]
    stop=board.resident_stop_value(board.OS_STOP_REBOOT_USB)
    # The application finishes: the result, the runner's `halt`, the records read over USB0, `reboot usb`, then FEL.
    result,model,calls=bench('bench-result','result')
    assert result['outcome']=='returned' and board.result_passed(result),result
    assert calls==['open','result','close','halt','open','halted',('read',address,len(fixed)),('read',PUBLISHED_AT,len(output)),
                   'close','reboot usb'],calls
    assert [entry['phase'] for entry in result['reclaimed']]==['stop'] and result['reclaimed'][0]['fel_s'] is not None
    assert result['breadcrumbs']['last']['value']==stop and result['normal_return']
    assert result['return_report']['output_capture_status']=='decoded'
    assert (root/'bench-result/run/output.bin').read_bytes()==b'complete'
    # The records went over USB0 only: no FEL request names them.
    assert not any(hex(at) in command for command in model.calls for at in (address,PUBLISHED_AT)),model.calls
    passed('bench-result-halt-usb0-read-then-reboot-usb-to-fel')
    # A result that fits the fixed record (an application with no ss_result_bytes, such as hello-compute) is in the
    # fixed record itself: status FINISHED there, and no second read.
    fixed=struct.pack('<7Q',0x31544c5553455241,1,104,1,0,1,8)+b'complete'+bytes(40)
    result,model,calls=bench('bench-result-inline','result')
    assert result['outcome']=='returned' and board.result_passed(result),result
    assert calls==['open','result','close','halt','open','halted',('read',address,len(fixed)),'close','reboot usb'],calls
    assert (root/'bench-result-inline/run/output.bin').read_bytes()==b'complete'
    passed('bench-result-in-the-fixed-record-is-decoded')
    # No result by the runner's limit: the runner stops the serving OS with `reboot usb`; the board came back as asked
    # (an expected reset), but the run did not pass.
    result,model,calls=bench('bench-late','late')
    assert result['outcome']=='watchdog-reset' and not board.result_passed(result) and result['expected_reset'],result
    assert calls==['open','no result','close','reboot usb'],calls
    assert [entry['phase'] for entry in result['reclaimed']]==['limit'] and result['breadcrumbs']['last']['value']==stop
    passed('bench-no-result-by-the-runner-limit-then-reboot-usb')
    # No OS device. A reset from the backup watchdog arrives after the WDT0 interval plus ten seconds.
    result,model,calls=bench('bench-silent','silent')
    assert result['outcome']=='watchdog-reset' and not board.result_passed(result) and not result.get('expected_reset'),result
    assert calls==[] and 'reclaimed' not in result and 'os_s' not in result['bench'],result
    passed('bench-no-os-device-then-backup-watchdog-reset')
    result,model,calls=bench('bench-usb0-error','unresponsive')
    assert calls==['open','result','close'] and model.serving and 'reclaimed' not in result,calls
    assert result['outcome']=='no-return' and result['usb_unresponsive'] and result['quarantined'],result
    passed('bench-usb0-transfer-failure-ends-the-run-without-reclaim')
    with patch.object(images,'capture',side_effect=OSError(errno.EIO,'host capture write failed')):
        result,model,calls=bench('bench-file-error','result')
    assert calls[-1]=='reboot usb' and 'usb_unresponsive' not in result and 'usb0_gone_epoch' not in result,calls
    assert result['reclaimed'][0]['fel_s'] is not None and not board.result_passed(result),result
    passed('bench-host-io-error-still-reclaims-the-serving-os')
    if hello:
        try:images.inspect(hello,'npu')
        except ValueError as error:assert 'NPU kind requires an application that uses the NPU' in str(error),str(error)
        else:raise AssertionError('CPU image relabeled as NPU accepted')
        passed('npu-kind-refuses-image-without-native-npu-service')
        try:images.inspect(hello,'gpu-return')
        except ValueError as error:assert 'GPU kind requires an application that submits GPU work' in str(error)
        else:raise AssertionError('CPU image relabeled as GPU accepted')
        passed('gpu-kind-refuses-image-that-submits-no-gpu-work')
        return_host=images.load('checked_return_host',ROOT/'apps/os/cpu-return-host.py')
        geo=images.inspect(hello,'cpu-return')['report_geometry']
        # Every OS image links the GPU queue's receipt; an application that opens no GPU returns the never-opened receipt
        # (version 2, reason 0, apps/os/gpu-return.py), which the runner's capture admits.
        assert 'gpu_receipt' in geo and 'thermal' not in geo
        untouched=struct.pack('<8Q',0x3152475033333741,2,64,1,2,0,0,0)+bytes(geo['gpu_receipt']['bytes']-64)
        for foreign in (False,True):
            control=root/('cpu-foreign-output' if foreign else 'cpu-normal-output');control.mkdir()
            args=arguments(control,development=True);args.image=hello;args.kind='cpu-return'
            model=Model('normal')
            changed=struct.pack('<7Q',0x31544c5553455241,1,56+limit,2 if foreign else 1,2,1,8)+b'complete'+bytes(limit-8)
            for at,data in [(geo['output_address'],published_fixed(PUBLISHED_AT,len(changed),1,2)),(PUBLISHED_AT,changed),
                            (geo['gpu_receipt']['address'],untouched)]:
                model.memory.update({at+n:b for n,b in enumerate(data)})
            console=bench_board(model,geo['output_address'],'result')
            class Backend(board.Live):
                rail_phases=()
                def __init__(self,*values):
                    super().__init__(*values,access=model,process=model.process,now=model.now,sleep=model.sleep)
                def dram(self):pass
                def rails(self,phase='rails'):self.rail_phases+=(phase,)
                def live_state(self):
                    return {'words':{hex(0x8871000+0x1000*d+o):v for d in range(3)
                                     for o,v in ((0,board.state.BOOT_PLL[d]),(0x1c,board.state.BOOT_MUX[d]))}}
                def prepare(self,info):
                    plan={'epoch':1,'generation':2,'watchdog':{'mode':0xb1},'run_seconds':1,
                          'uploads':[],'launch':['exe','0x52000'],'format':'generic','geometry':geo,'return_host':return_host,
                          'image_ram':return_host.IMAGE_RAM,'input_regions':[]}
                    plan['preserve_regions']=images.preservation_regions(plan)
                    return plan
            owners=[]
            class Recorded(Backend):
                def __init__(self,*values):
                    super().__init__(*values);owners.append(self)
            with patch.object(board.os,'access',return_value=True),bench_console(console),contextlib.redirect_stdout(io.StringIO()):
                result=board.run_image(args,Recorded)
            assert result['outcome']==('failure-return' if foreign else 'returned'),result
            # An OS image: the runner runs the pinned rail helper once, before the launch, and not after the run, whose
            # system reset loses DRAM (tools/board.py run_image).
            assert images.inspect(hello,'cpu-return')['generic']
            assert owners[0].rail_phases==('rails',),owners[0].rail_phases
            report=result['return_report']
            assert report['thermal_capture_status']=='absent'
            assert report['output_capture_status']==('malformed' if foreign else 'decoded')
            assert result['normal_return'] and not model.lock and not model.quarantined
            assert (control/'run/result-record.bin').read_bytes()==changed
            assert (control/'run/output.bin').read_bytes()==(b'' if foreign else b'complete')
            passed('generic-cpu-capture-'+('foreign' if foreign else 'normal'))


def owned_ddr_cases(out):
    for failed in (False,True):
        root=out/('owned-ddr-failure' if failed else 'owned-ddr-success');root.mkdir()
        args=arguments(root)
        build=root/'build';build.mkdir()
        files={}
        for name,size in [('boot0-head.bin',12288),('boot0-body.bin',233472),('ddr-entry.bin',64),('cache-off.bin',40)]:
            path=build/name;path.write_bytes(bytes([size%251])*size)
            files[name]={'size':size,'sha256':images.sha(path)}
        board.save(build/'manifest.json',{'files':files,'clock_point_word':15})
        args.ddr_build=build;args.training_dir=root/'records';args.training_dir.mkdir()
        (args.training_dir/'damaged.bin').write_bytes(b'invalid training record')
        args.fel=root/'fel';args.fel.write_bytes(b'MODEL FEL')
        class DDRModel(Model):
            def process(self,command,**kwargs):
                commands=command[3:];filtered=[];i=0
                while i<len(commands):
                    if commands[i]=='exe':
                        assert self.registers[board.crumbs.WDT_MODE]&1,'Every DRAM helper is host supervised.'
                        assert int(commands[i+1],0) in (0x71000,0x85000)
                        i+=2
                    else:
                        width={'read':4,'write':3,'readl':2,'writel':3,'version':1}[commands[i]]
                        filtered+=commands[i:i+width];i+=width
                return super().process(command[:3]+filtered,**kwargs)
        model=DDRModel('normal')
        model.registers.update({0x08871000:0xf8802600,0x0887101c:0x03010000,
            0x08872000:0xf8802700,0x0887201c:0x03000000,0x08873000:0xf8802600,0x0887301c:0x03010105})
        mailbox=struct.pack('<7I',0x53524444,5,4096,7 if failed else 0,0,0,0)+bytes(100)
        model.memory.update({0x86000+n:b for n,b in enumerate(mailbox)})
        owner=board.Live(args,root,{},access=model,process=model.process,now=model.now,sleep=model.sleep)
        with patch.object(board.os,'access',return_value=True),owner.locked():
            try:owner.dram()
            except board.DramFailure as error:
                assert failed and 'did not succeed' in str(error)
            else:assert not failed
            assert not owner.armed and not owner.failed
        assert not model.quarantined
        assert len(owner.record['dram_record_rejections'])==1 and owner.record['dram_training_record'] is None
        assert json.loads((root/'dram/run.json').read_text())['complete']==(not failed)
        passed('actual-ddr-owner-injection-'+('failure' if failed else 'success'))


def rail_cases(out):
    clocks=[]
    for name,pll,mux,mhz in [('CPU-L',0xf8802600,0x03010000,494),('CPU-B',0xf8802700,0x03000000,1014),('DSU',0xf8802600,0x03010105,494)]:
        for phase in ('before','after'):
            clocks.append(f'{name} {phase} pll={pll:#x} mux={mux:#x} mhz={mhz} pat0=0 pat1=0 lfm=0')
    common='\n'.join(clocks)+'\n'
    supply='SUPPLY dcdc5_uv=1000000 dcdc3_uv=800000 bin=4 dcxo_hz=26000000\n'
    log=common+supply+'VOLT dcdc5_selector=30 dcdc5_uv=800000\n'+board.state.RAIL_COMPLETE+'\n'
    assert images.rail_result((0x534b4552,5,0),log)['dcdc5_uv']==800000
    already=common+supply.replace('dcdc5_uv=1000000','dcdc5_uv=800000')+board.state.RAIL_COMPLETE+'\n'
    assert images.rail_result((0x534b4552,5,0),already)['already_normalized']
    try:images.rail_result((0x534b4552,5,1),already.replace('dcdc3_uv=800000','dcdc3_uv=1000000'))
    except ValueError as error:assert 'refused' in str(error)
    else:raise AssertionError('unsafe rail helper refusal accepted')
    passed('rail-normalization-idempotence-and-unsafe-supply-refusal')
    # A rail-helper run is not inspected, so it has no image facts: it resets, brings up DRAM, runs the pinned helper
    # and returns its rails record. 9f79713d4 read the card-recovery fact from the missing facts and failed at reset.
    result,model,owner=lifecycle(out/'rail-helper-kind','normal',helper=True)
    assert result['outcome']=='returned' and result['first_failure'] is None,result
    assert owner.rail_phases==['rails'] and 'dram' in result['durations'],(owner.rail_phases,result['durations'])
    assert result['return_report']['dcdc3_uv']==800000,result
    passed('rail-helper-kind-runs-the-pinned-helper')
    # (seconds from the arm to the board's return and enumeration, seconds more before the host notices and talks to it).
    # A loaded host delays the second figure only; the countdown runs on the board, so only the first decides.
    timing={'normal':(6,0),'expired':(20,0),'boundary':(14,0),'delayed-disarm':(6,0),'suspend':(6,0),'loaded-host':(2,15)}
    for variant in timing:
        expired=variant in ('expired','boundary','suspend')
        root=out/('rail-'+variant);root.mkdir();args=arguments(root)
        args.rail_helper=root/'pinned-model.bin';args.rail_helper.write_bytes(b'MODEL PINNED HELPER')
        raw=bytearray(16384)
        encoded=log.encode();struct.pack_into('<4Q',raw,0,0x534b4552,5,0,len(encoded));raw[256:256+len(encoded)]=encoded
        class RailModel(Model):
            suspended=0
            def discover(self,port):
                if self.pending:
                    returned,noticed=timing[variant]
                    self.created=self.clock+returned+(20 if variant=='suspend' else 0)       # the kernel's node creation, in the wall clock
                    self.clock+=returned+noticed
                    if variant=='suspend':self.suspended=20
                return super().discover(port)
            def process(self,command,**kwargs):
                if command[3:]==['reset64','0x41000000']:
                    assert self.registers[board.crumbs.WDT_MODE]==0xb1
                    self.pending=True
                    self.memory.update({0x42000000+n:b for n,b in enumerate(raw)})
                    return types.SimpleNamespace(returncode=0,stdout='',stderr='')
                result=super().process(command,**kwargs)
                if variant=='delayed-disarm' and command[3:]==board.crumbs.return_arguments():self.clock+=8
                return result
        model=RailModel('normal')
        model.created=None
        model.registers[0x07090160]=0x10008002
        owner=board.Live(args,root,{},access=model,process=model.process,now=model.now,sleep=model.sleep,
                         elapsed_now=lambda:model.clock+model.suspended,wall_now=lambda:model.clock+model.suspended,
                         instance_created=lambda node:model.created)
        with patch.object(board.state,'RAIL_HELPER_SHA256',images.sha(args.rail_helper)),patch.object(board.os,'access',return_value=True),owner.locked():
            try:owner.rails()
            except ValueError as error:assert expired and 'watchdog' in str(error)
            else:assert not expired
        assert not owner.armed and bool(model.quarantined)==expired
        if expired:assert not (root/'rails/rail-result.bin').exists(),'Never read DRAM after possible WDT expiry.'
        else:assert owner.record['rails']['dcdc5_uv']==800000
        passed('pinned-rail-helper-'+variant)


def removed_cases(out):
    """The hypothesis is the prediction: no expectation option, file or outcome, and no host-code refusal."""
    # --restore-rails went with the post-return restore, which no OS run can reach (its system reset loses DRAM).
    for option in (['--expect','x'],['--expect-result','x'],['--restore-rails'],['--no-restore-rails']):
        parser=argparse.ArgumentParser(exit_on_error=False)
        board.run_options(parser,True)
        try:
            with contextlib.redirect_stderr(io.StringIO()):parser.parse_args(['image.bin','--port','3-1',*option])
        except (SystemExit,argparse.ArgumentError):pass
        else:raise AssertionError(option[0]+' is still accepted')
    assert 'result-mismatch' not in board.OUTCOMES
    assert not any(hasattr(board,name) for name in ('expectation','matches_expectation','validate_expectation','references','verify_references'))
    result,model,owner=lifecycle(out/'recorded-decoder-failure','decoder-failure')
    assert result['outcome']=='returned' and result['decoded']=={'failed':True} and result['decoder_failures']==['native job failed'],result
    assert not (Path(result['evidence_path'])/'expect.json').exists()
    assert result['git_revision']
    passed('no-expectation-option-file-or-outcome')
    # The record names the revision of the source the image ran from and, apart from it, the daemon's own.
    daemon=subprocess.run(['git','-C',str(ROOT),'rev-parse','HEAD'],capture_output=True,text=True).stdout.strip()
    assert result['daemon_git_revision']==daemon and result['git_revision']==daemon and result['git_revision_source']=='daemon-checkout',result
    tree=out/'image-source-tree'
    tree.mkdir()
    for step in (['init','-q'],['config','user.email','x@example.invalid'],['config','user.name','x'],['commit','-q','--allow-empty','-m','image source']):
        subprocess.run(['git','-C',str(tree),*step],check=True,capture_output=True)
    image_head=subprocess.run(['git','-C',str(tree),'rev-parse','HEAD'],capture_output=True,text=True,check=True).stdout.strip()
    assert image_head!=daemon
    from_tree=board.source_revisions(tree)
    assert from_tree=={'git_revision':image_head,'git_revision_source':'host-tree','git_revision_dirty':False,'host_tree_git_revision':image_head,
                       'git_revision_host_tree_mismatch':None,'daemon_git_revision':daemon},from_tree
    (tree/'tracked').write_text('x\n')
    subprocess.run(['git','-C',str(tree),'add','tracked'],check=True,capture_output=True)
    assert board.source_revisions(tree)['git_revision_dirty'] is True
    passed('record-names-the-image-source-revision-and-the-daemon-revision')


def model_branch_runs(runner):
    """Supply a native probe receipt to the real runner in the disposable repository."""
    from functools import partial
    from unittest.mock import Mock
    import board_probe as probe
    runner.port_idle = lambda port: True
    def backend(args, evidence, result):
        owner = Mock(spec=runner.Live)
        owner.args, owner.evidence, owner.record = args, evidence, result
        owner.transfer_dir = evidence
        owner.journal_error, owner.armed = None, None
        owner.locked.return_value = contextlib.nullcontext()
        owner.prepare.side_effect = lambda info: runner.Live.prepare(owner, info)
        def launch(plan):
            (evidence/'at-launch').touch()
            release = Path(os.environ['PROBE_RETURN'])
            while not release.exists():
                time.sleep(.05)
            return 'returned'
        def capture(plan):
            payload = struct.pack('<4I', 10, 20, 30, 40)
            receipt = struct.pack('<16Q', probe.RESULT_MAGIC, 1, 128, plan['epoch'], plan['generation'],
                                  plan['lease'], 0, len(payload), probe.fnv(payload), 7, 0xfe, 24, 48, 0, 0, probe.COMPLETE)
            def read(address, size, path):
                data = {probe.RECEIPT: receipt, plan['marker']['payload_address']: payload}[address]
                assert len(data) == size
                path.write_bytes(data)
                return data
            owner.read.side_effect = read
            return runner.images.capture(owner, plan, args)
        owner.launch.side_effect, owner.capture.side_effect = launch, capture
        return owner
    runner.run_image = partial(runner.run_image, backend=backend)


def daemon_code_cases(out):
    """Check and run a worker's public ABI on the idle-following daemon, with modeled probe bytes."""
    root = (out/'daemon-code').resolve()
    home = root/'home'
    main = home/'git/sunstoneos-worktrees/main'
    main.parent.mkdir(parents=True)
    queue = root/'queue'
    cache = home/'.cache/sunstoneos'
    cache.mkdir(parents=True)
    (cache/'venv').symlink_to(Path(sys.executable).parent.parent, target_is_directory=True)
    env = {**os.environ, 'HOME':str(home), 'SUNSTONE_CACHE':str(cache), 'PROBE_RETURN':str(root/'release'),
           'GIT_AUTHOR_NAME':'fixture', 'GIT_AUTHOR_EMAIL':'fixture@example.invalid',
           'GIT_COMMITTER_NAME':'fixture', 'GIT_COMMITTER_EMAIL':'fixture@example.invalid'}
    def git(tree, *args):
        return subprocess.run(['git', '-C', tree, *args], env=env, text=True, capture_output=True, check=True).stdout.strip()
    git(root, 'clone', '--quiet', '--shared', '--no-checkout', str(ROOT), str(main))
    git(main, 'checkout', '-q', '-B', 'main', git(ROOT, 'rev-parse', 'HEAD'))
    script = main/'tools/board.py'
    entry = "if __name__=='__main__':"
    source = script.read_text()
    assert source.count(entry) == 1
    script.write_text(source.replace(entry, entry + """
    runpy.run_path(str(ROOT/'checks/board-runner.py'))['model_branch_runs'](sys.modules[__name__])"""))
    decoder = Path('apps/model-radio/host.py')
    (main/decoder).parent.mkdir()
    (main/decoder).write_text(r"""from pathlib import Path
import re
import struct

def decode(payload):
    header = Path(__file__).resolve().parents[2] / 'include/sunstone_app.h'
    fields = re.search(r'struct ss_radio_status \{\s*uint32_t ([^;]+);', header.read_text())[1].split(', ')
    return dict(zip(fields, struct.unpack('<4I', payload)))
""")
    git(main, 'add', 'tools/board.py', str(decoder))
    git(main, 'commit', '-qm', 'Model probe reads on both runner revisions')
    started = git(main, 'rev-parse', 'HEAD')
    worker = root/'worker'
    git(main, 'worktree', 'add', '-q', '-b', 'worker', str(worker), 'HEAD')
    sdk = worker/'include/sunstone_app.h'
    original = sdk.read_text()
    initial = 'stage, failed, done, no_device'
    changed = 'stage, failed, no_device, done'
    assert initial in original
    sdk.write_text(original.replace(initial, changed))
    git(worker, 'commit', '-qam', 'Change the application result layout')
    submitted = git(worker, 'rev-parse', 'HEAD')
    image = images.load('branch_probe_fixture', ROOT/'checks/board-usb-class.py').fixture(root, host=False)
    def command(tree, *args):
        return [sys.executable, '-B', str(tree/'tools/board.py'), '--queue', str(queue), *map(str,args)]
    def cli(tree, *args, success=True):
        done = subprocess.run(command(tree, *args), cwd=tree, env=env, capture_output=True, text=True, timeout=60)
        assert (done.returncode == 0) == success, (args, done.stdout, done.stderr)
        return done
    with (root/'daemon.log').open('w') as log:
        daemon = subprocess.Popen(command(main, 'serve'), cwd=main, env=env, stdout=log, stderr=subprocess.STDOUT)
    record = queue/'daemon.json'
    def wait_for(observe):
        deadline = time.monotonic() + 60
        while daemon.poll() is None and time.monotonic() < deadline:
            if observe():
                return
            time.sleep(.05)
        raise AssertionError((daemon.poll(), (root/'daemon.log').read_text(),
                              [p.read_text() for p in queue.glob('entries/*/runner.log')]))
    def revision():
        return json.loads(record.read_text())['started_revision'] if record.is_file() else None
    # --run-seconds passes through both CLIs and the exec into the daemon's runner, and is frozen with the submission.
    common = [image, '--kind','probe', '--port','3-1', '--verify','readback', '--decoder',worker/decoder, '--run-seconds','120']
    submit = ['submit', *common, '--no-wait', '--worker','fixture', '--hypothesis','Decode the four captured words.',
              '--reference','docs/board-runner.md#submit-a-frozen-image-and-hypothesis']
    try:
        wait_for(lambda: revision() == started)
        cli(worker, 'check', *common, '--evidence', root/'checked')
        assert json.loads((root/'checked/admission.json').read_text())['admitted']
        first = Path(cli(worker, *submit).stdout.splitlines()[-1])
        wait_for((first.parent/'at-launch').is_file)

        # Advance the ref while the first child owns the port, then publish a second submission.
        git(main, 'commit', '-q', '--allow-empty', '-m', 'Advance main while a run is active')
        advanced = git(main, 'rev-parse', 'HEAD')
        second = Path(cli(worker, *submit).stdout.splitlines()[-1])
        entry = json.loads((second.parent.parent/'entry.json').read_text())
        assert entry['state'] == 'queued' and entry['session_revision'] == submitted
        assert entry['options']['run_seconds'] == 120, entry['options']
        assert not second.exists() and revision() == started

        # Match the actual pathspecs against tracked files, including the stage-2 glob.
        covered = git(worker, 'ls-files', *board.revisions.policy_paths(main)).splitlines()
        required = {'drivers/storage/a733_storage_fence.c', 'drivers/storage/a733_storage_bounds.c',
                    'include/a733_storage_fence.h', 'apps/os/sd_owner.c', 'apps/os/thermal.c',
                    'drivers/thermal/a733_thermal.c', 'boot/a733/stage2/admission.c',
                    'boot/a733/stage2/loader.c', 'boot/a733/stage2/link.ld'}
        assert required.issubset(covered), required.difference(covered)
        policy = 'tools/cpu-reviewed-points.json'
        points = json.loads((worker/policy).read_text())
        points['points']['cpu-l'][1] += 1
        (worker/policy).write_text(json.dumps(points))
        sdk.write_text(original)
        git(worker, 'commit', '-qam', 'Change a reviewed operating point and advance the worker ABI')
        for args in (['check', *common, '--evidence', root/'refused'], submit):
            refused = cli(worker, *args, success=False)
            assert policy in refused.stderr, refused.stderr
        # A reviewed policy change is admitted by its exact content; any later edit of it is refused again.
        approved = cli(main, 'approve-policy', git(worker, 'rev-parse', 'HEAD'), '--reason', 'Reviewed in the fixture')
        assert policy in approved.stdout, approved.stdout
        cli(worker, 'check', *common, '--evidence', root/'approved')
        points['points']['cpu-l'][1] += 1
        (worker/policy).write_text(json.dumps(points))
        git(worker, 'commit', '-qam', 'Change the reviewed operating point again')
        refused = cli(worker, 'check', *common, '--evidence', root/'edited', success=False)
        assert policy in refused.stderr, refused.stderr
        assert len(list(queue.glob('entries/*/entry.json'))) == 2
        (root/'release').touch()
        wait_for(lambda: revision() == advanced)
        assert json.loads(record.read_text())['pid'] == daemon.pid
        assert advanced[:12] in (root/'daemon.log').read_text()
        for result_path in (first, second):
            result = json.loads(result_path.read_text())
            assert result['outcome'] == 'returned', result
            assert result['decoded'] == {'stage':10,'failed':20,'no_device':30,'done':40}, result
            assert result['host_tree_git_revision'] == submitted and result['daemon_git_revision'] == started
        # The sources are the fixed checkouts, moved in place (the daemon's from started to advanced), not one per commit.
        checkouts = {p.name for p in (queue/'sources').iterdir() if p.is_dir()}
        assert checkouts == {'daemon', 'submit', 'run-3-1'}, checkouts
        assert git(queue/'sources/daemon', 'rev-parse', 'HEAD') == advanced
        passed('sources-are-fixed-checkouts-moved-in-place')
        passed('submitted-ABI-admitted-and-decoded-after-the-worker-branch-advances')
        passed('check-and-submit-take-run-seconds-through-the-daemon-runner')
        passed('policy-path-named-by-check-and-submit')
        passed('approved-policy-content-admitted-and-later-edit-refused')
        passed('daemon-exec-follows-main-after-running-and-queued-children-finish')
    finally:
        (root/'release').touch()
        daemon.terminate()
        daemon.wait(timeout=10)


def replace_image(path,data):
    """Change a queued image as anything outside the runner could: the queued image is a read-only link to the queue's stored
    image (tools/board_image_store.py place), so a change replaces the file rather than writing through it."""
    path=Path(path);temporary=path.with_name(path.name+'.changed');temporary.write_bytes(data);os.replace(temporary,path)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out',type=Path,required=True)
    parser.add_argument('--hello',type=Path)
    parser.add_argument('--card-recovery-image',type=Path,help='Actual RAM-only first-stage RTC recovery ELF.')
    parser.add_argument('--gpu-image',type=Path,action='append',help='Real generic GPU ELF for gpu-capture group; repeat for diagnostic and ordinary images.')
    parser.add_argument('--only',default='transport,resident,card-recovery,queue,queue-integrity,policy,daemon-code,daemon,stop,artifacts,reports,ddr,rails,offline',help='Comma-separated groups to resume.')
    args=parser.parse_args()
    args.out.mkdir(parents=True,exist_ok=False)
    # The board runner's FEL lock, run evidence and scratch go to this check's own directory (checks/gate-slots.py).
    board.CACHE=args.out.resolve()/'board-cache';board.CACHE.mkdir()
    # The fake cache is in a scratch directory, which the gate keeps in RAM: no disk-space guard (tools/host_space.py).
    os.environ['SUNSTONE_HOST_SPACE'] = 'off'
    groups=args.only.split(',')
    if 'transport' in groups:transport_cases(args.out);removed_cases(args.out)
    if 'resident' in groups:resident_cases(args.out);bench_launcher_cases(args.out)
    if 'card-recovery' in groups:card_recovery_cases(args.out,args.card_recovery_image)
    if 'queue' in groups:
        with patch.object(board,'port_idle',return_value=True):queue_cases(args.out)
        with patch.object(board,'port_idle',return_value=True):withdraw_cases(args.out)
        with patch.object(board,'port_idle',return_value=True):reset_release_cases(args.out)
    if 'transport' in groups:development_dram_cases(args.out);reference_cases(args.out);upload_verify_cases(args.out);journal_cases(args.out)
    if 'queue-integrity' in groups:
        with patch.object(board,'port_idle',return_value=True):queue_integrity_cases(args.out)
    if 'policy' in groups:policy_cases(args.out)
    if 'daemon-code' in groups:daemon_code_cases(args.out)
    if 'daemon' in groups:
        with patch.object(board,'port_idle',return_value=True):daemon_cases(args.out)
    if 'stop' in groups:stop_cases(args.out);stop_board_cases(args.out)
    if 'artifacts' in groups:artifacts(args.out)
    if 'reports' in groups:report_cases(args.out,args.hello)
    if 'gpu-capture' in groups:gpu_capture_cases(args.out,args.gpu_image)
    if 'ddr' in groups:owned_ddr_cases(args.out)
    if 'rails' in groups:rail_cases(args.out)
    if args.hello and 'offline' in groups:offline(args.out,args.hello)
    board.save(args.out/'results.json',rows)
    print(f'{len(rows)} checks passed; no device access')


if __name__=='__main__':main()
