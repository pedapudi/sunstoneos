#!/usr/bin/env python3
"""Check descriptor identities, register layout, code bounds and C compilation."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import struct
import subprocess
from elftools.elf.elffile import ELFFile

ROOT=Path(__file__).resolve().parents[1]
GATE_RUNS = [['--build', '{output}', '--ld', '{cache}/host/usr/lib/llvm-21/bin/ld.lld']]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--build',type=Path,required=True)
p.add_argument('--cc',default='clang')
p.add_argument('--ld',default='ld.lld',help='configured AArch64-capable linker; preserve the ld.lld basename')
a=p.parse_args();a.build.mkdir(parents=True,exist_ok=True)
spec=importlib.util.spec_from_file_location('program_compile',ROOT/'tools/gpu-program-compile.py')
c=importlib.util.module_from_spec(spec);spec.loader.exec_module(c)
def program(folder,source):
    """A shipped queue program: its record, descriptor and the compiler binary rebuilt from the descriptor's words."""
    record=json.loads((ROOT/folder/'sources.json').read_text())
    text=(ROOT/folder/'program.h').read_text()
    words=[int(w,16) for w in re.findall(r'0x([0-9a-f]{8})u',text)]
    binary=bytes(c.precomp_prefix(record['metadata']))+struct.pack('<H',len(words))+bytes(1)+struct.pack('<'+'I'*len(words),*words)
    assert hashlib.sha256((ROOT/folder/source).read_bytes()).hexdigest()==record['source_sha256'],folder
    return record,text,binary

# Every shipped queue program reads its arguments once per task in unified registers (GPU_QUEUE_ABI_GRID_INLINE),
# and its descriptor reproduces from its compiler record.
PROGRAMS=[('apps/queue-add','vector_add.cl'),('apps/accel-overlap/add4','vector_add4.cl'),
          ('apps/accel-overlap/add4inline','vector_add4_inline.cl')]
cases=[]
for folder,source in PROGRAMS:
    record,text,binary=program(folder,source)
    assert record['queue_abi']=='grid_inline' and '.abi = GPU_QUEUE_ABI_GRID_INLINE,' in text,folder
    assert c.emit_queue_program(binary,record)==text,folder
    cases.append('reproducible-inline-descriptor-'+Path(folder).name)
mi,header,blobi=program('apps/queue-add','vector_add.cl')
code=blobi[8:]   # the instruction words that program.h links

def refused(name,binary,manifest):
    try:c.emit_queue_program(binary,manifest)
    except ValueError:cases.append(name)
    else:raise AssertionError(name+' accepted')

def grid_record(record):
    """A GRID record built from an inline one, as the compiler's GRID profile writes it: no queue program in this
    repository uses the GRID ABI, which the mimus kernel still does."""
    other=copy.deepcopy(record);del other['queue_abi']
    other['metadata'][1]=c.GRID_VTXINS+1;other['abi_vtxins']=c.GRID_VTXINS+1;other['explicit_vtxin_mask']=15
    other['sysval_ranges']=c.expected_sysvals(other['metadata'],3,False)
    words=blobi[8:]
    binary=bytes(c.precomp_prefix(other['metadata']))+struct.pack('<H',len(words)//4)+bytes(1)+words
    other['program_sha256']=c.digest(binary)
    return other,binary

m,blob=grid_record(mi)
assert '.abi = GPU_QUEUE_ABI_GRID,' in c.emit_queue_program(blob,m)
cases.append('accept-grid-contract-record')
for field,value in [('profile',2),('mesa_revision','0'*40),('schema','wrong'),
                    ('program_sha256','0'*64),('compiler_sha256','x'*64),
                    ('source_sha256','a'),('explicit_vtxin_mask',31),('abi_vtxins',6),
                    ('sysval_ranges',[4,1,0,3,4,3])]:
    other=copy.deepcopy(m);other[field]=value;refused('reject-'+field,blob,other)
for index,value in [(0,253),(1,6),(2,4),(3,1),(4,4),(5,1),(6,1),(7,1),(8,1),(9,1),
                    (10,64),(11,2),(12,2),(13,1),(14,1),(15,1),(16,1),(17,1)]:
    other=copy.deepcopy(m);other['metadata'][index]=value
    refused('reject-metadata-'+str(index),blob,other)
for name,binary in [('empty',bytes(8)),('short',blob[:-1]),('header',bytes([0])+blob[1:]),
                    ('reserved',blob[:7]+b'\1'+blob[8:]),('extent',blob[:5]+b'\1\0'+blob[7:])]:
    other=copy.deepcopy(m);other['program_sha256']=c.digest(binary);refused('reject-'+name,binary,other)
# Both coefficient allocations are supported. Code identity binds the complete
# compiler binary while the emitted instruction array excludes its header.
for size,coeff in [(8128,3),(4,7),(3 * 4096,3),(4 * 0xffff,3)]:
    other=copy.deepcopy(m);other['metadata'][2]=coeff
    other['sysval_ranges']=[4,1,0,3]+([4,3] if coeff==7 else [0,0])
    binary=bytes([10,5,coeff,0,0])+struct.pack('<H',size//4)+bytes(1)+bytes(size)
    other['metadata'][0]=10
    other['program_sha256']=c.digest(binary)
    assert '.coefficients = %uu'%coeff in c.emit_queue_program(binary,other)
    cases.append('accept-%d-bytes-%d-coefficients'%(size,coeff))
other=copy.deepcopy(m);other['metadata'][0]=10
# A word count beyond the compiler's 16-bit precompiled-code ABI cannot
# describe the trailing bytes, even when the source digest matches.
binary=bytes([10,5,3,0,0])+struct.pack('<H',0)+bytes(1)+bytes(4 * 0x10000)
other['program_sha256']=c.digest(binary);refused('reject-unrepresentable-pco-word-count',binary,other)
# A record whose registers do not fit the inline ABI is refused.
for field,value in [('queue_abi','grid'),('queue_abi','local'),('abi_vtxins',5),('sysval_ranges',[4,1,0,3,0,0]),
                    ('explicit_vtxin_mask',64),('explicit_vtxin_mask',0),('profile',4)]:
    other=copy.deepcopy(mi);other[field]=value;refused('reject-inline-'+field+'-'+str(value),blobi,other)
other=copy.deepcopy(mi);other['metadata'][1]=5;refused('reject-inline-metadata-1',blobi,other)
other=copy.deepcopy(m);other['queue_abi']='grid_inline';refused('reject-grid-record-as-inline',blob,other)
for mask in (1,15,63):
    other=copy.deepcopy(mi);other['explicit_vtxin_mask']=mask
    assert '.abi = GPU_QUEUE_ABI_GRID_INLINE,' in c.emit_queue_program(blobi,other)
    cases.append('accept-inline-mask-%d'%mask)
(a.build/'descriptor.c').write_text(header+'\nconst void *descriptor(void);\nconst void *descriptor(void) { return &gpu_queue_program; }\n')
for flags,suffix in [([], 'host'),(['--target=aarch64-none-elf','-ffreestanding'],'aarch64')]:
    subprocess.run([a.cc,*flags,'-std=c11','-Wall','-Wextra','-Werror','-Wpedantic',
                    '-I'+str(ROOT/'include'),'-c',str(a.build/'descriptor.c'),
                    '-o',str(a.build/(suffix+'.o'))],check=True)
# Link the actual descriptor without a live reference to its code. KEEP must
# retain the immutable application section even with --gc-sections. Both
# production scripts also define equal bounds when no program is linked.
section_name='sunstone_gpu_program'
start_name='__start_'+section_name
stop_name='__stop_'+section_name
(a.build/'entry.S').write_text('.text\n.global _start\n.global a733_smp_entry\n_start:\na733_smp_entry:\n    ret\n')
subprocess.run([a.cc,'--target=aarch64-none-elf','-c',str(a.build/'entry.S'),'-o',str(a.build/'entry.o')],check=True)
linked=[]
for script in ('platform/a733-smp-cached/link.ld','platform/qemu-smp/link.ld'):
    for nonempty in (False,True):
        tag=Path(script).parent.name+('-program' if nonempty else '-empty')
        elf=a.build/(tag+'.elf')
        objects=[str(a.build/'entry.o')]+([str(a.build/'aarch64.o')] if nonempty else [])
        subprocess.run([a.ld,'--gc-sections','-T',str(ROOT/script),*objects,'-o',str(elf)],check=True)
        with elf.open('rb') as stream:
            image=ELFFile(stream)
            symbols=image.get_section_by_name('.symtab')
            start=symbols.get_symbol_by_name(start_name)[0]['st_value']
            stop=symbols.get_symbol_by_name(stop_name)[0]['st_value']
            section=image.get_section_by_name(section_name)
            assert start%4 == 0 and 0x41000000 <= start <= stop < 0x41200000
            if nonempty:
                assert section is not None and section.data() == code
                assert section['sh_addr'] == start and stop-start == len(code)
                assert section['sh_flags']&2 and not section['sh_flags']&1
                symbol=symbols.get_symbol_by_name('gpu_queue_code')[0]
                assert symbol['st_value'] == start and symbol['st_size'] == len(code)
            else:
                assert start == stop and (section is None or section['sh_size'] == 0)
            linked.append({'case':tag,'start':hex(start),'stop':hex(stop),'bytes':stop-start})
            cases.append(tag+'-immutable-code-bounds' if nonempty else tag+'-defined-bounds')
result={'schema':'sunstone-gpu-queue-program-host-v2','physical_access':False,'cases':cases,
        'program_sha256':mi['program_sha256'],'linked_sections':linked}
(a.build/'result.json').write_text(json.dumps(result,indent=2)+'\n')
print(json.dumps({'cases':len(cases),'program_sha256':mi['program_sha256'],'linked_sections':linked}))
