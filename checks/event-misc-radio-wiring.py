#!/usr/bin/env python3
"""Validate the OS's radio owner and network client (apps/os/main.c radio_owner, radio_client): the owner waits for the
radio service's open, brings the radio up and publishes the service ready or absent; each task's wait is event-woken
with no deadline of its own, and a failed wait fails the board with the radio trail and wakes the other task; a failed
bring-up is not a board failure. Also the radio service's wait shims (apps/os/radio.c), the radio interrupt's route
(apps/os/image-tables.c), the tasks' core placement and the PMIC readiness notification (apps/os/main.c)."""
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
CHECK_INPUTS=['apps/os/main.c','apps/os/radio.c','apps/os/os.h','apps/os/os-services.h','cmake/sunstone-os-core.cmake',
    'apps/os/image-tables.c','checks/event-misc-radio-wiring.py',
    'checks/event-misc-radio-wiring.c','checks/event-misc-application.py','checks/host_rtos.py','checks/harness.py',
    'runtime/deadline.c','include/sunstone_deadline.h','checks/host/host_deadline.c','checks/host/host_rtos.c',
    'checks/host/FreeRTOSConfig.h','network/ssh/ssh_file_request.h']
def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',required=True,type=Path)
    a=parser.parse_args();a.output.mkdir(parents=True,exist_ok=False)
    spec=importlib.util.spec_from_file_location('extract',ROOT/'checks/event-misc-application.py')
    extract=importlib.util.module_from_spec(spec);spec.loader.exec_module(extract)
    source=(ROOT/'apps/os/main.c').read_text();park=extract.function(source,'board_park_at')+next(l for l in source.splitlines() if l.startswith('#define PARK('))+'\n'
    # The far deadline of a wait without one of its own (apps/os/os.h).
    far=next(l for l in (ROOT/'include/sunstone_deadline.h').read_text().splitlines() if l.startswith('#define OS_NO_DEADLINE_US '))
    (a.output/'radio-limits.h').write_text('#include <stdint.h>\n'+far+'\n')
    production=park+''.join(extract.function(source,n) for n in ('radio_owner','radio_client'))
    (a.output/'radio-loops.inc').write_text(production)
    # The wait shims: radio.c's block from radio_wait_registered to the supervisor's watch.
    shims=(ROOT/'apps/os/radio.c').read_text();start=shims.index('static unsigned radio_wait_registered')
    (a.output/'radio-shims.inc').write_text(shims[start:shims.index('/* The CPU0 supervisor samples the upload',start)])
    sources=['checks/event-misc-radio-wiring.c','runtime/deadline.c']
    includes=[a.output,ROOT/'apps/os']
    exe=host_rtos.build(a.output/'build',sources,'wiring',includes=includes)
    # Modes 0 and 1: the owner's and the client's waits end on their publication. 2 and 3: a failed owner or client wait
    # fails the board with the radio trail. 4: a stop parks the client. 5: a failed bring-up publishes the service absent
    # and goes on serving the Bluetooth controller service.
    for args in [[str(m)] for m in range(6)]:
        r=subprocess.run([str(exe),*args],capture_output=True,text=True,env=environment(),timeout=30)
        (a.output/('-'.join(args)+'.log')).write_text(r.stdout+r.stderr);assert not r.returncode,r.stderr
    # A tick wake before the owner's wait must be refused.
    mutant=production.replace('int waited=board_radio_owner_wait(&radio,until);','vTaskDelay(1);int waited=board_radio_owner_wait(&radio,until);')
    assert mutant!=production;(a.output/'radio-loops.inc').write_text(mutant)
    exe=host_rtos.build(a.output/'mutant',sources,'wiring-mutant',includes=includes)
    r=subprocess.run([str(exe),'0'],capture_output=True,text=True,env=environment(),timeout=30)
    (a.output/'mutant.log').write_text(r.stdout+r.stderr);assert r.returncode
    (a.output/'radio-loops.inc').write_text(production)
    # The bring-up's card requests may each wait for the card: after each one, both supervised radio tasks have reported.
    text=(ROOT/'apps/os/radio.c').read_text();first=text.index('/* One request of the bring-up to the card.')
    (a.output/'radio-card.c').write_text('''#include <assert.h>
#include <string.h>
#include "ssh_file_request.h"
enum { OS_TASK_RADIO, OS_TASK_NETWORK };
static unsigned late[2],calls;
#define BOARD_PROGRESS(task) (late[task]=0)
long os_storage_settings_file_call(struct ssh_file_request *r)
{
    ++calls;assert(!late[0]&&!late[1]);late[0]=late[1]=1;
    if(r->op==SSH_FILE_STAT)r->st.size=10;
    if(r->op==SSH_FILE_READ){const size_t n=r->bytes<4?r->bytes:4;memset(r->data,7,n);return (long)n;}
    return 0;
}
'''+text[first:text.index('/* The firmware images lie where this unit read them')]+'''
int main(void)
{
    char data[10];
    assert(file_size("/a")==10&&file_read("/a",data,10)&&data[9]==7);
    assert(calls==6&&!late[0]&&!late[1]);return 0;
}
''')
    subprocess.run(['clang-21','-std=c11','-Wall','-Wextra','-Werror','-I'+str(ROOT/'network/ssh'),'-I'+str(ROOT/'include'),
        str(a.output/'radio-card.c'),'-o',str(a.output/'radio-card')],check=True)
    subprocess.run([str(a.output/'radio-card')],check=True)
    # The radio line is routed in every OS image that links the radio events (SUNSTONE_A733_RADIO_IRQ). The radio is an
    # optional service: its first open wakes the owner task (index 5) that waits for it.
    assert 'os_service_owner(OS_SERVICE_RADIO,board.handles[5]);' in source
    app=(ROOT/'apps/os/image-tables.c').read_text()
    assert '#ifdef SUNSTONE_A733_RADIO_IRQ\nextern void os_radio_irq(void);\n#endif' in app
    # The line goes to A733_SMP_RADIO_IRQ_CORE (core 0 in elastic pool mode or when split explicitly) while the radio
    # owner runs on A733_SMP_RADIO_OWNER_MASK; a733_radio_events_begin checks both against the image table's declaration.
    assert ('#ifdef SUNSTONE_A733_RADIO_IRQ\n'
            "/* What a733_radio_events_begin checks the route and the owner's core against. */\n"
            'const unsigned a733_radio_irq_core=A733_SMP_RADIO_IRQ_CORE,a733_radio_owner_mask=A733_SMP_RADIO_OWNER_MASK;\n'
            '#endif') in app
    # USB2 (index 4) and the elastic radio owner (index 5) use the elastic A55 pool; the network client (index 6) runs
    # on the application cores, and core-0 bound tasks (0, 1, 2, 3, 7) stay on core 0.
    assert '#ifdef SUNSTONE_A733_RADIO_IRQ\n    {194,A733_SMP_RADIO_IRQ_CORE,0xd8,os_radio_irq},\n#endif' in app
    assert ('        if(i==4){\n'
            '            vTaskCoreAffinitySet(board.handles[i],os_elastic_affinity());\n'
            '            os_elastic_track(board.handles[i]);\n'
            '        }else if(i==5){\n'
            '#ifdef A733_SMP_ELASTIC_POOL\n'
            '            vTaskCoreAffinitySet(board.handles[i],os_elastic_affinity());\n'
            '            os_elastic_track(board.handles[i]);\n'
            '#else\n'
            '            vTaskCoreAffinitySet(board.handles[i],1u<<A733_SMP_NETWORK_CORE);\n'
            '#endif\n'
            '        }else if(i==6){\n'
            '            vTaskCoreAffinitySet(board.handles[i],a733_rt_effective_app_mask());\n'
            '        }else{\n'
            '            vTaskCoreAffinitySet(board.handles[i],1u);\n'
            '        }') in source
    assert 'if(!radio_ready_notified&&board.handles[5])' in source
    assert source.index('pmic_ready,1,memory_order_release')<source.index('radio_ready_notified=1;xTaskNotifyGive(board.handles[5])')
    cmake=(ROOT/'cmake/sunstone-os-core.cmake').read_text()
    assert 'drivers/net/a733_radio_events.c' in cmake and 'SUNSTONE_A733_RADIO_IRQ=1' in cmake
    result=dict(passed=True,physical_access=False,generated_loop_cases=6,tick_mutation_rejected=True,
        limits='Real OS task loops (apps/os/main.c) and deadline runtime; device and service providers modeled. Route and PMIC publisher checked from source.',
        inputs_sha256={n:hashlib.sha256((ROOT/n).read_bytes()).hexdigest() for n in CHECK_INPUTS})
    (a.output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print('PASS radio owner and client waits, bring-up and service publication, wait certificates and IRQ route')
if __name__=='__main__':main()
