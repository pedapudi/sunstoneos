#!/usr/bin/env python3
"""Compile actual GPU client API with modeled task, queue and service effects."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import host_rtos
from harness import environment
ROOT=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--output',type=Path,required=True)
p.add_argument('--baseline',default='9f7c1b00')
a=p.parse_args();a.output.mkdir(parents=True,exist_ok=True)
link=['-Wl,--wrap=ulTaskGenericNotifyTake']
# The worker cores of a main core and the peer's preferred core, as the OS's application.c defines them; that file links the
# whole OS, so the check compiles these three functions alone.
def extract(text,name):
    start=text.index('\n'+name+'(')+1
    depth,end=1,text.index('{',start)+1
    while depth:
        depth+=(text[end]=='{')-(text[end]=='}');end+=1
    return text[start:end]+'\n'
application=(ROOT/'apps/os/application.c').read_text()
placement=a.output/'worker-cores.c'
placement.write_text('#include <stdint.h>\n#include "sunstone_app.h"\n#include "a733_rt_partition.h"\n'+''.join(
    extract(application,n) for n in ('uint32_t os_worker_cores','unsigned os_preferred_worker','unsigned os_first_worker')))
def build(source,name,baseline=False):
    target=host_rtos.build(a.output,['checks/gpu-clients.c',source,'apps/os/gpu-share.c',placement],name,
        defines=['GPU_CLIENT_BASELINE=1','PVR_GPU_SERVICE_CLIENTS=PVR_GPU_SERVICE_NO_CLIENT'] if baseline else [],includes=([baseline_headers] if baseline else [])+[ROOT/'apps/os',ROOT/'platform/a733-smp-cached'],link=[] if baseline else link,
        flags=['-w'] if source!=ROOT/'drivers/gpu/gpu_queue.c' else [])
    return host_rtos.run(target)
baseline_headers=a.output/'baseline-include'
baseline_headers.mkdir(exist_ok=True)
for name in ('gpu_queue.h','pvr_compute_queue.h'):
    (baseline_headers/name).write_bytes(subprocess.check_output(['git','show',a.baseline+':include/'+name],cwd=ROOT))
old=subprocess.check_output(['git','show',a.baseline+':drivers/gpu/gpu_queue.c'],cwd=ROOT)
(a.output/'baseline-client.c').write_bytes(old)
failed=build(a.output/'baseline-client.c','baseline',True)
assert failed.returncode!=0 and 'q.final_close' in failed.stderr,failed.stderr
fixed=build(ROOT/'drivers/gpu/gpu_queue.c','clients')
assert fixed.returncode==0,fixed.stdout+fixed.stderr
controls={}
for name,before,after in (('foreign-task-joins','return expected && expected==xTaskGetCurrentTaskHandle();','return expected != 0;'),):
    mutant=build(host_rtos.mutated(a.output,'drivers/gpu/gpu_queue.c',before,after,name+'.c'),'control-'+name)
    assert mutant.returncode!=0,('control passed',name);controls[name]='fails'
(a.output/'result.json').write_text(json.dumps({'passed':True,'baseline_revision':a.baseline,
    'baseline_sha256':hashlib.sha256(old).hexdigest(),'baseline_failure':failed.stderr.strip(),
    'negative_controls':controls,'client_sha256':hashlib.sha256((ROOT/'drivers/gpu/gpu_queue.c').read_bytes()).hexdigest(),
    'checks':fixed.stdout.strip(),'physical_access':False,
    'scope':'Actual client API and pure app admission, modeled scheduler/service/worker; no GPU execution or worker scheduling claim.'},indent=2)+'\n')
print(fixed.stdout,end='')
