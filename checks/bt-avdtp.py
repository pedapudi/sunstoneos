#!/usr/bin/env python3
"""Check AVDTP and AVRCP over the lower stack with real SBC encoding and decoding."""
import argparse
import hashlib
import json
import pathlib
import re
import shutil
import subprocess

import bt_fixture

GATE_RUNS = [
    ['--source', '{cache}/sources/bluetooth-hci', '--l2cap-source', '{cache}/sources/bluetooth-l2cap', '--sdp-source', '{cache}/sources/bluetooth-sdp', '--sbc-source', '{cache}/sources/bluetooth-msbc', '--output', '{output}'],
]
p=argparse.ArgumentParser()
p.add_argument('--source',type=pathlib.Path,required=True)
p.add_argument('--l2cap-source',type=pathlib.Path,required=True)
p.add_argument('--sdp-source',type=pathlib.Path,required=True)
p.add_argument('--sbc-source',type=pathlib.Path,required=True)
p.add_argument('--output',type=pathlib.Path,required=True)
a=p.parse_args()
root=pathlib.Path(__file__).resolve().parents[1]
a.output.mkdir(parents=True,exist_ok=False)
files=['include/a733_uart.h','drivers/uart/a733_uart.c','include/bt_h4.h','include/bt_hci.h','include/bt_memory.h','include/bt_classic_memory.h','checks/bt-classic-fixture.h',
       'drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','checks/bt-avdtp.c','checks/bt-avdtp.py',
       'include/bt_avdtp.h','drivers/bluetooth/bt_avdtp.c','include/bt_avrcp.h','drivers/bluetooth/bt_avrcp.c',
       'checks/bt-avrcp.c','include/bt_sdp_server.h','drivers/bluetooth/bt_sdp_server.c',
       'include/bt_l2cap.h','drivers/bluetooth/bt_l2cap.c','include/bt_acl.h','drivers/bluetooth/bt_acl.c','drivers/bluetooth/msbc-source.json']
files += ['checks/bt-l2cap-fixture.h']
manifest = bt_fixture.prepare(a, files, sdp='avdtp')
# The pinned libsbc copy is verified against the existing source record.
sbc_record=json.loads((root/'drivers/bluetooth/msbc-source.json').read_text())
sbc=a.output/'sbc'
for item in sbc_record['sources']:
    data=(a.sbc_source/item['path']).read_bytes();assert hashlib.sha256(data).hexdigest()==item['sha256'],item['path']
    dest=sbc/item['path'];dest.parent.mkdir(parents=True,exist_ok=True);dest.write_bytes(data)
# The SBC information element layout in the driver must match libsbc's A2DP
# configuration bits: frequency and mode share byte 0, the rest byte 1.
sbc_c=(sbc/'sbc/sbc.c').read_text()
bits={m[0]:eval(m[1]) for m in re.findall(r'#define\s+(A2DP_\w+)\s+(\(1 << \d\)|\d)',sbc_c)}
assert bits=={'A2DP_SAMPLING_FREQ_16000':8,'A2DP_SAMPLING_FREQ_32000':4,'A2DP_SAMPLING_FREQ_44100':2,'A2DP_SAMPLING_FREQ_48000':1,
    'A2DP_CHANNEL_MODE_MONO':8,'A2DP_CHANNEL_MODE_DUAL_CHANNEL':4,'A2DP_CHANNEL_MODE_STEREO':2,'A2DP_CHANNEL_MODE_JOINT_STEREO':1,
    'A2DP_BLOCK_LENGTH_4':8,'A2DP_BLOCK_LENGTH_8':4,'A2DP_BLOCK_LENGTH_12':2,'A2DP_BLOCK_LENGTH_16':1,
    'A2DP_SUBBANDS_4':2,'A2DP_SUBBANDS_8':1,'A2DP_ALLOCATION_SNR':2,'A2DP_ALLOCATION_LOUDNESS':1},bits
layout=re.search(r'#if __BYTE_ORDER == __LITTLE_ENDIAN\s*struct a2dp_sbc \{(.*?)\}',sbc_c,re.S)[1]
assert re.findall(r'uint8_t (\w+)(?::(\d))?;',layout)==[('channel_mode','4'),('frequency','4'),('allocation_method','2'),
    ('subbands','2'),('block_length','4'),('min_bitpool',''),('max_bitpool','')]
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
sanitize=['-fsanitize=address,undefined','-g']
log=''
objects=[]
for name in ['sbc','sbc_primitives']:
    obj=a.output/(name+'.o');objects.append(obj)
    log+=run([cc,'-std=gnu11','-O1','-w','-DSBC_HIGH_PRECISION=1',*sanitize,'-I'+str(sbc),'-c',str(sbc/'sbc'/(name+'.c')),'-o',str(obj)])
exe=a.output/'bt-avdtp-model'
log+=run([cc,'-std=c11','-D_DEFAULT_SOURCE','-Wall','-Wextra','-Werror',*sanitize,'-Iinclude','-Ichecks','-I'+str(a.output),'-I'+str(sbc),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c',
         'drivers/bluetooth/bt_l2cap.c','drivers/bluetooth/bt_sdp_server.c','drivers/bluetooth/bt_avdtp.c','checks/bt-avdtp.c',
         *[str(o) for o in objects],'-lm','-o',str(exe)])
log+=run([str(exe)])
fixture=a.output/'a2dp-fixture.bin'
log+=run([str(exe),str(fixture)])
avrcp=a.output/'bt-avrcp-model'
log+=run([cc,'-std=c11','-Wall','-Wextra','-Werror',*sanitize,'-Iinclude','-Ichecks','-I'+str(a.output),
         'drivers/uart/a733_uart.c','drivers/bluetooth/bt_h4.c','drivers/bluetooth/bt_hci.c','drivers/bluetooth/bt_acl.c',
         'drivers/bluetooth/bt_l2cap.c','drivers/bluetooth/bt_avrcp.c','checks/bt-avrcp.c','-o',str(avrcp)])
log+=run([str(avrcp)])
native=[]
for name in ('bt_avdtp','bt_avrcp'):
    obj=a.output/(name+'.o')
    log+=run([cc,'--target=aarch64-none-elf','-std=c11','-Wall','-Wextra','-Werror','-ffreestanding','-fno-builtin','-O2','-Iinclude',
              '-c',f'drivers/bluetooth/{name}.c','-o',str(obj)])
    native.append(obj)
(a.output/'model.log').write_text(log)
manifest['commands']=commands
manifest['artifacts']={f.name:hashlib.sha256(f.read_bytes()).hexdigest() for f in [exe,avrcp,fixture,*native,*objects,a.output/'bt-ref.h',a.output/'l2cap-ref.h',a.output/'sdp-ref.h']}
manifest['compiler']={'path':cc,'sha256':hashlib.sha256(pathlib.Path(cc).read_bytes()).hexdigest()}
manifest['result']='AVDTP SBC source and sink and AVRCP controller and target passed over UART/HCI/ACL/L2CAP with ASan/UBSan and freestanding AArch64 compilation. Physical interoperability remains unqualified.'
(a.output/'results.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(log,end='');print(manifest['result'])
