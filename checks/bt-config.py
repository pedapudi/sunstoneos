#!/usr/bin/env python3
"""Build a focused controller configuration and ACL handoff model using wire structures from pinned Linux source."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess

import bt_fixture

GATE_RUNS = [
    ['--source', '{cache}/sources/bluetooth-hci', '--output', '{output}', '--spec', '{cache}/sources/bluetooth-incoming/hci-Core-54.html'],
]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--output',type=pathlib.Path,required=True)
p.add_argument('--spec',type=pathlib.Path,required=True)
a=p.parse_args()
a.output=a.output.resolve();a.source=a.source.resolve();a.spec=a.spec.resolve()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['checks/bt-config-fixture.h','include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h','include/a733_range.h','include/aic8800_firmware.h','include/aic8800_sdio_codec.h','include/a733_storage_digest.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','checks/bt-acl-incoming.c','checks/bt-config.c','checks/bt-config.py','include/bt_acl.h','drivers/bluetooth/bt_acl.c']
files += ['include/bt_l2cap.h', 'include/bt_sdp.h', 'include/bt_rfcomm.h', 'include/bt_sdp_server.h',
          'include/bt_hfp_ag.h', 'include/sunstone_classic.h', 'include/sunstone_bonds.h',
          'drivers/bluetooth/bt_l2cap.c', 'drivers/bluetooth/bt_sdp.c', 'drivers/bluetooth/bt_rfcomm.c',
          'drivers/bluetooth/bt_sdp_server.c', 'drivers/bluetooth/bt_hfp_ag.c']
manifest = bt_fixture.prepare(a, files, hci='incoming', snapshot=True)
bt_fixture.pinned(a.spec, 'bluetooth-core-5-4-hci', manifest)
manifest['spec'] = dict(manifest['sources']['bluetooth-core-5-4-hci'], sections=['6.27','7.3.1','7.3.3','7.3.13','7.3.14','7.3.17','7.3.18','7.3.19','7.3.20'])
(a.output/'input-hashes.json').write_text(json.dumps(manifest,indent=2)+'\n')
commands=[]
def run(args):
    commands.append([str(x) for x in args])
    result=subprocess.run(args,cwd=a.output/'inputs',stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True)
    with (a.output/'commands.jsonl').open('a') as log: log.write(json.dumps({'args':commands[-1],'returncode':result.returncode})+'\n')
    with (a.output/'build.log').open('a') as log: log.write(result.stdout)
    if result.returncode: raise SystemExit(result.stdout)
    return result.stdout
cc=shutil.which('clang-21');assert cc
exe=a.output/'bt-config-model'
log=run([cc,'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-include','aic8800_firmware.h','-DBT_TEST_UART_BAUD=AIC8800_BT_UART_DEFAULT_BAUD','-Iinclude','-I'+str(a.output),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','checks/bt-config.c','-o',str(exe)])
log+=run([str(exe)])

objects=[]
for name in ['bt_hci','bt_acl','bt_l2cap','bt_sdp','bt_rfcomm','bt_sdp_server','bt_hfp_ag']:
    obj=a.output/(name+'.o');objects.append(obj)
    log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2','-Iinclude',
              '-c','drivers/bluetooth/'+name+'.c','-o',str(obj)])
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [exe,*objects,a.output/'bt-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['result']='Pinned protocol/source review, ASan/UBSan configuration and incoming handoff composition, and native HCI/ACL/L2CAP/SDP/RFCOMM/SDP-server/AG consumer compilation passed.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
