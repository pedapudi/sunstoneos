#!/usr/bin/env python3
"""Execute linked CLOSE, local-stop coordination, finish gate, worker park and the stop's NPU retirement.

RTOS queue replies, the counter provider and platform-stop completion are
modeled effects. The linked OS wrappers, bootstrap, immutable publication,
finish readiness checks, the stop's class steps and the service parked loop
execute from the ELF.
"""
import argparse
import importlib.util
from pathlib import Path
import struct
import hashlib
from unicorn.arm64_const import UC_ARM64_REG_PC,UC_ARM64_REG_LR,UC_ARM64_REG_SP
from harness import Image,save,halt_ceiling,quiesce_class
CHECK_INPUTS = ['apps/cpu-npu-concurrency/main.c', 'apps/cpu-npu-concurrency/gemm.h', 'apps/cpu-npu-concurrency/receipt.h', 'apps/cpu-npu-concurrency/host.py', 'apps/cpu-npu-concurrency/vectors.py', 'apps/os/npu-observe.c', 'apps/os/application.c', 'apps/os/cpu-return.c', 'apps/os/npu.c', 'apps/os/npu-declaration.c', 'apps/os/npu-irq.c', 'apps/os/thermal.c', 'apps/os/cpu-return-host.py', 'checks/os-cpu-return.py', 'drivers/npu/npu_service.c', 'drivers/npu/a733_npu_runtime.c', 'platform/a733/npu_irq.c', 'include/sunstone_app.h', 'include/npu_service.h', 'include/a733_npu_irq.h', 'cmake/sunstone-os-core.cmake', 'checks/cpu-npu-concurrency/producer.c', 'checks/cpu-npu-concurrency/FreeRTOS.h', 'checks/cpu-npu-concurrency/task.h', 'checks/cpu-npu-concurrency/npu.h', 'checks/cpu-npu-concurrency/a733_npu_irq.h']
ROOT=Path(__file__).resolve().parents[1]
GATE_RUNS = [['{elf:ret-npu-load}', '--out', '{output}']]
def module(name,path):
 s=importlib.util.spec_from_file_location(name,path);m=importlib.util.module_from_spec(s);s.loader.exec_module(m);return m
owner=module('cpu_npu_return_owners',ROOT/'checks/os-cpu-return-services.py')
prior=owner.prior
terminal=module('cpu_npu_return_terminal',ROOT/'checks/os-cpu-return.py')

class Model(owner.Model):
 def __init__(self,image,layout):
  super().__init__(image,layout)
  self.n=layout.address('npu','apps/os/npu.c');self.nf=layout.layouts['os_npu_application']
  self.device=terminal.npu_device(self,self.s,layout,self.n);self.df=layout.layouts['os_npu_device']
  self.rt=self.device+self.df['runtime'];self.service=self.rt+layout.layouts['npu_runtime']['service']
  self.sig=self.n+self.nf['signals'];self.gf=layout.layouts['npu_service_signals']
  self.sf=layout.layouts['npu_service'];self.report=layout.address('os_npu_published_report')
  self.binding=layout.address('binding','apps/os/npu-irq.c')
  self.closed_operation=None;self.stop_calls=0;self.stop_pending=0;self.publish_stop=False
  self.failures=[];self.callback_after_park=0;self.wakes=0;self.waits=[];self.delays=0;self.expire_short=False
  self.hooks[layout.address('os_application_wake_main')]=self.wake_main
  assert self.grants & terminal.GRANTS['NPU'], 'the application must declare the NPU service'
  self.deadline_wait=layout.address('sunstone_deadline_wait_until')
  self.hooks[layout.address('board_service_blocked_until')]=lambda:1 # the service's health window is the board's, not under test
  self.hooks[layout.address('board_service_blocked_wait')]=lambda:1
  self.put32(self.n+self.nf['started'],1);self.put32(self.n+self.nf['active'],1)
  self.put32(self.n+self.nf['opened'],1);self.put64(self.n+self.nf['end'],55000000)
  self.put64(self.n+self.nf['initial_deadline'],55000000)
  self.put64(self.n+self.nf['gate'],(55000000<<3)|1)
  self.put64(self.n+self.nf['client'],0x3000);self.put64(self.n+self.nf['bootstrap'],0x4000)
  # The application's task has its own handle, which xTaskGetCurrentTaskHandle returns while its SDK entries run (call).
  self.put64(layout.address('main_task','apps/os/application.c'),0x5000)
  self.hooks[layout.address('xTaskGetCurrentTaskHandle')]=lambda:0x5000 if self.application else 0x3000
  grant=layout.address('grant','apps/os/application.c');self.put64(grant+layout.layouts['ss_grant']['finish_by_us'],55000000)
  # The slot table is carved from the runtime's reservation and the runtime points to it (fail_at reads slot 0).
  self.put64(self.rt+layout.layouts['npu_runtime']['slot'],0x41f01000)
  for k in ('initialized','irq_bound'):self.put32(self.service+self.sf[k],1)
  self.put64(self.service+self.sf['signals'],self.sig);self.put32(self.sig+self.gf['irq_stopped'],1) # device_take points the service at them
  self.put64(layout.address('instance','drivers/npu/npu_service.c'),self.service)
  self.put64(self.service+self.sf['runtime'],self.rt) # nonnull authority; parked loop uses no hooks
  self.put32(self.service+self.sf['activation_state'],2)
  self.put32(self.service+self.sf['controller']+layout.layouts['a733_npu_controller']['state'],9)
  self.put64(self.report,0x000000015255504e);self.put32(self.report+8,104)
  self.put64(self.report+16,4660);self.put64(self.report+24,9)
  self.uc.mem_write(0x41f00000,b'producer-receipt')
  # The result record admission publishes in ledger DRAM (os_result_memory, apps/os/application.c), here in the image's
  # scratch above the model's stack.
  session=self.board+layout.layouts['board_application']['session'];sf=layout.layouts['a733_board_session']
  self.result=0x41fc0000;self.uc.mem_write(self.result,struct.pack('<7Q',0x31544c5553455241,1,56+4096,
   self.u64(session+sf['epoch']),self.u64(session+sf['generation']),0,0))
  self.put64(layout.address('published','apps/os/application.c'),self.result)
  self.put64(layout.address('published_capacity','apps/os/application.c'),4096)
  self.uc.mem_write(layout.address('ss_result_record'),struct.pack('<7Q',0x31544c5553455241,1,104,
   self.u64(session+sf['epoch']),self.u64(session+sf['generation']),3,16))   # names the published record
  for name,fn in [('a733_counter_clock_now',self.clock_now),('npu_runtime_send',self.send),
   ('npu_runtime_collect',self.collect),('npu_runtime_stop_poll',self.local_stop),
   ('npu_runtime_startup_poll',lambda:0),('npu_service_activate',lambda:0)]:self.hooks[layout.address(name)]=fn
  self.hooks[layout.address('xTaskGetSchedulerState')]=lambda:2
  # Every image links the GPU queue and the finish retires it first (apps/os/application.c). This session grants no GPU,
  # so the retirement is the never-constructed return, whose real code checks/os-gpu-untouched.py and
  # os-gpu-unconstructed.py run; here it publishes that code's version-2 receipt with reason 0 (as cpu-npu-return-chain.py).
  def gpu_retire():
   self.uc.mem_write(layout.address('os_gpu_return_report'),struct.pack('<8Q',0x3152475033333741,2,64,
    self.u64(session+sf['epoch']),self.u64(session+sf['generation']),0,0,0)+bytes(32));return 1
  self.hooks[layout.address('os_gpu_retire')]=gpu_retire
  self.notify_wait=layout.address('ulTaskGenericNotifyTake') if 'ulTaskGenericNotifyTake' in layout.symbols else layout.address('ulTaskNotifyTake')
  self.s['host_bootstrap']=layout.address('bootstrap','apps/os/npu.c')
  self.s['host_runtime_worker']=layout.address('runtime_worker','drivers/npu/npu_service.c')
 application=False
 def call(self,c,symbol,args=(),budget=200000):
  # The SDK entries (ss_*) on core 6 run in the application's task.
  self.application=c==6 and symbol.startswith('ss_')
  try:return super().call(c,symbol,args,budget)
  finally:self.application=False
 def wake_main(self):
  self.wakes+=1;return 0
 def delay(self):
  self.delays+=1
  if self.thermal_running:return super().delay()
  self.time+=2400;return 0
 def clock_now(self):
  self.put64(self.uc.reg_read(prior.fault.REGS[1]),self.time//24);return 1
 def send(self):
  self.closed_operation=self.uc.reg_read(prior.fault.REGS[2]);assert self.closed_operation==5
  self.put64(self.uc.reg_read(prior.fault.REGS[6]),42);return 1
 def collect(self):
  at=self.uc.reg_read(prior.fault.REGS[3]);self.uc.mem_write(at,bytes(40))
  self.put64(at,42);self.put32(at+self.layout.layouts['npu_service_reply']['state'],9);return 1
 def local_stop(self):
  self.stop_calls+=1
  return 2 if self.stop_calls<=self.stop_pending else 0 # platform PENDING=2 READY=0
 def code(self,uc,address,size,unused):
  if address==self.layout.address('board_fail_at'):
   self.failures.append((uc.reg_read(prior.fault.REGS[0]),uc.reg_read(prior.fault.REGS[1])))
   self.stop='failure';uc.emu_stop();return
  if address==self.deadline_wait and not self.thermal_running:
   until=uc.reg_read(prior.fault.REGS[0]);self.waits.append(until)
   if self.expire_short and until<self.u64(self.n+self.nf['end']):
    # A short exact deadline (the local-stop settle) expires: time advances
    # to it and the wait returns SUNSTONE_DEADLINE_EXPIRED (1).
    self.time=max(self.time,until*24);uc.reg_write(prior.fault.REGS[0],1)
    uc.reg_write(UC_ARM64_REG_PC,uc.reg_read(UC_ARM64_REG_LR));return
   self.stop='waiting';uc.emu_stop();return
  if address==self.notify_wait:
   self.stop='blocked';uc.emu_stop();return
  super().code(uc,address,size,unused)
 def stopped(self):
  self.put32(self.n+self.nf['stopped'],1);self.put32(self.sig+self.gf['runtime_parked'],1)
  self.put32(self.report+12,1);self.put32(self.report+56,1)
  # Native IRQ binding after the real source stop: service, masked, stopped,
  # fault (platform/a733/npu_irq.c, included by apps/os/npu-irq.c).
  self.put64(self.binding,self.service)
  self.put32(self.binding+8,1);self.put32(self.binding+12,1)

p=argparse.ArgumentParser(description=__doc__);p.add_argument('elf',type=Path);p.add_argument('--out',type=Path,required=True);p.add_argument('--payload',type=Path);p.add_argument('--late-isr-only',action='store_true');a=p.parse_args();a.out.mkdir(parents=True,exist_ok=False)
names={'board_application','a733_board_session','board_provider','a733_native_usb','a733_pmic','a733_pmic_slot',
'a733_platform_locks','os_thermal_service','os_quiesce','os_npu_application','os_npu_device','npu_runtime','npu_runtime_slot','npu_service','npu_service_signals','a733_npu_controller','a733_npu_startup','ss_grant','npu_service_reply'}
layout=Image(a.elf,names);image=prior.fault.Image(a.elf);results=[]
if not a.late_isr_only:
 m=Model(image,layout)
 assert m.call(1,'os_npu_close')==1 and m.closed_operation==5
 assert m.u32(m.n+m.nf['closed'])==1 and m.u32(m.n+m.nf['opened'])==0
 assert m.call(0,'os_npu_complete')==0
 results.append(dict(case='actual-close-does-not-authorize-local-stop',passed=True))
 # Execute the actual final runtime loop: it must publish parked, then block
 # before any backend/runtime callback can execute, including on another wake.
 m.call(1,'host_runtime_worker',(m.service,));assert m.stop=='blocked'
 assert m.u32(m.sig+m.gf['runtime_parked'])==1
 results.append(dict(case='final-close-worker-parks-before-backend',passed=True))
 # The real generic stop entry refuses provider access until worker park and
 # retains a late runtime fault before testing that acknowledgment.
 for parked,failed,pending,expected,calls in [(0,0,0,2,0),(1,0,0,0,1),(0,1,0,3,0),(1,0,3,3,0)]:
  m=Model(image,layout);m.hooks.pop(layout.address('npu_runtime_stop_poll'))
  startup=m.device+m.df['startup'];rf=layout.layouts['npu_runtime']
  m.put64(m.rt+rf['startup'],startup);m.put32(m.rt+rf['bound'],1);m.put32(m.rt+rf['prepared'],1)
  slots=0x41f01000 # the slot table is carved from the reservation: the runtime points to it
  m.put64(m.rt+rf['slot'],slots);m.put32(m.rt+rf['slots'],1);m.put32(slots+layout.layouts['npu_runtime_slot']['state'],8)
  m.put64(startup+layout.layouts['a733_npu_startup']['task'],0x3000)
  m.put32(m.sig+m.gf['runtime_parked'],parked);m.put32(m.sig+m.gf['runtime_failed'],failed)
  if pending:
   m.put32(m.sig+m.gf['irq_pending'],pending);m.put32(m.sig+m.gf['irq_stopped'],0)
  stop_calls=[];m.hooks[layout.address('a733_npu_startup_stop')]=lambda:stop_calls.append(1) or 0
  assert m.call(1,'npu_runtime_stop_poll',(m.rt,))==expected
  assert len(stop_calls)==calls
  results.append(dict(case=f'actual-stop-entry-park{parked}-fault{failed}-pending{pending}',passed=True,startup_stop_calls=len(stop_calls)))
 # Preserve/resume the real bootstrap frame across a separate actual CLOSE.
 # Its precise-deadline wait (sunstone_deadline_wait_until) is an RTOS
 # effect; the local C loop and all stop ordering execute without replacing
 # the bootstrap function. Each resume returns SUNSTONE_DEADLINE_NOTIFIED (0).
 m=Model(image,layout);m.call(1,'host_bootstrap');assert m.stop=='waiting' and m.waits==[55000000]
 context=m.uc.context_save();sp=m.uc.reg_read(UC_ARM64_REG_SP)
 stack=bytes(m.uc.mem_read(sp,m.s['__a733_smp_boot_stack_top']-sp))
 assert m.call(1,'os_npu_close')==1
 m.uc.mem_write(sp,stack);m.uc.context_restore(context)
 m.uc.reg_write(prior.fault.REGS[0],0);m.uc.reg_write(UC_ARM64_REG_PC,m.uc.reg_read(UC_ARM64_REG_LR));m.stop=None
 m.uc.emu_start(m.uc.reg_read(UC_ARM64_REG_PC),0,count=50000)
 assert m.stop=='waiting' and not m.stop_calls and not m.u32(m.n+m.nf['stopped'])
 # Worker park notification then allows local stop to remain pending twice and
 # publish its completion only after the third platform reply.
 context=m.uc.context_save();sp=m.uc.reg_read(UC_ARM64_REG_SP);stack=bytes(m.uc.mem_read(sp,m.s['__a733_smp_boot_stack_top']-sp))
 m.call(1,'host_runtime_worker',(m.service,));assert m.stop=='blocked'
 m.uc.mem_write(sp,stack);m.uc.context_restore(context);m.stop_pending=2;m.expire_short=True
 m.uc.reg_write(prior.fault.REGS[0],0);m.uc.reg_write(UC_ARM64_REG_PC,m.uc.reg_read(UC_ARM64_REG_LR));m.stop=None
 m.uc.emu_start(m.uc.reg_read(UC_ARM64_REG_PC),0,count=100000)
 # Stopped, the bootstrap waits for a restart request (stopped_wait in apps/os/npu.c).
 assert m.stop=='blocked' and m.stop_calls==3 and m.u32(m.n+m.nf['stopped'])==1
 assert m.wakes>=1 # the local stop wakes the application's end wait
 results.append(dict(case='actual-bootstrap-close-park-delayed-local-stop',passed=True,platform_stop_calls=m.stop_calls))

 # Bootstrap begins with accepted startup false; force its already-started
 # active loop by resuming the real closed-local-stop interval through a hook.
 # Its local-stop function executes separately below via the finished gate.
# A real late ISR revokes the stopped proof while the parked worker performs
# no device callback. The task-side retirement check retains original flags
# as the first NPU operand before generic completion failure.
m=Model(image,layout);m.stopped()
notify=next(name for name in ('vTaskGenericNotifyGiveFromISR','vTaskNotifyGiveFromISR') if name in layout.symbols)
m.hooks[layout.address(notify)]=lambda:0
m.call(1,'npu_service_irq_notify_from_isr',(m.service,1,0x41f00000))
assert m.u32(m.sig+m.gf['irq_pending'])==3 and not m.u32(m.sig+m.gf['irq_stopped'])
assert m.call(6,'os_npu_complete')==0
m.call(6,'ss_finish',(0x41f00000,16))
assert m.stop=='failure' and m.failures and m.failures[0][0]&0xf000==0xa000
assert m.failures[0][1]&3==3
results.append(dict(case='actual-parked-late-isr-retains-original-flags',passed=True,failures=m.failures))
if not a.late_isr_only:
 # ss_finish requests the halt, which steps the owners up to the CPU clock class; `reboot usb` then steps on to the PMIC
 # (apps/os/cpu-return.c os_stop_supervise). A late NPU interrupt or runtime fault, before the NPU's class or after the
 # halt, is the NPU owner's fault, with the original flags as its operand. With the devices not drained, the thermal
 # owner refuses to stop (thermal_quiesce_step in apps/os/thermal.c), so it keeps watching, and the stop goes on to the
 # PMIC. The fault is the stop's record, not a board failure.
 for failure in [None,'before-halt','after-halt','runtime-before-halt','runtime-after-halt']:
  m=Model(image,layout);m.stopped();m.register()
  m.call(6,'ss_finish',(0x41f00000,16));assert m.stop=='suspended' and m.u32(m.flags['closing'])==1
  def inject():
   if failure.startswith('runtime-'):
    m.put32(m.sig+m.gf['runtime_failed'],1)
    return
   m.hooks[layout.address(notify)]=lambda:0
   m.call(1,'os_npu_irq')
   assert m.u32(m.sig+m.gf['irq_pending'])==3 and not m.u32(m.sig+m.gf['irq_stopped'])
  step=lambda ceiling:m.call(0,'os_quiesce_step_to',(0,ceiling,0))&0xffffffff
  if failure and failure.endswith('before-halt'):inject()
  halt=step(halt_ceiling())
  if failure and failure.endswith('after-halt'):inject()
  assert m.call(0,'os_stop_request',(3,))==1     # reboot usb
  first=step(quiesce_class('OS_QUIESCE_PMIC'))
  done,fault,pending=1,2,0
  assert halt==(fault if failure and failure.endswith('before-halt') else done),(failure,halt)
  assert first==pending and not m.failures and not m.u32(m.board+layout.layouts['board_application']['fatal']),(failure,first)
  if failure is None:
   assert m.q('npu','result')==done and m.events[-1]==('notify',0x3000)     # the thermal owner is woken to stop
  else:
   expected=1<<8 if failure.startswith('runtime-') else 3
   assert m.q('npu','result')==fault and m.q('npu','value')&expected==expected,(failure,hex(m.q('npu','value')))
   assert m.q('thermal','result')==fault and ('notify',0x3000) not in m.events and m.events[-1]==('notify',0x1000),(failure,m.events)
  results.append(dict(case='actual-retirement-owners-'+str(failure),passed=True,failures=m.failures))

if not a.late_isr_only:
 for variant in ['complete','unpublished' ,'pending-local-stop','worker-not-parked','late-irq','late-runtime-fault','reserve-exhausted']:
  m=Model(image,layout);m.stopped()
  if variant=='unpublished':m.put32(m.report+12,0)
  if variant=='pending-local-stop':m.put32(m.n+m.nf['stopped'],0)
  if variant=='worker-not-parked':m.put32(m.sig+m.gf['runtime_parked'],0)
  if variant=='late-irq':m.put32(m.sig+m.gf['irq_pending'],1)
  if variant=='late-runtime-fault':m.put32(m.sig+m.gf['runtime_failed'],1)
  if variant=='reserve-exhausted':m.time=55000000*24
  elif variant!='complete':m.time=(55000000-50)*24
  payload=a.payload.read_bytes() if a.payload else b'producer-receipt'
  m.uc.mem_write(0x41f00000,payload)
  m.call(6,'ss_finish',(0x41f00000,len(payload)))
  record=m.result;finished=layout.address('finished','apps/os/application.c')
  if variant=='complete':
   assert m.stop=='suspended' and m.u32(finished)==1 and m.u64(record)==0x31544c5553455241,(m.stop,m.u32(finished),hex(m.u64(record)),m.failures)
   assert m.u32(m.flags['closing'])==1 and not m.failures
   (a.out/'native-result.bin').write_bytes(bytes(m.uc.mem_read(record,56+len(payload))))
  else:
   assert m.stop=='failure' and m.u32(finished)==0 and not m.u32(m.flags['closing']),(variant,m.stop,m.failures)
  results.append(dict(case='finish-'+variant,passed=True,failures=m.failures))
# A session whose NPU retirement never completes must end with the named failure of ss_finish (site group 4, detail
# 0x75f, value the unmet NPU conditions), recorded before the supervisor's cutoff test, and the supervisor's own cutoff
# failure must carry the application's latest progress site and the unmet conditions instead of an empty record.
if not a.late_isr_only:
 SECOND=24000000
 for variant in ['unpublished','not-stopped']:
  m=Model(image,layout);m.stopped()
  if variant=='unpublished':m.put32(m.report+12,0)
  else:m.put32(m.n+m.nf['stopped'],0)
  m.time=(55000000-1000000+50)*24 # inside the last second before the cutoff of the supervisor
  m.uc.mem_write(0x41f00000,b'producer-receipt')
  m.call(6,'ss_finish',(0x41f00000,16))
  assert m.stop=='failure' and m.failures,(variant,m.stop)
  site,value=m.failures[0]
  assert site&0x80000fff==0x8000075f and (site>>12)&15==4,(variant,hex(site))
  assert value&0x4000 and value&{'unpublished':1,'not-stopped':8}[variant],(variant,hex(value))
  results.append(dict(case='finish-names-the-unmet-npu-conditions-'+variant,passed=True,failures=m.failures))
 m=Model(image,layout);m.stopped();m.put32(m.report+12,0)
 m.put32(layout.address('progress_site','apps/os/application.c'),0x41234568)
 m.time=55000000*24
 # At the cutoff the supervisor notes the progress site and the unmet NPU conditions, then requests the DEADLINE stop
 # (apps/os/cpu-return.c os_cpu_return_supervise); the stop's reset ends the session with the note in the breadcrumbs.
 notes=[]
 m.hooks[layout.address('board_fail_note')]=lambda:notes.append((m.uc.reg_read(prior.fault.REGS[0]),m.uc.reg_read(prior.fault.REGS[1]))) or 0
 m.call(0,'os_cpu_return_supervise')
 assert m.stop=='return' and not m.failures and notes,(m.stop,m.failures)
 assert m.u32(m.flags['closing'])==1 and m.u32(layout.address('target','cpu-return.c'))==4    # OS_STOP_DEADLINE
 site,value=notes[0]
 assert site&0x80000fff==0x8000073c and (site>>12)&15==3,hex(site)
 assert (site>>16)&0x4001==0x4001 and value==0x41234568,(hex(site),hex(value))
 results.append(dict(case='supervisor-cutoff-notes-progress-site-and-npu-state-then-deadline-stop',passed=True,notes=notes))
# The retirement wait of ss_finish is an event wait, not a poll: with the retirement incomplete and time to spare, the main
# task sleeps once in the deadline wait, which ends one second before the cutoff, and calls vTaskDelay never.
if not a.late_isr_only:
 m=Model(image,layout);m.stopped();m.put32(m.report+12,0)
 m.time=(55000000-5000000)*24
 m.uc.mem_write(0x41f00000,b'producer-receipt')
 m.call(6,'ss_finish',(0x41f00000,16))
 assert m.stop=='waiting' and m.waits==[54000000] and m.delays==0,(m.stop,m.waits,m.delays,[(hex(a),hex(b)) for a,b in m.failures])
 results.append(dict(case='finish-waits-for-the-retirement-event',passed=True,wait_until_us=m.waits))
save(a.out/'results.json',dict(physical_access=False,model_boundary=__doc__,cases=results,
 image_sha256=hashlib.sha256(a.elf.read_bytes()).hexdigest(),
 sources={name:hashlib.sha256((ROOT/name).read_bytes()).hexdigest() for name in CHECK_INPUTS},
 command=['checks/cpu-npu-integration.py',str(a.elf),'--out',str(a.out)]))
print('PASS',len(results),'linked CPU/NPU close/finish/park cases')
