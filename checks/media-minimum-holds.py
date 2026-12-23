#!/usr/bin/env python3
"""Exercise media minimum holds with a fractional 24 MHz counter.

The original driver callbacks and state machines execute on the host. Models
supply hardware effects and admission; no device is accessed. Small native
helpers are extracted verbatim where their complete application needs hardware.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shlex
import subprocess

import harness

ROOT = Path(__file__).resolve().parents[1]
GATE_RUNS = [['--evidence', '{output}', '--dsi-reference', '{cache}/evidence/dsi-phy-20261016/reference.c']]
CLOCK = r'''
#include <stdint.h>
#include <assert.h>
#include "a733_range.h"
static uint64_t ticks, cost, last_lock_ticks, analog_ticks, command_ticks, reset_ticks __attribute__((unused));
static uint64_t us(void){return ticks/24;}
static void write_cost(void){ticks+=cost;}
'''

def extract(path, name):
    source = (ROOT/path).read_text()
    match = re.search(r'^(?:static )?[\w *]+\b'+name+r'\([^;{}]*\)\s*\{', source, re.M)
    assert match, name
    end, depth = match.end(), 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]+'\n'


def fixture(name):
    return '#define main preserved_fixture_main\n#include "'+name+'"\n#undef main\n'+CLOCK

DSI = fixture('a733-dsi-phy.c')+r'''
static int clock_hold(void *v,uint64_t *out){struct model *m=v;m->now=us();*out=us();return 1;}
static int read_hold(void *v,uintptr_t a,uint32_t *out){
 struct model *m=v;m->now=us();
 if(a==0x055070e0){if(last_lock_ticks)assert(ticks-last_lock_ticks>=5*24);last_lock_ticks=ticks;}
 return read32(v,a,out);
}
static int write_hold(void *v,uintptr_t a,uint32_t value){
 struct model *m=v;
 if(!m->writes)assert(last_lock_ticks&&ticks-last_lock_ticks>=20*24);
 if(a==0x05507118){write_cost();analog_ticks=ticks;}
 if(a==0x05507058&&analog_ticks)assert(ticks-analog_ticks>=24);
 m->now=us();return write32(v,a,value);
}
int main(void){
 for(unsigned phase=0;phase<3;phase++)for(unsigned costly=0;costly<2;costly++){
  struct a733_dsi_phy p;struct model m;setup(&p,&m,0,4,480000000,80000000);
  ticks=24+(phase==2?23:phase);cost=costly?37:0;last_lock_ticks=analog_ticks=0;
  p.config.ops.now_us=clock_hold;p.config.ops.read32=read_hold;p.config.ops.write32=write_hold;
  for(unsigned n=0;p.state==A733_DSI_PHY_PENDING;n++){assert(n<100000);a733_dsi_phy_poll(&p);++ticks;}
  assert(p.state==A733_DSI_PHY_READY&&analog_ticks);
 }
 struct a733_dsi_phy p;struct model m;setup(&p,&m,0,4,480000000,80000000);
 ticks=47;last_lock_ticks=analog_ticks=0;m.no_lock=1;p.config.deadline=100;
 p.config.ops.now_us=clock_hold;p.config.ops.read32=read_hold;p.config.ops.write32=write_hold;
 for(unsigned n=0;p.state==A733_DSI_PHY_PENDING;n++){assert(n<10000);a733_dsi_phy_poll(&p);++ticks;}
 assert(p.state==A733_DSI_PHY_RETAINED&&!m.writes);
 puts("PASS DSI fractional LOCK/analog minima, costly trigger and retained expiry");
}
'''
SENSOR = fixture('ov5640.c')+r'''
static uint64_t power_ticks,pwdn_ticks,mode_ticks,table_ticks;
static int clock_hold(void *v,uint64_t *out){struct model *m=v;m->now=us();*out=us();return 1;}
static int acquire_hold(void *v,uint64_t d,uint64_t *t){write_cost();((struct model*)v)->now=us();int r=acquire(v,d,t);power_ticks=ticks;return r;}
static int line_hold(void *v,uint64_t t,enum ov5640_line l,int a,uint64_t d){
 if(l==OV5640_PWDN_LINE)assert(ticks-power_ticks>=5000*24);
 else assert(ticks-pwdn_ticks>=1000*24);
 write_cost();((struct model*)v)->now=us();int r=line(v,t,l,a,d);
 if(l==OV5640_PWDN_LINE)pwdn_ticks=ticks;else reset_ticks=ticks;return r;
}
static void bus_hold(void){assert(reset_ticks&&ticks-reset_ticks>=20000*24);if(table_ticks)assert(ticks-table_ticks>=300000*24);if(mode_ticks)assert(ticks-mode_ticks>=500*24);}
static int read_hold(void *v,uint64_t t,uint8_t a,uint16_t r,uint8_t *out,uint64_t d){bus_hold();return read_reg(v,t,a,r,out,d);}
static int write_hold(void *v,uint64_t t,uint8_t a,uint16_t r,uint8_t value,uint64_t d){
 bus_hold();write_cost();((struct model*)v)->now=us();int result=write_reg(v,t,a,r,value,d);
 if(r==0x3c00&&((struct model*)v)->writes<300&&!table_ticks)table_ticks=ticks;
 if(r==0x3019)mode_ticks=ticks;return result;
}
int main(void){
 for(unsigned phase=0;phase<3;phase++)for(unsigned costly=0;costly<2;costly++){
  struct ov5640 s;struct model m;selected=&single;setup(&s,&m,1);
  ticks=24+(phase==2?23:phase);cost=costly?37:0;power_ticks=pwdn_ticks=reset_ticks=mode_ticks=table_ticks=0;
  s.ops.now_us=clock_hold;s.ops.acquire=acquire_hold;s.ops.line=line_hold;s.ops.read=read_hold;s.ops.write=write_hold;
  for(unsigned n=0;s.state!=OV5640_READY;n++){
   assert(n<100000);m.now=us();assert(ov5640_poll(&s)>=0);
   if(s.wait_until&&ticks<(s.wait_until-1)*24)ticks=(s.wait_until-1)*24;else ++ticks;
  }
  assert(mode_ticks&&table_ticks);
 }
 struct ov5640 s;struct model m;selected=&single;setup(&s,&m,1);ticks=47;cost=37;power_ticks=0;
 s.deadline=100;s.ops.now_us=clock_hold;s.ops.acquire=acquire_hold;s.ops.line=line_hold;
 for(unsigned n=0;s.state!=OV5640_FAULT;n++){assert(n<3000);m.now=us();ov5640_poll(&s);++ticks;}
 assert(!m.line_calls&&!m.writes);
 puts("PASS sensor fractional power/PWDN/reset/table/mode minima, costly callbacks and expiry");
}
'''


def video_reset():
    return CLOCK+r'''
#include "a733_video_platform.h"
#include <stdio.h>
#define CCU UINT32_C(0x02002000)
#define VE UINT32_C(0x01c0e000)
#define BIT(n) (UINT32_C(1)<<(n))
static unsigned releases;
static int fail(struct a733_video_unit *u){u->failed=1;return -1;}
static int timely(struct a733_video_unit *u){u->last_now=us();return !u->failed&&us()<u->deadline;}
static int lock(struct a733_video_unit *u){u->locked=1;return timely(u);}
static int unlock(struct a733_video_unit *u){u->locked=0;return timely(u);}
static int held(struct a733_video_unit *u){(void)u;return 1;}
int a733_video_unit_rmw(struct a733_video_unit *u,uintptr_t a,uint32_t mask,uint32_t value,uint32_t *before)
{(void)u;(void)a;(void)mask;(void)value;(void)before;assert(0);return 0;}
int a733_video_unit_identity(struct a733_video_unit *u,uint64_t *v){(void)u;(void)v;assert(0);return 0;}
/* As drivers/video/a733_video_unit.c: an access reads no clock, so last_now stays at the hold's lock unless the
 * caller reads the clock after the write. The write lands after its cost; a pulse anchored before it is short. */
static int update(struct a733_video_unit *u,uintptr_t a,uint32_t mask,uint32_t value){
 assert(a==CCU+0xa8c&&mask==BIT(18));
 if(!value){write_cost();reset_ticks=ticks;}
 else {assert(reset_ticks&&ticks-reset_ticks>=10*24);++releases;}
 ticks+=41;return !u->failed;
}
int a733_video_unit_now(struct a733_video_unit *u,uint64_t *out){*out=us();u->last_now=*out;return 1;}
'''+extract('drivers/video/a733_video_platform.c','prep_step')+extract('drivers/video/a733_video_platform.c','prepare')+r'''
int main(void){
 for(unsigned phase=0;phase<3;phase++)for(unsigned costly=0;costly<2;costly++)for(unsigned expire=0;expire<2;expire++){
  struct a733_video_decoder p={.checked=1,.mapped=1,.version=UINT64_C(0x3332100021321),.step=1};
  p.unit.token=42;p.unit.deadline=100000;ticks=2400+(phase==2?23:phase);cost=costly?37:0;releases=0;
  assert(prepare(&p,42,NULL,p.unit.deadline,0,640)==0&&p.step==2&&reset_ticks);
  uint64_t target=p.reset_until;ticks=(target-1)*24;
  if(expire)p.unit.deadline=us();
  assert(prepare(&p,42,NULL,p.unit.deadline,0,640)==(expire?-1:0)&&!releases);
  if(expire){assert(p.unit.failed);continue;}
  ticks+=24;assert(prepare(&p,42,NULL,p.unit.deadline,0,640)==0&&p.step==3&&releases==1);
 }
 puts("PASS actual video reset preparation, fractional/costly hold and original deadline");
}
'''


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--evidence',type=Path,required=True)
    p.add_argument('--dsi-reference',type=Path,required=True)
    p.add_argument('--case',choices=['dsi','sensor','video','all'],default='all')
    p.add_argument('--cc',default=str(harness.CLANG))
    a=p.parse_args();a.evidence.mkdir(parents=True,exist_ok=True)
    cases={
        'dsi':(DSI,['drivers/display/a733_dsi_phy.c','drivers/display/a733_dsi.c',str(a.dsi_reference)]),
        'sensor':(SENSOR,['drivers/camera/ov5640.c']),
        'video':(video_reset(),[]),
    }
    commands=[];results={};dependencies=set()
    def run(command):
        r=subprocess.run(command,cwd=ROOT,env=harness.environment(),capture_output=True,text=True)
        commands.append(dict(command=command,returncode=r.returncode,stdout=r.stdout,stderr=r.stderr))
        (a.evidence/'commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        assert r.returncode==0,r.stdout+r.stderr
        return r.stdout
    flags=['-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-parameter',
           '-Wno-misleading-indentation','-Wno-unused-but-set-variable','-Wno-sign-compare',
           '-Wno-return-type','-Wno-unused-variable','-Wno-unused-function',*harness.SANITIZE,
           '-ffunction-sections','-fdata-sections','-Iinclude','-Ichecks','-Ichecks/npu-startup-host']
    for name,(source,units) in cases.items():
        if a.case not in ('all',name):continue
        src=a.evidence/(name+'.c');src.write_text(source);binary=a.evidence/name;objects=[]
        for index,unit in enumerate([str(src),*units]):
            obj=a.evidence/f'{name}-{index}.o';dep=a.evidence/f'{name}-{index}.d'
            run([a.cc,*flags,'-MD','-MF',str(dep),'-c',unit,'-o',str(obj)])
            objects.append(str(obj))
            for item in shlex.split(dep.read_text().replace('\\\n',' ').split(':',1)[1]):
                path=Path(item);dependencies.add(path if path.is_absolute() else ROOT/path)
        run([a.cc,*harness.SANITIZE,'-Wl,--gc-sections',*objects,'-o',str(binary)])
        results[name]=run([str(binary)]);print(results[name],end='')
    inputs=[Path(__file__),Path(harness.__file__),a.dsi_reference,*dependencies]
    inputs += [ROOT/u for _,units in cases.values() for u in units if not Path(u).is_absolute()]
    inputs += [ROOT/'checks'/name for name in ['a733-dsi-phy.c','ov5640.c']]
    inputs += [ROOT/u for u in ('drivers/video/a733_video_platform.c',)]
    (a.evidence/'results.json').write_text(json.dumps(dict(passed=True,physical=False,scope=__doc__,results=results,inputs={str(f):hashlib.sha256(f.read_bytes()).hexdigest() for f in inputs}),indent=2)+'\n')

if __name__=='__main__':main()
