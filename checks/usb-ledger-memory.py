#!/usr/bin/env python3
"""Check build-sized USB NC leases using the native constructor."""
import argparse
import importlib.util
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from unicorn import UC_HOOK_CODE
from unicorn.arm64_const import UC_ARM64_REG_X0, UC_ARM64_REG_X2, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_LR

ROOT=Path(__file__).resolve().parents[1]
CHECK_INPUTS=['cmake/usb-host-devices.cmake','include/a733_usb_memory.h','include/a733_memory_uncached.h',
              'apps/os/owner-memory.h']
sys.path.insert(0,str(ROOT/'checks'))
import harness
import elf_image


def build(out,count):
    out.mkdir(parents=True,exist_ok=True)
    (out/'FreeRTOS.h').write_text('#include <stdint.h>\n#include <stddef.h>\n')
    (out/'task.h').write_text('#define taskSCHEDULER_NOT_STARTED 0\nint xTaskGetSchedulerState(void);\n')
    (out/'link.ld').write_text('ENTRY(a733_memory_uncached_init)\nSECTIONS { . = 0x41000000; .text : { *(.text*) } '
        '.rodata : { *(.rodata*) } . = 0x41200000; .data : { *(.data*) } .bss : { *(.bss*) *(COMMON) } }\n')
    flags=[str(harness.CLANG),'--target=aarch64-none-elf','-march=armv8-a','-std=c11','-O2','-g','-ffreestanding',
        '-fno-builtin','-fno-stack-protector','-mstrict-align','-mgeneral-regs-only','-Wall','-Wextra','-Werror',
        '-DDEVICE_MEMORY_POOL_SINGLE_THREAD=1','-DSUNSTONE_USB_LEDGER_MEMORY=1','-DSUNSTONE_USB_HOST_MEMORY=1',
        '-DSUNSTONE_USB_HOST_DEVICES='+str(count)+'u','-I'+str(out),'-I'+str(ROOT/'include'),
        '-I'+str(ROOT/'apps/os'),'-I'+str(ROOT/'runtime/include')]
    objects=[]
    for name,path in (('usb',ROOT/'apps/os/usb-memory.c'),('pool',ROOT/'runtime/device_memory_pool.c'),
                      ('fixture',ROOT/'checks/usb-ledger-memory.c')):
        obj=out/(name+'.o')
        r=subprocess.run(flags+['-c',str(path),'-o',str(obj)],capture_output=True,text=True)
        (out/(name+'.log')).write_text(r.stdout+r.stderr);r.check_returncode();objects.append(str(obj))
    elf=out/'usb-ledger-memory.elf'
    r=subprocess.run([str(harness.LLD),'-T',str(out/'link.ld'),*objects,'-o',str(elf)],capture_output=True,text=True)
    (out/'link.log').write_text(r.stdout+r.stderr);r.check_returncode()
    return elf_image.Image(elf,layout_names=())


class Machine:
    def __init__(self,image):
        self.image=image;self.uc=harness.machine();self.uc.mem_map(0x41000000,0x800000)
        for a,data in image.parts:self.uc.mem_write(a,data)
        self.el=4;self.fail_pool=False;self.trace=[]
        self.decoder=Cs(CS_ARCH_ARM64,CS_MODE_ARM)
        self.uc.hook_add(UC_HOOK_CODE,self.code)

    def code(self,u,address,size,cookie):
        if address==0x417ff000:u.emu_stop();return
        if address==self.image.address('device_memory_pool_init_typed'):
            self.trace.append('pool')
            if self.fail_pool:
                u.reg_write(UC_ARM64_REG_X0,0);u.reg_write(UC_ARM64_REG_PC,u.reg_read(UC_ARM64_REG_LR));return
        if address==self.image.address('os_owner_memory_below'):
            self.trace.append('owner' if u.reg_read(UC_ARM64_REG_X2) else 'records')
        op=next(self.decoder.disasm(bytes(u.mem_read(address,4)),address))
        if op.mnemonic=='mrs':
            dst,reg=op.op_str.lower().split(', ');assert reg=='currentel',reg
            u.reg_write(UC_ARM64_REG_X0+int(dst[1:]),self.el);u.reg_write(UC_ARM64_REG_PC,address+4)

    def call(self,name,*args):
        self.uc.reg_write(UC_ARM64_REG_SP,0x41700000);self.uc.reg_write(UC_ARM64_REG_LR,0x417ff000)
        for i,v in enumerate(args):self.uc.reg_write(UC_ARM64_REG_X0+i,v)
        self.uc.emu_start(self.image.address(name),0,count=100000)
        assert self.uc.reg_read(UC_ARM64_REG_PC)==0x417ff000,name+' did not return'
        return self.uc.reg_read(UC_ARM64_REG_X0)

    def put(self,name,value,size=4):self.uc.mem_write(self.image.address(name),value.to_bytes(size,'little'))
    def words(self):return struct.unpack('<10Q',self.uc.mem_read(self.image.address('fixture_trace'),80))


# The ledger build's data pool (include/a733_usb_memory.h: the first A733_USB_MEMORY_DATA_BYTES, under
# SUNSTONE_USB_LEDGER_MEMORY); the parent is 256 KiB of control and head records before it.
DATA_BYTES=int(re.search(r'#define A733_USB_MEMORY_DATA_BYTES (0x[0-9a-f]+)',
                         (ROOT/'include/a733_usb_memory.h').read_text()).group(1),16)


def native_cases(image,count):
    parent=0x40000+DATA_BYTES+max(0,count-4)*0xa000
    total=(parent+0x300000+0x1fffff)&~0x1fffff
    base=0x50000000
    cases=[]
    m=Machine(image)
    assert m.call('a733_memory_uncached_prepare')==1 and m.words()==(0,)*10
    p=m.call('a733_memory_uncached_init');assert p
    assert m.trace==['owner','records','pool'],m.trace
    assert m.words()[:5]==(total,0x200000,1,1<<32,1),m.words()
    assert struct.unpack('<3Q',m.uc.mem_read(p,24))==(base,base,total)
    assert m.call('a733_memory_uncached_init')==p and m.call('a733_usb_memory_parent_base')==base
    assert m.trace==['owner','records','pool'] and m.words()[9]
    assert m.call('fixture_pool_valid',0)==1
    for variant in range(1,8):assert m.call('fixture_pool_valid',variant)==0,variant
    assert m.call('fixture_pool_valid',0)==1
    assert m.call('fixture_take_parent')==base and m.call('fixture_take_jpeg')==base+parent
    assert int.from_bytes(m.uc.mem_read(image.address('fixture_clean'),4),'little')==0
    cases+=['allocate-bind-publish-once','native-pool-identity-and-backing','parent-and-retained-leases']
    for mode,expected,case in ((1,['owner'],'allocation-refused'),
                               (3,['owner','records'],'records-refused-retains-memory')):
        m=Machine(image);m.put('fixture_mode',mode)
        assert not m.call('a733_memory_uncached_init') and m.trace==expected
        assert not m.call('a733_usb_memory_parent_base')
        assert not m.call('a733_memory_uncached_init') and m.trace==expected
        cases.append(case)
    for invalid in (base+4096,(1<<32)-0x200000,(1<<64)-0x200000):
        m=Machine(image);m.put('fixture_base',invalid,8)
        assert not m.call('a733_memory_uncached_init') and m.trace==['owner']
    cases.append('unaligned-and-unreachable-refused')
    m=Machine(image);m.fail_pool=True
    assert not m.call('a733_memory_uncached_init') and m.trace==['owner','records','pool']
    assert not m.call('a733_usb_memory_parent_base')
    assert not m.call('a733_memory_uncached_init') and m.trace==['owner','records','pool']
    cases.append('typed-pool-refused-retains-memory')
    m=Machine(image);m.put('fixture_scheduler',1)
    assert not m.call('a733_memory_uncached_init') and not m.trace
    m.put('fixture_scheduler',0);assert m.call('a733_memory_uncached_init')
    cases.append('runtime-construction-refused')
    m=Machine(image);m.el=0
    assert not m.call('a733_memory_uncached_init') and not m.trace
    m.el=4;assert m.call('a733_memory_uncached_init')
    cases.append('unprivileged-construction-refused')
    return dict(devices=count,parent_bytes=parent,backing_bytes=total,cases=cases)


def cmake_cases(out):
    """Check shared device capacity and the hub depth selected at OS startup."""
    source=out/'cmake-source';source.mkdir()
    (source/'empty.c').write_text('void unused(void) {}\n')
    text='''cmake_minimum_required(VERSION 3.20)
project(usb_host_devices C)
include("@ROOT@/cmake/usb-host-devices.cmake")
add_library(sunstone-a733-os-core OBJECT empty.c)
add_library(a733-board-usb2-host OBJECT empty.c)
add_library(sunstone-os-settings INTERFACE)
sunstone_usb_host_devices(sunstone-a733-os-core a733-board-usb2-host sunstone-os-settings)
get_source_file_property(startup "@ROOT@/apps/os/main.c" COMPILE_DEFINITIONS)
set(expected_settings SUNSTONE_USB_HOST_HUB_TIERS=${EXPECTED_TIERS}u)
if(EXPECT_PD)
  list(APPEND expected_settings SUNSTONE_USB_PD_6W_QUALIFIED=1)
endif()
if(NOT startup STREQUAL expected_settings)
  message(FATAL_ERROR "OS startup has the wrong USB settings: ${startup}")
endif()
foreach(target sunstone-a733-os-core a733-board-usb2-host)
  get_target_property(value ${target} COMPILE_DEFINITIONS)
  if(NOT value STREQUAL "SUNSTONE_USB_HOST_DEVICES=${EXPECTED}u")
    message(FATAL_ERROR "${target} has the wrong device count: ${value}")
  endif()
endforeach()
get_target_property(value sunstone-os-settings INTERFACE_COMPILE_DEFINITIONS)
if(NOT value STREQUAL "SUNSTONE_USB_HOST_DEVICES=${EXPECTED}u")
  message(FATAL_ERROR "The application settings have the wrong device count: ${value}")
endif()
'''.replace('@ROOT@',str(ROOT))
    (source/'CMakeLists.txt').write_text(text)
    cases=[]
    for name,setting,expected,tiers in (('default',None,127,None),('one',1,1,1),('all',127,127,2),
                                        ('zero',0,None,None),('above',128,None,None),('word','many',None,None),
                                        ('sixth-tier',127,127,6)):
        command=['cmake','-S',str(source),'-B',str(out/('cmake-'+name)),'-G','Unix Makefiles','-DCMAKE_MAKE_PROGRAM=/usr/bin/make',
                 '-DCMAKE_C_COMPILER='+str(harness.CLANG),'-DEXPECTED='+str(expected),'-DEXPECTED_TIERS='+str(tiers or 5)]
        if name=='all':command.extend(['-DSUNSTONE_USB_PD_6W_QUALIFIED=ON','-DEXPECT_PD=ON'])
        if tiers is not None:command.append('-DSUNSTONE_USB_HOST_HUB_TIERS='+str(tiers))
        if setting is not None:command.append('-DSUNSTONE_USB_HOST_DEVICES='+str(setting))
        r=subprocess.run(command,capture_output=True,text=True)
        (out/('cmake-'+name+'.log')).write_text(r.stdout+r.stderr)
        if expected is None:assert r.returncode and '1 to 127' in r.stderr,r.stderr
        elif tiers==6:assert r.returncode and 'must be 1 to 5' in r.stderr,r.stderr
        else:r.check_returncode()
        cases.append(name)
    return cases


def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True)
    args=p.parse_args();out=args.output.resolve();out.mkdir(parents=True,exist_ok=True)
    cmake=cmake_cases(out)
    native=[native_cases(build(out/str(n),n),n) for n in (24,127)]
    harness.save(out/'result.json',dict(passed=True,physical_access=False,cmake=cmake,native=native,
        scope='Actual AArch64 OS NC-pool constructor, native binding predicate and lease allocator; owner allocation is modeled. No controller DMA executes.'))
    print('PASS USB ledger backing: 127 by default and smaller arenas, NC request, publication order, leases and refusal paths')


if __name__=='__main__':main()
