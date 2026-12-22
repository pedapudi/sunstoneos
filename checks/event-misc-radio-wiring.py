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
CHECK_INPUTS=['apps/os/board-slots.h','apps/os/main.c','apps/os/radio.c','apps/os/os.h','apps/os/os-services.h','cmake/sunstone-os-core.cmake',
    'apps/os/image-tables.c','checks/event-misc-radio-wiring.py',
    'checks/event-misc-radio-wiring.c','checks/event-misc-application.py','checks/host_rtos.py','checks/harness.py',
    'runtime/deadline.c','include/sunstone_deadline.h','checks/host/host_deadline.c','checks/host/host_rtos.c',
    'checks/host/FreeRTOSConfig.h','include/sunstone_file_request.h', 'include/sunstone_storage.h','apps/os/storage.h']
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
    shims=(ROOT/'apps/os/radio.c').read_text();start=shims.index('void os_radio_irq(')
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
    # The bring-up reads every file in one storage request (os_storage_read_files, served by the storage service's own
    # code; checks/storage-service.c runs it on a FAT volume), which may wait for the card: after it, both supervised radio
    # tasks have reported. The model below keeps the request's contract: files in order, the first one that is absent or
    # over its capacity ends the list, and a file without a destination gets memory of its own. A missing image or a
    # profile of another size fails the bring-up; the time server file is optional and last.
    text=(ROOT/'apps/os/radio.c').read_text();first=text.index('#define RADIO_PROFILE_FILE')
    timer=text.index('/* The time client\'s declared server')
    (a.output/'radio-card.c').write_text('''#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "storage.h"
enum { OS_TASK_RADIO, OS_TASK_NETWORK };
struct board_radio_profile { unsigned char bytes[24]; };
static unsigned late[2],calls;
#define BOARD_PROGRESS(task) (late[task]=0)
/* The volume: each file's bytes are its text, or its index plus one without one. */
struct file { const char *path, *text; size_t size; };
static struct file volume[6];
static int find(const char *path){for(int i=0;i<6;++i)if(volume[i].path&&!strcmp(volume[i].path,path))return i;return -1;}
int os_storage_read_files(struct os_storage_file_read *files,unsigned count)
{
    ++calls;assert(!late[0]&&!late[1]&&count==6);late[0]=late[1]=1;
    unsigned n=0;
    for(;n<count;++n){
        struct os_storage_file_read *f=&files[n];const int i=find(f->path);
        assert(!f->bytes);
        if(i<0||volume[i].size>f->capacity)break;
        if(!f->data)f->data=calloc(1,volume[i].size);
        if(volume[i].text)memcpy(f->data,volume[i].text,volume[i].size);else memset(f->data,i+1,volume[i].size);
        f->bytes=volume[i].size;
    }
    return (int)n;
}
'''+text[first:text.index('/* The firmware images lie where this unit read them')]+text[timer:text.index('/* Radio owner task, once the radio service')]+'''
int main(void)
{
    static const char time_text[]="192.0.2.10:1234\\n";
    const struct file all[6]={{RADIO_PROFILE_FILE,NULL,sizeof(raw_profile)},{firmware_file[0],NULL,7},
        {firmware_file[1],NULL,11},{firmware_file[2],NULL,3},{firmware_file[3],NULL,13},
        {"/sunstone/time",time_text,sizeof(time_text)-1}};
    uint8_t address[4];uint16_t port=0;
    memcpy(volume,all,sizeof volume);
    assert(card()&&calls==1&&!late[0]&&!late[1]&&raw_profile.bytes[23]==1);
    for(unsigned i=0;i<4;++i)assert(firmware_bytes[i]==all[i+1].size&&((uint8_t *)firmware[i])[firmware_bytes[i]-1]==i+2);
    assert(os_time_server(address,&port)==1&&address[0]==192&&address[3]==10&&port==1234);
    /* Without the time file the radio still comes up, with no declared server. */
    volume[5].path=NULL;assert(card()&&calls==2&&!os_time_server(address,&port));
    /* A missing image or a profile of another size fails the bring-up's request. */
    volume[3].path=NULL;assert(!card()&&calls==3&&!late[0]&&!late[1]&&!firmware_bytes[2]);
    memcpy(volume,all,sizeof volume);volume[0].size=sizeof(raw_profile)+1;assert(!card()&&!firmware[0]);
    memcpy(volume,all,sizeof volume);volume[0].size=sizeof(raw_profile)-1;assert(!card());
    /* A time file that fills its line is no declared server, and the radio still comes up. */
    memcpy(volume,all,sizeof volume);volume[5].size=sizeof(time_line);assert(card()&&!os_time_server(address,&port));
    (void)profile;(void)profile_digest;return 0;
}
''')
    subprocess.run(['clang-21','-std=c11','-Wall','-Wextra','-Werror','-I'+str(ROOT/'apps/os'),'-I'+str(ROOT/'network/ssh'),'-I'+str(ROOT/'include'),
        str(a.output/'radio-card.c'),'-o',str(a.output/'radio-card')],check=True)
    subprocess.run([str(a.output/'radio-card')],check=True)
    # Run the board creation loop with modeled task handles and distinct core masks.
    table=source[source.index('static const struct board_task {'):source.index('void a733_smp_diagnostic_start(')]
    boot=source[source.index('void a733_smp_diagnostic_start('):]
    create=boot[boot.index('    for(enum board_task_slot '):boot.index('    if(!a733_native_usb_bind(')]
    (a.output/'slots.c').write_text('''#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "board-slots.h"
#include "os-services.h"
#define configNUMBER_OF_CORES 8
#define A733_SMP_NETWORK_CORE 3
#define os_elastic_affinity() 0x3eu
#define a733_rt_effective_app_mask() 0x30u
#define os_guarded_task_stack(words) (words)
#define platform_panic(...) abort()
#include <stdlib.h>
static struct {unsigned tasks[BOARD_SLOT_COUNT],stacks[BOARD_SLOT_COUNT],*handles[BOARD_SLOT_COUNT];} board;
static unsigned created,tracked,usb,radio;
static void pmic(void *p){} static void board_usb0_task(void *p){} static void typec(void *p){} static void power(void *p){}
static void board_host_task(void *p){} static void radio_owner(void *p){} static void radio_client(void *p){} static void supervise(void *p){}
static int board_application_task_privileged(void (*entry)(void *),void *context){return 0;}
''' + table + '''
static unsigned *xTaskCreateStatic(void (*entry)(void *),const char *name,unsigned words,void *arg,unsigned priority,unsigned stack,unsigned *task)
{
    assert(task==&board.tasks[created++] && stack==words && words && priority && name[0]);
    assert(a733_storage_native_task_privileged(entry,arg) && !a733_storage_native_task_privileged(entry,task));
    if(entry==pmic)assert(words==4096 && priority==OS_PRIORITY_BOARD_PMIC && !strcmp(name,"board-pmic"));
    if(entry==board_usb0_task)assert(words==2048 && priority==OS_PRIORITY_BOARD_USB0 && !strcmp(name,"board-usb0"));
    return task;
}
static void vTaskCoreAffinitySet(unsigned *task,unsigned mask){*task=mask;}
static void os_elastic_track(unsigned *task){tracked|=1u<<(task-board.tasks);}
static void os_service_owner(enum os_service s,unsigned *task)
{
    if(s==OS_SERVICE_USB_HOST)usb|=1u<<(task-board.tasks);
    else {assert(s==OS_SERVICE_RADIO && task==&board.tasks[BOARD_SLOT_RADIO]);++radio;}
}
int main(void){
''' + create + '''
    assert(created==BOARD_SLOT_COUNT && board_tasks[BOARD_SLOT_PMIC].entry==pmic && board_tasks[BOARD_SLOT_USB0].entry==board_usb0_task);
    assert(board_tasks[BOARD_SLOT_RADIO].entry==radio_owner && board_tasks[BOARD_SLOT_NETWORK].entry==radio_client);
    assert(radio==1 && usb==((1u<<BOARD_SLOT_TYPEC)|(1u<<BOARD_SLOT_POWER)|(1u<<BOARD_SLOT_USB2)));
    unsigned elastic=1u<<BOARD_SLOT_USB2;
#ifdef A733_SMP_ELASTIC_POOL
    elastic|=1u<<BOARD_SLOT_RADIO;
#endif
    assert(tracked==elastic);
    for(unsigned i=0;i<BOARD_SLOT_COUNT;++i)
        assert(board.tasks[i]==((elastic>>i)&1?0x3eu:i==BOARD_SLOT_RADIO?8u:i==BOARD_SLOT_NETWORK?0x30u:1u));
}
''')
    for flags in ([],['-DA733_SMP_ELASTIC_POOL']):
        subprocess.run(['clang-21','-std=c11',*flags,'-I'+str(ROOT/'apps/os'),str(a.output/'slots.c'),'-o',str(a.output/'slots')],check=True)
        subprocess.run([str(a.output/'slots')],check=True)
    app=(ROOT/'apps/os/image-tables.c').read_text()
    assert '#ifdef SUNSTONE_A733_RADIO_IRQ\nextern void os_radio_irq(void);\n#endif' in app
    # The line goes to A733_SMP_RADIO_IRQ_CORE (core 0 in elastic pool mode or when split explicitly) while the radio
    # owner runs on A733_SMP_RADIO_OWNER_MASK; a733_radio_events_begin checks both against the image table's declaration.
    assert ('#ifdef SUNSTONE_A733_RADIO_IRQ\n'
            "/* What a733_radio_events_begin checks the route and the owner's core against. */\n"
            'const unsigned a733_radio_irq_core=A733_SMP_RADIO_IRQ_CORE,a733_radio_owner_mask=A733_SMP_RADIO_OWNER_MASK;\n'
            '#endif') in app
    assert '#ifdef SUNSTONE_A733_RADIO_IRQ\n    {194,A733_SMP_RADIO_IRQ_CORE,0xd8,os_radio_irq},\n#endif' in app
    assert 'if(!radio_ready_notified&&board.handles[BOARD_SLOT_RADIO])' in source
    assert source.index('pmic_ready,1,memory_order_release')<source.index('radio_ready_notified=1;xTaskNotifyGive(board.handles[BOARD_SLOT_RADIO])')
    cmake=(ROOT/'cmake/sunstone-os-core.cmake').read_text()
    assert 'drivers/net/a733_radio_events.c' in cmake and 'SUNSTONE_A733_RADIO_IRQ=1' in cmake
    result=dict(passed=True,physical_access=False,generated_loop_cases=6,tick_mutation_rejected=True,
        limits='Real OS task loops (apps/os/main.c) and deadline runtime; device and service providers modeled. Route and PMIC publisher checked from source.',
        inputs_sha256={n:hashlib.sha256((ROOT/n).read_bytes()).hexdigest() for n in CHECK_INPUTS})
    (a.output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print('PASS radio owner and client waits, bring-up and service publication, wait certificates and IRQ route')
if __name__=='__main__':main()
