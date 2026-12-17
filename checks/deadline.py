#!/usr/bin/env python3
"""Check precise deadline and service health races on the host."""
import argparse
from pathlib import Path
import subprocess
import host_rtos
from harness import CLANG, SANITIZE, environment, save
ROOT=Path(__file__).resolve().parents[1]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=False)
    # The service supervisor uses the OS's declared task set. Select that
    # same reservation in both the runtime and every mutation build.
    # Every scan of the slots asserts that no critical section is held (deadline_scan_check in checks/deadline-host.c).
    owner_defines=['SUNSTONE_A733_OS=1','SUNSTONE_DEADLINE_SCAN_CHECK=deadline_scan_check']
    exe=host_rtos.build(args.output,['checks/deadline-host.c','runtime/deadline.c'],'deadline-host',
                        includes=[ROOT/'apps/os'],defines=owner_defines)
    host=''
    for scenario in ('runtime','services'):
        done=subprocess.run([str(exe),scenario],capture_output=True,text=True,env=environment())
        assert done.returncode==0,(scenario,done.stdout,done.stderr)
        host+=done.stdout
    # Negative controls: each reintroduced bug must fail the scenario that guards it.
    controls={}
    for name,scenario,source,old,new in (
        ('no-notified-wake-time','runtime','runtime/deadline.c','if(!s->woken_us)s->woken_us=sunstone_deadline_now_us();',
         '(void)0;'),
        ('wake-every-due-owner','runtime','runtime/deadline.c','if(d&&(!*first||d<*first)){*first=d;slot=s;}',
         'if(d){*first=d;slot=s;}'),
        ('slot-ownership-unchecked','runtime','runtime/deadline.c',
         'if(s<slots||s>=slots+DEADLINE_SLOTS||atomic_load_explicit(&s->owner,memory_order_relaxed)!=self)return NULL;',
         '(void)self;'),
        # The supervisor's record reads with the slot scan back inside their critical sections.
        ('supervisor-scan-under-lock','services','apps/os/services.c','int recorded=sunstone_deadline_slot_record(slot,&r);',
         'int recorded=sunstone_deadline_owner_record(owner,&r);'),
        ('blocked-scan-under-lock','services','apps/os/services.c',
         'int ok=sunstone_deadline_slot_record(slot,&r)&&','int ok=sunstone_deadline_owner_record(owner,&r)&&'),
        # Deadline waits back on the task's default index, so an owner's index-0 input is taken by its waits.
        ('deadline-waits-on-index-0','runtime','runtime/deadline.c',
         'wait_recorded(s,until,s->own_index?s->own_index-1:sunstone_deadline_notify_index())',
         'wait_recorded(s,until,sunstone_deadline_notify_index())')):
        sources=['checks/deadline-host.c','runtime/deadline.c']
        defines=list(owner_defines)
        if source.startswith('apps/'):
            defines+=['SERVICES_SOURCE="%s"'%host_rtos.mutated(args.output,source,old,new,name+'.c')]
        else:
            sources[1]=host_rtos.mutated(args.output,source,old,new,name+'.c')
        mutant=host_rtos.build(args.output,sources,'control-'+name,includes=[ROOT/'apps/os'],defines=defines,flags=['-w'],deadline=True)
        done=subprocess.run([str(mutant),scenario],capture_output=True,text=True,env=environment())
        assert done.returncode!=0,('control passed',name)
        controls[name]=scenario
    result={'passed':True,'host':host,'negative_controls':controls,'limits':'Actual service supervisor and common deadline C on the real FreeRTOS kernel under the host shim (scripted time and interrupts).'}
    save(args.output/'result.json',result);print(host,end='')


if __name__=='__main__':main()
