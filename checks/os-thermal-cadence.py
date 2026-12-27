#!/usr/bin/env python3
"""Run the actual thermal owner step with delayed reads and cached-policy snapshots.

The owner runs as a task of the real FreeRTOS kernel under the host shim, with the
shim's A733 counter and the kernel's critical sections. Device reads, clock
completion and GIC calls are modeled. The owner branch, policy, record writer,
window publication, quiesce registry and host classification are actual code.
No return is requested, no device is opened and no host coverage limit is changed.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys

import host_rtos
from harness import environment

ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--build',type=Path,help='accepted for compatibility; the host build needs no OS build')
p.add_argument('--output',type=Path,required=True)
p.add_argument('--thermal-source',type=Path,default=ROOT/'apps/os/thermal.c',help='thermal owner source under test')
p.add_argument('--no-control',action='store_true')
a=p.parse_args();a.output.mkdir(parents=True,exist_ok=False)
spec=importlib.util.spec_from_file_location('thermal_report',ROOT/'apps/os/thermal-report.py')
report=importlib.util.module_from_spec(spec);spec.loader.exec_module(report)
DEFINES=['SUNSTONE_SYSINFO=1','SUNSTONE_A733_FAULT_PAGE=1','SUNSTONE_A733_OS=1','SUNSTONE_BOARD_APPLICATION=1',
         'SUNSTONE_BOARD_USB2_DUAL=1']
INCLUDES=[ROOT/'apps/os',ROOT/'apps/os/config',ROOT/'platform/a733-smp-cached',ROOT/'drivers/usb',ROOT/'network/include']

class Model:
    """The fixture process, driven one command per line."""
    def __init__(self,path):
        self.proc=subprocess.Popen([str(path)],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True,
                                   env=environment())
        self.last=[0]*12
    def ask(self,line):
        self.proc.stdin.write(line+'\n');self.proc.stdin.flush()
        reply=self.proc.stdout.readline();assert reply,'fixture exited'
        return reply.split()
    def call(self,op,at,value=0):
        fields=self.ask(f'call {op} {at} {value}')
        self.last=[int(v) for v in fields[1:]]
        return int(fields[0])&0xffffffff
    def state(self):return tuple(self.last)
    def decode(self):
        n=self.last[6];data=bytes.fromhex(self.ask('report')[0]) if n else b''
        return report.decode(data,11,12)
    # Cause bits, stale mask, passive mask, cooling stage, NPU allow, stop, changes and deadline.
    def status(self):return tuple(map(int,self.ask('status')))
    def read_times(self):return [int(v) for v in self.ask('times')]
    def close(self):
        self.proc.stdin.close();assert self.proc.wait()==0

def build(name,source):
    out=a.output/name
    exe=host_rtos.build(out,['checks/os-thermal-cadence.c','drivers/thermal/a733_thermal.c','apps/os/quiesce.c'],'cadence',
        defines=DEFINES+['THERMAL_SOURCE="'+str(Path(source).resolve())+'"'],includes=INCLUDES,
        flags=['-Wno-error','-w','-ffunction-sections','-fdata-sections'],link=['-Wl,--gc-sections','-Wl,--wrap=a733_smp_counter'])
    return Model(exe)

def step(m,at,delay=0,irq=False):
    m.call(4,at,delay)
    if irq:m.call(11,at)
    return m.call(1,at)

def finish(m,at,success=1):
    m.call(3,at,success);return m.decode()

m=build('fixed',a.thermal_source);cases=['thermal-readiness-and-expiry']
m.call(0,1000000);m.call(2,1000010)
assert report.classify(finish(m,1000020))=='incomplete'
cases.append('window-ending-before-first-sample')
# Real one-ms owner passes, delayed reads and actual policy updates.
m.call(0,1000000);step(m,1000000,2);m.call(2,1000010)
for tick in range(1,501):
    wake=999 if tick%25==24 else 0
    step(m,1000000+tick*1000+wake,4 if tick%250==125 else 2)
r=finish(m,1500010)
assert report.classify(r)=='complete' and r['rows']==5
assert r['scheduled_first_us']==1000002
assert [x['time_us'] for x in r['readings']][:3]==[1000002,1125004,1250002]
assert m.state()[9]==1525000
cases.append('one-ms-polls-and-read-completion-jitter-without-phase-drift')
for extra,expected in ((0,'complete'),(1,'incomplete')):
    m.call(0,1000000);step(m,1000000);m.call(2,1000010)
    step(m,1126000,1001+extra)
    assert report.classify(finish(m,m.state()[11]+10))==expected
cases.append('read-completion-at-and-beyond-2001us-budget')
m.call(0,1000000);step(m,1000000);step(m,1010000,100,True)
assert m.state()[2]==2 and m.state()[9]==1025000
step(m,1024000);assert m.state()[2]==2
step(m,1025000);assert m.state()[2]==3
cases.append('early-irq-preserves-periodic-sensor-deadline')
m.call(0,1000000);step(m,1000000);step(m,1024000,2000,True)
assert m.state()[9]==1050000 and m.state()[2]==2
step(m,1027000);assert m.state()[2]==2
cases.append('read-completion-skips-crossed-sensor-slot')
# The first read's completion shifts record slots two us after sensor slots.
m.call(0,1000000);step(m,1000000,2);m.call(2,1000010)
step(m,1125000);before=m.state()[2]
step(m,1125002)
assert m.state()[2]==before and m.state()[0]==2
assert report.classify(finish(m,1125010))=='complete'
cases.append('actual-owner-nonread-branch-records-without-extra-ths-read')
first=m.decode();step(m,1375000);m.call(2,1375010);m.call(3,1375020,0)
assert m.decode()==first
cases.append('later-recognition-preserves-first-window')

def startup(m):
    m.call(0,1000000)
    for offset,mask in [(0,0),(25000,1),(50000,8),(75000,22)]:
        m.call(9,1000000+offset,mask);step(m,1000000+offset)
        if offset<75000:assert m.state()[8]==1 and m.state()[0]==0 and m.state()[1]==0
    assert m.state()[8]==0 and m.state()[0]==1
    m.call(2,1075001)
    return finish(m,1080000)
first=startup(m)
assert report.classify(first)=='complete' and first['readings'][0]['seen']==31
assert first['readings'][0]['time_us']==first['scheduled_first_us']==1075000
cases.append('partial-startup-recorded-before-load-release-and-first-window')
m.call(0,1000000);m.call(9,1000000,0);step(m,1000000);m.call(2,1000001)
m.call(9,1025000,31);step(m,1025000)
assert report.classify(finish(m,1025010))=='incomplete'
cases.append('begin-before-first-valid-row-retains-missing-start-coverage')
m.call(0,1000000);m.call(9,1000000,1);step(m,1000000)
m.call(9,2100001,30);step(m,2100001)
assert m.state()[0]==0 and m.state()[1]==0 and m.state()[8]==1
m.call(9,2125001,1);step(m,2125001)
assert m.state()[0]==1 and m.state()[8]==0
m.call(2,2125002);assert report.classify(finish(m,2125003))=='complete'
cases.append('stale-startup-waits-for-full-fresh-coverage')
m.call(0,1000000);step(m,1000000);m.call(2,1000001)
m.call(9,2100001,0);step(m,2100001)
r=finish(m,2100002)
assert r['readings'][-1]['stale']==31 and report.classify(r)=='incomplete'
cases.append('later-stale-snapshot-remains-visible')
m.call(0,1000000);m.call(9,1000000,0);m.call(10,1000000,1);m.call(2,1000000)
assert step(m,1000000)==0xffffffff and m.state()[0]==1 and m.state()[3]==0
r=finish(m,1000001,0)
assert r['readings'][0]['seen']==0 and r['readings'][0]['level']==2
cases.append('critical-startup-with-missing-channels-remains-visible')
m.call(0,1000000);step(m,1000000);m.call(2,1000001);step(m,1400000,3)
assert m.state()[0]==2 and m.state()[1]==1500000 and m.state()[9]==1425000
assert report.classify(finish(m,1400010))=='incomplete'
cases.append('missed-slots-not-backfilled')
m.call(0,1000000);step(m,1000000);m.call(2,1000001);m.call(5,1025000,110000)
assert step(m,1025000)==0xffffffff and m.state()[0]==2 and m.state()[4]>0
assert m.state()[1]==1125000 and m.state()[3]==1
assert m.status()[:2]==(1,0) and m.state()[8]==1
r=finish(m,1025001)
assert r['readings'][-1]['level']==2 and report.classify(r)=='thermal-stop'
cases.append('immediate-critical-preserves-phase-and-stops-cpu-step')
for label,op in [('inactive',8),('retaining',6),('rearm-fault',7)]:
    m.call(0,1000000);step(m,1000000);step(m,1124000,2000);before=m.state()[0]
    m.call(op,1127000,1);step(m,1127000)
    assert m.state()[0]==before,label
    cases.append('no-cached-publication-'+label)
# Absolute deadlines preserve sample, record and freshness phases. Only
# no-interrupt progress paths retain the one-millisecond retry interval.
m.call(0,1000000);step(m,1000000)
assert m.call(12,1000000)==1025000 and m.call(12,1015000)==1025000 and m.call(12,1024500)==1025000
for label,change in [('inactive',(8,1)),('retaining',(6,1)),('rearm-pending',(7,1)),('clock-busy',(13,1))]:
    m.call(0,1000000);step(m,1000000);assert m.call(12,1000000)==1025000,label
    m.call(*change[:1],1000000,change[1]);assert m.call(12,1000000)==1001000,label
    if label in ('clock-busy','rearm-pending'):
        assert m.call(12,1024500)==1025000,label
    cases.append('precise-retry-'+label)
m.call(0,1000000);step(m,1000000);m.call(13,1000000,1);m.call(13,1000000,0);assert m.call(12,1000000)==1025000
cases.append('idle-sleep-to-next-reading')
# A GIC without completion notification gets the elapsed propagation budget.
# Device notifications must not turn that budget into a count of attempts.
m.call(0,1000000);step(m,1000000);m.call(14,1000000)
for offset in range(150):assert step(m,1000100+offset)==1
assert m.call(12,1024500)==1025000
assert step(m,1100000)==1 and m.call(12,1100000)==1100100
assert step(m,1100100)==0xffffffff
cases.append('gic-rearm-deadline-survives-frequent-notifications')
# The owner steps only at its absolute deadline. The first usable row comes from an interrupt-notified read, off the 25 ms
# read grid, and starts the 125 ms record phase there: each later record slot must wake the owner (board run
# 1793934571637827194-6be652e2 recorded every slot after the first 19.9 ms late, on the next periodic read).
m.call(0,1000000);m.call(9,1000000,0);step(m,1000000)
m.call(9,1010000,31);step(m,1010000,0,True)
assert m.state()[0]==1 and m.state()[10]==1010000
m.call(2,1010001)
t=1010000
while t<1600000:
    t=m.call(12,t);step(m,t)
r=finish(m,t+10)
assert r['rows']>=5 and report.classify(r)=='complete',[x['time_us'] for x in r['readings']]
cases.append('idle-sleep-wakes-for-each-record-slot')
# No record slot follows a complete first window or a full ring, and the owner then sleeps from one reading to the next. A
# slot left in the past ends every wait at once: the owner held core 0 and the PMIC owner's silence reset the board
# (board run 1797387720130441843-57362fa1).
for label,until in (('complete',2000000),('full',80000000)):
    m.call(0,1000000);step(m,1000000);m.call(2,1000001);t=1000000;ended=False
    while t<until:
        if label=='complete' and not ended and t>=1500000:m.call(3,t,1);ended=True
        after=m.call(12,t);assert after>t,('the owner would not sleep',label,t,after)
        t=after;step(m,t)
    cases.append('idle-sleep-continues-after-a-'+label+'-window')
# A read that faults the driver retains the clock token. The owner stops on that pass and the failure value is the driver's
# fault site, not the owner's lost-liveness word (board run 1796812119762570071-958c0ace recorded only 0x20000004, the
# clock registry's flag, and the driver's site was lost). It is the thermal service's own record: a "no device" with no
# board failure (apps/os/quiesce.c os_quiesce_fault_at).
SITE=0x30077
m.call(0,1000000);step(m,1000000);m.call(15,1025000,1)
assert step(m,1025000)==0xffffffff and m.state()[4]==0
fault_val=m.call(16,1025000)
assert fault_val>>16==2 and (fault_val&0xffff)>0,hex(fault_val)
cases.append('hardware-fault-in-read-reports-its-site')
# The pass after a hardware fault finds the owner lost: the failure value is still the fault site.
m.call(0,1000000);step(m,1000000);m.call(17,1025000,SITE)
assert step(m,1025000)==0xffffffff and m.state()[4]==0 and m.call(16,1025000)==SITE,hex(m.call(16,1025000))
cases.append('lost-owner-after-hardware-fault-reports-its-site')
# Keep only the NPU sensor silent. The two CPU sensors can already be at
# their passive trip when that reading expires. Observe the application
# status, cooling stage and NPU admission changes through recovery.
for passive in (0,9):
    m.call(0,1000000)
    if passive:assert m.call(18,1000000,35000)
    step(m,1000000);m.call(9,1000000,31^4)
    for t in range(1025000,2000001,25000):step(m,t)
    level=int(bool(passive))
    assert m.status()==(level,0,passive,level,1,0,1,2000001)
    assert m.call(12,2000000)==2000001
    reads=m.state()[2]
    # The public clock check reports expiry even before the owner runs.
    m.call(13,2000001,1)
    assert m.status()[0]==(level|2) and m.state()[8]==1
    assert m.call(12,2000001)==2000001
    m.call(13,2000001,0)
    step(m,2000001)
    assert m.state()[2]==reads and m.call(12,2000001)==2025000
    assert m.status()==(3,4,passive,2,0,0,2,2000001),m.status()
    step(m,2025000)
    assert m.status()==(3,4,passive,2,0,0,2,2000001)
    m.call(9,2050000,31);step(m,2050000)
    assert m.status()==(level,0,passive,2*level,1,0,3,3050001)
    m.call(5,2075000,30000);step(m,2075000)
    assert m.status()==(0,0,0,0,1,0,3,3075001)
    cases.append('expire-and-restore-admission-'+('passive' if passive else 'normal'))
# A read that recovers a channel just after expiry still latches the floor
# while the CPU passive trip remains active.
m.call(0,1000000);assert m.call(18,1000000,35000)
step(m,1000000);m.call(9,1000000,31^4)
step(m,1975000);m.call(9,2000000,31);step(m,2000000,2)
assert m.status()==(1,0,9,2,1,0,1,3000003)
cases.append('read-straddles-expiry-and-restores-admission')
# A delayed task must not overwrite the last observation before checking loss.
for at,label in ((6000001,'at-deadline'),(6025000,'before-late-recovery')):
    m.call(0,1000000);step(m,1000000);m.call(9,1000000,31^4)
    step(m,2025000)
    assert m.status()==(3,4,0,2,0,0,2,2000001)
    assert step(m,6000000)==1 and m.call(12,6000000)==6000001
    m.call(9,at,31)
    assert step(m,at)==0xffffffff and m.status()[5]==1
    assert m.call(16,at)>>24==0xc2 and m.status()[:2]==(3,4)
    cases.append('lost-sensor-stop-'+label)
# Reboot masks the SPI before the next periodic read. A pending hot conversion
# must request a critical stop before shutdown, without rearming or clock work.
m.call(0,1000000);step(m,1000000)
m.call(11,1000100);assert m.call(19,1000100)==0
m.call(5,1000200,110000)
assert m.call(19,1000200)==1 and m.state()[2:5]==(2,1,0) and m.status()[5]==1
cases.append('critical-reading-during-sensor-shutdown')
controls={}
if not a.no_control:
    # Negative control: a read that restarts the 25 ms sensor period from its own completion
    # drifts the phase; the same cases must fail against that owner.
    mutant=host_rtos.mutated(a.output,'apps/os/thermal.c','thermal.next_read+=(1+(t-thermal.next_read)/25000)*25000;',
                             'thermal.next_read=t+25000;','thermal-phase-drift.c')
    done=subprocess.run([sys.executable,'-B',__file__,'--output',str(a.output/'control'),'--thermal-source',str(mutant),
                         '--no-control'],capture_output=True,text=True)
    assert done.returncode!=0,'control passed: sensor phase drift'
    controls['sensor-phase-drift']='fails'
(a.output/'result.json').write_text(json.dumps(dict(passed=True,cases=cases,negative_controls=controls,
    period_us=125000,lateness_us=2001,source_sha256=hashlib.sha256((ROOT/'apps/os/thermal.c').read_bytes()).hexdigest(),
    quiesce_sha256=hashlib.sha256((ROOT/'apps/os/quiesce.c').read_bytes()).hexdigest(),
    limits='Modeled device, task and stop request boundaries; actual owner, policy, registry, writer and v2 classifier.'),indent=2)+'\n')
print('PASS thermal cadence:',len(cases),'cases')
