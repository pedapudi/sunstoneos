#!/usr/bin/env python3
"""Check AG control over incoming HCI, SDP and RFCOMM against pinned HFP commands."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess

import bt_fixture

GATE_RUNS = [
    ['--source', '{cache}/sources/bluetooth-hci', '--l2cap-source', '{cache}/sources/bluetooth-l2cap', '--sdp-source', '{cache}/sources/bluetooth-sdp', '--rfcomm-source', '{cache}/sources/bluetooth-rfcomm', '--hfp-source', '{cache}/sources/bluetooth-hfp', '--output', '{output}'],
]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--l2cap-source',type=pathlib.Path,required=True)
p.add_argument('--sdp-source',type=pathlib.Path,required=True)
p.add_argument('--rfcomm-source',type=pathlib.Path,required=True)
p.add_argument('--hfp-source',type=pathlib.Path,required=True)
p.add_argument('--remaining',action='store_true',help='Reuse earlier command/indicator assertions; execute unfinished ownership/error cases')
p.add_argument('--output',type=pathlib.Path,required=True)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['checks/bt-config-fixture.h','checks/bt-hfp-ag.c','checks/bt-hfp-ag.py','include/bt_hfp_ag.h','drivers/bluetooth/bt_hfp_ag.c','include/bt_sdp_server.h','drivers/bluetooth/bt_sdp_server.c','include/bt_rfcomm.h','drivers/bluetooth/bt_rfcomm.c','include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','include/bt_sdp.h','drivers/bluetooth/bt_sdp.c','include/bt_l2cap.h','drivers/bluetooth/bt_l2cap.c','include/bt_acl.h','drivers/bluetooth/bt_acl.c']
files += ['checks/bt-l2cap-fixture.h', 'checks/bt-sdp-fixture.h', 'checks/bt-rfcomm-fixture.h', 'checks/bt-hfp-fixture.h']
manifest = bt_fixture.prepare(a, files, hci='hfp')
bt_fixture.pinned(a.hfp_source / 'HFP_v1.9.pdf', 'bluetooth-hfp-HFP_v1-9-pdf', manifest)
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
# Both call-control settings: the default build without it, and the option
# that keeps it for HFP conformance.
log='';executables=[];objects=[]
for suffix,defines in (('',[]),('-calls',['-DSUNSTONE_BT_HFP_CALL_CONTROL=1'])):
    exe=a.output/('bt-hfp-ag-model'+suffix);executables.append(exe)
    log+=run([cc,'-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-g',*defines,'-Iinclude','-Ichecks','-I'+str(a.output),
             'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','drivers/bluetooth/bt_l2cap.c','drivers/bluetooth/bt_sdp.c','drivers/bluetooth/bt_rfcomm.c','drivers/bluetooth/bt_sdp_server.c','drivers/bluetooth/bt_hfp_ag.c','checks/bt-hfp-ag.c','-o',str(exe)])
    log+=run([str(exe)]+(['--remaining'] if a.remaining else []))
    for name in ['bt_hfp_ag','bt_l2cap','bt_sdp','bt_rfcomm','bt_sdp_server']:
        if suffix and name!='bt_hfp_ag':continue
        obj=a.output/(name+suffix+'.o');objects.append(obj)
        log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2',*defines,'-Iinclude','-Ichecks',
                  '-c','drivers/bluetooth/'+name+'.c','-o',str(obj)])
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [*executables,*objects,a.output/'bt-ref.h',a.output/'l2cap-ref.h',a.output/'sdp-ref.h',a.output/'rfcomm-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['reused_command_indicator_evidence']=a.remaining
manifest['result']='AG control source-defined responses, voice recognition and both call-control settings over actual incoming UART/HCI/ACL/SDP/RFCOMM composition with ASan/UBSan and native AG plus lower ABI consumer compilation passed; prior scenarios not executed.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
