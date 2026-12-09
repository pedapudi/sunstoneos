#!/usr/bin/env python3
"""The pinned A733 H.264 encoder library's register programming for any picture size and format, from its own instructions in isolated Unicorn.

The instruction-reference harness of the stage 3 reference model (git history: checks/h264-encode-reference.py, 2026-10-21), with its
inputs generated instead of read from fixtures: the library's VencBaseConfig and VencInputBuffer for the requested picture (LP64 layout,
checked against vencoder.h), the stage 1 fixture's parameter block (High 100 unless --profile says otherwise, CAVLC, fixed QP 26, 30 fps) with the level the picture
needs, and the fixed-QP and VBV settings. It runs H264EncOpenVer2, H264SetParameterVer2 (three blocks), H264InitVer2 and
H264EncEncodeVer2 for the requested number of pictures and writes result.json with every MMIO write in order (offset, width, value, phase)
and every allocation. Memory, waits and MMIO are host models and no device is touched; the modeled entropy bytes prove framing only."""
import argparse,hashlib,json,struct,gzip,pickle
from pathlib import Path
from elftools.elf.elffile import ELFFile
from unicorn import Uc,UC_ARCH_ARM64,UC_MODE_ARM,UC_HOOK_CODE,UC_HOOK_MEM_WRITE,UC_HOOK_MEM_READ,UC_HOOK_MEM_INVALID
from unicorn.arm64_const import *
REGS=[UC_ARM64_REG_X0,UC_ARM64_REG_X1,UC_ARM64_REG_X2,UC_ARM64_REG_X3,UC_ARM64_REG_X4,UC_ARM64_REG_X5,UC_ARM64_REG_X6,UC_ARM64_REG_X7]
RAM=0x10000000;OPS=RAM+0x2000;VECTX=RAM+0x3000;LEVEL=RAM+0x4000;CONFIG=RAM+0x5000;FRAME=RAM+0x6000;VALUE=RAM+0x7000;HEAP=RAM+0x100000;INPUT=0x16000000;STOP=0x300ff000;STACK=0x300fe000;STUB=0x30000000;MMIO=0x01c10000
PINS={'libvenc_base.so':'5282b1cd4f69014bb11b3dba9e13daa734de2407c39f4dec3566b7af534b599d','libvenc_codec.so':'b39fcc6e9c0b7deb58cfd4263c93825135c662fcc770b869d78caa5af91097cb','libVE.so':'3af49a5eb24f6832518a858274fb206d60e490985bff02f5d5be36d053f65be4'}
def main():
 p=argparse.ArgumentParser(description=__doc__)
 for n in ['libraries','output']:p.add_argument('--'+n,type=Path,required=True)
 p.add_argument('--width',type=int,default=640);p.add_argument('--height',type=int,default=480);p.add_argument('--stride',type=int,default=0)
 p.add_argument('--format',type=int,default=0,help='VENC_PIXEL_FMT value: 0 NV12, 1 NV21, 2 I420, 3 YV12')
 p.add_argument('--level',type=int,default=0,help='H.264 level_idc (0: the smallest that holds the picture at 30 fps)')
 p.add_argument('--profile',type=int,default=100,choices=[66,77,100],help='H.264 profile_idc of the parameter block')
 p.add_argument('--router-only',action='store_true')
 p.add_argument('--resume',type=Path)
 
 
 p.add_argument('--frames',type=int,choices=range(65),default=0)
 # --release takes and frees each output as an acknowledging caller would;
 # --entropy sets the modeled per-picture payload, to observe ring placement.
 p.add_argument('--release',action='store_true')
 p.add_argument('--entropy',type=int,default=512)
 p.add_argument('--case',choices=['finish','no-finish','stall','mb-timeout','hw-timeout','wait-error'],default='finish')
 a=p.parse_args();a.output.mkdir(parents=True,exist_ok=False);model_identity=hashlib.sha256(Path(__file__).read_bytes()).hexdigest();external_identity={};resume_identity=None if a.resume is None else dict(path=str(a.resume.resolve()),sha256=hashlib.sha256(a.resume.read_bytes()).hexdigest());stride=a.stride or a.width
 mbs=((a.width+15)//16)*((a.height+15)//16);level=a.level or next(l for l,m in ((31,3600),(40,8192),(42,8704),(50,19660),(51,32768),(52,36864)) if mbs<=m)
 input_identity=dict(width=a.width,height=a.height,stride=stride,format=a.format,level=level,frames=a.frames)
 config=bytearray(80);struct.pack_into('<IIIIII',config,4,a.width,a.height,a.width,a.height,stride,a.format);struct.pack_into('<QQQ',config,32,0x10001000,0x10002000,0x10003000)
 # The stage 1 fixture's parameter block with the profile of --profile (High by default: the device codes the 8x8 transform), the level, fixed QP 26 throughout, 30 fps, one reference, a 2,000,000 bps rate.
 parameters=bytearray(408)
 for off,v in {0x0:a.profile,0x4:level,0xc:26,0x10:26,0x14:26,0x18:26,0x1c:26,0x24:30,0x28:30,0x2c:2000000,0x30:30,0x38:1,0x3c:1,0x58:4,0xd0:1,0xd4:26,0xd8:26}.items():struct.pack_into('<I',parameters,off,v)
 fixqp=struct.pack('<III',1,26,26);vbv=struct.pack('<I',0x400000)
 layout=dict(param_index=256,fixqp_index=262,vbv_index=15)
 plane=stride*a.height*3//2;slot=(plane+0xfffff)&~0xfffff;INPUTS=[INPUT,INPUT+slot]
 def frame_bytes(k):
  d=bytearray(376);y=INPUTS[k&1];struct.pack_into('<Iq',d,0,17+k,k*33333);struct.pack_into('<4Q',d,0x18,y,y+stride*a.height,y,y+stride*a.height);struct.pack_into('<III',d,0x38,a.width,a.height,16);return bytes(d)
 u=Uc(UC_ARCH_ARM64,UC_MODE_ARM)
 for start,n in [(0,0x100000),(0x1000000,0x100000),(0x2000000,0x100000),(RAM,0x6000000),(INPUT,0x4000000),(STUB,0x100000),(MMIO,0x1000)]:u.mem_map(start,n)
 u.reg_write(UC_ARM64_REG_CPACR_EL1,3<<20)
 images=[];symbols={};stubs={};stubnames={};allocations=[];events=[];trace=[];phase=['setup'];heap=[HEAP];ctx=[0];ring=[0];trigger=[False];waits=[0]
 def put(address,value,fmt='Q'):u.mem_write(address,struct.pack('<'+fmt,value))
 def get(address,fmt='Q'):return struct.unpack('<'+fmt,u.mem_read(address,struct.calcsize(fmt)))[0]
 def stub(name):
  if name not in stubs:stubs[name]=STUB+16*len(stubs);stubnames[stubs[name]]=name
  return stubs[name]
 names=['libvenc_codec.so','libvenc_base.so','libVE.so']
 for i,name in enumerate(names):
  path=a.libraries/name;digest=hashlib.sha256(path.read_bytes()).hexdigest();assert name not in PINS or digest==PINS[name];f=path.open('rb');elf=ELFFile(f);base=i*0x1000000;images.append((name,base,elf,f,digest))
  for segment in elf.iter_segments():
   if segment['p_type']=='PT_LOAD':u.mem_write(base+segment['p_vaddr'],segment.data())
  for s in elf.get_section_by_name('.symtab').iter_symbols():
   if s['st_value'] and s['st_shndx']!='SHN_UNDEF':symbols.setdefault(s.name,base+s['st_value'])
 model={'cdc_malloc','cdc_calloc','cdc_free','malloc','calloc','free','memset','memcpy','memmove','memcmp','printf','puts','pthread_mutex_init','pthread_mutex_lock','pthread_mutex_unlock','pthread_mutex_destroy','__EncAdapterMemPalloc','__EncAdapterMemNoCachePalloc','__EncAdapterMemPfree','__EncAdapterMemFlushCache','__EncAdapterMemGetPhysicAddress'}
 for name,base,elf,f,digest in images:
  for section_name in ['.rela.dyn','.rela.plt']:
   section=elf.get_section_by_name(section_name)
   if section is None:continue
   table=elf.get_section(section['sh_link'])
   for rel in section.iter_relocations():
    s=table.get_symbol(rel['r_info_sym']);n=s.name;t=rel['r_info_type']
    if t==1027:value=base+rel['r_addend']
    elif n=='GLOBAL_LOG_LEVEL':value=LEVEL
    elif n in model:value=stub(n)
    elif n in symbols:value=symbols[n]+rel['r_addend']
    else:value=stub(n)
    put(base+rel['r_offset'],value)
 for n in model:
  if n in symbols:stubnames[symbols[n]]=n
 def alloc(n,kind):
  assert 0<n<=0x2000000;start=(heap[0]+4095)&~4095;heap[0]=start+((n+4095)&~4095);assert heap[0]<INPUT;u.mem_write(start,bytes(n));allocations.append(dict(address=start,bytes=n,kind=kind,phase=phase[0]));return start
 def ret(value=0):u.reg_write(REGS[0],value&0xffffffffffffffff);u.reg_write(UC_ARM64_REG_PC,u.reg_read(UC_ARM64_REG_LR))
 def hook(m,pc,size,unused):
  if pc==STOP:m.emu_stop();return
  name=stubnames.get(pc)
  if name is None:return
  v=[m.reg_read(r) for r in REGS];events.append(dict(name=name,args=v[:4],phase=phase[0]))
  if name in ['malloc','calloc','cdc_malloc','cdc_calloc']:ret(alloc(v[0]*(v[1] if name in ['calloc','cdc_calloc'] else 1),name))
  elif name in ['__EncAdapterMemPalloc','__EncAdapterMemNoCachePalloc']:ret(alloc(v[1],name))
  elif name=='memset':assert v[2]<=0x800000;m.mem_write(v[0],bytes([v[1]&255])*v[2]);ret(v[0])
  elif name in ['memcpy','memmove']:assert v[2]<=0x800000;m.mem_write(v[0],bytes(m.mem_read(v[1],v[2])));ret(v[0])
  elif name=='memcmp':ret(int(bytes(m.mem_read(v[0],v[2]))!=bytes(m.mem_read(v[1],v[2]))))
  elif name=='__EncAdapterMemGetPhysicAddress':ret(v[1])
  # libcdc_base.so CdcIonGetMemType0x5900..0x5918 returns constant1.
  elif name=='CdcIonGetMemType':ret(1)
  elif name=='clock_gettime':put(v[1],1);put(v[1]+8,waits[0]*33333333);ret(0)
  elif name in ['free','cdc_free','printf','puts','__EncAdapterMemPfree','__EncAdapterMemFlushCache'] or name.startswith('pthread_mutex_'):ret(0)
  elif name=='MODEL_WAIT':
   waits[0]+=1;assert trigger[0]
   if a.case=='wait-error':ret(-1);return
   start=get(MMIO+0xb88,'I');end=start+a.entropy*8;assert end<=get(MMIO+0xb8c,'I'),('limit',hex(start),hex(end));out=(get(MMIO+0xb80,'I')<<8)+start//8
   assert any(x['address']<=out and out+a.entropy<=x['address']+x['bytes'] for x in allocations if x['kind']=='__EncAdapterMemPalloc'),('ring end',hex(out))
   m.mem_write(out,bytes([0x55])*a.entropy);put(MMIO+0xb1c,0x200|{'finish':1,'no-finish':0,'stall':2,'mb-timeout':4,'hw-timeout':8}[a.case],'I');put(MMIO+0xb90,end,'I');ret(0)
  elif name in ['MODEL_RESET','MODEL_ENABLE','MODEL_DISABLE','MODEL_SET_VE_MODE','MODEL_LOCK','MODEL_UNLOCK']:ret(0)
  else:raise RuntimeError(('unmodeled external boundary',name,hex(pc),v[:4]))
 def write(m,access,address,size,value,unused):
  trace.append(dict(phase=phase[0],pc=m.reg_read(UC_ARM64_REG_PC),offset=address-MMIO,width=size,value=value))
  if address==MMIO+0xb18 and value==8:trigger[0]=True
 def read(m,access,address,size,value,unused):
  if address==MMIO+0xb1c and not trigger[0]:put(address,0x200,'I')
 def invalid(m,access,address,size,value,unused):raise RuntimeError(('unmapped',access,hex(address),hex(m.reg_read(UC_ARM64_REG_PC))))
 for pc in sorted(set(stubnames)|{STOP}):u.hook_add(UC_HOOK_CODE,hook,begin=pc,end=pc)
 # Additional modeled operation-table callbacks are allocated after relocation.
 for n in ['MODEL_WAIT','MODEL_RESET','MODEL_ENABLE','MODEL_DISABLE','MODEL_SET_VE_MODE','MODEL_LOCK','MODEL_UNLOCK']:
  pc=stub(n);u.hook_add(UC_HOOK_CODE,hook,begin=pc,end=pc)
 u.hook_add(UC_HOOK_MEM_WRITE,write,begin=MMIO,end=MMIO+0xfff);u.hook_add(UC_HOOK_MEM_READ,read,begin=MMIO,end=MMIO+0xfff);u.hook_add(UC_HOOK_MEM_INVALID,invalid)
 put(LEVEL,7,'I');u.mem_write(CONFIG,bytes(config));u.mem_write(FRAME,frame_bytes(0))
 # Reuse the checked split-map router context, explicitly encoder not decoder.
 put(VECTX+0x70,2,'I');put(VECTX+0x74,3,'I');put(VECTX+0x48,MMIO);put(VECTX+0x98,0x0003331000021320);put(VECTX,0,'I');put(VECTX+4,1,'I')
 for off,name in [(0xe0,'VeGetEncoderVersion'),(0x48,'VeGetDramType'),(0x50,'VeGetPhyOffset'),(0x20,'MODEL_RESET'),(0x28,'MODEL_WAIT'),(0x40,'VeGetGroupRegAddr'),(0x80,'MODEL_ENABLE'),(0x88,'MODEL_DISABLE'),(0xf0,'MODEL_SET_VE_MODE')]:put(OPS+off,symbols[name] if name in symbols else stubs[name])
 def call(name,*values):
  phase[0]=name
  for reg,value in zip(REGS,values):u.reg_write(reg,value)
  u.reg_write(UC_ARM64_REG_SP,STACK);u.reg_write(UC_ARM64_REG_LR,STOP);u.emu_start(symbols[name],STOP,count=2000000);assert u.reg_read(UC_ARM64_REG_PC)==STOP,(name,hex(u.reg_read(UC_ARM64_REG_PC)));return u.reg_read(REGS[0])
 if a.router_only:
  routes=[call('VeGetGroupRegAddr',VECTX,group,0) for group in [0,12,14,17]];assert routes==[MMIO+0x800,MMIO+0xa00,MMIO+0xb00,MMIO+0xc00]
  (a.output/'result.json').write_text(json.dumps(dict(passed=True,router_only=True,libraries=PINS,external_inputs=external_identity,inputs=input_identity,model_sha256=model_identity,decoder_flag=0,encoder_flag=1,map=3,routes=routes,physical_access=False,scope='Actual pinned group-router instructions only; context flags derived from VideoEncCreate and VeInitialize. No reset/power/codec execution.'),indent=2)+'\n');print('PASS encoder TOP/ENCPP/ENC routing');return
 def save(stage):
  record=dict(stage=stage,model_sha256=model_identity,stub_map=stubnames,external_inputs=external_identity,inputs=input_identity,libraries=PINS,context=ctx[0],heap=heap[0],allocations=allocations,events=events,mmio=trace,memory=[(at,bytes(u.mem_read(at,n))) for at,n in [(0,0x100000),(0x1000000,0x100000),(0x2000000,0x100000),(RAM,(heap[0]-RAM+0xfff)&~0xfff),(INPUT,2*slot),(STUB,0x100000),(MMIO,0x1000)]])
  (a.output/(stage+'.pkl.gz')).write_bytes(gzip.compress(pickle.dumps(record,protocol=4),compresslevel=1))
 stage=''
 if a.resume:
  saved=pickle.loads(gzip.decompress(a.resume.read_bytes()));assert saved['inputs']==input_identity and saved['libraries']==PINS
  for at,data in saved['memory']:u.mem_write(at,data)
  resume_identity['stage']=saved['stage'];assert 'stub_map' not in saved or all(stubnames.get(k)==v for k,v in saved['stub_map'].items())
  stage=saved['stage'];ctx[0]=saved['context'];heap[0]=saved['heap'];allocations[:]=saved['allocations'];events[:]=saved['events'];trace[:]=saved['mmio'];assert stage in ['opened','configured','initialized'] or stage.startswith('frame')
 # Explicit owned lock callbacks from VeOpsS; no codec context fields patched.
 put(OPS+0x10,stubs['MODEL_LOCK']);put(OPS+0x18,stubs['MODEL_UNLOCK'])
 try:
  if not stage:ctx[0]=call('H264EncOpenVer2',CONFIG,0x21320);assert ctx[0];save('opened')
  if stage not in ['configured','initialized'] and not stage.startswith('frame'):
   for index,blob in [(layout['param_index'],parameters),(layout['fixqp_index'],fixqp),(layout['vbv_index'],vbv)]:
    u.mem_write(VALUE,bytes(blob));assert call('H264SetParameterVer2',ctx[0],index,VALUE)==0
   save('configured')
  if stage!='initialized' and not stage.startswith('frame'):assert call('H264InitVer2',ctx[0],CONFIG)==0;save('initialized')
  routes=[get(ctx[0]+off) for off in [0x270,0x278,0x280,0x288]]
  assert routes==[MMIO+0x800,MMIO+0xa00,MMIO+0xb00,MMIO+0xc00]
  first=int(stage[5:]) if stage.startswith('frame') else 0
  for i in range(first,a.frames):
   trigger[0]=False
   u.mem_write(FRAME,frame_bytes(i))
   result=call('H264EncEncodeVer2',ctx[0],FRAME);assert result==0,(result,i)
   if a.release:
    out=RAM+0x8000;u.mem_write(out,bytes(4096));assert call('H264GetOneBitstreamVer2',ctx[0],out)==0
    events.append(dict(name='OUTPUT',args=[get(out+20,'I'),get(out+24,'I'),get(out+32),get(out+40)],phase='frame'+str(i+1)));assert call('H264FreeOneBitstreamVer2',ctx[0],out)==0
   save('frame'+str(i+1))
  summary=dict(passed=True,stage=('frame'+str(a.frames)) if a.frames else 'initialized',resume=resume_identity,model_sha256=model_identity,stub_map=stubnames,routes=routes,libraries=PINS,external_inputs=external_identity,inputs=input_identity,context=ctx[0],allocations=allocations,events=events,mmio=trace,physical_access=False,scope='Isolated pinned H264 Open/SetParameter/Init only. Memory/libc callbacks modeled; frame completion/placeholder entropy bytes are modeled; no numeric encoding, reference contents, drain or physical effects.')
 except Exception as ex:
  summary=dict(passed=False,resume=resume_identity,model_sha256=model_identity,stub_map=stubnames,libraries=PINS,external_inputs=external_identity,inputs=input_identity,error=repr(ex),pc=hex(u.reg_read(UC_ARM64_REG_PC)),context=ctx[0],allocations=allocations,events=events,mmio=trace,physical_access=False)
 (a.output/'result.json').write_text(json.dumps(summary,indent=2)+'\n')
 for name,base,elf,f,digest in images:f.close()
 if not summary['passed']:raise RuntimeError(summary['error'])
 print('PASS H264 initialization',len(trace),len(allocations))
if __name__=='__main__':main()
