#!/usr/bin/env python3
"""Validate native radio task waits, route generation and service publication."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import host_rtos
from harness import environment
ROOT=Path(__file__).resolve().parents[1]
CHECK_INPUTS=['apps/os/main.patch','apps/os/radio.c','apps/board/main.c','cmake/sunstone-os-core.cmake',
    'apps/os/image-tables.c','checks/event-misc-radio-wiring.py',
    'checks/event-misc-radio-wiring.c','checks/event-misc-application.py','checks/host_rtos.py','checks/harness.py',
    'runtime/deadline.c','include/sunstone_deadline.h','checks/host/host_deadline.c','checks/host/host_rtos.c',
    'checks/host/FreeRTOSConfig.h']
def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',required=True,type=Path)
    a=parser.parse_args();a.output.mkdir(parents=True,exist_ok=False)
    generated=a.output/'main.c'
    r=subprocess.run(['patch','--fuzz=0','--output',str(generated),str(ROOT/'apps/board/main.c'),str(ROOT/'apps/os/main.patch')],capture_output=True,text=True)
    (a.output/'patch.log').write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
    spec=importlib.util.spec_from_file_location('extract',ROOT/'checks/event-misc-application.py')
    extract=importlib.util.module_from_spec(spec);spec.loader.exec_module(extract)
    source=generated.read_text();park=extract.function(source,'board_park_at')+next(l for l in source.splitlines() if l.startswith('#define PARK('))+'\n'
    production=park+''.join(extract.function(source,n) for n in ('radio_owner','radio_client'))
    (a.output/'radio-loops.inc').write_text(production)
    shims=(ROOT/'apps/os/radio.c').read_text();shims=shims[shims.index('static unsigned radio_wait_registered'):shims.index('static struct board_radio_profile profile;')]
    (a.output/'radio-shims.inc').write_text(shims.replace('#endif\n',''))
    sources=['checks/event-misc-radio-wiring.c','runtime/deadline.c']
    exe=host_rtos.build(a.output/'build',sources,'wiring',includes=[a.output])
    # A failed owner or client wait claims the failure return and keeps running when it can (claim), and otherwise fails
    # the board with the radio trail.
    for args in [[str(m)] for m in range(6)]+[['2','claim'],['3','claim']]:
        r=subprocess.run([str(exe),*args],capture_output=True,text=True,env=environment(),timeout=30)
        (a.output/('-'.join(args)+'.log')).write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
    mutant=production.replace('int waited=until?board_radio_owner_wait(&radio,until):-1;','vTaskDelay(1);int waited=until?board_radio_owner_wait(&radio,until):-1;')
    assert mutant!=production;(a.output/'radio-loops.inc').write_text(mutant)
    exe=host_rtos.build(a.output/'mutant',sources,'wiring-mutant',includes=[a.output])
    r=subprocess.run([str(exe),'0'],capture_output=True,text=True,env=environment(),timeout=30)
    (a.output/'mutant.log').write_text(r.stdout+r.stderr);assert r.returncode
    (a.output/'radio-loops.inc').write_text(production)
    # The radio line is routed only in the radio station's build (SUNSTONE_A733_OS_RADIO_SCAN), whose session can grant its
    # owner (apps/os/image-tables.c).
    app=(ROOT/'apps/os/image-tables.c').read_text()
    assert '#ifdef SUNSTONE_A733_RADIO_IRQ\nextern void os_radio_irq(void);\n#endif' in app
    # The line goes to the network owner's core (A733_SMP_NETWORK_CORE), and the radio owner (index 5) runs there, as a733_radio_events_begin requires; every
    # other board task but USB2 with its interrupt runs on core 0.
    assert '#if defined(SUNSTONE_A733_RADIO_IRQ) && defined(SUNSTONE_A733_OS_RADIO_SCAN)\n    {194,A733_SMP_NETWORK_CORE,0xd8,os_radio_irq},\n#endif' in app
    assert ('#ifdef SUNSTONE_BOARD_USB2_IRQ\n        if(i!=4)\n#endif\n'
            '        vTaskCoreAffinitySet(board.handles[i],i==5?1u<<A733_SMP_NETWORK_CORE:1u);') in source
    assert 'if(!radio_ready_notified&&board.handles[5])' in source
    assert source.index('pmic_ready,1,memory_order_release')<source.index('radio_ready_notified=1;xTaskNotifyGive(board.handles[5])')
    cmake=(ROOT/'cmake/sunstone-os-core.cmake').read_text()
    assert 'drivers/net/a733_radio_events.c' in cmake and 'SUNSTONE_A733_RADIO_IRQ=1' in cmake
    result=dict(passed=True,physical_access=False,generated_loop_cases=6,tick_mutation_rejected=True,
        limits='Real generated OS task loops and deadline runtime; device and service providers modeled. Route and PMIC publisher checked from generated source.',
        inputs_sha256={n:hashlib.sha256((ROOT/n).read_bytes()).hexdigest() for n in CHECK_INPUTS})
    (a.output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print('PASS native radio task wiring, service certificates and generated IRQ route')
if __name__=='__main__':main()
