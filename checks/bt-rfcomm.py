#!/usr/bin/env python3
"""Check native RFCOMM against the real lower stack and pinned reference header."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess

import bt_fixture

GATE_RUNS = [
    ['--source', '{cache}/sources/bluetooth-hci', '--l2cap-source', '{cache}/sources/bluetooth-l2cap', '--sdp-source', '{cache}/sources/bluetooth-sdp', '--rfcomm-source', '{cache}/sources/bluetooth-rfcomm', '--output', '{output}'],
]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--l2cap-source',type=pathlib.Path,required=True)
p.add_argument('--sdp-source',type=pathlib.Path,required=True)
p.add_argument('--rfcomm-source',type=pathlib.Path,required=True)
p.add_argument('--output',type=pathlib.Path,required=True)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['include/bt_rfcomm.h','include/sunstone_classic.h','include/aic8800_firmware.h','include/aic8800_sdio_codec.h','include/a733_storage_digest.h','apps/os/bluetooth-measure.c','drivers/bluetooth/bt_rfcomm.c','checks/bt-rfcomm.c','checks/bt-rfcomm.py','include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','include/bt_sdp.h','drivers/bluetooth/bt_sdp.c','include/bt_l2cap.h','drivers/bluetooth/bt_l2cap.c','include/bt_acl.h','drivers/bluetooth/bt_acl.c']
files += ['checks/bt-l2cap-fixture.h', 'checks/bt-sdp-fixture.h', 'checks/bt-rfcomm-fixture.h']
manifest = bt_fixture.prepare(a, files)
commands=[]
def run(args):
    commands.append([str(x) for x in args])
    try:
        return subprocess.check_output(args,cwd=root,stderr=subprocess.STDOUT,text=True)
    except subprocess.CalledProcessError as error:
        (a.output/'failure.log').write_text(error.output)
        (a.output/'failed-commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        print(error.output,end='')
        raise
cc=shutil.which('clang-21');assert cc
exe=a.output/'bt-rfcomm-model'
log=run([cc,'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-g','-include','aic8800_firmware.h','-DBT_TEST_UART_BAUD=AIC8800_BT_UART_DEFAULT_BAUD','-DSUNSTONE_A733_BLUETOOTH_MEASURE=1','-Iinclude','-Ichecks','-I'+str(a.output),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','drivers/bluetooth/bt_l2cap.c','drivers/bluetooth/bt_sdp.c','drivers/bluetooth/bt_rfcomm.c','apps/os/bluetooth-measure.c','checks/bt-rfcomm.c','-o',str(exe)])
log+=run([str(exe)])

objects=[]
for name in ['bt_rfcomm','bt_l2cap','bt_sdp']:
    obj=a.output/(name+'.o');objects.append(obj)
    log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2','-Iinclude','-Ichecks',
              '-c','drivers/bluetooth/'+name+'.c','-o',str(obj)])
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [exe,*objects,a.output/'bt-ref.h',a.output/'l2cap-ref.h',a.output/'sdp-ref.h',a.output/'rfcomm-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['result']='RFCOMM source-byte comparison, actual SDP/UART/HCI/ACL/L2CAP composition with ASan/UBSan and native RFCOMM compilation passed; prior suites not executed.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
