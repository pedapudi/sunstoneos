#!/usr/bin/env python3
"""Execute the CPU clock owner of the linked image (apps/os/cpu.c): its request order, its publication and its close at
a stop.

The clock driver's transitions, the counter and the clock-token status are modeled; the owner, the driver's report,
close planner and retained-failure setters, and the close's marker (return_clock_last; the OS compiles its EL1
progress breadcrumbs out) are the image's own. The cases:
  publication   the host's decoder of the owner's packed record (apps/os/cpu-return-host.py decode_clock);
  order         the owner requests CPU-B's top point, then CPU-L's, each once its sensor has a reading;
  formatter     the clock line publishes the applied DSU point once a transition completed it, the decoded boot point
                before;
  stop          a stop requested while the owner is in each phase: the owner then starts no inspection or request,
                and the close lowers every domain above its boot point and settles both rails to 800 mV; a modeled
                transition completion writes its domain's PLL and mux words; CPU-L and the DSU are compared with their
                boot words after a modeled ROM reset of both, CPU-B with what the close left;
  retained      a retained driver failure in each driver state records its cause once, with the owner's phase.
The returning lifetime's initial-state guard (apps/os/cpu-return-entry.c) runs only when os_returning(), which no
image is, so no image links it and no case runs it.
"""
import argparse,importlib.util,struct
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn.arm64_const import UC_ARM64_REG_PC,UC_ARM64_REG_LR,UC_ARM64_REG_SP
from unicorn import UC_HOOK_MEM_WRITE
from harness import Image,save
GATE_RUNS = [['{elf:os-all-services}', '--out', '{output}']]
ROOT=Path(__file__).resolve().parents[1]
spec_crumb=importlib.util.spec_from_file_location('owner_cpu_crumbs',ROOT/'tools/a733-crumbs.py')
cpu_crumbs=importlib.util.module_from_spec(spec_crumb);spec_crumb.loader.exec_module(cpu_crumbs)
spec=importlib.util.spec_from_file_location('entry_prior',ROOT/'checks/cpu-runtime-qualification.py')
prior=importlib.util.module_from_spec(spec);spec.loader.exec_module(prior)
spec=importlib.util.spec_from_file_location('owner_return_host',ROOT/'apps/os/cpu-return-host.py')
return_host=importlib.util.module_from_spec(spec);spec.loader.exec_module(return_host)
class Model(prior.Model):
 """The clock words of boot0 (CPU-L and the DSU on their PLLs at 1014 and 494 MHz class rates, CPU-B at 1014), SID bin
 4, the thermal policy with every sensor read, and the owner's driver granted both clusters up to bin 4's top points."""
 def __init__(self,image,layout,owner_fields):
  super().__init__(image);self.layout=layout
  for a,n in ((0x08871000,0x3000),(0x03006000,0x1000)):
   self.uc.mem_map(a,n)
  self.put32(0x07090160,0x10008002);self.put32(0x0300624c,0x400)
  for i,(pll,mux) in enumerate(zip((0xf8802600,0xf8802700,0xf8802600),(0x03010000,0x03000000,0x03010105))):
   self.put32(0x08871000+4096*i,pll);self.put32(0x0887101c+4096*i,mux)
  self.owner=layout.address('owner','apps/os/cpu.c');self.c=self.owner;self.p=0x41ee0000
  c=layout.layouts['a733_cpu_clock'];p=layout.layouts['a733_thermal_policy'];g=layout.layouts['a733_cpu_clock_grant']
  grant=self.c+c['config']+layout.layouts['a733_cpu_clock_config']['grant']
  self.put32(grant+g['clusters'],3);self.put32(grant+g['max_mhz'],1794);self.put32(grant+g['max_mhz']+4,2002)
  self.put32(self.c+c['inherited'],3)
  self.put32(self.c+c['rail_uv'],800000);self.put32(self.c+c['rail_uv']+4,800000)
  self.put32(self.c+c['report']+layout.layouts['a733_cpu_clock_report']['sid_word'],0x400)
  self.put32(self.p+p['initialized'],1);self.put32(self.p+p['cpu_critical_millicelsius'],110000)
  self.put32(self.p+p['published_seen'],31)
  for i in range(5):self.put64(self.p+p['seen_us']+i*8,1000000)
  self.read_callback=layout.address('read_word','apps/os/cpu.c')
  # The boot record that EL3 admission wrote (apps/os/admission.c): the owner names its generation in the grant.
  self.put64(layout.address('record','apps/os/admission.c')+layout.layouts['os_boot']['generation'],GENERATION)
  self.requests=[];self.crumb_trace=[]
  # The OS stores no progress breadcrumb (include/sunstone_crumb.h): return_clock_progress still writes each changed
  # close marker to return_clock_last, and the trace is read from those writes.
  last=layout.address('return_clock_last','apps/os/cpu.c')
  self.uc.hook_add(UC_HOOK_MEM_WRITE,lambda uc,access,address,size,value,data:self.crumb_trace.append((0x0204,value&0xffffffff)),
                   begin=last,end=last+3)
  self.put32(self.owner+owner_fields['phase'],2)
  self.hooks={layout.address('a733_cpu_clock_burst'):lambda:0,
   layout.address('os_stop_requested'):lambda:0,
   layout.address('a733_cpu_clock_request'):self.request,
   layout.address('a733_counter_clock_now'):self.now,
   layout.address('a733_clock_token_status'):lambda:0}
 def now(self):self.put64(self.uc.reg_read(prior.fault.REGS[1]),1000100);return 1
 def request(self):self.requests.append((self.uc.reg_read(prior.fault.REGS[1]),self.uc.reg_read(prior.fault.REGS[2])));return 1
 def code(self,uc,a,size,unused):
  if a in self.hooks:
   uc.reg_write(prior.fault.REGS[0],self.hooks[a]());uc.reg_write(UC_ARM64_REG_PC,uc.reg_read(UC_ARM64_REG_LR));return
  super().code(uc,a,size,unused)
 def step(self):return self.call(0,'os_cpu_clock_step',(self.p,))&0xffffffff

# Boot (boot0) and top-point PLL/mux words of CPU-L, CPU-B and the DSU.
BOOT=((0xf8802600,0x03010000),(0xf8802700,0x03000000),(0xf8802600,0x03010105))
# The boot generation the owner names in its grant (os_boot()->generation); the model writes it into the record.
GENERATION=0x5eed
TOP={0:(1794,0xf8804500,0x03000000),1:(2002,0xf8804d00,0x03000000),2:(1274,0xf8803100,0x03000105)}
READY,PENDING,COMPLETE,EXPIRED,RETAINED=0,1,2,6,7
def point(d,mhz):
 """The words of a point on its PLL without the post-divider: N = MHz / 26."""
 assert mhz%26==0,(d,mhz)
 return (mhz,0xf8800000|(mhz//26)<<8,0x03000000|(0x105 if d==2 else 0))
class ReturnModel(Model):
 """A return requested while the owner is in a given phase.

 The owner and the driver's close planner (a733_cpu_clock_close, with the
 owner's read adapter over the modeled clock words) are actual code; the
 driver's transitions are modeled. Each modeled burst takes the next scripted
 result, or completes the transition in flight. A completion applies it: an
 owner transition's point in applied_mhz and its words in the clock
 registers; a close step its point and the voltage it leaves (both boot
 points need 800 mV in bin 4); a close settle 800 mV, the voltage of every
 state a settle can start from. The owner must start no inspection or request
 after the return request."""
 def __init__(self,image,layout,owner_fields,phase,cluster,raised=(),flight=None):
  super().__init__(image,layout,owner_fields)
  self.fields=owner_fields;self.cf=layout.layouts['a733_cpu_clock']
  # What the production initializer sets for the close: self, the session and its adapters.
  self.put64(self.c+self.cf['self'],self.c);self.put64(self.c+self.cf['cookie'],self.owner)
  ops=self.c+self.cf['ops']
  self.put64(ops,layout.address('clock_now','apps/os/cpu.c'));self.put64(ops+8,layout.address('clock_read','apps/os/cpu.c'))
  grant=self.c+self.cf['config']+layout.layouts['a733_cpu_clock_config']['grant']
  self.put32(grant+layout.layouts['a733_cpu_clock_grant']['session'],GENERATION)
  # The boot report that the thermal start reads before the scheduler (os_cpu_admit): the owner publishes a domain it
  # never applied at that rate.
  assert self.call(0,'a733_cpu_clock_report',(self.read_callback,0,layout.address('report','apps/os/cpu.c')))==1
  self.initial_owner_phase=phase
  self.put32(self.owner+owner_fields['phase'],phase);self.put32(self.owner+owner_fields['cluster'],cluster)
  if phase==3:self.put32(self.owner+owner_fields['ready'],1)
  self.put32(self.c+self.cf['applied_mhz'],494);self.put32(self.c+self.cf['applied_mhz']+4,1014)
  for d in raised:self.apply(d,TOP[d])
  self.flight=flight;self.script=[];self.inspections=[];self.bursts=0;self.closing=1
  self.closed=[];self.flights=0
  self.quiesce=layout.address('clock_quiesce','apps/os/cpu.c')
  assert self.call(0,'os_cpu_quiesce_register')==1
  self.hooks[layout.address('os_stop_requested')]=lambda:self.closing
  self.hooks[layout.address('a733_cpu_clock_burst')]=self.burst
  self.hooks[layout.address('a733_cpu_clock_inspect')]=self.inspect
  assert self.pass_()==0
 def field(self,name):return self.u32(self.c+self.cf[name])
 def rail(self,d,uv):self.put32(self.c+self.cf['rail_uv']+4*d,uv)
 def apply(self,d,point):
  mhz,pll,mux=point;self.put32(self.c+self.cf['applied_mhz']+4*d,mhz)
  self.put32(0x08871000+4096*d,pll);self.put32(0x0887101c+4096*d,mux)
  if d<2 and mhz==TOP[d][0]:self.rail(d,(1000000,1050000)[d])
 def burst(self):
  self.bursts+=1
  closing=self.field('state')!=0     # only the actual close starts a driver transition here
  r=self.script.pop(0) if self.script else COMPLETE if closing or self.flight is not None else READY
  if closing and r!=PENDING:
   d,to=self.field('cluster'),self.field('target_mhz')
   if r==COMPLETE and self.field('settling'):self.closed.append(('settle',d));self.rail(d,800000)
   elif r==COMPLETE:
    self.closed.append((d,to));self.apply(d,point(d,to))
    dsu=self.u32(self.c+self.cf['applied_mhz']+8)
    if d==1 and to==1014:self.rail(1,800000)
    if d==0 and to==1014 and dsu<=910:self.rail(0,800000)
   self.put32(self.c+self.cf['state'],0)
  elif r==COMPLETE and self.flight is not None:
   self.apply(*self.flight);self.flight=None;self.flights+=1
  return r
 def inspect(self):
  self.inspections.append(self.uc.reg_read(prior.fault.REGS[1]));self.put32(self.c+self.cf['inspect_only'],1);return PENDING
 def pass_(self):
  """The supervisor's stop pass over every quiesce class (os_quiesce_step_to up to OS_QUIESCE_TERMINALS)."""
  return self.call(0,'os_quiesce_step_to',(0,6,0))&0xffffffff
 def request(self):
  self.requests.append((self.uc.reg_read(prior.fault.REGS[1]),self.uc.reg_read(prior.fault.REGS[2])));return PENDING
 def result(self):return self.u32(self.quiesce+self.layout.layouts['os_quiesce']['result'])
 def done(self):
  # The close takes one owner step per transition; then it reports done.
  for _ in range(8):
   if self.u32(self.layout.address('return_done','apps/os/cpu.c')) or self.step()!=1:break
  self.pass_();return self.result()==1
 def failed(self):return self.result()==2
 def words(self):return tuple((self.u32(0x08871000+4096*d),self.u32(0x0887101c+4096*d)) for d in range(3))

def returns(image,layout,members):
 """A return in every phase closes every granted domain to its boot point, lowers only, and leaves both rails at 800 mV."""
 rows=[]
 def run(name,m,steps,closed,readbacks=(800000,800000)):
  """steps: (scripted burst results for this step, expected step result); closed: the close's completed steps."""
  for script,expected in steps:
   m.script=list(script);assert m.step()==expected,(name,script,expected)
  assert not m.requests and not m.inspections,(name,m.requests,m.inspections)
  ok=all(e!=0xffffffff for _,e in steps)
  assert m.done()==ok and m.failed()==(not ok),(name,m.done(),m.failed())
  assert m.closed==closed,(name,m.closed)
  if ok:
   assert m.words()[1]==BOOT[1],(name,[hex(w) for w in m.words()[1]])
   # The ROM return resets CPU-L and the DSU; CPU-B keeps what the image left.
   for d in (0,2):m.put32(0x08871000+4096*d,BOOT[d][0]);m.put32(0x0887101c+4096*d,BOOT[d][1])
   assert m.words()==BOOT,name
   assert 'os_cpu_return_rail_uv' in layout.symbols,'return must publish confirmed CPU rail readbacks'
   address=layout.address('os_cpu_return_rail_uv')
   raw=bytes(m.uc.mem_read(address,8));actual=struct.unpack('<2I',raw)
   assert actual==readbacks,(name,actual,readbacks)
   assert return_host.geometry(image.path)['cpu_rails']=={'address':address,'bytes':8}
   decoded=return_host.decode_rails(raw)
   assert (decoded['dcdc5_uv'],decoded['dcdc3_uv'])==readbacks,(name,decoded)
   # The host reads the owner's publication from image RAM after the return (cpu_clock in the return geometry). The
   # close always republishes: CPU-B at 1014 MHz, both rails at their confirmed readbacks, and one transition for each
   # clock step of the close or owner transition completed during the stop.
   clock=return_host.geometry(image.path)['cpu_clock']
   assert {n:p['address'] for n,p in clock.items()}=={n:layout.address(n,'apps/os/cpu.c') for n in clock},(name,clock)
   raw={n:bytes(m.uc.mem_read(p['address'],p['bytes'])) for n,p in clock.items()}
   published=return_host.decode_clock(raw['record'],raw['dsu_mhz'],raw['pattern_bits'],raw['parked_max_us'])
   assert published['published'] and (published['cpu_b_mhz'],published['cpu_b_mv'])==(1014,readbacks[1]//1000),(name,published)
   assert published['cpu_l_mv']==readbacks[0]//1000,(name,published)
   steps_done=sum(1 for c in m.closed if c[0]!='settle')+m.flights
   assert published['transitions']==steps_done,(name,published,steps_done)
  trace=[value for stage,value in m.crumb_trace if stage==0x0204]
  assert trace and trace[0]>>12==1,(name,'missing drain breadcrumb',trace)
  # START becomes INSPECT once the driver is initialized, before the first marker.
  assert all((value>>10&3)==(m.initial_owner_phase or 1) for value in trace),(name,trace)
  assert all(a!=b for a,b in zip(trace,trace[1:])),(name,'repeated unchanged marker',trace)
  if any(c[0]!='settle' for c in m.closed):assert any(value>>12==2 for value in trace),(name,'missing clock step',trace)
  if any(c[0]=='settle' for c in m.closed):assert any(value>>12==6 for value in trace),(name,'missing settle',trace)
  if ok:assert [value>>12 for value in trace[-2:]]==[4,5],(name,'missing verification/completion',trace)
  else:assert all(value>>12!=5 for value in trace),(name,'failed return reported done',trace)
  rows.append({'name':name,'passed':True,'closed':m.closed,'returned':ok,'clock_return_breadcrumbs':trace})
 F=0xffffffff
 # Before the first owner pass: the owner initializes the driver with a grant of both clusters up to bin 4's top points
 # under this boot's generation, inspects nothing, and the close reads each rail (never read: the initializer leaves 0)
 # and settles it, here to 800 mV with no write. The initializer is modeled as the production one leaves the driver.
 m=ReturnModel(image,layout,members,0,0)
 m.uc.mem_write(m.c,bytes(members['phase']));grants=[]
 m.put64(m.c+m.cf['self'],m.c);m.put64(m.c+m.cf['cookie'],m.owner)
 m.put64(m.c+m.cf['ops'],layout.address('clock_now','apps/os/cpu.c'));m.put64(m.c+m.cf['ops']+8,layout.address('clock_read','apps/os/cpu.c'))
 config_layout=layout.layouts['a733_cpu_clock_config'];grant_layout=layout.layouts['a733_cpu_clock_grant']
 def init():
  config=m.uc.reg_read(prior.fault.REGS[1])+config_layout['grant']
  g=bytes(m.uc.mem_read(config,grant_layout['perf']+4))
  grants.append((struct.unpack_from('<Q',g,grant_layout['session'])[0],struct.unpack_from('<I',g,grant_layout['clusters'])[0],
                 struct.unpack_from('<2I',g,grant_layout['max_mhz'])))
  m.uc.mem_write(m.c+m.cf['config']+config_layout['grant'],g)
  return 1
 m.hooks[layout.address('a733_cpu_clock_init')]=init
 run('return-in-START',m,[((READY,),1)],[('settle',0),('settle',1)])
 assert grants==[(GENERATION,3,(TOP[0][0],TOP[1][0]))],grants
 # CPU-L's inspection in flight: it finishes (no change); CPU-B is never inspected; nothing is above its boot point.
 m=ReturnModel(image,layout,members,1,0);m.put32(m.c+m.cf['inspect_only'],1)
 run('return-in-INSPECT',m,[((PENDING,),1),((COMPLETE,),1)],[])
 # Inspected, before the entry guard and any request: no guard, no request.
 run('return-in-REQUEST-before-any-request',ReturnModel(image,layout,members,2,0),[((READY,),1)],[])
 # CPU-B's raise to 2002 MHz in flight: it completes, then the close lowers CPU-B.
 run('return-in-REQUEST-with-request-in-flight',
     ReturnModel(image,layout,members,2,1,flight=(1,TOP[1])),
     [((PENDING,),1),((COMPLETE,),1)],[(1,1014)])
 # CPU-L's raise in flight after CPU-B's: both are lowered, CPU-B first.
 run('return-in-REQUEST-with-CPU-L-in-flight',
     ReturnModel(image,layout,members,2,2,raised=(1,),flight=(0,TOP[0])),
     [((COMPLETE,),1)],[(1,1014),(0,1014)])
 # Every domain at its top point: CPU-B (the DSU fits the cap CPU-L leaves), the DSU to 598 MHz, then CPU-L.
 run('return-in-FOLLOW',ReturnModel(image,layout,members,3,3,raised=(0,1,2)),
     [((READY,),1)],[(1,1014),(2,598),(0,1014)])
 # Thermal lowering left CPU-B at 1014 MHz: CPU-L and the DSU are still lowered.
 m=ReturnModel(image,layout,members,3,3,raised=(0,2))
 run('return-in-FOLLOW-after-CPU-B-lowered',m,[((READY,),1)],[(2,598),(0,1014)])
 # A close step that cannot finish before its deadline ends the session.
 run('return-lowering-expired',ReturnModel(image,layout,members,3,3,raised=(0,1,2)),
     [((READY,),1),((EXPIRED,),F)],[])
 # A raise can confirm 1050 mV, then expire before changing CPU-B's PLL. The applied point stays at 1014 MHz; the
 # close's settle lowers DCDC3 to that point's 800 mV.
 m=ReturnModel(image,layout,members,2,1)
 m.rail(1,1050000)
 run('return-reports-expired-raise-voltage',m,[((EXPIRED,),1)],[('settle',1)])
 # A thermal lowering of CPU-B in flight completes without its voltage write; the close lowers the DSU and CPU-L, then
 # settles DCDC3 from 1050 to 800 mV.
 m=ReturnModel(image,layout,members,3,3,raised=(0,1,2),flight=(1,(1014,*BOOT[1])))
 run('return-reports-thermal-lowering-voltage',m,[((PENDING,),1),((COMPLETE,),1)],[(2,598),(0,1014),('settle',1)])
 return rows

def retained_diagnostics(image,layout,members):
 """Actual driver setters and the real SVC recorder; only failing APIs are modeled."""
 rows=[];defines,_=cpu_crumbs.header()
 # State numbers are private to the frozen driver; guard their mapping below.
 states=('IDLE','CLOCK','RAIL','INSPECT','READ','VOLTAGE','WRITTEN','SETTLE',
         'PARK','UPDATE','LOCK','UNPARK','RELEASE')
 driver=(ROOT/'drivers/clock/a733_cpu_clock.c').read_text()
 enum=driver.split('enum { S_IDLE,',1)[1].split('};',1)[0]
 assert ('S_IDLE,'+enum).replace('\n','').replace(' ','').split(',')==['S_'+x for x in states]
 cases=[('counter-failed-idle',0,2,0,0,None,0xffff),
        ('clock-acquire-fault',1,1,0,1,('a733_clock_acquire',4),4),
        ('rail-acquire-retained',2,1,0,1,('a733_rail_poll',5),5),
        ('inspection-PMIC-invalid',3,1,0,1,('a733_pmic_submit',5),5),
        ('PMIC-result-retained',4,1,0,1,('a733_pmic_result',6),6),
        ('thermal-lowering-PLL-mismatch',9,0,1,1,None,0xffff),
        ('restore-lock-expired',10,0,2,0,None,0xffff),
        ('return-lowering-release-timeout',12,1,0,1,None,0xffff)]
 for name,state,domain,origin,closing,hook,status in cases:
  m=ReturnModel(image,layout,members,3,3,raised=(0,1,2));m.closing=closing
  c=m.cf
  m.put64(m.c+c['self'],m.c)
  m.put64(m.c+c['ops'],layout.address('clock_now','apps/os/cpu.c'))
  m.put64(m.c+c['ops']+8,layout.address('clock_read','apps/os/cpu.c'))
  m.put64(m.c+c['cookie'],m.owner)
  m.put32(m.c+c['state'],state);m.put32(m.c+c['cluster'],domain)
  m.put32(m.c+c['thermal'],origin);m.put32(m.c+c['target_mhz'],1014)
  m.put32(m.c+c['result'],2 if state else 0)
  m.put64(m.c+c['deadline'],2000000)
  # Real tokens remain live. Retain callbacks poison the modeled managers
  # after the observer, so a late snapshot would report false causes.
  for field,value in (('clock',7),('rail',9)):
   m.put64(m.c+c[field],value)
  shared=layout.address('providers')+layout.layouts['board_provider']['shared']
  nf=layout.layouts['a733_native_usb']
  clock_failed=shared+nf['clocks']+layout.layouts['a733_clock_leases']['failed']
  authority=shared+nf['rails']+layout.layouts['a733_rail_leases']['authority']
  counter_failed=shared+nf['counter']+layout.layouts['a733_counter_clock']['failed']
  def retain_clock():m.put32(clock_failed,1);return 4
  def retain_rail():m.put32(authority,1<<10);return 5
  m.hooks[layout.address('a733_clock_retain')]=retain_clock
  m.hooks[layout.address('a733_rail_retain')]=retain_rail
  if state==0:m.put32(counter_failed,1)
  m.put64(m.c+c['timer'],1000000) # already expired for RELEASE and LOCK
  if state==0:m.hooks[layout.address('a733_counter_clock_now')]=lambda:0
  if state==3:m.put32(m.c+c['inspect_only'],1)
  if hook:m.hooks[layout.address(hook[0])]=lambda value=hook[1]:value
  # Read actual PLL N=69 for CPU-L: requested N=0 makes S_UPDATE fail.
  # LOCK with the whole request expired distinguishes expiry from a lock read.
  if state==10:m.put64(m.c+c['deadline'],1000000)
  assert m.call(0,'a733_cpu_clock_poll',(m.c,))==RETAINED,name
  words={k:m.u32(0x07090000+off) for k,off in cpu_crumbs.WORDS.items()}
  failure=cpu_crumbs.board_failure(words,defines,image.path)
  if state==9:
   assert failure['group']=='cpu_pll' and failure['expected_n']==0 and failure['observed_n']==69,(name,failure)
   assert failure['domain']==domain and failure['driver_state']==state and failure['closing']==bool(closing),(name,failure)
   rows.append({'name':name,'passed':True,'failure':failure});continue
  assert failure['group']=='cpu_retained',(name,failure)
  assert (failure['driver_state'],failure['domain'],failure['origin'])==(state,domain,origin),(name,failure)
  assert (failure['phase'],failure['request_cursor'],failure['target_mhz'])==(3,3,1014),(name,failure)
  assert failure['prior_status']==(0 if state==0 else 2),(name,failure)
  assert failure['provider_status']==(None if status==0xffff else status),(name,failure)
  assert failure['closing']==bool(closing) and failure['inspection']==(state==3),(name,failure)
  assert not failure['clocks_failed'] and not failure['ledger_failed'],(name,failure)
  assert 'a733_cpu_clock.c:' in failure['caller_source'],(name,failure)
  assert m.u32(m.c+c['failed'])==1,name
  assert failure['clock_held'] and failure['rail_held'],(name,failure)
  assert m.u32(clock_failed)==1 and m.u32(authority)==1<<10,name
  assert failure['counter_failed']==(state==0),(name,failure)
  assert not failure['pmic_failed'],(name,failure)
  assert not [w for w in m.writes if 0x08871000<=w[1]<0x08874000],name
  # Repeated RETAINED and the later owner refusal cannot replace the setter.
  original={k:words[k] for k in ('fault','esr','elr','far')}
  assert m.call(0,'a733_cpu_clock_poll',(m.c,))==RETAINED,name
  m.script=[RETAINED];assert m.step()==0xffffffff,name
  assert {k:m.u32(0x07090000+cpu_crumbs.WORDS[k]) for k in original}==original,name
  rows.append({'name':name,'passed':True,'failure':failure})
 return rows

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('elf',type=Path);p.add_argument('--out',type=Path,required=True);a=p.parse_args();a.out.mkdir(parents=True,exist_ok=False)
 names={'a733_cpu_clock','a733_cpu_clock_grant','a733_cpu_clock_config','a733_cpu_clock_report','a733_thermal_policy','board_provider','a733_native_usb','a733_counter_clock','a733_clock_leases','a733_rail_leases','os_quiesce','os_boot'}
 layout=Image(a.elf,names);image=prior.fault.Image(a.elf)
 with a.elf.open('rb') as f:
  dwarf=ELFFile(f).get_dwarf_info();members=None
  for cu in dwarf.iter_CUs():
   if not cu.get_top_DIE().attributes['DW_AT_name'].value.decode().endswith('apps/os/cpu.c'):continue
   for d in cu.iter_DIEs():
    if d.tag=='DW_TAG_variable' and d.attributes.get('DW_AT_name') and d.attributes['DW_AT_name'].value==b'owner':
     members={c.attributes['DW_AT_name'].value.decode():int(c.attributes['DW_AT_data_member_location'].value) for c in d.get_DIE_from_attribute('DW_AT_type').iter_children() if c.tag=='DW_TAG_member'}
 assert members and members['driver']==0
 rows=[]
 # The publication's packing (pack() in apps/os/cpu.c): 11-bit points and voltages, then a 20-bit transition count.
 word=1794|2002<<11|1000<<22|1050<<33|3<<44
 assert return_host.decode_clock(struct.pack('<Q',word),struct.pack('<I',1274),struct.pack('<I',2),struct.pack('<Q',31))=={
  'published':True,'cpu_l_mhz':1794,'cpu_b_mhz':2002,'cpu_l_mv':1000,'cpu_b_mv':1050,'transitions':3,'dsu_mhz':1274,
  'pattern_bits':2,'parked_max_us':31,'source':'CPU clock owner publication at return'}
 rows.append({'name':'clock-publication-readout','passed':True})
 # CPU-B's top point first, then CPU-L's, one request a pass while each is in flight.
 m=Model(image,layout,members);assert m.step()==1 and m.requests==[(1,2002)]
 assert m.step()==1 and m.requests==[(1,2002),(0,1794)]
 rows.append({'name':'requests-CPU-B-then-CPU-L','passed':True})
 # Each request waits for its domain's sensor: CPU-B for channel 0 (bit 0), CPU-L for channel 3 (bit 3).
 m=Model(image,layout,members);pf=layout.layouts['a733_thermal_policy'];m.put32(m.p+pf['published_seen'],31&~1)
 assert m.step()==1 and not m.requests;m.put32(m.p+pf['published_seen'],1)
 assert m.step()==1 and m.requests==[(1,2002)]
 assert m.step()==1 and m.requests==[(1,2002)];m.put32(m.p+pf['published_seen'],9)
 assert m.step()==1 and m.requests==[(1,2002),(0,1794)]
 rows.append({'name':'each-request-waits-for-its-sensor','passed':True})
 # The formatter must publish the applied DSU point, not its boot snapshot.
 m=Model(image,layout,members);cf=layout.layouts['a733_cpu_clock'];reported=[]
 assert m.call(0,'os_cpu_admit')==1
 def clock_line():
  reported.append(m.u32(m.uc.reg_read(UC_ARM64_REG_SP)))
  return 1
 m.hooks[layout.address('snprintf')]=clock_line
 def formatted_dsu():
  assert m.call(0,'os_cpu_clock_line',(0x41ef0000,512))==1
  return reported[-1]
 m.hooks[layout.address('a733_cpu_clock_burst')]=lambda:2
 # A completion with no applied DSU point keeps the decoded boot value.
 assert m.step()==1 and formatted_dsu()==494
 m.put32(m.owner+members['phase'],2);m.put32(m.owner+members['cluster'],3)
 m.put32(m.owner+members['ready'],0);m.put32(m.owner+members['count'],2)
 m.hooks[layout.address('a733_cpu_clock_burst')]=lambda:1
 assert m.step()==1 and m.call(0,'os_cpu_clock_ready')==0 and formatted_dsu()==494
 m.put32(m.c+cf['applied_mhz']+8,1274)
 m.hooks[layout.address('a733_cpu_clock_burst')]=lambda:2
 assert m.step()==1 and m.call(0,'os_cpu_clock_ready')==1 and formatted_dsu()==1274
 assert m.u32(m.owner+members['count'])==3
 rows.append({'name':'formatter-publishes-completed-DSU-point','passed':True})
 rows+=returns(image,layout,members)
 rows+=retained_diagnostics(image,layout,members)
 save(a.out/'results.json',{'scope':'the image\'s clock owner, close planner and failure setters with a modeled driver API, counter and clock-token status; no hardware','cases':rows})
 print('PASS os CPU clock owner:',len(rows),'ordering, publication, stop and retained-failure cases')
if __name__=='__main__':main()
