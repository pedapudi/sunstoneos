#!/usr/bin/env python3
"""Check synchronous audio over actual configured HCI/ACL/AG ownership."""
import argparse
import hashlib
import json
import pathlib
import shutil
import subprocess

import bt_fixture
from harness import SANITIZE, environment

GATE_RUNS = [
    ['--source', '{cache}/sources/bluetooth-hci', '--l2cap-source', '{cache}/sources/bluetooth-l2cap', '--sdp-source', '{cache}/sources/bluetooth-sdp', '--rfcomm-source', '{cache}/sources/bluetooth-rfcomm', '--hfp-source', '{cache}/sources/bluetooth-hfp', '--audio-source', '{cache}/sources/bluetooth-audio', '--core-source', '{cache}/sources/bluetooth-incoming', '--output', '{output}'],
]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--l2cap-source',type=pathlib.Path,required=True)
p.add_argument('--sdp-source',type=pathlib.Path,required=True)
p.add_argument('--rfcomm-source',type=pathlib.Path,required=True)
p.add_argument('--hfp-source',type=pathlib.Path,required=True)
p.add_argument('--close-held',action='store_true',help='Check only retained RX after confirmed close and compile changed SCO object')
p.add_argument('--reopen',action='store_true',help='Check only completed local close/reopen and compile the SCO object')
p.add_argument('--remaining',action='store_true',help='Reuse preserved acknowledgement backlog proof; execute remaining audio cases')
p.add_argument('--references-only',action='store_true',help='Build wire headers without compiling or running the model')
p.add_argument('--audio-source',type=pathlib.Path,required=True)
p.add_argument('--core-source',type=pathlib.Path,required=True)
p.add_argument('--output',type=pathlib.Path,required=True)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['checks/bt-sco.c','checks/bt-sco.py','include/bt_sco.h','drivers/bluetooth/bt_sco.c','checks/bt-config-fixture.h','include/bt_hfp_ag.h','drivers/bluetooth/bt_hfp_ag.c','include/bt_sdp_server.h','drivers/bluetooth/bt_sdp_server.c','include/bt_rfcomm.h','drivers/bluetooth/bt_rfcomm.c','include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','include/bt_sdp.h','drivers/bluetooth/bt_sdp.c','include/bt_l2cap.h','drivers/bluetooth/bt_l2cap.c','include/bt_acl.h','drivers/bluetooth/bt_acl.c']
files += ['checks/bt-l2cap-fixture.h', 'checks/bt-sdp-fixture.h', 'checks/bt-rfcomm-fixture.h', 'checks/bt-hfp-fixture.h']
manifest = bt_fixture.prepare(a, files, hci='sco')
bt_fixture.pinned(a.hfp_source / 'HFP_v1.9.pdf', 'bluetooth-hfp-HFP_v1-9-pdf', manifest)
bt_fixture.pinned(a.core_source / 'hci-Core-54.html', 'bluetooth-core-5-4-hci', manifest)
core_text=(a.audio_source/'hci-Core-54.txt').read_bytes()
audio_sources=json.loads((a.audio_source/'sources.json').read_text())
for source_item in audio_sources:
    data=(a.audio_source/source_item['path']).read_bytes()
    assert hashlib.sha256(data).hexdigest()==source_item['sha256']
(a.output/'audio-sources.json').write_text(json.dumps(audio_sources,indent=2)+'\n')
manifest['primary_sources']={'Core54_HTML':manifest['sources']['bluetooth-core-5-4-hci']['sha256'],
    'Core54_text':hashlib.sha256(core_text).hexdigest(),'HFP19':manifest['sources']['bluetooth-hfp-HFP_v1-9-pdf']['sha256']}
if a.references_only:
    manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest()
        for f in a.output.iterdir() if f.is_file()}
    manifest['scope']='Generated wire headers only.'
    (a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print('Generated Bluetooth wire headers')
    raise SystemExit(0)
commands=[]
def run(args):
    commands.append([str(x) for x in args])
    try:
        return subprocess.check_output(args,cwd=root,stderr=subprocess.STDOUT,text=True,env=environment())
    except subprocess.CalledProcessError as error:
        (a.output/'failure.log').write_text(error.output)
        (a.output/'failed-commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        print(error.output,end='')
        raise
cc=shutil.which('clang-21');assert cc
exe=a.output/'bt-sco-model'
log=run([cc,'-std=c11','-Wall','-Wextra','-Werror',*SANITIZE,'-g','-Iinclude','-Ichecks','-I'+str(a.output),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c','drivers/bluetooth/bt_l2cap.c','drivers/bluetooth/bt_sdp.c','drivers/bluetooth/bt_rfcomm.c','drivers/bluetooth/bt_sdp_server.c','drivers/bluetooth/bt_hfp_ag.c','drivers/bluetooth/bt_sco.c','checks/bt-sco.c','-o',str(exe)])
log+=run([str(exe)]+(['--reopen'] if a.reopen else ['--close-held'] if a.close_held else ['--remaining'] if a.remaining else []))

objects=[]
for name in (['bt_sco'] if a.close_held or a.reopen else ['bt_h4','bt_hci','bt_acl','bt_l2cap','bt_sdp','bt_rfcomm','bt_sdp_server','bt_hfp_ag','bt_sco']):
    obj=a.output/(name+'.o');objects.append(obj)
    log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2','-Iinclude','-Ichecks',
              '-c','drivers/bluetooth/'+name+'.c','-o',str(obj)])
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [exe,*objects,a.output/'bt-ref.h',a.output/'l2cap-ref.h',a.output/'sdp-ref.h',a.output/'rfcomm-ref.h',a.output/'sco-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['case']='reopen' if a.reopen else 'close-held' if a.close_held else 'remaining' if a.remaining else 'all'
manifest['result']='Synchronous audio control/PCM/credits over actual configured UART/HCI/ACL/AG composition with ASan/UBSan and affected native ABI consumers passed; prior suites not executed.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
