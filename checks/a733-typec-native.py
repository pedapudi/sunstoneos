#!/usr/bin/env python3
"""Native Type-C composition with modeled hardware and saved fault checkpoints."""
import argparse, copy, gzip, hashlib, json, shutil, subprocess, sys, time, zlib
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm64_const import UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_LR, UC_ARM64_REG_FP, UC_ARM64_REG_PSTATE
GATE_RUNS = [['--output', '{output}']]

parser=argparse.ArgumentParser()
parser.add_argument('--repository',type=Path,default=Path(__file__).resolve().parents[1])
parser.add_argument('--output',type=Path,required=True)
parser.add_argument('--dcxo26',action='store_true')
parser.add_argument('--found-twi',action='store_true',help='Start with S_TWI1 clocked and out of reset, as a warm watchdog reset inside a stop leaves it; select stop cases after preparation (a stop before it leaves the found word)')
parser.add_argument('--block-only',action='store_true')
parser.add_argument('--stop-only',action='store_true',help='Run shutdown continuations after the nominal attachment checkpoint')
parser.add_argument('--stop-cases',nargs='+',help='Selected shutdown continuation names; omitted means all')
parser.add_argument('--resume',action='store_true',help='Reuse the frozen ELF and archived checkpoints; execute only unfinished cases')
parser.add_argument('--mode',choices=['all','build','execute'],default='all')
parser.add_argument('--steady-max-reads',type=int,default=21,help='STATUS0 reads allowed in 100 ms of attached monitoring')
# Attached monitoring refreshes status every A733_TYPEC_REFRESH_US (5 ms): 20 timed wakes of each owner in 100 ms,
# one more for the phase of the first. An empty port waits for the toggle interrupt alone: no timed wake.
parser.add_argument('--steady-max-wakes',type=int,default=21,help='timed wakes of each owner allowed in 100 ms of attached monitoring')
parser.add_argument('--fault-cases',type=int,nargs='+',choices=range(1,23),default=list(range(1,23)),
                    help='Fault continuations after nominal checkpoint setup; select failed or unexecuted cases')
args=parser.parse_args();repo=args.repository.resolve();out=args.output.resolve()
if args.resume:args.mode='execute'
cache=Path.home()/'.cache/sunstoneos';source=cache/'sources'
compiler=Path('/usr/lib/llvm-21/bin/clang').resolve()
linker=cache/'host/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf/bin/aarch64-none-elf-ld'
fr=source/'FreeRTOS-Kernel-97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2'
smp=out/'freertos-smp'
elfpath=out/'typec-native.elf';inputs={};commands=[]
def keep(p):
 p=p.resolve();data=p.read_bytes();digest=hashlib.sha256(data).hexdigest()
 if str(p) in inputs:
  assert inputs[str(p)]['sha256']==digest;return
 dest=out/'inputs'/str(p).lstrip('/');dest.parent.mkdir(parents=True,exist_ok=True);dest.write_bytes(data)
 inputs[str(p)]={'sha256':digest,'snapshot':str(dest)}
def run(cmd,name):
 r=subprocess.run([str(x) for x in cmd],cwd=repo,capture_output=True,text=True)
 commands.append({'name':name,'command':[str(x) for x in cmd],'returncode':r.returncode})
 (out/(name+'.stdout')).write_text(r.stdout);(out/(name+'.stderr')).write_text(r.stderr)
 (out/'commands.json').write_text(json.dumps(commands,indent=2)+'\n')
 if r.returncode:raise SystemExit(name+': '+r.stderr[-5000:])
def dependencies(dep):
 for f in dep.read_text().replace('\\\n',' ').split(':',1)[1].split():keep(Path(f) if Path(f).is_absolute() else repo/f)
 (out/'inputs.json').write_text(json.dumps(inputs,indent=2)+'\n')
if args.mode!='execute':
 out.mkdir(parents=True,exist_ok=False)
 (out/'assert.h').write_text('#pragma once\n_Noreturn void platform_panic(const char *,unsigned);\n#define assert(x) do {if(!(x))platform_panic(__FILE__,__LINE__);} while(0)\n')
 (out/'support.c').write_text('_Noreturn void platform_panic(const char *file,unsigned line){(void)file;(void)line;for(;;)__asm__ volatile("brk #0");}\n')
 (out/'link.ld').write_text('ENTRY(typec_native_check)\nSECTIONS { . = 0x40000000; .text : { *(.text*) } .rodata : { *(.rodata*) } .data : { *(.data*) } .bss : { *(.bss*) *(COMMON) } }\n')
 units=['checks/a733-typec.c','drivers/usb/a733_typec.c','drivers/usb/a733_typec_pd.c','platform/a733/typec_native.c','drivers/board/orangepi_zero3w.c','drivers/i2c/a733_twi.c',
  'drivers/clock/a733_clock_leases.c','drivers/power/a733_rail_leases.c','drivers/power/a733_pmic.c','drivers/power/a733_pmic_native.c',
  'drivers/pinctrl/a733_pins.c','drivers/pinctrl/a733_pin_tables.c','drivers/pinctrl/a733_pins_native.c','drivers/gpu/a733_gpu_resources.c',
  'platform/a733/counter_clock.c','arch/aarch64/device_memory.c','platform/a733/shared_locks.c','runtime/memory.c']
 for p in [Path(__file__),compiler,linker,Path(sys.executable).resolve(),*(repo/u for u in units),out/'assert.h',out/'support.c',out/'link.ld']:keep(p)
 references=['typec-host/fusb302-primary-web-extract.json','usb2-electrical/sy6280-rev1.0e.pdf','usb2-electrical/usb-typec-r2.0.pdf',
  'board-documents/schematic-v1.2.pdf','camera-research/A733_User_Manual_V1.00.pdf',
  'usb2-research/drivers/usb/typec/tcpm/fusb302.c','usb2-research/drivers/usb/typec/tcpm/fusb302_reg.h']
 for p in references:keep(source/p)
 flags=['--target=aarch64-none-elf','-std=c11','-march=armv8-a','-mgeneral-regs-only','-mstrict-align','-mno-outline-atomics',
  '-ffreestanding','-fno-builtin','-fno-stack-protector','-ffunction-sections','-fdata-sections','-fstack-usage','-O2','-g','-Wall','-Wextra','-Werror',
  '-DINCLUDE_xSemaphoreGetMutexHolder=1','-DINCLUDE_xTaskGetCurrentTaskHandle=1','-DINCLUDE_xTaskGetSchedulerState=1']
 incs=[out,repo/'include',repo/'runtime/include',fr/'include',fr/'portable/GCC/ARM_AARCH64_SRE']
 objects=[]
 for i,p in enumerate([repo/u for u in units]+[out/'support.c']):
  obj=out/(str(i)+'-'+p.stem+'.o');dep=obj.with_suffix('.d');objects.append(obj)
  run([compiler,*flags,*('-I'+str(x) for x in incs),'-MD','-MF',dep,'-c',p,'-o',obj],'compile-'+str(i));dependencies(dep)
 smp.mkdir(parents=True,exist_ok=True)
 run(['patch','--fuzz=0','--silent','-o',smp/'portmacro.h',fr/'portable/GCC/ARM_CR82/portmacro.h',repo/'patches/freertos-smp-macro.patch'],'patch-smp-macro')
 smp_dep=out/'typec-native-smp.d'
 run([compiler,*flags,*('-I'+str(x) for x in [out,repo/'platform/a733-smp-cached',repo/'include',repo/'runtime/include',fr/'include',smp]),
  '-MD','-MF',smp_dep,'-c',repo/'platform/a733/typec_native.c','-o',out/'typec-native-smp.o'],'compile-native-smp');dependencies(smp_dep)
 run([linker,'--gc-sections','-T',out/'link.ld',*objects,'-o',elfpath],'link')
 import unicorn,elftools
 venv_config=Path(sys.prefix)/'pyvenv.cfg'
 if venv_config.is_file():keep(venv_config)
 for package in [unicorn,elftools]:
  for p in Path(package.__file__).parent.rglob('*'):
   if p.is_file() and (p.suffix in ('.py','.so') or '.so.' in p.name):keep(p)
 (out/'inputs.json').write_text(json.dumps(inputs,indent=2)+'\n')
 (out/'artifacts.json').write_text(json.dumps({str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in [elfpath,*objects,out/'typec-native-smp.o']},indent=2)+'\n')
 if args.mode=='build':raise SystemExit(0)
else:
 inputs=json.loads((out/'inputs.json').read_text())
 assert all(hashlib.sha256(Path(p).read_bytes()).hexdigest()==v['sha256'] for p,v in inputs.items() if not(args.resume and Path(p)==Path(__file__).resolve()))
 assert hashlib.sha256(elfpath.read_bytes()).hexdigest()==json.loads((out/'artifacts.json').read_text())[str(elfpath)]
if args.resume:
 stamp=str(time.time_ns());runner=out/('resume-runner-'+stamp+'.py');runner.write_bytes(Path(__file__).read_bytes())
 previous=json.loads((out/'results.json').read_text());(out/('results-before-resume-'+stamp+'.json')).write_text(json.dumps(previous,indent=2)+'\n')
 completed_cases={c['name'] for c in previous['cases'] if c['passed']}
else:
 assert not (out/'results.json').exists(),'Preserve previous execution; do not replay it implicitly.'
 completed_cases=set()
with elfpath.open('rb') as f:
 elf=ELFFile(f);segments=[(s['p_vaddr'],s.data()) for s in elf.iter_segments() if s['p_type']=='PT_LOAD']
 symbols={s.name:s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
u=Uc(UC_ARCH_ARM64,UC_MODE_ARM)
regions=[(0x40000000,0x800000),(0x03400000,0x1000),(0x07010000,0x1000),(0x07025000,0x1000),
 (0x07083000,0x2000),(0x07090000,0x1000),(0x02002000,0x1000)]
for a,n in regions:u.mem_map(a,n)
for a,data in segments:u.mem_write(a,data)
def put(a,v,n=4):u.mem_write(a,int(v).to_bytes(n,'little'))
def get(a,n=4):return int.from_bytes(u.mem_read(a,n),'little')
def variable(name,n=4):return get(symbols[name],n)
def test_time():return variable('typec_test_time',8)
put(0x07090160,0x10008002 if args.dcxo26 else 0x10000002);put(0x0701019c,0x30003 if args.found_twi else 0x10001)
# The handoff that every FEL run reads on both boards: APBS1 (R_CCU+0x10) = 0x04000000, SYS_CLK24M with M=1, from PLL_REF
# (CCU+0) normalized to 24 MHz, N=96 and M=104 from the 26 MHz DCXO (0xf8675f00), N=M=96 from a 24 MHz one.
put(0x07010010,0x04000000);put(0x02002000,0xf8675f00 if args.dcxo26 else 0xf85f5f00)
put(0x07025000,0x22);put(0x07025014,0x11);put(0x07025024,5)
for base,control in [(0x07083000,0x40),(0x07084000,0)]:
 for off,v in [(0xc,control),(0x10,0xf8),(0x14,0x29 if args.dcxo26 and base==0x07083000 else 0x28),(0x20,0x30),(0x200,0xf81000),(0x210,0x80c0),(0x218,0x100010)]:put(base+off,v)
u.cpr_write(3,3,14,0,0,24000000);u.reg_write(UC_ARM64_REG_PSTATE,0x345)
u.reg_write(UC_ARM64_REG_SP,0x407ff000);u.reg_write(UC_ARM64_REG_LR,0x407fe000)
state={'bus':{0x07083000:{'wire':0},0x07084000:{'wire':0}},'fusb':{1:0x80,0xa:255,0xe:255,0xf:1},
 'pmic':{0xe:3,0x10:1,0x11:16,0x12:23},'interrupt':0,'interrupta':0,'toggled':False,'status':0,'gpio':0,'events':[],
 'translations':0,'mmio':0,'delayed_stop':False,'vbus_low_samples':[],'debounce_reads':[]}
checkpoints={};mode='nominal';panic=[];results=[];start_wall=time.monotonic();instruction_allowance=0
if args.resume:
 results=[c for c in previous['cases'] if c['passed']]
 for checkpoint_dir in sorted(out.glob('checkpoint-*')):
  cpu=json.loads((checkpoint_dir/'cpu.json').read_text())
  for i,v in enumerate(cpu['x']):u.reg_write(UC_ARM64_REG_X0+i,v)
  for reg,key in [(UC_ARM64_REG_PC,'pc'),(UC_ARM64_REG_SP,'sp'),(UC_ARM64_REG_PSTATE,'pstate'),(UC_ARM64_REG_LR,'lr'),(UC_ARM64_REG_FP,'fp')]:u.reg_write(reg,cpu[key])
  for fields,key in [((3,3,14,0,0),'cntfrq'),((3,0,7,4,0),'par_el1'),((3,0,13,0,4),'tpidr_el1'),((3,0,1,0,0),'sctlr_el1')]:u.cpr_write(*fields,cpu['system'][key])
  hardware=json.loads((checkpoint_dir/'hardware.json').read_text())
  for field in ('bus','fusb','pmic'):hardware[field]={int(k):v for k,v in hardware[field].items()}
  memory=[(b,gzip.decompress((checkpoint_dir/(hex(b)+'.bin.gz')).read_bytes())) for b,_ in regions]
  checkpoints[int(checkpoint_dir.name.split('-')[1])]=(u.context_save(),memory,hardware)

def status():
 f=state['fusb'];sw=f.get(2,0);mdac=f.get(4,0);partner=variable('typec_partner_cc')
 # typec_vbus_stuck: the switch is enabled and VBUS stays low.
 on=(bool(state['gpio']&256) and not variable('typec_vbus_stuck')) or bool(variable('typec_external_vbus'))
 if mdac&0x40:voltage=5000 if on else 0;threshold=((mdac&63)+1)*420
 else:
  selected=1 if sw&4 else 2 if sw&8 else 0
  # partner 3: Rd on both lines (a debug accessory)
  voltage=500 if selected and (selected==partner or partner==3) else 3300 if selected else 0
  # 3-1: CC1 read below the Ra threshold with both pulls, Rd in isolation. CC2 stayed Ra.
  if partner in (4,5) and selected:
   voltage=400 if partner==4 and selected==1 and sw&0xc0==0x40 else 100
  threshold=((mdac&63)+1)*42
 value=(0x80 if on else 0)|(0x20 if voltage>threshold else 0)
 state['interrupt']|=(state['status']^value)&0xa0;state['status']=value
 # Toggling stops on a result and latches I_TOGDONE once (FUSB302 data sheet, STATUS1A TOGSS and INTERRUPTA).
 if f.get(8,0)&1 and partner and not state['toggled']:state['interrupta']|=0x40;state['toggled']=True
 return value

def pd_send(tx):
 case=variable('typec_fault_case')
 sent=state.setdefault('pd_sent',[])
 index=len(sent)
 # Expected source messages and sink currents in 10 mA units.
 messages,op,maximum={20:([1,3,6,1,4],120,120),21:([1,1,3,6],90,150),22:([1,4],121,150)}[case]
 kind=messages[index] # Source_Capabilities, Accept, PS_RDY or Reject
 obj=bytes.fromhex('78 90 01 04') if kind==1 else b'' # fixed 5 V, 1200 mA, USB communication
 h=0x160|kind|(index<<9)|((len(obj)//4)<<12)
 packet=h.to_bytes(2,'little')+obj
 assert tx==b'\x12\x12\x12\x13'+bytes([0x80|len(packet)])+packet+b'\xff\x14\xfe\xa1',tx.hex()
 sent.append(test_time())
 # RETRYFAIL consumes a MessageID (PD 2.0 section 6.9.2.1.9).
 if case==21 and index==0:
  state['interrupta']|=0x10
  return
 if case==21 and index==1:assert 100000<=sent[1]-sent[0]<=200000,sent
 def frame(body):return b'\xe0'+body+zlib.crc32(body).to_bytes(4,'little')
 rx=frame((0x41|(index<<9)).to_bytes(2,'little')) # GoodCRC
 if kind==1:
  # Capability Mismatch allows a higher maximum. The operating current must fit the offer.
  if index==3:op,maximum=121,150 # New request after Get_Source_Cap
  rdo=(1<<28)|((maximum>120)<<26)|(op<<10)|maximum
  rx+=frame((0x1442 if index==3 else 0x1042).to_bytes(2,'little')+rdo.to_bytes(4,'little'))
 assert not state.get('pd_rx')
 state.update(pd_rx=list(rx),pd_kind=kind)

def fusb_read(reg):
 value=status()
 # Toggling stops on the first line where it finds Rd: CC1 when both have it.
 if reg==0x3d:
  partner=variable('typec_partner_cc')
  return ((1 if partner>=3 else partner)<<3) if state['fusb'].get(8,0)&1 else 0
 if reg==0x40:
  if state['fusb'].get(4,0)==0x40:state['vbus_low_samples'].append([test_time(),value,state['fusb'].get(2,0)])
  return value
 if reg==0x41:return 0 if state.get('pd_rx') else 0x20
 if reg==0x43:
  v=state['pd_rx'].pop(0)
  if not state['pd_rx'] and state['pd_kind'] in (4,6):put(symbols['typec_pd_ack'],state['pd_kind'])
  return v
 if reg==0x42:
  v=state['interrupt'];state['interrupt']=0;state['debounce_reads'].append([test_time(),v]);return v
 if reg==0x3e:v=state['interrupta'];state['interrupta']=0;return v
 if reg==0x3f:return 0
 return state['fusb'].get(reg,0)
def fusb_write(reg,value):
 status()
 if reg==6 and variable('typec_fault_case')>=20:
  assert value&12==(8 if variable('typec_pd_ack')==6 else 4),value
  if value==8 and variable('typec_fault_case')==20:
   body=b'\x47\x02' # Get_Source_Cap, sink message 1, after the explicit contract
   state['pd_rx']=list(b'\xe0'+body+zlib.crc32(body).to_bytes(4,'little'))
 # A device busy with an internal function does not acknowledge its address (UM10204 rev. 7 3.1.6). The data sheet
 # gives no SW_RES recovery time, so the model NACKs the next two addresses after SW_RES: the driver must STOP and start
 # the transfer again (a733_twi acknowledge polling). This is a modelling choice, not a measured FUSB302 time.
 if reg==0xc and value==1:state['fusb']={1:0x80,0xa:255,0xe:255,0xf:1};state['interrupt']=state['interrupta']=0;state['fusb_nacks']=2
 else:state['fusb'][reg]=value
 if reg==8 and not value&1:state['toggled']=False
 status();state['events'].append(['fusb',reg,value,test_time()])

def code(uc,a,n,context):
 word=get(a);masked=word&0xffffffe0;rt=word&31
 values={0xd5384240:4,0xd5381000:5,0xd53b0020:(4<<24)|(4<<16)}
 if masked==0xd53be020:
  countdown=variable('typec_cross_clock')
  if countdown:
   put(symbols['typec_cross_clock'],countdown-1)
   if countdown==1:
    put(symbols['typec_test_time'],variable('typec_access_deadline',8),8)
    put(symbols['typec_deadline_crossed'],1)
  # A line level the bus clear holds (lcr_write) is timed by polling the counter: each read moves the model 1 us.
  if state.get('lcr_hold'):put(symbols['typec_test_time'],test_time()+1,8)
  values[masked]=test_time()*24
 if masked in values:
  assert rt<29;uc.reg_write(UC_ARM64_REG_X0+rt,values[masked]);uc.reg_write(UC_ARM64_REG_PC,a+4)
 elif masked in (0xd5087800,0xd5087820):
  address=uc.reg_read(UC_ARM64_REG_X0+rt);uc.cpr_write(3,0,7,4,0,(address&~4095)|0x100)
  state['translations']+=1;put(symbols['typec_translation_count'],state['translations']);uc.reg_write(UC_ARM64_REG_PC,a+4)
def cpu_record():
 return {'pc':u.reg_read(UC_ARM64_REG_PC),'sp':u.reg_read(UC_ARM64_REG_SP),'pstate':u.reg_read(UC_ARM64_REG_PSTATE),
  'x':[u.reg_read(UC_ARM64_REG_X0+i) for i in range(29)],'lr':u.reg_read(UC_ARM64_REG_LR),'fp':u.reg_read(UC_ARM64_REG_FP),
  'system':{'cntfrq':u.cpr_read(3,3,14,0,0),'par_el1':u.cpr_read(3,0,7,4,0),
   'tpidr_el1':u.cpr_read(3,0,13,0,4),'sctlr_el1':u.cpr_read(3,0,1,0,0)}}
def archive_state(name,memory,hardware):
 dest=out/name;dest.mkdir(exist_ok=False)
 (dest/'cpu.json').write_text(json.dumps(cpu_record(),indent=2)+'\n')
 (dest/'hardware.json').write_text(json.dumps(hardware,indent=2)+'\n')
 for a,data in memory:
  with gzip.open(dest/(hex(a)+'.bin.gz'),'wb') as f:f.write(data)
def checkpoint(uc,a,n,context):
 which=uc.reg_read(UC_ARM64_REG_X0)
 if mode=='nominal' and which not in checkpoints:
  assert which in (1,2,3,4,5,9,*range(10,22))
  memory=[(b,bytes(uc.mem_read(b,size))) for b,size in regions]
  checkpoints[which]=(uc.context_save(),memory,copy.deepcopy(state))
  archive_state('checkpoint-'+str(which),memory,state)
def failure(uc,a,n,context):
 text=bytes(uc.mem_read(uc.reg_read(UC_ARM64_REG_X0),512)).split(b'\0')[0].decode(errors='replace')
 panic.append({'file':text,'line':uc.reg_read(UC_ARM64_REG_X1)});uc.emu_stop()
# A fault's containment (a733_fault_block.h) gates and resets S_TWI1 after the deadline that caused the fault: reading
# R_CCU+0x19c and writes that only clear its bits are not device access, so they may follow the deadline. Before the
# gate it ends a transfer left on the bus, also past the deadline (bounded on the raw counter): it may read STAT and the
# line control register, clear the controller's control word and drive the lines (block_off, bus_clear); no transfer.
def containment(a,value=None):
 if a in (0x07084010,0x07084020) or (a==0x0708400c and not value):return True
 return a==0x0701019c and (value is None or not value&~get(a))
# S_TWI1's line control register (LCR): bits 3:0 the forced levels and their enables as written, bit 4 the SDA line and
# bit 5 the SCL line. The FUSB302 may hold SDA low (fusb_sda_hold): for that many SCL pulses (a device stopped inside a
# byte, released when the master clocks it out), or for good (-1, as entry 1797262662786320820-62e0b2ac found on 3-1).
# fusb_shift models the device stopped inside a read byte as an I2C slave transmitter does it: SDA carries the current
# bit (a 0 holds it low), each SCL falling edge shifts the next bit out, and after the last bit the device lets SDA go.
# A START or STOP on the lines (SDA changing while SCL is high) resets the device's interface and releases SDA.
def lcr_lines(ctl):
 scl=0 if ctl&4 and not ctl&8 else 1
 shift=state.get('fusb_shift') or []
 sda=0 if (ctl&1 and not ctl&2) or state.get('fusb_sda_hold',0) or (shift and not shift[0]) else 1
 return scl,sda
def lcr_state():
 ctl=state.get('lcr',0)&15
 scl,sda=lcr_lines(ctl)
 return ctl|sda<<4|scl<<5
def lcr_write(value):
 old=state.get('lcr',0);state['lcr']=value&15
 scl0,sda0=lcr_lines(old);scl1,sda1=lcr_lines(value&15)
 # An SCL pulse ends on the rising edge: a device inside a byte moves one bit.
 if old&4 and not old&8 and not(value&4 and not value&8) and state.get('fusb_sda_hold',0)>0:state['fusb_sda_hold']-=1
 if state.get('fusb_shift'):
  if scl0 and not scl1:state['fusb_shift']=state['fusb_shift'][1:]
  elif scl0 and scl1 and sda0!=sda1:state['fusb_shift']=[]
def read(uc,access,a,n,value,context):
 if a>=0x40000000:return
 if variable('typec_deadline_crossed') and not containment(a):
  put(symbols['typec_late_mmio'],variable('typec_late_mmio')+1)
  raise AssertionError(('MMIO after return deadline',hex(a),test_time()))
 state['mmio']+=1;put(symbols['typec_mmio_count'],state['mmio'])
 if a==0x07025010:
  status();f=state['fusb']
  active=not(f.get(6,0)&0x20) and bool((state['interrupt']&~f.get(0xa,255))|(state['interrupta']&~f.get(0xe,255)))
  # Fault injection: the SY6280 enable remains high after the requested low.
  # Native pin-manager output verification must refuse the resulting readback.
  put(a,state['gpio']|(256 if variable('typec_low_fault') else 0)|(0 if active else 512));return
 if a==0x07025004 and variable('typec_pin_restore_fault') and state.get('pin_restore_written'):
  put(a,get(a)|1);return
 base=a&~4095
 if base not in state['bus']:return
 if base==0x07084000:assert state['translations']>=8
 if a==0x07084020:put(a,lcr_state());return
 state['lcr_hold']=False
 b=state['bus'][base];off=a-base
 if off in (8,0xc,0x10):
  if off==0xc and 'due' in b:
   if test_time()<b['due']:put(a,0x58 if b.get('stop') else 0x40);return
   if b.get('stop'):
    b.update(wire=0,control=0x40,status=0xf8,stop=False);b.pop('due')
  if off==8 and 'data' in b:put(a,b['data'])
  elif off==0xc and 'control' in b:put(a,b['control'])
  elif off==0x10 and 'status' in b:put(a,b['status'])
  # Advance the modeled counter after an admitted control read. The next
  # native access within this same TWI poll must observe the deadline.
  if base==0x07084000 and off==0xc and variable('typec_cross_deadline'):
   put(symbols['typec_test_time'],variable('typec_access_deadline',8),8)
   put(symbols['typec_deadline_crossed'],1);put(symbols['typec_cross_deadline'],0)
def write(uc,access,a,n,value,context):
 if a>=0x40000000:return
 if variable('typec_deadline_crossed') and not containment(a,value):
  put(symbols['typec_late_mmio'],variable('typec_late_mmio')+1)
  raise AssertionError(('MMIO after return deadline',hex(a),test_time()))
 state['mmio']+=1;put(symbols['typec_mmio_count'],state['mmio'])
 state['events'].append(['mmio',a,value,test_time()])
 if a==0x07025004 and variable('typec_pin_restore_fault') and not value&15:
  state['pin_restore_written']=True
 if a==0x07025010:
  old=state['gpio'];state['gpio']=value
  if value&256 and not old&256:
   assert not variable('typec_external_vbus')
   assert state['vbus_low_samples'] and state['vbus_low_samples'][-1][1]&0xa0==0
   assert state['vbus_low_samples'][-1][2]&12==0
  status()
  # Scheduler preemption between a write and its readback exceeds one tick
  # but remains within the accepted five-millisecond GPIO operation budget.
  if not value&256 and variable('typec_pin_delay'):
   put(symbols['typec_test_time'],test_time()+1500,8);put(symbols['typec_pin_delay'],0)
  return
 base=a&~4095
 if base not in state['bus']:return
 if a==0x07084020:lcr_write(value);state['lcr_hold']=True;return
 state['lcr_hold']=False
 b=state['bus'][base];off=a-base
 if off==8:b['data']=value;return
 # A733 manual 18.11.7 legacy control: clearing BUS_EN on an idle
 # controller disables it. The injected stale readback retains BUS_EN.
 if off==0xc and not value&0x48:
  if not variable('typec_restore_fault'):b['control']=value
  return
 if off!=0xc or not value&8:return
 wire=b['wire'];data=b.get('data',0)
 if value==0x68:
  assert wire in (0,3);b['status']=8 if wire==0 else 0x10;b['wire']=wire+1
 elif value in (0x48,0x4c):
  # A repeated START goes from wire 3 to 4 without a data byte. A write keeps feeding the FIFO.
  if 'fifo' in b or (wire==3 and base==0x07084000 and b['selected']==0x43):
   b.setdefault('fifo',[]).append(data);b['status']=0x28
  elif wire in (1,4) and base==0x07084000 and state.get('fusb_nacks'):
   assert data==(0x44 if wire==1 else 0x45);state['fusb_nacks']-=1;state['nacked_addresses']=state.get('nacked_addresses',0)+1
   b['status']=0x20 if wire==1 else 0x48;b['nacked']=True
  elif wire==1:assert data==(0x6c if base==0x07083000 else 0x44);b['status']=0x18
  elif wire==2:b['selected']=data;b['status']=0x28
  elif wire==3:
   assert base==0x07084000;fusb_write(b['selected'],data);b['status']=0x28
  elif wire==4:assert data==(0x6d if base==0x07083000 else 0x45);b['status']=0x40
  # The FUSB302 advances the register address after each byte read, except in the FIFO (0x43; data sheet table 18 note 11).
  elif wire>=5:b['data']=state['pmic'].get(b['selected'],0) if base==0x07083000 else fusb_read(b['selected']+(wire-5 if b['selected']!=0x43 else 0));b['status']=0x50 if value==0x4c else 0x58
  else:raise AssertionError(('wire',base,wire,data))
  b['wire']=wire+1
 elif value==0x58:
  if 'fifo' in b:pd_send(bytes(b.pop('fifo')))
  else:assert wire==4 or wire>=6 or b.pop('nacked',False)
  delay=250 if base==0x07084000 and b['selected']==0x40 and variable('typec_delay_stop') else 25
  if delay==250:put(symbols['typec_delay_stop'],0);state['delayed_stop']=True
  b.update(control=0x58,stop=True,due=test_time()+delay);return
 else:raise AssertionError(('control',value))
 # The injected wire fault answers every byte with 0x20; after the write address that is a NACK, which the engine STOPs
 # and starts again until its deadline, so the STOP model accepts it there.
 if base==0x07084000 and variable('typec_wire_fault'):b['status']=0x20;b['nacked']=b['wire']==2
 b['control']=0x48|(value&4);b['due']=test_time()+90
# Only special instructions need callbacks; ordinary instructions execute natively.
for base,data in segments:
 for i in range(0,len(data)-3,4):
  word=int.from_bytes(data[i:i+4],'little')&0xffffffe0
  if word in (0xd5384240,0xd5381000,0xd53b0020,0xd53be020,0xd5087800,0xd5087820):u.hook_add(UC_HOOK_CODE,code,begin=base+i,end=base+i)
u.hook_add(UC_HOOK_CODE,checkpoint,begin=symbols['typec_checkpoint'],end=symbols['typec_checkpoint'])
u.hook_add(UC_HOOK_CODE,failure,begin=symbols['platform_panic'],end=symbols['platform_panic'])
for base,size in regions[1:]:
 u.hook_add(UC_HOOK_MEM_READ,read,begin=base,end=base+size-1)
 u.hook_add(UC_HOOK_MEM_WRITE,write,begin=base,end=base+size-1)
def execute(name,start):
 global panic,instruction_allowance
 panic=[];error=None;u.reg_write(UC_ARM64_REG_PC,start)
 for chunk in range(60):
  # Each case is bounded by its own 60 chunks of 10 million instructions and 10 s; a shared budget would fail the
  # last cases whenever a case is added.
  try:u.emu_start(u.reg_read(UC_ARM64_REG_PC),0x407fe000,timeout=10000000,count=10000000)
  except Exception as exc:error=str(exc)
  instruction_allowance+=10000000
  print(json.dumps({'case':name,'chunk':chunk,'pc':hex(u.reg_read(UC_ARM64_REG_PC)),'modeled_us':test_time(),'mmio':state['mmio']}),flush=True)
  if panic or error or u.reg_read(UC_ARM64_REG_PC)==0x407fe000:break
 passed=not panic and not error and u.reg_read(UC_ARM64_REG_PC)==0x407fe000 and u.reg_read(UC_ARM64_REG_X0)==0
 result={'name':name,'passed':passed,'panic':panic,'error':error,'cpu':cpu_record(),'modeled_us':test_time(),'mmio':state['mmio']}
 results.append(result);(out/'results.json').write_text(json.dumps({'elf_sha256':hashlib.sha256(elfpath.read_bytes()).hexdigest(),'cases':results},indent=2)+'\n')
 if not passed:
  archive_state('stopped-'+name+('-'+str(time.time_ns()) if args.resume else ''),[(b,bytes(u.mem_read(b,size))) for b,size in regions],state)
  raise SystemExit('Stopped without retry: inspect preserved CPU, hardware and memory state.')
if args.resume:state=json.loads((out/'nominal-trace.json').read_text())
else:
 if args.block_only:put(symbols['typec_block_only'],1)
 execute('attach-cc1-block-read' if args.block_only else 'attach-cc1-delayed-stop-detach',symbols['typec_native_check'])
assert state['delayed_stop']
# The chip is reset and set up at bring-up, and again after each of the two times the sink leaves. The two addresses NACKed
# after each SW_RES were STOPped and started again: the set-up completed through them.
setups=1 if args.block_only else 3
assert state.get('nacked_addresses',0)==2*setups,state.get('nacked_addresses')
if not args.resume:(out/'nominal-trace.json').write_text(json.dumps(state,indent=2)+'\n')
# Source-derived expectations applied to the actual native trace, independently
# of controller state fields. No additional device execution is required.
events=state['events']
enabled=next(t for kind,a,v,t in events if kind=='mmio' and a==0x07025010 and v&256)
assert enabled-state['debounce_reads'][0][0]>=120000
# Found clocked and out of reset, preparation gates S_TWI1 off and asserts its reset before the start sequence.
assert [v for kind,a,v,t in events if kind=='mmio' and a==0x0701019c]==([0x30001,0x10001] if args.found_twi else [])+[0x30001,0x30003]
divider=[v for kind,a,v,t in events if kind=='mmio' and a==0x07084014]
assert len(divider)==1 and 24000000==100000*(1<<(divider[0]&7))*(((divider[0]>>3)&15)+1)*10
assert all(not(v&0x30) for kind,a,v,t in events if kind=='fusb' and a==2)
assert [v for kind,a,v,t in events if kind=='fusb' and a==3]==[0xb0]*setups

if args.block_only:
 assert sum(1 for kind,a,v,t in events if kind=='mmio' and a==0x0708400c and v==0x4c)==2
 assert all(hashlib.sha256(Path(p).read_bytes()).hexdigest()==v['sha256'] for p,v in inputs.items())
 (out/'completed.json').write_text(json.dumps({'result':'pass','physical':False,'scope':'actual native adapter: byte default-host regression, three-byte repeated-START block read, two ACKs, last NACK and completed STOP'},indent=2)+'\n')
 raise SystemExit(0)
assert all(which in checkpoints for which in (1,2,3,4))
legacy_cases=[] if args.stop_only else [(1,1,'attach-cc2-detach'),(2,2,'external-vbus-refusal'),(3,3,'retained-i2c-independent-power-off'),
 (4,3,'provider-stall-power-off'),(5,3,'invalid-host-token'),(6,3,'pin-lock-pending-shutdown'),(7,4,'pre-pin-authority-loss'),
 (8,3,'steady-monitor-100ms'),(8,3,'steady-monitor-100ms-poll-mutant'),
 (9,1,'empty-port-idle-100ms'),(9,1,'empty-port-idle-100ms-poll-mutant'),(10,1,'attach-debug-accessory-rd-rd-detach'),
 (11,2,'sink-leaves-before-vbus-then-returns'),(12,1,'contact-opens-at-debounce-entry'),
 (3,3,'retained-i2c-device-holds-sda'),(13,4,'prepare-sda-held-for-good'),(14,4,'prepare-sda-held-three-pulses'),
 (15,4,'prepare-status1-stopped-mid-read'),
 (16,2,'vbus-stays-low-then-attaches'),(17,2,'vbus-stays-low-then-never-discharges'),
 (18,1,'usb2-sink-with-ra'),(19,1,'sink-becomes-ra-during-debounce'),
 (20,5,'pd-1200ma'),(21,5,'pd-retry-mismatch-900ma'),(22,5,'pd-reject-1210ma')]
# The SDA holds each case starts with (lcr_state above).
sda_holds={'retained-i2c-device-holds-sda':3,'prepare-sda-held-for-good':-1,'prepare-sda-held-three-pulses':3}
for fault,point,name in legacy_cases:
 if name in completed_cases:continue
 if fault not in args.fault_cases:continue
 mode=name;context,memory,hardware=checkpoints[point]
 for a,data in memory:u.mem_write(a,data)
 u.context_restore(context);state=copy.deepcopy(hardware);put(symbols['typec_fault_case'],fault)
 state['fusb_sda_hold']=sda_holds.get(name,0);event_start=len(state['events'])
 # Neon's case (entries d222dd37, 62e0b2ac on 3-1): a warm reset stopped a STATUS1 read (idle 0x28, 0010 1000) after
 # bit 7 went out, so SDA carries bit 7 (0); the bits left are 6 to 0. A clear that ends with one more SCL falling edge
 # after SDA rises shifts out bit 4 (0), and its STOP cannot happen.
 state['fusb_shift']=[0,0,1,0,1,0,0,0] if name=='prepare-status1-stopped-mid-read' else []
 mutant=name.endswith('-poll-mutant')
 if mutant:put(symbols['typec_wait_mutant'],1)
 execute(name,u.reg_read(UC_ARM64_REG_PC))
 if fault>=20:assert state['fusb'][6]&12==(4 if fault==22 else 8)
 if fault==3:
  # Containment of a transfer the I2C fault left in flight: the controller is disabled and the bus is clocked free with
  # SDA left to the device, then ended with a START and a STOP under SCL high (LCR c, d, f, then released) before
  # S_TWI1's gate and reset.
  after=[(a,v) for kind,a,v,t in state['events'][event_start:] if kind=='mmio']
  gate=next(i for i,(a,v) in enumerate(after) if a==0x0701019c)
  lcr=[v for a,v in after[:gate] if a==0x07084020]
  assert lcr[-4:]==[0xc,0xd,0xf,0] and (0x0708400c,0) in after[:gate],lcr
  assert state['fusb_sda_hold']==0 and lcr_state()==0x30
  assert lcr.count(4)==(3 if name=='retained-i2c-device-holds-sda' else 0),lcr
 if fault==19:assert not any(v&256 for k,a,v,t in state['events'][event_start:] if k=='mmio' and a==0x07025010)
 if fault==14:assert state['fusb_sda_hold']==0
 if fault in (16,17):
  # PL8 goes low at the 275 ms rise limit, within one 5 ms read and one command of it, and high again only once off.
  switched=[(bool(v&256),t) for kind,a,v,t in state['events'][event_start:] if kind=='mmio' and a==0x07025010]
  assert switched[0][0] and not switched[1][0] and 275000<=switched[1][1]-switched[0][1]<=285000,switched
  assert any(on for on,t in switched[2:])==(fault==16),switched
 if fault==15:assert not state['fusb_shift'] and lcr_state()==0x30
 if fault in (8,9):
  waits={'polls':variable('typec_steady_polls'),'status_reads':variable('typec_steady_reads'),'mmio':variable('typec_steady_mmio'),
         'provider_wakes':variable('typec_provider_wakes'),'power_wakes':variable('typec_power_wakes')}
  print(json.dumps({name:waits}),flush=True)
  (out/(name+'.json')).write_text(json.dumps(waits,indent=2)+'\n')
  limit=args.steady_max_wakes if fault==8 else 0
  within=max(waits['provider_wakes'],waits['power_wakes'])<=limit
  # The mutant shows the count sees a poll: the one-tick loop must exceed the limit.
  assert within!=mutant,(name,waits,limit)
  if fault==8 and not mutant:assert 0<waits['status_reads']<=args.steady_max_reads
stop_cases=[(1,9,'stop-constructor'),*((1,10+i,'stop-stage-'+str(i)) for i in range(10)),
 (1,3,'stop-attached'),(2,3,'stop-inflight'),(3,3,'stop-i2c-fault'),(4,3,'stop-vbus-high'),
 (5,3,'stop-gpio-fault'),(6,3,'stop-deadline'),(7,3,'stop-transaction-deadline'),
 (8,3,'stop-gpio-busy'),(9,14,'stop-pmic-first-pending'),(9,15,'stop-pmic-second-pending'),
 (10,3,'stop-power-ack'),(12,3,'stop-control-readback'),(13,3,'stop-pin-readback'),
 (14,3,'stop-unknown-stage'),(15,3,'stop-revoked-inflight'),(27,3,'stop-after-unplug-inflight'),
 (16,18,'stop-lock-held-before-request'),(1,20,'stop-enable-pending'),(17,21,'stop-already-discharged'),
 (18,3,'stop-local-deadline-between-accesses'),(19,3,'stop-shared-deadline-between-accesses'),
 (20,3,'stop-pin-readback-after-one-tick'),(21,18,'stop-lock-contention-pending'),
 (22,3,'stop-shared-deadline-between-clock-samples'),
 *((23+k,3,'stop-in-shutdown-measure-'+str(k)) for k in range(4))]
if args.stop_cases:
 assert set(args.stop_cases)<=set(name for _,_,name in stop_cases)
 stop_cases=[case for case in stop_cases if case[2] in args.stop_cases]
for fault,point,name in stop_cases:
 if name in completed_cases:continue
 mode=name;context,memory,hardware=checkpoints[point]
 for a,data in memory:u.mem_write(a,data)
 u.context_restore(context);state=copy.deepcopy(hardware);put(symbols['typec_stop_case'],fault)
 event_start=len(state['events'])
 execute(name,u.reg_read(UC_ARM64_REG_PC))
 if fault in (1,2,9,10,15,17,20,21,23,24,25,26,27):
  assert get(0x0701019c)&0x20002==0
  assert get(0x07025004)==0
  # Register restoration follows GPIO-low readback, discharge and the power
  # task's publication. The C fixture checks the atomic publication boundary.
  after=state['events'][event_start:]
  gates=[v for kind,a,v,t in after if kind=='mmio' and a==0x0701019c]
  if point in (3,19,20,21):
   assert gates==[0x30001,0x10001]
   assert state['bus'][0x07084000]['control']&0xfc==0
  else:assert not gates
  if point==20:assert not any(kind=='mmio' and a==0x07025010 and v&256 for kind,a,v,t in after)
 (out/(name+'-trace.json')).write_text(json.dumps(state,indent=2)+'\n')
assert all(hashlib.sha256(Path(p).read_bytes()).hexdigest()==v['sha256'] for p,v in inputs.items() if not(args.resume and Path(p)==Path(__file__).resolve()))
(out/'completed.json').write_text(json.dumps({'result':'pass','nominal_runs':1,'checkpoint_continuations':len(results)-1,'fault_cases':args.fault_cases,'stop_cases':[c[2] for c in stop_cases],'physical':False,
 'inputs':len(inputs),'instruction_allowance_upper_bound':instruction_allowance,'scope':'actual native providers; modeled MMIO, scheduler and electrical qualification'},indent=2)+'\n')
