#!/usr/bin/env python3
"""Execute cycle-counter ownership, nested cause hooks and benchmark boundaries."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
from capstone import Cs,CS_ARCH_ARM64,CS_MODE_ARM
from elftools.elf.elffile import ELFFile
from unicorn import UC_HOOK_CODE,UC_HOOK_MEM_READ,UC_HOOK_MEM_WRITE
from unicorn import arm64_const as R
from harness import machine,environment,LLD
ROOT=Path(__file__).resolve().parents[1]
CHECK_INPUTS=['kernel/scheduler/latency_cause.c','kernel/scheduler/latency_cause.h',
              'kernel/scheduler/freertos.c','kernel/scheduler/freertos_control.c',
              'kernel/scheduler/owner.c','runtime/latency_irq.c',
              'checks/scheduler-cause-host','checks/scheduler-pmu-support.c',
              'kernel/scheduler/service_cycles.c','kernel/scheduler/service_cycles.h','checks/service-cycles-support.c',
              'platform/a733-smp-cached/FreeRTOSConfig.h','include/FreeRTOSConfig.h',
              'include/a733_smp_placement.h','include/a733_cpu_power.h','include/sunstone_latency.h']
RETURN,STACK,OUTPUT,SCRATCH=0x47fff000,0x47f00000,0x43010000,0x43000000
CC=1<<31
EVENTS=0x1f
# PMCEID0 advertises the counted events below 0x20 (0x01, 0x03, 0x17); 0x24 and 0x2a are in PMCEID1.
PMCEID0=(1<<0x01)|(1<<0x03)|(1<<0x17)
class Model:
    def __init__(self,image,skip_mask=False,mismatch=False,skip_pair_mask=False):
        with image.open('rb') as f:
            e=ELFFile(f);self.parts=[(p['p_vaddr'],p.data()) for p in e.iter_segments() if p['p_type']=='PT_LOAD']
            self.sym={s.name:s['st_value'] for s in e.get_section_by_name('.symtab').iter_symbols() if s['st_shndx']!='SHN_UNDEF'}
            self.size={s.name:s['st_size'] for s in e.get_section_by_name('.symtab').iter_symbols() if s['st_shndx']!='SHN_UNDEF'}
        self.uc=machine();self.uc.mem_map(0x40000000,0x08000000)
        for p,data in self.parts:
            if data and not 0x40000000<=p<0x48000000:
                low=p&~4095;high=(p+len(data)+4095)&~4095;self.uc.mem_map(low,high-low)
            if data:self.uc.mem_write(p,data)
        self.uc.reg_write(R.UC_ARM64_REG_SP,STACK)
        self.pair_pending=False;self.pair_attempts=0;self.skip_pair_mask=skip_pair_mask
        self.core=0;self.el1=True;self.clock=1000;self.skip_mask=skip_mask;self.mismatch=mismatch
        self.regs={'pmcr_el0':6<<11,'pmccntr_el0':0,'pmcntenset_el0':0,'pmintenset_el1':0,
                   'pmuserenr_el0':0,'pmccfiltr_el0':0,'pmovsclr_el0':0,'daif':0,
                   'pmceid0_el0':PMCEID0,'midr_el1':0x410fd050,
                   **{f'pmevcntr{n}_el0':0 for n in range(5)},'mpidr_el1':0x80000000,'icc_ctlr_el1':0x40,'icc_pmr_el1':0xf0}
        self.sgi_values=[];self.cache={};self.ops=[];self.writes=[];self.measuring=False;self.samples=[];self.violation=None
        self.dis=Cs(CS_ARCH_ARM64,CS_MODE_ARM)
        self.uc.hook_add(UC_HOOK_CODE,self.code);self.uc.hook_add(UC_HOOK_MEM_WRITE,self.write)
    def readq(self,address,n=1):return struct.unpack('<'+'Q'*n,self.uc.mem_read(address,n*8))
    def row(self,core):return self.readq(self.sym['report']+64+core*144,18)
    def write(self,uc,access,address,size,value,unused):
        self.writes.append((uc.reg_read(R.UC_ARM64_REG_PC),address,size,value,self.measuring))
        if self.measuring and address not in [SCRATCH,self.sym['bench_store']]:
            self.violation=('recorder store between benchmark timestamps',hex(address));uc.emu_stop()
    def code(self,uc,pc,size,unused):
        if pc==RETURN:uc.emu_stop();return
        if pc not in self.cache:self.cache[pc]=next(self.dis.disasm(bytes(uc.mem_read(pc,4)),pc))
        i=self.cache[pc];self.ops.append((pc,i.mnemonic,i.op_str));self.clock+=1
        if self.regs['pmcntenset_el0']&CC:self.regs['pmccntr_el0']+=1
        for n in range(5):
            if self.regs['pmcntenset_el0']>>n&1:self.regs[f'pmevcntr{n}_el0']=(self.regs[f'pmevcntr{n}_el0']+1)&0xffffffff
        leaf=self.sym['ss_latency_cause_bench_leaf']<=pc<self.sym['ss_latency_cause_bench_leaf']+self.size['ss_latency_cause_bench_leaf']
        if i.mnemonic=='mrs':
            dst,key=i.op_str.split(', ')
            if key=='tpidrro_el0':value=0x43000000|(self.core<<48)|((1<<56) if self.el1 else 0)
            elif key=='tpidr_el1':assert self.el1;value=self.core
            # CNTKCTL_EL1.EL0VCTEN is set on the board (platform/a733-smp-cached/continue.S).
            elif key=='cntvct_el0':value=self.clock
            elif key=='cntpct_el0':
                if self.pair_pending:
                    self.pair_attempts+=1
                    if not self.regs['daif']&0x80:self.violation=('IRQ skews paired clock endpoint',hex(pc))
                    self.pair_pending=False
                value=self.clock
            elif key=='pmccntr_el0':
                assert self.el1 or self.regs['pmuserenr_el0']&4
                value=self.regs[key]
                if any(self.sym[n]<=pc<self.sym[n]+self.size[n] for n in ['ss_latency_cause_irq_end','ss_latency_cause_tick_end']):self.pair_pending=True
                if leaf:
                    if not self.regs['daif']&0x80:self.violation=('benchmark admits IRQ',hex(pc))
                    self.measuring=not self.measuring;self.samples.append((pc,self.measuring))
            elif key.startswith('pmevcntr') and not self.el1:
                # PMUSERENR_EL0.ER grants EL0 event counter reads (Arm ARM, PMUSERENR_EL0); without it the read traps.
                if not self.regs['pmuserenr_el0']&8:self.violation=('EL0 event read without PMUSERENR.ER',hex(pc));uc.emu_stop();return
                value=self.regs[key]
            else:
                assert self.el1,('privileged read at EL0',key)
                value=self.regs.get(key);assert value is not None,(key,hex(pc))
                if self.mismatch and key=='pmccfiltr_el0':value=1
                if key=='mpidr_el1':value|=self.core<<8
            uc.reg_write(getattr(R,'UC_ARM64_REG_'+dst.upper()),value);uc.reg_write(R.UC_ARM64_REG_PC,pc+4)
        elif i.mnemonic=='msr':
            assert self.el1
            key,src=i.op_str.split(', ')
            value=int(src[1:],0) if src.startswith('#') else (0 if src=='xzr' else uc.reg_read(getattr(R,'UC_ARM64_REG_'+src.upper())))
            if key=='pmcntenset_el0':self.regs[key]|=value
            elif key=='pmcntenclr_el0':self.regs['pmcntenset_el0']&=~value
            elif key=='pmintenclr_el1':self.regs['pmintenset_el1']&=~value
            elif key=='pmovsclr_el0':self.regs[key]&=~value
            elif key.lower()=='daifset':
                pair=any(self.sym[n]<=pc<self.sym[n]+self.size[n] for n in ['ss_latency_cause_irq_end','ss_latency_cause_tick_begin','ss_latency_cause_tick_end'])
                if not((self.skip_mask and leaf) or (self.skip_pair_mask and pair)):self.regs['daif']|=value<<6
            elif key=='icc_sgi1r_el1':self.sgi_values.append(value)
            elif key=='pmcr_el0':
                # P (bit 1) and C (bit 2) reset the counters and read as zero (Arm ARM, PMCR_EL0 field descriptions).
                if value&2:
                    for n in range(5):self.regs[f'pmevcntr{n}_el0']=0
                if value&4:self.regs['pmccntr_el0']=0
                self.regs[key]=value&~6
            else:self.regs[key]=value
            uc.reg_write(R.UC_ARM64_REG_PC,pc+4)
    def call(self,name,*args,allow_violation=False):
        for n,v in enumerate(args):self.uc.reg_write(R.UC_ARM64_REG_X0+n,v&((1<<64)-1))
        self.uc.reg_write(R.UC_ARM64_REG_LR,RETURN)
        self.uc.emu_start(self.sym[name],RETURN,count=1000000)
        if not allow_violation:assert self.violation is None,self.violation
        return self.uc.reg_read(R.UC_ARM64_REG_X0)
    def setup(self):
        self.call('ss_latency_cause_arm');self.call('ss_latency_cause_irq_begin',0,30)
        assert self.call('ss_latency_cause_core_ready',0)==1

def build(out,name,defines,sources,expect_error=None):
    flags=['/usr/bin/clang-21','--target=aarch64-none-elf','-march=armv8.1-a+lse','-mgeneral-regs-only',
           '-ffreestanding','-fno-builtin','-fno-stack-protector','-O2','-g','-Wall','-Wextra','-Werror',
           '-DSUNSTONE_LATENCY_CAUSE=1','-DSUNSTONE_LATENCY=1','-DSUNSTONE_SCHED_LATENCY_TRACE=1',
           *defines,
           '-I'+str(ROOT/'checks/scheduler-cause-host'),'-I'+str(ROOT/'kernel/scheduler'),'-I'+str(ROOT/'include')]
    objects=[]
    for source in sources:
        obj=out/f'{name}-{Path(source).stem}.o';objects.append(obj)
        run=subprocess.run(flags+['-c',str(ROOT/source),'-o',str(obj)],text=True,capture_output=True,env=environment())
        (out/(obj.stem+'.log')).write_text(run.stdout+run.stderr)
        if expect_error:
            assert run.returncode and expect_error in run.stderr,run.stderr
            return
        assert not run.returncode,run.stderr
    image=out/f'{name}.elf'
    subprocess.run([str(LLD),'-Ttext=0x41000000','-Tdata=0x41100000','-Tbss=0x41200000','-e','ss_latency_cause_arm',*map(str,objects),'-o',str(image)],check=True,env=environment())
    return image
# struct ss_wake_seg_report (kernel/scheduler/latency_cause.h), in bytes.
WAKE_CELL,WAKE_SAMPLE,WAKE_CORE,WAKE_TICK=134*8,83*8,857*8,62*8
WAKE_FIRST=64+2*WAKE_CELL
def wake_core(m,c):return m.sym['wake_report']+128+c*WAKE_CORE
def wake_cell(m,c,setting):return wake_core(m,c)+64+setting*WAKE_CELL
def wake_tick_cell(m,n):return m.sym['wake_report']+128+8*WAKE_CORE+n*WAKE_TICK
def wake_chain(m,core,skip=None,nest=False):
    """One wake chain on `core`: interrupt entry and wrapper return, the owner exit points and a service part."""
    m.core=core;m.el1=True
    m.call('ss_latency_cause_irq_begin',core,30)
    if nest:m.call('ss_latency_cause_irq_begin',core,0);m.call('ss_latency_cause_irq_end',core)
    m.call('ss_latency_cause_irq_end',core)
    for point in range(2,8):
        if point==skip:continue
        m.call('ss_wake_seg_point',core,point)
        if point==3:m.call('ss_wake_seg_part_begin',core);m.call('ss_wake_seg_part_end',core,1)
def run_wake(m,core,ready,running,index,setting,deadline=None,**options):
    """The woken task marks its running stamp, then closes its chain (apps/latency/workload.c, wake_worker). A core
    that times itself is due at its release; pass `deadline` for a release that came later than the wake was due."""
    m.call('ss_wake_seg_mark',core,**options)
    return m.call('ss_wake_seg_running',core,ready if deadline is None else deadline,ready,running,index,setting,**options)
def worst(m,core,setting,i):
    """worst[setting][i]: deadline, release, entry, running, index."""
    return m.readq(wake_core(m,core)+WAKE_FIRST+(1+3*setting+i)*WAKE_SAMPLE,5)
# The tear: the woken task copies its linked chain with interrupts open (ss_wake_seg_running), and an interrupt on its
# core restarts the current chain at point 0. TEAR_GUARD is the reader without its generation check.
TEAR_GUARD=('        torn=__atomic_load_n(&w->generation,__ATOMIC_RELAXED)!=generation;\n',
            '        torn=false;(void)generation;\n')
CHAIN_STATE=752  # sizeof(struct chain_state), the copy's length
def torn_run(image,tears,fire=True):
    """A completed chain on CPU1, then its woken task's running call with `tears` interrupts on CPU1, each between the
    task's link test and the end of one copy: at the copy's first read past the chain's stage and stamps, the chain
    memory becomes what the real interrupt path leaves (each state computed beforehand with ss_latency_cause_irq_begin
    and ss_latency_cause_irq_end, then the completed chain put back). With fire False the states are computed and never
    written, which gives the untorn run the same instructions before its running call. Returns the model and CPU1's
    report core."""
    m=Model(image);m.setup();m.call('ss_latency_cause_irq_end',0);m.core=1
    m.call('ss_latency_cause_irq_begin',1,30);m.call('ss_latency_cause_irq_end',1)
    ready=m.clock;wake_chain(m,1)
    base=m.sym['chain']+m.size['chain']//8;size=m.size['chain']//8
    completed=bytes(m.uc.mem_read(base,size));states=[]
    for _ in range(tears):
        m.call('ss_latency_cause_irq_begin',1,0);m.call('ss_latency_cause_irq_end',1);states.append(bytes(m.uc.mem_read(base,size)))
    m.uc.mem_write(base,completed);m.el1=False
    pending={'armed':False}
    def copy_entry(uc,pc,size_,unused):
        if fire and states:pending['armed']=True
    def read(uc,access,address,size_,value,unused):
        if pending['armed'] and base+32<=address<base+2*CHAIN_STATE:
            uc.mem_write(base,states.pop(0));pending['armed']=False
    m.uc.hook_add(UC_HOOK_CODE,copy_entry,begin=m.sym['memcpy'],end=m.sym['memcpy'])
    m.uc.hook_add(UC_HOOK_MEM_READ,read,begin=base,end=base+size-1)
    m.call('ss_wake_seg_mark',1);m.call('ss_wake_seg_running',1,ready,ready,m.clock+10,1,1)
    assert not fire or not states,('interrupts left over',len(states))
    return m,m.readq(wake_core(m,1),5)
def tear_cases(image,mutant,results):
    untorn,plain=torn_run(image,1,fire=False)
    m,core=torn_run(image,1)
    # The chain copied after the interrupt is the completed one, now held: its sample equals the untorn run's.
    x=m.readq(wake_core(m,1)+WAKE_FIRST+4*WAKE_SAMPLE,83);y=untorn.readq(wake_core(untorn,1)+WAKE_FIRST+4*WAKE_SAMPLE,83)
    assert core[:4]==(1,0,0,1) and plain[:4]==(1,0,0,0) and x[4]==y[4]|1<<32 and x[:4]==y[:4] and x[5:]==y[5:],(core,plain)
    results.append('an interrupt on the woken core during the chain copy makes the task copy again and file the completed chain, '
                   'now held, with the values of an untorn copy')
    m,core=torn_run(image,4)
    cell=m.readq(wake_cell(m,1,1),1)[0]
    assert core[:4]==(0,0,0,0) and core[4]>>32==1 and not core[4]>>10&1 and cell==0,core
    results.append('a wake torn in every one of its four copies is counted torn, neither linked nor unlinked, and files nothing')
    m,core=torn_run(mutant,1)
    x=m.readq(wake_core(m,1)+WAKE_FIRST+4*WAKE_SAMPLE,83)
    assert x[5:]!=y[5:],'the reader without its generation check filed an untorn sample'
    results.append('without the generation check the same interrupt files a torn sample (mutant)')
def wake_cases(image,results):
    m=Model(image);m.setup();assert m.row(0)[4]==12
    m.call('ss_latency_cause_irq_end',0)
    # A remote wake: CPU1's chain starts at the interrupt after the release.
    m.core=1;m.call('ss_latency_cause_irq_begin',1,30);assert m.call('ss_latency_cause_core_ready',1);m.call('ss_latency_cause_irq_end',1)
    ready=m.clock;wake_chain(m,1);m.el1=False
    run_wake(m,1,ready,m.clock+10,0,1)
    assert m.readq(wake_core(m,1),3)==(1,0,0)
    first=m.readq(wake_core(m,1)+WAKE_FIRST,5)
    assert first[0]==first[1]==ready and ready<=first[2]<=first[3] and first[4]==0 and m.readq(wake_cell(m,1,1),1)[0]==0
    ready=m.clock;wake_chain(m,1,nest=True);m.el1=False
    run_wake(m,1,ready,m.clock+10,1,1)
    assert m.readq(wake_core(m,1),3)==(2,0,1)
    cell=m.readq(wake_cell(m,1,1),4+13*6)
    segments=[cell[4+k*6] for k in range(8)];part=cell[4+8*6+6]
    assert cell[0]==1 and cell[1]>0 and cell[3]==cell[2] and all(segments[:7]) and 0<part<segments[3],cell
    assert worst(m,1,1,0)[4]==1|1<<33
    results.append('a remote wake chain from interrupt entry to the running task files its segments and service part; the first busy wake is kept apart; nesting is counted')
    ready=m.clock;wake_chain(m,1,skip=3);m.el1=False
    run_wake(m,1,ready,m.clock+10,2,1)
    wake_chain(m,1);ready=m.clock+1;m.el1=False
    run_wake(m,1,ready,m.clock+10,3,1)
    assert m.readq(wake_core(m,1),3)==(2,2,1) and m.readq(wake_cell(m,1,1),1)[0]==1
    results.append('a remote chain with a missing point, or one whose interrupt began before the release, is counted unlinked')
    # An interrupt between the switch and running (the model's first busy wake on CPU0 met one) keeps the completed chain.
    def interrupt_without_switch(m,core):
        m.el1=True;m.call('ss_latency_cause_irq_begin',core,0);m.call('ss_latency_cause_irq_end',core)
        for point in range(2,6):m.call('ss_wake_seg_point',core,point)
    ready=m.clock;wake_chain(m,1);interrupt_without_switch(m,1);m.el1=False
    run_wake(m,1,ready,m.clock+10,4,1)
    core=m.readq(wake_core(m,1),4)
    assert core[:2]==(3,2) and core[3]==1 and m.readq(wake_cell(m,1,1),1)[0]==2,core
    results.append('a completed chain links through a later interrupt that switched nothing, and is counted interrupted')
    wake_chain(m,1);m.el1=False;run_wake(m,1,0,m.clock+10,5,1)
    ready=m.clock;interrupt_without_switch(m,1);m.el1=False
    run_wake(m,1,ready,m.clock+10,6,1)
    assert m.readq(wake_core(m,1),4)[:2]==(4,3)
    m.core=0;m.el1=True;m.call('ss_latency_cause_irq_begin',0,30);m.call('ss_latency_cause_irq_end',0)
    for point in range(2,8):m.call('ss_wake_seg_point',0,point)
    ready=m.clock;interrupt_without_switch(m,0);m.el1=False
    run_wake(m,0,ready,m.clock+10,7,1)
    assert m.readq(wake_core(m,0),4)[:2]==(0,1)
    results.append('a completed chain is consumed by its running task, and one that switched before the release cannot link')
    # CPU0 releases its own task inside the tick interrupt that starts its chain (apps/latency/workload.c, ss_latency_tick_hook).
    m.core=0;m.el1=True;m.call('ss_latency_cause_irq_begin',0,30);ready=m.clock
    m.call('ss_latency_cause_irq_end',0)
    for point in range(2,8):m.call('ss_wake_seg_point',0,point)
    m.el1=False;run_wake(m,0,0,m.clock+10,0,1)
    run_wake(m,0,ready,m.clock+10,1,1)
    wake_chain(m,0);m.el1=False;run_wake(m,0,ready,m.clock+10,2,1)
    assert m.readq(wake_core(m,0),3)==(0,4,0) and m.readq(wake_cell(m,0,1),2)==(0,0)
    # CPU0's deadline is its tick's compare value, before the chain; a deadline inside the chain cannot link.
    due=m.clock;m.core=0;m.el1=True;m.call('ss_latency_cause_irq_begin',0,30);ready=m.clock;m.call('ss_latency_cause_irq_end',0)
    for point in range(2,8):m.call('ss_wake_seg_point',0,point)
    m.el1=False;run_wake(m,0,ready,m.clock+10,1,1)
    assert m.readq(wake_core(m,0),3)==(0,5,0)
    m.core=0;m.el1=True;m.call('ss_latency_cause_irq_begin',0,30);ready=m.clock;m.call('ss_latency_cause_irq_end',0)
    for point in range(2,8):m.call('ss_wake_seg_point',0,point)
    m.el1=False;running=m.clock+10;run_wake(m,0,ready,running,1,1,deadline=due)
    x=worst(m,0,1,0);cell=m.readq(wake_cell(m,0,1),4)
    assert m.readq(wake_core(m,0),3)==(1,5,0) and x[:2]==(due,ready) and x[0]<=x[2]<=x[1]
    assert cell==(1,x[2]-due,running-due,running-ready),(cell,x)
    results.append("CPU0's own wake links only when its release falls inside the tick chain and its deadline before it; "
                   "its time before entry runs from the deadline")
    bad=Model(image);bad.setup();bad.call('ss_latency_cause_irq_end',0);bad.core=1
    bad.call('ss_latency_cause_irq_begin',1,30);bad.call('ss_latency_cause_irq_end',1);wake_chain(bad,1);bad.el1=False
    bad.regs['pmuserenr_el0']=4;run_wake(bad,1,0,bad.clock+10,1,1,allow_violation=True)
    assert bad.violation and bad.violation[0]=='EL0 event read without PMUSERENR.ER'
    results.append('the woken task reads event counters at EL0 only with PMUSERENR.ER, which the wake build sets')
    m=Model(image);m.setup()
    for tick in range(3):
        m.call('ss_latency_cause_tick_begin')
        for target in range(8):
            m.call('ss_latency_cause_release_begin',target,1);m.call('ss_latency_cause_release_end',target)
            m.call('ss_latency_cause_state_begin',target);m.call('ss_latency_cause_state_end',target,1,10,20,1)
        m.call('ss_latency_cause_tick_end')
    filed=[m.readq(wake_tick_cell(m,n),4) for n in range(4)]
    assert [x[0] for x in filed]==[0,3,1,1] and filed[1][1]==sum(x[1] for x in filed[1:2]) and filed[2][1]>0
    releases=m.readq(wake_tick_cell(m,1)+14*8,8);assert all(releases)
    assert filed[2][1]+filed[3][1]<=filed[1][1]
    results.append('busy complete ticks are filed by band setting with their releases, and the first and second are kept apart')
    m.el1=False;assert not m.call('ss_wake_seg_snapshot',OUTPUT)
    for c in range(8):m.core=c;m.call('ss_latency_cause_freeze',c)
    assert m.call('ss_wake_seg_snapshot',OUTPUT)
    assert m.readq(OUTPUT,10)==(0x5353574b53454731,4,56960,8,9,5,0,1,0xff,0xff)
    results.append('the wake snapshot waits for every core to freeze and names its layout, release mask and scan mask')
    # The last segment ends at the woken task's mark, not after its bookkeeping (stage 3 counted the bookkeeping).
    m=Model(image);m.setup();m.call('ss_latency_cause_irq_end',0);m.core=1
    ready=m.clock;wake_chain(m,1);m.el1=False
    m.call('ss_wake_seg_mark',1);marked=m.regs['pmccntr_el0'];m.regs['pmccntr_el0']+=1000000
    m.call('ss_wake_seg_running',1,ready,ready,m.clock+10,0,1)
    first=m.readq(wake_core(m,1)+WAKE_FIRST,5+13*6)
    last=first[5+7*6]
    assert m.readq(wake_core(m,1),1)[0]==1 and 0<last<1000000,last
    m.call('ss_wake_seg_running',1,ready,ready,m.clock+10,1,1)
    assert m.readq(wake_core(m,1),2)==(1,1)
    results.append('the last wake segment ends at the running mark, and a running call without a mark is unlinked')
    # Version 3: a released core's wake runs from CPU0's deadline; the cell ranks each span and keeps the worst three wakes.
    m=Model(image);m.setup();m.call('ss_latency_cause_irq_end',0);m.core=4
    m.call('ss_latency_cause_irq_begin',4,30);m.call('ss_latency_cause_irq_end',4)
    due=m.clock;m.clock+=50;ready=m.clock;wake_chain(m,4);m.el1=False
    run_wake(m,4,ready,m.clock+10,1,1,deadline=ready+1)
    assert m.readq(wake_core(m,4),2)==(0,1)
    results.append('a wake whose deadline follows its release is counted unlinked')
    lengths=[]
    for index,(late,stall) in enumerate([(30,4000),(10,9000),(70,1000),(20,6000),(40,2000)],start=2):
        due=m.clock;m.clock+=late;ready=m.clock;wake_chain(m,4)
        m.regs['pmccntr_el0']+=stall;m.el1=False;running=m.clock+10
        run_wake(m,4,ready,running,index,1,deadline=due);lengths.append(running-due)
    cell=m.readq(wake_cell(m,4,1),4)
    ranks=m.readq(wake_cell(m,4,1)+(4+13*6)*8,13*4);top,least=ranks[:13*3],ranks[13*3:]
    last=[top[7*3+i] for i in range(3)]
    assert cell[0]==5 and cell[2]==sum(lengths) and cell[3]<cell[2] and cell[1]>0,cell
    assert last[0]>=last[1]>=last[2] and last[0]-last[1]>=2900 and least[7]<=last[2] and least[7]+5000<last[0],(last,least[7])
    assert all(top[k*3]>=top[k*3+1]>=top[k*3+2]>0 and 0<least[k]<=top[k*3+2] for k in [*range(8),9]),ranks
    kept=[worst(m,4,1,i) for i in range(3)]
    assert [x[3]-x[0] for x in kept]==sorted(lengths,reverse=True)[:3] and all(x[0]<x[1]<=x[2]<=x[3] for x in kept),kept
    assert worst(m,4,0,0)==(0,0,0,0,0)
    results.append("a released core's wake runs from the deadline before its release; each span keeps its three largest "
                   "and smallest cycles, and each setting its three longest wakes from the deadline, longest first")
    # A local timer arm: an empty bracket is subtracted, and only an armed EL1 core counts.
    m=Model(image);m.setup();m.call('ss_latency_cause_irq_end',0);m.core=3
    m.call('ss_latency_cause_irq_begin',3,30);m.call('ss_latency_cause_irq_end',3)
    stamp=SCRATCH+0x100
    m.call('ss_wake_seg_arm_begin',3,stamp);begin=m.readq(stamp,2);m.regs['pmccntr_el0']+=500
    m.call('ss_wake_seg_arm_end',3,stamp)
    arms=m.readq(wake_core(m,3)+40,3)
    assert begin[0]<begin[1] and arms[0]==1 and 500<=arms[1]<600 and arms[2]==arms[1],(begin,arms)
    m.el1=False;m.call('ss_wake_seg_arm_begin',3,stamp);assert m.readq(stamp,2)==(0,0)
    m.call('ss_wake_seg_arm_end',3,stamp);assert m.readq(wake_core(m,3)+40,1)[0]==1
    results.append('a timer arm counts its cycles net of an empty bracket, and EL0 takes no stamps')

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True);a=p.parse_args()
    out=a.output.resolve();out.mkdir(parents=True,exist_ok=True)
    image=build(out,'cause',['-DSUNSTONE_LATENCY_SERVICE_CYCLES=1'],
                ('kernel/scheduler/latency_cause.c','checks/scheduler-pmu-support.c',
                 'kernel/scheduler/service_cycles.c','checks/service-cycles-support.c'))
    wake_image=build(out,'wake',['-DSUNSTONE_LATENCY_WAKE_SEGMENTS=1'],
                     ('kernel/scheduler/latency_cause.c','checks/scheduler-pmu-support.c'))
    local_image=build(out,'local',['-DSUNSTONE_LATENCY_WAKE_SEGMENTS=1','-DSUNSTONE_LATENCY_RELEASE_MASK=0x11u'],
                      ('kernel/scheduler/latency_cause.c','checks/scheduler-pmu-support.c'))
    results=[]
    generic_image=build(out,'cause-generic',['-DSS_CAUSE_HOST_GENERIC_SGI=1','-DSUNSTONE_LATENCY_MODEL=1'],
                        ('kernel/scheduler/latency_cause.c','checks/scheduler-pmu-support.c'))
    build(out,'missing-native',['-DSS_CAUSE_HOST_GENERIC_SGI=1'],('kernel/scheduler/latency_cause.c',),
          expect_error='requires the native platform SGI encoding')
    for actual,expected in ((image,0x10001),(generic_image,2)):
        m=Model(actual);m.setup();m.call('ss_latency_cause_bench_request')
        # Skip the seven cases preceding the first SGI sample.
        m.uc.mem_write(m.sym['report']+6016+88,struct.pack('<15Q',*([64]*7+[0]*8)))
        m.call('ss_latency_cause_tick_begin');m.call('ss_latency_cause_tick_end')
        assert m.sgi_values==[expected],(str(actual),m.sgi_values,expected)
    results.append('benchmark CPU1 SGI uses native Aff1 value 0x10001 or model target-list value 2; missing native encoding fails compilation')
    m=Model(image);m.call('ss_latency_cause_irq_begin',0,30);assert not m.call('ss_latency_cause_core_ready',0)
    m.call('ss_latency_cause_arm');m.el1=False;before=len(m.ops);m.call('ss_latency_cause_irq_begin',0,30)
    assert not any(i[1]=='mrs' and i[2].split(', ')[1] not in ['tpidrro_el0'] for i in m.ops[before:])
    m.el1=True;m.call('ss_latency_cause_irq_begin',1,30);assert not m.call('ss_latency_cause_core_ready',1)
    results.append('unarmed, EL0 and wrong-core IRQs cannot configure a PMU')
    m=Model(image);m.setup();assert m.row(0)[3]&0x4f==0x41 and m.row(0)[4]==4 and m.row(0)[6]==CC|EVENTS
    cc=m.regs['pmccntr_el0'];m.call('ss_latency_cause_irq_end',0);m.call('ss_latency_cause_irq_begin',0,30)
    assert m.regs['pmccntr_el0']>cc
    m=Model(image,mismatch=True)
    m.call('ss_latency_cause_arm');m.call('ss_latency_cause_irq_begin',0,30)
    assert not m.call('ss_latency_cause_core_ready',0) and m.row(0)[0]==4
    results.append('CR-only EL0 access, 64-bit full-rate free-running CC and mismatch rejection')
    m=Model(image);m.setup();m.call('ss_latency_cause_tick_begin');m.call('ss_latency_cause_release_begin',2,0)
    m.call('ss_latency_cause_sgi_begin',2);m.call('ss_latency_cause_sgi_begin',2);m.call('ss_latency_cause_sgi_sent',2)
    m.call('ss_latency_cause_sgi_end',2);m.call('ss_latency_cause_sgi_end',2)
    m.call('ss_latency_cause_mask_tail_begin');m.call('ss_latency_cause_mask_tail_end');m.call('ss_latency_cause_release_end',2)
    m.call('ss_latency_cause_release_begin',3,0);m.call('ss_latency_cause_irq_begin',0,0)
    m.call('ss_latency_cause_release_begin',3,0);m.call('ss_latency_cause_release_end',3)
    m.call('ss_latency_cause_sgi_begin',4);m.call('ss_latency_cause_sgi_sent',4);m.call('ss_latency_cause_sgi_end',4)
    m.call('ss_latency_cause_irq_end',0);m.call('ss_latency_cause_release_end',3)
    for target in range(8):
        if target not in [2,3]:
            m.call('ss_latency_cause_release_begin',target,0);m.call('ss_latency_cause_release_end',target)
        m.call('ss_latency_cause_state_begin',target);m.call('ss_latency_cause_state_end',target,1,10,20,1)
    m.call('ss_latency_cause_tick_end')
    tick=m.readq(m.sym['report']+5056,8);assert tick[5]==255 and tick[6]==255 and tick[7]==1,tick
    assert m.readq(m.sym['report']+1216+2*32,4)[0]==1
    assert m.readq(m.sym['report']+1216+4*32,4)[0]==1
    assert m.readq(m.sym['report']+3264+2*112,14)[12]>0
    previous_tick=m.readq(m.sym['report']+5056,120)
    m.call('ss_latency_cause_tick_begin');m.call('ss_latency_cause_tick_end')
    assert m.readq(m.sym['report']+5056,120)==previous_tick
    results.append('nested same-target child cannot close parent; SGIs and mask tail separated; partial tick cannot replace all-eight maximum')
    m=Model(image);m.setup();boundaries=[]
    for case in range(15):
        start=len(m.ops);m.samples=[];m.writes=[]
        value=m.call('ss_latency_cause_bench_leaf',case,SCRATCH,0x10001,0xf0)
        assert value>0 and len(m.samples)==2 and not m.measuring and not m.regs['daif']&0x80
        body=[x for x in m.ops[start:] if m.samples[0][0]<x[0]<m.samples[1][0]]
        stores=[x for x in m.writes if x[4]]
        assert len(stores)==(1 if case in [4,5,6] else 0)
        if case in [7,8,9,11,12,13]:assert any(x[1]=='msr' and x[2].startswith('icc_sgi1r') for x in body)
        if case in [8,9]:
            sgi=next(n for n,x in enumerate(body) if x[1]=='msr');dsb=next(n for n,x in enumerate(body) if x[1]=='dsb')
            assert not any(x[1]=='isb' for x in body[sgi+1:dsb])
        if case in [12,13]:
            sgi=next(n for n,x in enumerate(body) if x[1]=='msr');dsb=next(n for n,x in enumerate(body) if x[1]=='dsb')
            assert any(x[1]=='isb' for x in body[sgi+1:dsb])
        boundaries.append({'case':case,'begin_pc':hex(m.samples[0][0]),'end_pc':hex(m.samples[1][0]),'cycles_model':value,'stores_in_body':len(stores)})
    results.append('all 15 leaf bodies retain register timestamps; only declared Normal-store arms write between them')
    bad=Model(image,skip_mask=True);bad.setup();bad.call('ss_latency_cause_bench_leaf',8,SCRATCH,0x10001,0xf0,allow_violation=True)
    assert bad.violation and bad.violation[0]=='benchmark admits IRQ'
    results.append('omitting benchmark DAIF mask fails forced IRQ negative')
    m=Model(image);m.setup();m.call('ss_latency_cause_irq_end',0);assert m.pair_attempts and not m.regs['daif']&0x80
    bad=Model(image,skip_pair_mask=True);bad.setup();bad.call('ss_latency_cause_irq_end',0,allow_violation=True)
    assert bad.violation and bad.violation[0]=='IRQ skews paired clock endpoint'
    control=(ROOT/'kernel/scheduler/freertos_control.c').read_text()
    selfbody=control.split('bool ss_control_suspend_current(',1)[1].split('bool ss_control_resume_isr',1)[0]
    assert 'ss_latency_cause_sgi_' not in selfbody
    results.append('paired CC/time endpoints exclude IRQ skew; unmasked self publication has no per-core scope')
    m=Model(image);m.setup();m.call('ss_latency_cause_bench_request');wait_tested=False
    bench=m.sym['report']+6016
    for iteration in range(970):
        if m.call('ss_latency_cause_bench_done'):break
        m.call('ss_latency_cause_tick_begin');m.call('ss_latency_cause_tick_end')
        prefix=m.readq(bench,11)
        if prefix[6]:
            if not wait_tested:
                before=m.readq(bench+88,15)
                m.call('ss_latency_cause_tick_begin');m.call('ss_latency_cause_tick_end')
                assert m.readq(bench+88,15)==before and m.readq(bench,11)[5]>0
                wait_tested=True
            ack=m.sym['report']+64+144+13*8
            m.uc.mem_write(ack,struct.pack('<Q',m.readq(ack)[0]+1))
    assert m.call('ss_latency_cause_bench_done') and wait_tested
    prefix=m.readq(bench,11)
    assert prefix[3:5]==(384,384) and prefix[6]==0 and prefix[7]==64 and 0<prefix[8]<=prefix[9]<=prefix[10],prefix
    assert m.readq(bench+88,15)==(64,)*15
    results.append('960 quiet samples, 384 SGI acknowledgments, no sample while pending, and real empty C-hook calibration')
    m=Model(image);m.setup();m.el1=False
    assert not m.call('ss_latency_cause_snapshot',OUTPUT,17328)
    assert m.readq(OUTPUT,8)[7]==2
    m.call('ss_latency_cause_freeze',1);assert m.call('ss_latency_cause_core_ready',0)
    for c in range(8):m.core=c;m.call('ss_latency_cause_freeze',c)
    dsu=[v for c in range(8) for v in (1,0x41,0x200a,0,c,0x73,0x48,0,0,0,int(c<4),int(c<4),0x1e*(c==0),0x1e*(c==0))]
    m.uc.mem_write(m.sym['ss_latency_cause_dsu_boot'],struct.pack('<112Q',*dsu))
    assert m.call('ss_latency_cause_snapshot',OUTPUT,17328)==1
    assert m.readq(OUTPUT,8)[:7]==(0x5353434155534531,4,17328,8,2,15,64)
    assert m.readq(OUTPUT+17328-112*8,112)==tuple(dsu)
    results.append('EL0-safe own-core freeze, wrong-core rejection and all-core snapshot acknowledgments')
    # Service cycle spans (kernel/scheduler/service_cycles.c). Tasks call the drain at EL0, where the cycle counter is
    # readable only after the cause build configured that CPU; the board trapped such a read (entry 1794644402407062582-0b1d2013).
    def busy_cells(m,kind):
        base=m.sym['service_report']+128+((1*8+0)*2+kind)*2*464
        return m.readq(base,1)[0]+m.readq(base+464,1)[0]
    def bounds(m):m.uc.mem_write(m.sym['ss_service_cycles_test_bounds'],struct.pack('<6Q',0,500,500,600,600,0))
    m=Model(image);m.call('ss_latency_cause_arm');bounds(m);m.el1=False
    m.call('ss_service_cycles_begin',SCRATCH,1,0);m.call('ss_service_cycles_end',SCRATCH,0)
    assert busy_cells(m,1)==0
    results.append('an EL0 drain on a CPU the cause build has not configured reads no cycle counter')
    m=Model(image);m.setup();bounds(m);m.el1=False
    m.call('ss_service_cycles_begin',SCRATCH,1,0);m.call('ss_service_cycles_end',SCRATCH,0)
    assert busy_cells(m,1)==1
    m.call('ss_service_cycles_begin',SCRATCH,1,0)
    m.core=1;m.regs['pmuserenr_el0']=0;m.call('ss_service_cycles_end',SCRATCH,1);m.core=0;m.regs['pmuserenr_el0']=4
    assert busy_cells(m,1)==1
    results.append('a configured EL0 drain is recorded; one that resumes on an unconfigured CPU reads no counter and is dropped')
    wake_cases(wake_image,results)
    source=(ROOT/'kernel/scheduler/latency_cause.c').read_text();assert source.count(TEAR_GUARD[0])==1
    mutated=out/'latency_cause-no-generation.c';mutated.write_text(source.replace(*TEAR_GUARD))
    tear_cases(wake_image,build(out,'tear-mutant',['-DSUNSTONE_LATENCY_WAKE_SEGMENTS=1'],(str(mutated),'checks/scheduler-pmu-support.c')),results)
    # Local timers (stage 4): CPU0's tick releases CPUs 0 and 4 and reads CPU0's deadlines only. Such a tick is complete;
    # one that released and read all eight is not, since the build's masks name the ticks it compares.
    m=Model(local_image);m.setup()
    m.uc.mem_write(m.sym['ss_test_scan_mask'],struct.pack('<I',1))
    def tick(m,releases,scans):
        m.call('ss_latency_cause_tick_begin')
        for target in releases:m.call('ss_latency_cause_release_begin',target,1);m.call('ss_latency_cause_release_end',target)
        for target in scans:m.call('ss_latency_cause_state_begin',target);m.call('ss_latency_cause_state_end',target,1,10,20,1)
        m.call('ss_latency_cause_tick_end')
        return m.readq(m.sym['report']+5056,8)
    assert tick(m,[0,4],[0])[0]==1
    assert tick(m,range(8),range(8))[0]==1
    retained=tick(m,[0,4],[0]);assert retained[0]==2 and retained[5]==0x11 and retained[6]==1,retained
    for c in range(8):m.core=c;m.call('ss_latency_cause_freeze',c)
    m.el1=False;assert m.call('ss_wake_seg_snapshot',OUTPUT) and m.readq(OUTPUT+64,2)==(0x11,1)
    results.append("with local timers a tick that releases the release mask and reads CPU0's deadlines is complete, and the wake report names both masks")
    r={'passed':True,'cases':results,'leaf_boundaries':boundaries,'image':str(image),'image_sha256':hashlib.sha256(image.read_bytes()).hexdigest(),
       'wake_image_sha256':hashlib.sha256(wake_image.read_bytes()).hexdigest(),'physical_access':False}
    (out/'report.json').write_text(json.dumps(r,indent=2)+'\n');print(json.dumps(r,indent=2))
if __name__=='__main__':main()
