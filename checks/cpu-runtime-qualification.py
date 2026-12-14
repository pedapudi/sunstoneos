#!/usr/bin/env python3
"""The unicorn model of an OS image that the linked-code checks build on (checks/os-cpu-return-entry.py,
os-cpu-return-services.py, cpu-npu-integration.py, el3-stop-trace.py, returning-watchdog.py).

It maps the MMIO the OS touches, models system-register reads and writes, routes SVC and SMC to the image's own
vectors and stops at the EL3 stop call (a733_smp_stop). No hardware access occurs. The success terminal and its
qualification report, which this model once executed on all eight cores, went with the ROM return: a returning
session ends with the stop routine (docs/designs/failure-return.md).
"""
import importlib.util
import struct
from pathlib import Path
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_LR

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('fault_capture', ROOT/'checks/fault-capture.py')
fault = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fault)
Q = lambda n: struct.pack('<Q', n)
EPOCH = 0x73520261024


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
        self.writes = []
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
        elif ins.mnemonic in ('dsb','dmb','isb','sev','ic','tlbi','dc'):
            self.advance(a)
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
        if 0x03460000<=a<0x03560000:
            r=0x03460000+((a-0x03460000)//0x20000)*0x20000
            offset=a-r
            if offset in (0x10180,0x10280):
                dst=a-0x80;self.put32(dst,self.u32(dst)&~value)
            if offset==0x14 and value==2:self.put32(a,6) # applied after hook in code below
        self.writes.append((self.core,a,size,value))
    def read(self,uc,access,a,size,value,unused):
        pass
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
