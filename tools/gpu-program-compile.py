#!/usr/bin/env python3
"""Compile a source-admitted two-pointer kernel using pinned Mesa, offline."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess

MESA='86c7176d2dd0065555521bf8c61f208bf53c75d6'
CLC_HASH='1281aa7e7b909d496a25f145ebc72bcdebc2755aec83bdde351b700091e9a1d4'
LOCAL_SOURCE_HASHES={
 'src/imagination/pco/pco_nir.c':'9bf212b20b3a2c65eecdade6a9733836507c53824298d33e713537fff60a79b0',
 'src/imagination/pco/pco_nir_io.c':'0ee110906c2d9cac5eac7f5546ae0bb6b442e7289253f008777cdae1cfd29f1c',
 'src/imagination/pco/pco_nir_sync.c':'a79650155605cb95b0fa0f57bd1ca8377d07c9096456549e444afd765fbabfe0',
 'src/imagination/pco/pco_trans_nir.c':'a25cd9853a00759517c1787946d54689c2a092f14910cc055e5518d444b24025',
}
# The source combinations checked with the local-memory adapter. Use the
# pinned lowering or the corresponding Mesa overlay's exact source.
LOCAL_COMPUTE_OVERLAY={
 **LOCAL_SOURCE_HASHES,
 'src/imagination/pco/pco_trans_nir.c':'c5e57e4ba21402eb4d101bebadec253404948a22837cd00978a913cc46f2d19a',
}
LOCAL_WORKLOAD_OVERLAY={
 **LOCAL_COMPUTE_OVERLAY,
 'src/imagination/pco/pco_nir.c':'470c675b5a27daf1a0113961e9048835d32a304613078ffc5c449db8c64a9ea5',
 'src/imagination/pco/pco_nir_io.c':'89b8bc80613bfb1302b769af566724f930c13e60cb65b9b3e8b2824bd4e411e8',
 'src/imagination/pco/pco_trans_nir.c':'ca0622e22f9b95c72e90c5d0092d201ea82e498c00a36f67c7d2d2f48b44429b',
}
LOCAL_COISSUE_FP16_OVERLAY={
 **LOCAL_WORKLOAD_OVERLAY,
 'src/imagination/pco/pco_nir.c':'686d8619f96a85fafe269a950a0b5c0f42a2f71e4e419804bff731259f31f7a5',
 'src/imagination/pco/pco_trans_nir.c':'ea64ce3707540c1ff4a7c1f3dae5ba4c9a654c88afae7c47f286cf4b76fd0723',
}
CODE=4032
# A native session program (--session) has no package: its code is linked
# into the image and copied into two 4 KiB program pages at session open.
SESSION_CODE=8128
INPUT=4096
# A733 common-store capacity and CDM maximum (gpu_queue.h). The PCO
# precompiled header independently holds only 12 coefficient count bits.
COMMON_STORE_WORDS=256*16
PRECOMP_COEFFICIENT_MAX=(1<<12)-1
BVNC=(36<<48)|(56<<32)|(104<<16)|183

def digest(raw):return hashlib.sha256(raw).hexdigest()
def run(command,cwd,out,name,env=None):
    p=subprocess.run(command,cwd=cwd,env=env,capture_output=True,text=True)
    (out/(name+'.log')).write_text(p.stdout+p.stderr)
    if p.returncode:raise ValueError(name+' failed; inspect '+str(out/(name+'.log')))
    return p.stdout,p.stderr

def upstream_binary(build,out,compiler,predicated_cf,env):
    env={**env,'PCO_DEBUG':'' if predicated_cf else 'no_pred_cf'}
    command=[str(compiler or build/'src/imagination/pco/uscgen/pco_clc'),str(out/'kernel.spv'),str(out/'upstream.h'),str(out/'upstream.c')]
    run(command,build,out,'upstream-usc',env)
    arrays=re.findall(r'static const uint32_t \w+\[\d+\] = \{(.*?)\};',(out/'upstream.c').read_text(),re.S)
    if len(arrays)!=1:raise ValueError('Unexpected upstream program count')
    return b''.join(struct.pack('<I',int(x,16)) for x in re.findall(r'0x[0-9a-fA-F]+',arrays[0])),command

# Unified registers before the local invocation index: two pointer arguments,
# or for the inline-argument queue ABI (GPU_QUEUE_ABI_GRID_INLINE, gpu_queue.h)
# block bytes 0-7, binding 0 and block bytes 8-15.
GRID_VTXINS=4
INLINE_VTXINS=6

def metadata_valid(meta,profile,session=False,inline=False):
    if len(meta)!=18 or any(type(v) is not int or v<0 for v in meta) or (meta[0]+3)//4>63:return False
    if profile==4:
        # One hardware task: PCO removes workgroup barriers and emits direct
        # common-store accesses. No global backing, initialization or usclib.
        start=meta[2]-meta[13]
        return session and not any(meta[3:8]) and meta[8] in (0,1) and not meta[9] and \
            meta[1]==5 and start in (3,7) and meta[13]>0 and \
            meta[2]<=min(COMMON_STORE_WORDS,PRECOMP_COEFFICIENT_MAX) and not any(meta[14:]) and \
            meta[12]==1 and 0<meta[10]<=32 and 0<meta[11]<=32 and meta[10]*meta[11]==32
    if any(meta[3:10]) or any(meta[13:]):return False
    if profile==3:
        vtxins=INLINE_VTXINS+1 if inline else GRID_VTXINS+1
        return (meta[1:3]==[vtxins,7] or (session and meta[1:3]==[vtxins,3])) and meta[12]==1 and \
            0<meta[10]<=32 and 0<meta[11]<=32 and meta[10]*meta[11]==32
    return meta[2]==0 and meta[10:13]==[32,1,1] and meta[1]<=(6 if profile==2 else 4)

def precomp_prefix(meta):
    # PCO packs 12 coefficient bits followed by 12 shared-register bits.
    return bytes(meta[:2])+int(meta[2]|(meta[3]<<12)).to_bytes(3,'little')

def grid_compiler_source(original,mesa,local_memory=False,vtxins=GRID_VTXINS):
    pipeline=(mesa/'src/imagination/vulkan/pvr_arch_pipeline.c').read_text()
    if digest(pipeline.encode())!='4e2742f0534d9de7783cb1f7180b22f5c9ada27802c23a253d3143d73171c4e8':
        raise ValueError('Pinned compute sysval allocator differs')
    def extract(name):
        start=pipeline.index('static void '+name+'(');end=pipeline.index('{',start)+1;depth=1
        while depth:
            depth+=(pipeline[end]=='{')-(pipeline[end]=='}');end+=1
        return pipeline[start:end]
    functions='\n'.join(extract(x) for x in ('allocate_val','check_unused_sysvals','pvr_alloc_cs_sysvals')+ (('pvr_alloc_cs_shmem',) if local_memory else ()))
    source=original.decode().replace('static pco_shader *build_shader(',functions+'\nstatic pco_shader *build_shader(')
    # Same postprocess/allocate/translate order as the Vulkan compiler path.
    allocation=r'''
   for (unsigned u=0; u<SYSTEM_VALUE_MAX; ++u) {
      if (BITSET_TEST(nir->info.system_values_read,u) &&
          u!=SYSTEM_VALUE_LOCAL_INVOCATION_INDEX && u!=SYSTEM_VALUE_WORKGROUP_ID && u!=SYSTEM_VALUE_NUM_WORKGROUPS)
         abort();
   }
   data->common.vtxins=4; /* Two explicit pointer arguments. */
   pvr_alloc_cs_sysvals(data,nir);
'''
    if vtxins==INLINE_VTXINS:
        allocation=allocation.replace('data->common.vtxins=4; /* Two explicit pointer arguments. */',
                                      'data->common.vtxins=6; /* Inline argument block and binding 0. */')
    elif vtxins!=GRID_VTXINS:raise ValueError('Unsupported unified-register ABI')
    if local_memory:
        allocation += '\n   pvr_alloc_cs_shmem(data,nir);\n'
        # Preserve workgroup variables until the PCO lowering pass assigns their
        # byte offsets. Other address spaces retain the upstream usclib ABI.
        source=source.replace('''         NIR_PASS(_,
                  s,
                  nir_lower_vars_to_explicit_types,
                  nir_var_mem_shared,
                  glsl_get_cl_type_size_align);
''','')
        source=source.replace('.shared_addr_format = nir_address_format_62bit_generic,',
                              '.shared_addr_format = nir_address_format_32bit_offset,')
        source=source.replace('nir_var_mem_shared | nir_var_mem_global,\n                  nir_address_format_62bit_generic);',
                              'nir_var_mem_global,\n                  nir_address_format_62bit_generic);')
        # The upstream usclib tool supplies zero runtime limits. Use a bounded
        # admitted limit so PCO can select its common-store implementation.
        source=source.replace('struct pvr_device_runtime_info dev_runtime_info = { 0 };',
            'struct pvr_device_runtime_info dev_runtime_info = { .cdm_max_local_mem_size_regs = %u };' %
            COMMON_STORE_WORDS)
    return source.replace('   pco_postprocess_nir(ctx, nir, data);','   pco_postprocess_nir(ctx, nir, data);'+allocation)

def build_adapters(mesa, build, out, ninja, patched, reference_source, env):
    """Build the metadata adapter and, for grid programs, its uninstrumented reference."""
    metadata_source = out / 'pco_clc_metadata.c'
    metadata_compiler = out / 'pco_clc_metadata'
    metadata_source.write_text(patched)
    entries = json.loads((build / 'compile_commands.json').read_text())
    entry = next((e for e in entries if e['file'].endswith('/pco_clc.c')), None)
    if entry is None:
        raise ValueError(f'Missing pco_clc.c command in {build / "compile_commands.json"}')
    cc = shlex.split(entry['command'])
    cc[cc.index('-o') + 1] = str(out / 'metadata.o')
    cc[-1] = str(metadata_source)
    # Quoted local includes belong to the unchanged source directory.
    cc.append('-I' + str(mesa / 'src/imagination/pco/uscgen'))
    run(cc, build, out, 'metadata-build', env)
    link = shlex.split(subprocess.check_output(
        [str(ninja), '-t', 'commands', 'src/imagination/pco/uscgen/pco_clc'],
        cwd=build, env=env, text=True).splitlines()[-1])
    link[link.index('-o') + 1] = str(metadata_compiler)
    link = [str(out / 'metadata.o') if x == 'src/imagination/pco/uscgen/pco_clc.p/pco_clc.c.o' else x
            for x in link]
    run(link, build, out, 'metadata-link', env)
    commands = [cc, link]

    reference_compiler = None
    if reference_source is not None:
        reference_c = out / 'pco_clc_grid_reference.c'
        reference_compiler = out / 'pco_clc_grid_reference'
        reference_c.write_text(reference_source)
        substitutions = {str(out / 'metadata.o'): str(out / 'reference.o'),
                         str(metadata_source): str(reference_c),
                         str(metadata_compiler): str(reference_compiler)}
        ref_cc = [substitutions.get(arg, arg) for arg in cc]
        ref_link = [substitutions.get(arg, arg) for arg in link]
        run(ref_cc, build, out, 'reference-build', env)
        run(ref_link, build, out, 'reference-link', env)
        commands.extend((ref_cc, ref_link))
    return metadata_compiler, reference_compiler, commands


def compile_program(source,mesa,build,out,ninja,profile=1,session=False,queue_program=False,inline_arguments=False,
                    predicated_cf=True, *, env=None, adapters=None):
    """Compile a supported GPU profile and check its resource metadata.

    inline_arguments: a profile 3 queue program for GPU_QUEUE_ABI_GRID_INLINE,
    which reads its argument block from unified registers 0-1 and 4-5.

    An adapter map belongs to one sequential batch with fixed Mesa build inputs.
    Its binaries live in the output directory of the first program that uses them.
    """
    if queue_program:session=True
    if profile not in (1,2,3,4) or (session and profile not in (3,4)) or (profile==4 and not session) or \
       (inline_arguments and (profile!=3 or not queue_program)):raise ValueError('Unsupported register/dispatch ABI')
    source,mesa,build,out=map(lambda p:Path(p).resolve(),(source,mesa,build,out))
    env = os.environ if env is None else env
    out.mkdir(parents=True,exist_ok=True)
    local_source_hashes = {}
    if profile==4:
        local_source_hashes={name:digest((mesa/name).read_bytes()) for name in LOCAL_SOURCE_HASHES}
        if local_source_hashes not in (LOCAL_SOURCE_HASHES, LOCAL_COMPUTE_OVERLAY, LOCAL_WORKLOAD_OVERLAY, LOCAL_COISSUE_FP16_OVERLAY):
            raise ValueError('Pinned local-memory compiler source combination differs')
    original=(mesa/'src/imagination/pco/uscgen/pco_clc.c').read_bytes()
    if digest(original)!=CLC_HASH:raise ValueError('Pinned Mesa pco_clc source differs')
    # Instrument only metadata export; compilation passes and code output stay upstream.
    anchor='pco_shader *shader = build_shader(ctx, clone, &data);'
    export=r'''
            const pco_data *m = pco_shader_data(shader);
            fprintf(stderr,"SUNSTONE_META %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
              m->common.temps,m->common.vtxins,m->common.coeffs,m->common.shareds,
              m->common.entry_offset,m->common.scratch,m->common.spilled_temps,
              m->common.uses.atomics,m->common.uses.barriers,m->common.uses.usclib,
              m->cs.workgroup_size[0],m->cs.workgroup_size[1],m->cs.workgroup_size[2],
              m->cs.shmem.count,m->cs.zero_shmem,m->cs.global_shmem,
              m->common.uses.point_sampler,m->common.uses.ia_sampler);
            fprintf(stderr,"SUNSTONE_LOCAL_START %u\n",m->cs.shmem.start);
'''
    scan=r'''
   sunstone_vtxin_mask = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_vtxin_pco) continue;
            if (!nir_src_is_const(intr->src[0])) { sunstone_vtxin_mask = 0xffffffffu; continue; }
            unsigned first = nir_src_as_uint(intr->src[0]);
            unsigned width = intr->def.num_components;
            if (first >= 32 || width > 32-first || width == 32) { sunstone_vtxin_mask = 0xffffffffu; continue; }
            sunstone_vtxin_mask |= ((1u << width)-1u) << first;
         }
      }
   }
'''
    base_source=grid_compiler_source(original,mesa,profile==4,INLINE_VTXINS if inline_arguments else GRID_VTXINS) \
        if profile>=3 else original.decode()
    patched=base_source.replace('static pco_shader *build_shader(', 'static unsigned sunstone_vtxin_mask;\nstatic pco_shader *build_shader(')
    patched=patched.replace('   pco_postprocess_nir(ctx, nir, data);', '   pco_postprocess_nir(ctx, nir, data);'+scan)
    patched=patched.replace(anchor,anchor+export+'\n            fprintf(stderr,"SUNSTONE_VTXIN_MASK %u\\n",sunstone_vtxin_mask);\n')
    if profile>=3:
        sysvals=r'''
            fprintf(stderr,"SUNSTONE_SYSVALS %u %u %u %u %u %u\n",
              m->common.sys_vals[SYSTEM_VALUE_LOCAL_INVOCATION_INDEX].start,m->common.sys_vals[SYSTEM_VALUE_LOCAL_INVOCATION_INDEX].count,
              m->common.sys_vals[SYSTEM_VALUE_WORKGROUP_ID].start,m->common.sys_vals[SYSTEM_VALUE_WORKGROUP_ID].count,
              m->common.sys_vals[SYSTEM_VALUE_NUM_WORKGROUPS].start,m->common.sys_vals[SYSTEM_VALUE_NUM_WORKGROUPS].count);
'''
        patched=patched.replace(export,export+sysvals)
    if profile==4:
        patched=patched.replace('   pco_shader *shader = pco_trans_nir(ctx, nir, data, NULL);',
            '   nir_print_shader(nir,stderr);\n   pco_shader *shader = pco_trans_nir(ctx, nir, data, NULL);')
        patched=patched.replace('   pco_encode_ir(ctx, shader);',
            '   pco_encode_ir(ctx, shader);\n   pco_print_shader(shader,stderr,"local-memory compiler evidence");')
    reference_source = base_source if profile >= 3 else None
    key = (mesa, build, ninja, tuple(sorted(env.items())), patched, reference_source)
    tools = adapters.get(key) if adapters is not None else None
    if tools is None:
        tools = build_adapters(mesa, build, out, ninja, patched, reference_source, env)
        if adapters is not None:
            adapters[key] = tools
    metadata_compiler, reference_compiler, adapter_commands = tools
    commands = list(adapter_commands)
    includes=['include','src/compiler/libcl','src/imagination/pco/usclib','src/imagination','src/imagination/include','src']
    clc=[str(build/'src/compiler/clc/mesa_clc'),'-o',str(out/'kernel.spv'),str(source),'--']
    clc+=['-I'+str(mesa/x) for x in includes]+['-I'+str(build/'src/imagination'),'-cl-std=cl2.0','-D__OPENCL_VERSION__=200','-DHAVE___BUILTIN_FFS','-DHAVE___BUILTIN_CLZ','-DNDEBUG']
    commands.append(clc);run(clc,build,out,'spirv',env)
    usc_env={**env,'PCO_DEBUG':'' if predicated_cf else 'no_pred_cf','PYTHONDONTWRITEBYTECODE':'1'}
    cmd=[str(metadata_compiler),str(out/'kernel.spv'),str(out/'kernel.h'),str(out/'kernel.c')]
    commands.append(cmd);_,err=run(cmd,build,out,'usc',usc_env)
    lines=re.findall(r'^SUNSTONE_META (.*)$',err,re.M)
    if len(lines)!=1:raise ValueError('Require exactly one common-profile entrypoint')
    meta=list(map(int,lines[0].split()))
    masks=re.findall(r'^SUNSTONE_VTXIN_MASK (\d+)$',err,re.M)
    if len(masks)!=1:raise ValueError('Missing explicit input-register use metadata')
    explicit_mask=int(masks[0])
    if profile==2 and explicit_mask!=63:raise ValueError('Profile2 requires exactly six explicit input registers')
    if not metadata_valid(meta,profile,session,inline_arguments):
        raise ValueError('Unsupported compiler metadata: '+str(meta))
    arrays=re.findall(r'static const uint32_t \w+\[\d+\] = \{(.*?)\};',(out/'kernel.c').read_text(),re.S)
    if len(arrays)!=1:raise ValueError('Require exactly one common binary')
    blob=b''.join(struct.pack('<I',int(x,16)) for x in re.findall(r'0x[0-9a-fA-F]+',arrays[0]))
    # A queue program is linked into the application and sized on CREATE.
    # The PCO header records its word count (pco_data.h:250-263).
    if len(blob) < 12 or len(blob) != 8 + int.from_bytes(blob[5:7], 'little') * 4:
        raise ValueError('Invalid USC extent')
    if not queue_program and len(blob) - 8 > (SESSION_CODE if session else CODE - (32 if profile == 3 else 0)):
        raise ValueError('USC exceeds the diagnostic payload')
    if blob[:2]!=bytes(meta[:2]) or blob[2:5]!=precomp_prefix(meta)[2:5]:raise ValueError('Metadata/header disagreement')
    upstream,command=upstream_binary(build,out,reference_compiler,predicated_cf,env)
    commands.append(command)
    if upstream!=blob:raise ValueError('Instrumented compiler changed USC bytes')
    sysvals=[]
    if profile>=3:
        fields=re.findall(r'^SUNSTONE_SYSVALS (.*)$',err,re.M)
        if len(fields)!=1:raise ValueError('Missing compiler sysval allocation')
        sysvals=list(map(int,fields[0].split()))
        if sysvals!=expected_sysvals(meta,profile,inline_arguments) or not explicit_mask_valid(explicit_mask,inline_arguments):
            raise ValueError('Grid register ABI differs')
    if profile==4:
        starts=re.findall(r'^SUNSTONE_LOCAL_START (\d+)$',err,re.M)
        if starts!=[str(meta[2]-meta[13])]:raise ValueError('Local-memory allocator range differs')
    (out/'program.bin').write_bytes(blob)
    (out/'source.cl').write_bytes(source.read_bytes())
    manifest={'schema':'sunstone-pco-profile-v'+str(profile),'profile':profile,'session':session,'explicit_vtxin_mask':explicit_mask,'abi_vtxins':(INLINE_VTXINS+1 if inline_arguments else GRID_VTXINS+1) if profile>=3 else 6 if profile==2 else 4,'sysval_ranges':sysvals,'mesa_revision':MESA,'source_sha256':digest(source.read_bytes()),
      'spirv_sha256':digest((out/'kernel.spv').read_bytes()),'program_sha256':digest(blob),'metadata':meta,
      'compiler_sha256':digest(metadata_compiler.read_bytes()),
      'upstream_compiler_sha256':digest((build/'src/imagination/pco/uscgen/pco_clc').read_bytes()),
      'reference_compiler_sha256':digest((reference_compiler or build/'src/imagination/pco/uscgen/pco_clc').read_bytes()),
      'reference_adapter_source_sha256':digest(base_source.encode()) if profile>=3 else None,
      'metadata_export_source_sha256':digest(patched.encode()),'commands':commands,
      'predicated_cf':predicated_cf,
      'source_bounds':'Native package validation checks the selected format and resource bounds.'}
    if profile==4:
        manifest['local_source_hashes']=local_source_hashes
        manifest['source_bounds']='Native queue admission checks descriptor and resource bounds; source review establishes accesses and uniform barriers.'
    if inline_arguments:manifest['queue_abi']='grid_inline'
    if queue_program:
        manifest['queue_program']=True
        (out/'program.h').write_text(emit_queue_program(blob,manifest))
    (out/'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    return manifest

def expected_sysvals(meta,profile,inline=False):
    """Local index, workgroup id and group counts: [start, count] each."""
    coefficients=meta[2]-meta[13] if profile==4 else meta[2]
    return [INLINE_VTXINS if inline else GRID_VTXINS,1,0,3]+([4,3] if coefficients==7 else [0,0])

def explicit_mask_valid(mask,inline=False):
    """GRID reads both pointer pairs; GRID_INLINE reads any of registers 0-5."""
    return mask==15 if not inline else 0<mask<64

def emit_queue_program(blob,manifest):
    """Emit a trusted grid program after checking its compiler metadata and identity.

    program_sha256 covers the complete compiler binary, including its eight-byte
    resource header. The code array contains only the following USC instructions.
    Source admission remains an independent review requirement.
    """
    m=manifest
    meta=m.get('metadata',[])
    profile=m.get('profile')
    if profile not in (3,4) or m.get('schema')!='sunstone-pco-profile-v'+str(profile) or m.get('mesa_revision')!=MESA:
        raise ValueError('Queue program requires the pinned grid profile')
    abi=m.get('queue_abi','grid')
    if abi not in ('grid','grid_inline') or (abi=='grid_inline' and profile!=3):
        raise ValueError('Unsupported queue program ABI')
    inline=abi=='grid_inline'
    if not isinstance(meta,list) or len(meta)!=18 or any(type(v) is not int or v<0 for v in meta) or \
       not metadata_valid(meta,profile,True,inline):
        raise ValueError('Unsupported queue program metadata')
    sysval_coeffs=meta[2]-meta[13] if profile==4 else meta[2]
    mask=m.get('explicit_vtxin_mask')
    if type(mask) is not int or not explicit_mask_valid(mask,inline) or \
       m.get('abi_vtxins')!=(INLINE_VTXINS if inline else GRID_VTXINS)+1 or \
       m.get('sysval_ranges')!=expected_sysvals(meta,profile,inline):
        raise ValueError('Queue program register ABI differs')
    if len(blob)<12 or (len(blob)-8)%4 or \
       len(blob)!=8+int.from_bytes(blob[5:7],'little')*4 or blob[7]!=0 or \
       blob[:5]!=precomp_prefix(meta):
        raise ValueError('Queue program binary/header differs')
    hashes=[]
    for field in ('program_sha256','source_sha256','compiler_sha256'):
        value=m.get(field,'')
        if not isinstance(value,str) or not re.fullmatch('[0-9a-f]{64}',value):
            raise ValueError('Invalid queue program '+field)
        hashes.append(bytes.fromhex(value))
    if digest(blob)!=m['program_sha256']:raise ValueError('Queue program identity differs')
    words=struct.unpack('<'+'I'*((len(blob)-8)//4),blob[8:])
    lines=['/* SPDX-License-Identifier: MIT */','#include "gpu_queue.h"',
           'static const uint32_t gpu_queue_code[] __attribute__((section("sunstone_gpu_program"), aligned(4), used)) = {']
    for offset in range(0,len(words),8):
        lines.append('    '+', '.join('0x%08xu'%w for w in words[offset:offset+8])+',')
    lines+=['};','static const struct gpu_queue_program gpu_queue_program = {',
            '    .abi = '+('GPU_QUEUE_ABI_LOCAL' if profile==4 else 'GPU_QUEUE_ABI_GRID_INLINE' if inline else 'GPU_QUEUE_ABI_GRID')+
            ', .code_bytes = sizeof(gpu_queue_code),',
            '    .temps = %uu, .coefficients = %uu,'%(meta[0],sysval_coeffs),
            '    .local_size = {%uu, %uu, %uu}, .reserved = 0,'%tuple(meta[10:13]),
            '    .code = gpu_queue_code,']
    if profile==4:lines.append('    .local_words = %uu, .barriers = %uu,'%(meta[13],meta[8]))
    for field,raw in zip(('program_sha256','source_sha256','compiler_sha256'),hashes):
        lines.append('    .'+field+' = {'+', '.join('0x%02x'%b for b in raw)+'},')
    return '\n'.join(lines+['};',''])

def package(program,manifest,input_data,output_bytes,input_header_bytes,input_element_bytes,output_element_bytes):
    m=json.loads(Path(manifest).read_text());blob=Path(program).read_bytes();data=Path(input_data).read_bytes()
    profile=m.get('profile',1)
    if profile not in (1,2,3) or m['schema']!='sunstone-pco-profile-v'+str(profile) or m['mesa_revision']!=MESA or digest(blob)!=m['program_sha256']:raise ValueError('Program identity differs')
    if m.get('session'):raise ValueError('A session program has no package')
    if len(data)<4 or len(data)>INPUT or not 0<output_bytes<=3968 or output_bytes%4:raise ValueError('Invalid data bounds')
    meta=m['metadata']
    if not metadata_valid(meta,profile):raise ValueError('Unsupported profile')
    if blob[:5]!=precomp_prefix(meta) or meta[1]>(5 if profile==3 else 6 if profile==2 else 4) or (meta[0]+3)//4>63:raise ValueError('Compiler header/resource metadata differs')
    count=struct.unpack_from('<I',data)[0]
    groups=(count+31)//32 if profile>=2 else 0
    if profile==2 and (count>992 or m.get('explicit_vtxin_mask')!=63 or m.get('abi_vtxins')!=6):raise ValueError('Unsupported dispatch extent or register ABI')
    geometry=b''
    if profile>=3:
        if len(data)<12 or input_header_bytes<12 or m.get('sysval_ranges')!=[4,1,0,3,4,3] or m.get('explicit_vtxin_mask')!=15 or m.get('abi_vtxins')!=5:
            raise ValueError('Grid metadata/input header differs')
        width,height=struct.unpack_from('<2I',data,4);lx,ly,_=meta[10:13]
        gx,gy=(width+lx-1)//lx,(height+ly-1)//ly
        if not width or not height or width*height!=count or count>992 or gx*gy>31 or len(blob)-8>4000:raise ValueError('Grid extent exceeds supported bounds')
        geometry=struct.pack('<8I',gx,gy,1,width,height,1,1,0);groups=1
    header=struct.pack('<4IQ8I4I' ,0x50435650,profile,8288,profile,BVNC,len(blob)-8,len(data),output_bytes,struct.unpack_from('<I',data)[0],0,0,0,0,*meta[10:13],groups)
    header+=blob[:8]+bytes.fromhex(m['source_sha256'])+bytes.fromhex(m['compiler_sha256'])+struct.pack('<4I',input_header_bytes,input_element_bytes,output_element_bytes,32 if profile>=2 else 0)
    count=struct.unpack_from('<I',data)[0]
    if not count or input_header_bytes<4 or input_element_bytes<1 or output_element_bytes<1 or len(data)!=input_header_bytes+count*input_element_bytes or output_bytes!=count*output_element_bytes:raise ValueError('Caller data violates trusted element bounds')
    return header+geometry+blob[8:]+bytes(CODE-len(geometry)-(len(blob)-8))+data+bytes(INPUT-len(data))

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);sub=p.add_subparsers(dest='operation',required=True)
    c=sub.add_parser('compile')
    for x in ('source','mesa','build','output','ninja'):c.add_argument('--'+x,type=Path,required=True)
    c.add_argument('--profile',type=int,choices=(1,2,3,4),default=1)
    c.add_argument('--session',action='store_true',help='Grid profile without a package: code linked into the image')
    c.add_argument('--queue-program',action='store_true',help='Grid profile with a gpu_queue_program descriptor in program.h')
    c.add_argument('--inline-arguments',action='store_true',help='With --queue-program: the argument block in unified registers 0-1 and 4-5 (GPU_QUEUE_ABI_GRID_INLINE)')
    c.add_argument('--predicated-cf',action=argparse.BooleanOptionalAction,default=True,
                   help='Allow PCO to predicate eligible control flow (default). Disable to reproduce older captures.')
    b=sub.add_parser('package')
    for x in ('program','manifest','input','output'):b.add_argument('--'+x,type=Path,required=True)
    for x in ('output-bytes','input-header-bytes','input-element-bytes','output-element-bytes'):b.add_argument('--'+x,type=int,required=True)
    a=p.parse_args()
    if a.operation=='compile':compile_program(a.source,a.mesa,a.build,a.output,a.ninja,a.profile,a.session,a.queue_program,a.inline_arguments,a.predicated_cf)
    else:a.output.write_bytes(package(a.program,a.manifest,a.input,a.output_bytes,a.input_header_bytes,a.input_element_bytes,a.output_element_bytes))
