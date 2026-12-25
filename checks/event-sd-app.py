#!/usr/bin/env python3
"""Check the large-region-test application (its file read, result layout and idle SD observation) and its decoder."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import struct
from harness import environment

ROOT=Path(__file__).resolve().parents[1]
CHECK_INPUTS=['apps/large-region-test/main.c','apps/large-region-test/host.py',
              'apps/large-region-test/sd-read.c','apps/large-region-test/sd-read.h',
              'include/fat32_ro.h','include/sunstone_storage.h','tools/region_test_file.py','checks/event-sd-app.c','checks/event-sd-app.py']


def load(name,path):
    spec=importlib.util.spec_from_file_location(name,path)
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module);return module


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=True)
    app=ROOT/'apps/large-region-test'
    source=(app/'main.c').read_text()
    extraction=load('sd_app_extract',ROOT/'checks/os-quiesce-storage.py')
    start=source.index('struct large_region_test_result {');end=source.index('};',start)+2
    model=(source[start:end]+'\n'+extraction.function(source,'read_input')+'\n'+
           extraction.function(source,'large_region_main'))
    (args.output/'event-sd-app-production.h').write_text(model)
    executable=args.output/'app'
    subprocess.run(['/usr/bin/clang-21','-std=c11','-O1','-Wall','-Wextra','-Werror','-Wno-unused-function',
                    '-fsanitize=address,undefined','-fno-sanitize-recover=all','-DSUNSTONE_LARGE_REGION_SD_COUNTERS=1',
                    '-I'+str(ROOT/'include'),'-I'+str(args.output),
                    str(ROOT/'checks/event-sd-app.c'),str(app/'sd-read.c'),'-o',str(executable)],check=True,env=environment())
    decoder=load('sd_app_decoder',app/'host.py')
    backup = b''.join(struct.pack('<Q', 2048+i) + bytes([i & 255])*512 for i in range(16384))
    summary = dict(reason=0, captured=16384, card_sectors=32768, cid=bytes(range(1,17)).hex(),
                   backup_sha256=hashlib.sha256(backup).hexdigest())
    reference = decoder.sd_reference(summary, backup)
    try:
        decoder.sd_reference(dict(summary, backup_sha256='00'*32), backup)
    except ValueError:
        pass
    else:
        raise AssertionError('Accepted an unverified capture')
    cases = (0,1,2,3,4,5,7,8,9,10,11,12,13,14,15,16)
    for case in cases:
        payload=args.output/f'case-{case}.bin'
        data = reference if case >= 9 else None
        if case == 16:
            data = bytearray(reference)
            struct.pack_into('<Q', data, 8, 2**64-1)
        run=subprocess.run([str(executable),str(case),str(payload)],capture_output=True,input=data,env=environment())
        (args.output/f'case-{case}.log').write_bytes(run.stdout+run.stderr);assert not run.returncode,run.stdout+run.stderr
        if case==5:continue
        decoded=decoder.decode(payload.read_bytes())
        failures=decoder.failures(decoded, data)
        if case >= 9:
            assert bool(failures) == (case != 9), (case, failures)
            assert decoded['step'] == ('ok', 'card', 'limit', 'data', 'recovery', 'read', 'card', 'input')[case - 9]
            if case == 12:
                assert decoded['mismatch'] == (8 << 20) - 1
            if case == 9:
                assert decoder.failures(dict(decoded, first=2049), reference)
                assert [p['elapsed_us'] for p in decoded['passes']] == [99204, 98504, 98504, 99204]
            continue
        assert bool(failures)==(case in (2,3,4,7,8)),(case,failures)
        if case in (4,7,8):
            assert decoded['tag'] != decoder.TAG_DONE and 'card' not in decoded, decoded
            assert decoded['step'] == {4: 'read', 7: 'stat', 8: 'size'}[case], decoded
            continue
        if case in (0,1):assert decoded['retired_idle_wakes_per_second']==0
        if case < 4:
            card = decoded['card']
            assert card['hz'] == 200000000 and card['timing'] == 3 and card['signal_1v8'], card
            assert card['sdr104_200_window'] == {'start': 30, 'width': 34}, card
    (args.output/'result.json').write_text(json.dumps(dict(passed=True,physical_access=False,cases=len(cases),
        scope='Application control flow, native result layout and decoder; file, device and memory effects are modeled.'),indent=2)+'\n')
    print(f'PASS {len(cases)} large-region-test application/decoder cases; storage and memory effects are modeled')


if __name__=='__main__':main()
