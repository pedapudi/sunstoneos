#!/usr/bin/env python3
"""Build a focused ACL/link/UART model using wire structures from pinned Linux source."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess

import bt_fixture

GATE_RUNS = [['--source', '{cache}/sources/bluetooth-hci', '--output', '{output}']]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--output',type=pathlib.Path,required=True)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','checks/bt-acl.c','checks/bt-acl.py','include/bt_acl.h','drivers/bluetooth/bt_acl.c','apps/os/bluetooth-measure.c']
manifest = bt_fixture.prepare(a, files)
commands=[]
def run(args):
    commands.append([str(x) for x in args])
    return subprocess.check_output(args,cwd=root,stderr=subprocess.STDOUT,text=True)
cc=shutil.which('clang-21');assert cc
exe=a.output/'bt-acl-model'
log=run([cc,'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-Iinclude','-I'+str(a.output),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','checks/bt-acl.c','-o',str(exe)])
log+=run([str(exe)])
measured_exe=a.output/'bt-acl-measured-model'
log+=run([cc,'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-DSUNSTONE_A733_BLUETOOTH_MEASURE=1','-Iinclude','-I'+str(a.output),
          'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','apps/os/bluetooth-measure.c','checks/bt-acl.c','-o',str(measured_exe)])
log+=run([str(measured_exe)])

objects=[]
for name in ['bt_h4','bt_hci','bt_acl']:
    obj=a.output/(name+'.o');objects.append(obj)
    log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2','-Iinclude',
              '-c','drivers/bluetooth/'+name+'.c','-o',str(obj)])
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [exe,measured_exe,*objects,a.output/'bt-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['result']='Pinned source wire-layout comparison, ASan/UBSan UART/H4/HCI/ACL composition and native compilation passed.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
