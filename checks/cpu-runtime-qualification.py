#!/usr/bin/env python3
"""Execute the linked current-image terminal/cleanup with modeled peripherals.

This tests shutdown integration, not execution of the preceding 32-round
FreeRTOS workload or physical coherence. Completed workload records are input
fixtures. The real SVC/SMC vectors, fault recorder, C cleanup and assembly
restoration run from the supplied ELF. No hardware access occurs.
"""
import argparse
import hashlib
import importlib.util
import json
import re
import struct
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_LR

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('fault_capture', ROOT/'checks/fault-capture.py')
fault = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fault)
Q = lambda n: struct.pack('<Q', n)
EPOCH = 0x73520261024
DEADLINE = 480000000


def scheduler_interrupts():
    """The enable bits the workload holds on each core when the terminal starts: the tick (PPI30) and SGI 0
    (platform/a733/cpu_continue.c), and SGIs 1-3 when publications use reschedule bands (configSS_BAND_SGIS in
    platform/a733-smp-cached/FreeRTOSConfig.h; platform/a733-smp-cached/continue.c enables them). Stage 2 of the bands
    (board entry 1794685533239173548-a5db9331) parked every core in the capture when it disabled only SGI 0 and PPI30."""
    config = (ROOT / 'platform/a733-smp-cached/FreeRTOSConfig.h').read_text()
    bands = re.search(r'^#define configSS_BAND_SGIS 1\b', config, re.M)
    return 1 << 30 | (0xf if bands else 1)

class Model:
    def __init__(self, image):
        self.image = image
        self.s = image.symbols
        self.uc = image.machine()
        # Returning images disarm WDT0 (0x02050000) and keep breadcrumbs in RTC words (0x07090000).
        for a,n in ((0x02050000,0x1000),(0x03400000,0x200000),(0x07050000,0x10000),(0x07090000,0x1000),(0x08000000,0x10000)):
            self.uc.mem_map(a,n)
        self.core = 0
        # The modeled entries start after the EL3 entry code, which sets CNTFRQ_EL0 to the 24 MHz counter rate
        # (platform/a733/cpu_continue.S); the OS's counter conversion reads it (include/a733_counter_time.h).
        self.reg = [dict(scr_el3=0x530, mpidr_el1=0x81000000|(c<<8), currentel=12, cntfrq_el0=24000000,
                         daif=0x3c0, sctlr_el3=0, icc_sre_el3=0,
                         icc_igrpen0_el1=0, icc_igrpen1_el3=0) for c in range(8)]
        self.count = 0
        self.time = 1000
        self.stop = None
        self.parked = set()
        self.cleaned = [set() for _ in range(8)]
        self.postclean = []
        self.writes = []
        self.clean_started = False
        self.corrupt_readback = False
        self.skip_off = False
        self.uc.hook_add(UC_HOOK_CODE,self.code)
        self.uc.hook_add(UC_HOOK_MEM_WRITE,self.write)
        self.uc.hook_add(UC_HOOK_MEM_READ,self.read)
        self.put32(0x03400000,0x30)
        self.put32(0x03400004,3)
        for c in range(8):
            r=0x03460000+c*0x20000
            self.put64(r+8,(c<<40)|(16 if c==7 else 0))
            self.put32(r+0x14,6 if c else 0)
            self.put32(r+0x10400,0x10203040+c)
            self.put32(r+0x1041c,0x50607080+c)
            self.reg[c]['sctlr_el1:s']=0x30d00800
            self.reg[c]['sctlr_el1:ns']=0x30d00800
            self.reg[c]['sp_el1:ns']=0x41f90000+c*4096
            self.reg[c]['sp_el0']=0x41f00000+c*4096
        self.report=self.s['a733_qualification_report']
        # The returning lifetime: the EL3 word (apps/os/admission.c) and the sealed EL1 copy with its ready flag
        # (apps/os/sealed-lifetime.h). Images that branch on neither ignore them.
        if 'a733_smp_lifetime' in self.s:self.put32(self.s['a733_smp_lifetime'],3)
        if 'os_crumb_lifetime' in self.s:
            word=self.s['os_crumb_lifetime']
            self.put32(word-4,1);self.put32(word,3)

    def put32(self,a,v): self.uc.mem_write(a,struct.pack('<I',v))
    def put64(self,a,v): self.uc.mem_write(a,Q(v))
    def u64(self,a): return struct.unpack('<Q',self.uc.mem_read(a,8))[0]
    def u32(self,a): return struct.unpack('<I',self.uc.mem_read(a,4))[0]
    def key(self,name):
        # EL1 translation/context/ICC interface registers have Secure and NS
        # banks. Identification, DAIF and top-level group controls do not.
        banked=('sctlr_el1','tcr_el1','ttbr0_el1','ttbr1_el1','mair_el1','vbar_el1',
                'cpacr_el1','cntkctl_el1','tpidr_el1','icc_sre_el1','icc_ctlr_el1',
                'icc_bpr1_el1','icc_igrpen1_el1','sp_el1','tpidrro_el0')
        return name+(':ns' if self.reg[self.core].get('scr_el3',0)&1 else ':s') if name in banked else name
    def get(self,name):
        if name=='cntpct_el0': self.time+=24; return self.time
        return self.reg[self.core].get(self.key(name),0)
    def set(self,name,v): self.reg[self.core][self.key(name)]=v
    def gpr(self,name):
        if name in ('xzr','wzr'): return 0
        return self.uc.reg_read(fault.REGS[int(name[1:])])
    def advance(self,a): self.uc.reg_write(UC_ARM64_REG_PC,a+4)
    def code(self,uc,a,size,unused):
        if a==fault.SENTINEL:
            self.stop='return';uc.emu_stop();return
        if a==self.s['a733_smp_stop']:
            self.stop='native-retained';uc.emu_stop();return
        self.count+=1
        ins=self.image.insn(uc,a);args=ins.op_str.split(', ')
        if ins.mnemonic=='mrs':
            uc.reg_write(fault.REGS[int(args[0][1:])],self.get(args[1]));self.advance(a)
        elif ins.mnemonic=='msr':
            value=int(args[1][1:],0) if args[1].startswith('#') else self.gpr(args[1])
            if args[0]!='spsel':self.set(args[0],value)
            self.advance(a)
            if args[0]=='rmr_el3':self.stop='rom';uc.emu_stop()
        elif ins.mnemonic in ('dsb','dmb','isb','sev','ic','tlbi'):
            self.advance(a)
        elif ins.mnemonic=='dc':
            assert args[0]=='civac',ins.op_str
            address=self.gpr(args[1]);self.cleaned[self.core].add(address)
            for c in range(8):
                assert self.u64(self.report+688+c*1024+8)==EPOCH,('clean before all captures',c)
                assert self.u64(self.report+688+c*1024+104)==EPOCH,('clean before all drains',c)
            self.clean_started=True;self.advance(a)
        elif ins.mnemonic=='svc':
            self.set('esr_el1',0x56000000|int(args[0][1:],0));self.set('elr_el1',a+4)
            self.set('spsr_el1',0)
            uc.reg_write(UC_ARM64_REG_PC,self.s['a733_cached_el1_vectors']+8*128)
        elif ins.mnemonic=='eret':
            # Only the EL1 vector's breadcrumb SVC returns by ERET in modeled paths.
            uc.reg_write(UC_ARM64_REG_PC,self.get('elr_el1'))
        elif ins.mnemonic=='smc':
            self.set('esr_el3',0x5e000000);self.set('elr_el3',a+4)
            uc.reg_write(UC_ARM64_REG_PC,self.s['a733_cached_el3_vectors']+8*128)
        elif ins.mnemonic in ('wfe','wfi'):
            self.stop='park';self.parked.add(self.core);uc.emu_stop()
    def write(self,uc,access,a,size,value,unused):
        if self.clean_started and 0x41200000<=a<0x42000000:
            self.postclean.append((self.core,a,size,value))
        if 0x03460000<=a<0x03560000:
            r=0x03460000+((a-0x03460000)//0x20000)*0x20000
            offset=a-r
            if offset in (0x10180,0x10280):
                dst=a-0x80;self.put32(dst,self.u32(dst)&~value)
            if offset==0x14 and value==2:self.put32(a,6) # applied after hook in code below
        if a==self.report+688+self.core*1024+40 and value==EPOCH and not self.skip_off:
            self.put32(0x07052008+self.core*0x1000,0)
        self.writes.append((self.core,a,size,value))
    def read(self,uc,access,a,size,value,unused):
        if self.corrupt_readback and self.clean_started and a==0x03460000+3*0x20000+0x1041c:
            self.put32(a,self.u32(a)^1)
    def apply_side_effects(self):
        # Unicorn write hooks run before the store; model completion values
        # are applied between bounded instruction slices.
        for c in range(8):
            r=0x03460000+c*0x20000
            if self.u32(r+0x14)==2:self.put32(r+0x14,6)
    def call(self,c,symbol,args=(),budget=200000):
        self.core=c;self.stop=None
        for i,v in enumerate(args):self.uc.reg_write(fault.REGS[i],v)
        self.uc.reg_write(UC_ARM64_REG_SP,self.s['__a733_smp_boot_stack_top'])
        self.uc.reg_write(UC_ARM64_REG_LR,fault.SENTINEL)
        self.uc.reg_write(UC_ARM64_REG_PC,self.s[symbol])
        for _ in range(budget//64):
            self.uc.emu_start(self.uc.reg_read(UC_ARM64_REG_PC),0,count=64)
            self.apply_side_effects()
            if self.stop:return self.uc.reg_read(fault.REGS[0])
        raise AssertionError(('call budget',symbol,hex(self.uc.reg_read(UC_ARM64_REG_PC))))
    def initialize(self):
        assert self.call(0,'a733_qualification_boot',(EPOCH,DEADLINE))==1
        for c in range(8):assert self.call(c,'a733_qualification_local',(c,EPOCH))==1
        # Model the production table builder's current identity descriptors.
        for i in range(512):
            self.put64(self.s['a733_cached_el3_l2']+i*8,(0x40000000+i*0x200000)|0x725)
            self.put64(self.s['a733_cached_el3_l3']+i*8,(0x42000000+i*4096)|(1<<54)|0x443)
        self.put64(self.s['a733_cached_el3_l2']+128,self.s['a733_cached_el3_l3']|3)
        with open(self.image.path,'rb') as f:
            elf=ELFFile(f)
            arrived=next(x['st_value'] for x in elf.get_section_by_name('.symtab').iter_symbols() if x.name=='arrived')
        contexts=[]
        for c in range(8):
            self.core=c;self.reg[c].update(scr_el3=0x531,sctlr_el3=0x1005,
                ttbr0_el3=self.s['a733_cached_el3_l1'],icc_sre_el3=15,icc_igrpen1_el3=0)
            self.set('tpidr_el1',c);self.set('sctlr_el1',0x30d01805);self.set('tcr_el1',0x80803519)
            self.set('icc_sre_el1',1);self.set('icc_sre_el2',9)
            self.put64(arrived+c*8,EPOCH)
            self.put64(self.s['a733_qualification_idle_completed']+c*8,1)
            self.put64(self.s['a733_qualification_idle_wakes']+c*8,7 if c else 6)
            self.uc.mem_write(self.s['a733_cached_records']+c*128,struct.pack('<3Q',EPOCH,c,3))
            self.uc.mem_write(self.s['a733_smp_core_results']+c*128,struct.pack('<5Q',32,7,2,0,40 if c==0 else 1))
            r=0x03460000+c*0x20000
            self.put32(r+0x14,0);self.put32(r+0x10100,scheduler_interrupts())
            # NS priority0xe0 is Secure0xf0. Every timer now changes PPI30,
            # while its neighboring priority bytes must survive restoration.
            self.put32(r+0x1041c,(self.u32(r+0x1041c)&~0x00ff0000)|0x00f00000)
            self.put32(r+0x10200,scheduler_interrupts())
            if c:self.put32(0x07052008+c*0x1000,8)
            self.uc.reg_write(fault.REGS[0],c)
            self.uc.reg_write(UC_ARM64_REG_SP,self.s['a733_cpu_el1_stacks']+(c+1)*32768)
            self.uc.reg_write(UC_ARM64_REG_PC,self.s['a733_qualification_terminal_el0'])
            contexts.append(self.uc.context_save())
        return contexts
    def execute(self,contexts,missing=None,budget=12000000):
        initial=self.count
        while self.count-initial<budget:
            for c in range(8):
                if c==missing or c in self.parked:continue
                self.core=c;self.stop=None;self.uc.context_restore(contexts[c])
                self.uc.emu_start(self.uc.reg_read(UC_ARM64_REG_PC),0,count=256)
                self.apply_side_effects();contexts[c]=self.uc.context_save()
                if self.stop=='rom':return 'rom'
                if self.stop=='native-retained':self.parked.add(c)
            if len(self.parked)+(missing is not None)==8:return 'retained'
        raise AssertionError(('execution budget',self.count-initial,[hex(self.uc.context_restore(x) or self.uc.reg_read(UC_ARM64_REG_PC)) for x in contexts]))
