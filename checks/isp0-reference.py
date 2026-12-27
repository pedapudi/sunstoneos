#!/usr/bin/env python3
"""Check ISP600 replay addresses, DMA completion and parameter RAM against the pinned source."""
import argparse,hashlib,json,re,subprocess
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
def run(out,cc):
 out.mkdir(parents=True,exist_ok=False);manifest=json.loads((ROOT/'drivers/camera/isp0-sources.json').read_text());texts={}
 for row in manifest['files']:
  p=Path(row['path']);assert hashlib.sha256(p.read_bytes()).hexdigest()==row['sha256'];texts[p.name]=re.sub(r'^#include.*$','',p.read_text(),flags=re.M)
 preamble='''#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
typedef uint32_t u32;
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "isp0-replay.h"
#include "iommu.h"
#define CONFIG_ARCH_SUN60IW2 1
#define ISP_600 1
#define IS_ENABLED(x) x
#define writel(v,p) (*(volatile uint32_t *)(p)=(v))
#define readl(p) (*(volatile uint32_t *)(p))
typedef uint64_t vin_dma_addr_t;
'''
 main='''
static uint32_t regs[0x1300/4],source_load[0x7700/4],source_save_load[0x3400/4];
static uint8_t actual_load[0x7700],actual_save_load[0x3400],vipp[1024];
static uint32_t mmio[0x111000/4];
#define CTRL (0x100020/4)
#define DMA(off) mmio[(0x30000+(off))/4]
static unsigned ready,drop_feedback,attaches,scans,fault_master;
static int attach_result;
static uint64_t now;
static void cold(void){
 memset(mmio,0,sizeof(mmio));
 /* Local gates after the camera owner's ccu_open for parser 0. */
 mmio[0]=3;mmio[1]=0x101;mmio[2]=0x33;mmio[3]=0x10101;
 now=1;ready=attaches=scans=fault_master=0;attach_result=1;
}
int os_iommu_attach(uint16_t masters,const struct a733_iommu_span *spans,unsigned n){
 assert(!attaches++&&masters==6&&n==6);
 for(unsigned i=0;i<n;++i)assert(spans[i].iova&&spans[i].physical);
 return attach_result;
}
static int bank_read(void *c,uint32_t off,uint32_t *v){
 /* The second scan can report a walk fault for the first master. */
 if(off==0x638)scans|=2;
 if(off==0x838)scans|=4;
 *v=0;
 if(fault_master&&scans==2){
  if(off==0x88)*v=1u<<17;
  if(off==0xb4)*v=1u<<fault_master;
 }
 return 1;
}
static int bank_write(void *c,uint32_t off,uint32_t v){
 assert(off==0x84||off==0x10); /* Only acknowledge faults, never bypass. */
 return 1;
}
int os_iommu_scan_group(uint16_t masters){
 assert(attaches==1&&masters==6);
 struct a733_iommu_owner owner={.ops={.read=bank_read,.write=bank_write},
  .state=A733_IOMMU_OWNER_ACTIVE,.attached=masters};
 scans=0;
 return a733_iommu_owner_scan_group(&owner,masters);
}
static int test_now(void *c,uint64_t *t){*t=now;return 1;}
static int test_read(void *c,uintptr_t a,uint32_t *v){
 if(a>=0x05910000)assert((mmio[3]&0x10100)==0x10100);
 else if(a>=0x05900000)assert(mmio[2]&1);
 else if(a>=0x05830000)assert((mmio[3]&0x10001)==0x10001);
 *v=mmio[(a-0x05800000)/4];return 1;}
static int test_write(void *c,uintptr_t a,uint32_t v){
 assert(attaches==1&&attach_result==1);
 if(a==0x05900020){
  if(v&2){
   const struct a733_isp0 *isp=c;
   assert((!(v&1)||isp->phase)&&mmio[0x100024/4]==isp->spans[A733_ISP0_LOAD].iova>>2);
   ready=1;
   v&=~2u;
  }
  if(v&1){
   assert(ready);
   if(drop_feedback)v&=~0x60000000u;
  }
 }
 mmio[(a-0x05800000)/4]=(a==0x0590002c||a==0x05910030)?0:v;
 return 1;
}
static void compare(unsigned w,unsigned h,unsigned bits){
 cold();
 struct a733_isp0 s={0};
 const struct a733_isp0_ops ops={test_now,test_read,test_write,os_iommu_attach,os_iommu_scan_group};
 assert(!a733_isp0_init(&s,&ops,NULL,10,3280,h,bits));
 assert(a733_isp0_init(&(struct a733_isp0){0},&ops,NULL,10,3264,4224,bits));
 assert(!a733_isp0_init(&s,&ops,NULL,10,w,h,11));
 assert(a733_isp0_init(&s,&ops,&s,10,w,h,bits));
 const struct a733_isp0 untested=s;
 mmio[2]=0;
 assert(a733_isp0_entry(&s)==-1&&s.last_address==0x05800008&&!attaches);
 cold();s=untested;DMA(0x84c)=1;
 assert(a733_isp0_entry(&s)==-1&&s.last_address==0x0583084c&&!attaches);
 cold();s=untested;
 assert(a733_isp0_entry(&s)==1&&!attaches);
 assert(s.plane_bytes==w*h&&s.spans[A733_ISP0_INPUT].bytes==((2*w*h+64+4095)&~4095u));
 bsp_isp_map_reg_addr(0,(uintptr_t)regs);
 bsp_isp_map_load_dram_addr(0,(uintptr_t)source_load);
 bsp_isp_map_save_load_dram_addr(0,(uintptr_t)source_save_load);
 memcpy(source_load,isp_default_reg,0x1000);
 assert(source_load[0x160/4]==0x1e0c1e1e&&source_load[0x164/4]==0x00240130);
 bsp_isp_set_input_fmt(0,ISP_BGGR);bsp_isp_set_last_blank_cycle(0,5);bsp_isp_set_speed_mode(0,3);
 struct isp_size_settings size={.ob_black={w,h},.ob_valid={w,h},.ob_start={0,0}};
 bsp_isp_set_size(0,&size);bsp_isp_set_ch_input_bit(0,0,bits);
 bsp_isp_module0_disable(0,ISP_MODULE0_EN_ALL);bsp_isp_module_disable(0,ISP_MODULE1_EN_ALL);
 assert(a733_isp0_parameters(&s,actual_load,sizeof(actual_load),actual_save_load,sizeof(actual_save_load),vipp,sizeof(vipp))==1);
 assert(!memcmp(actual_load,source_load,sizeof(actual_load)));
 assert(!memcmp(actual_save_load,source_save_load,sizeof(actual_save_load)));
 uint32_t size_word;
 memcpy(&size_word,vipp+0x208,sizeof(size_word));
 assert(size_word==(w|(h<<16)));
 /* Reserve guarded addresses in the OS directory beside another master. */
 struct os_iommu_space space={0};
 struct os_iommu_iova ranges[A733_ISP0_BUFFERS]={0},peer={0};
 uint64_t other;
 assert(os_iommu_space_reserve(&space,4096,4096,&other,&peer,1u<<10,0)==1);
 for(unsigned i=0;i<A733_ISP0_BUFFERS;++i){
  struct a733_iommu_span *b=&s.spans[i];
  assert(os_iommu_space_reserve(&space,b->bytes,4096,&b->iova,&ranges[i],A733_ISP0_MASTERS,4096)==1);
  b->physical=0x50000000u+i*0x4000000u;
  assert(b->iova>other);
 }
 const struct a733_isp0 initial=s;
 s.spans[A733_ISP0_LOAD].iova=0;
 assert(a733_isp0_poll(&s)==-1&&!attaches);
 s=initial;attach_result=OS_IOMMU_ATTACH_RETAINED;
 assert(a733_isp0_poll(&s)==-1&&s.attach_result==OS_IOMMU_ATTACH_RETAINED&&!ready);
 cold();s=initial;
 int result;
 do result=a733_isp0_poll(&s);while(result==0);
 assert(result==1&&mmio[0x820/4]==2*w*h&&mmio[0x828/4]==size_word);
 assert(mmio[0x808/4]==(bits==10?0x061c0008u:0x062c0008u));
 bsp_isp_update_table(0,GAMMA_UPDATE|CEM_UPDATE);
 bsp_isp_capture_start(0);
 assert(mmio[CTRL]==regs[0x20/4]);
 assert(mmio[0x824/4]==s.spans[A733_ISP0_INPUT].iova>>2);
 assert(mmio[0x10003c/4]==s.spans[A733_ISP0_SAVE].iova>>2);
 assert(mmio[0x100040/4]==s.spans[A733_ISP0_SAVE_LOAD].iova>>2);
 assert(mmio[0x110050/4]==s.spans[A733_ISP0_VIPP].iova>>2);
 const uint64_t y=s.spans[A733_ISP0_NV16].iova;
 DMA(0x200)=1;DMA(0x220)=y>>2;DMA(0x228)=(y+s.uv_offset)>>2;
 const struct a733_isp0 armed=s;
 ++DMA(0x228);
 assert(a733_isp0_trigger(&s)==-1&&!mmio[0x804/4]);
 s=armed;--DMA(0x228);DMA(0x254)=1;
 assert(a733_isp0_trigger(&s)==-1&&!mmio[0x804/4]);
 s=armed;DMA(0x254)=0;
 /* READY issued the parameter load. Local or translation faults must
  * suppress TOP START even though DMA0 has no error. */
 mmio[0x10002c/4]=DDR_RW_ERROR_PD;
 assert(a733_isp0_trigger(&s)==-1&&s.fault&&s.attach_result==1&&!mmio[0x804/4]);
 s=armed;mmio[0x10002c/4]=PARA_LOAD_PD;mmio[0x110030/4]=0x100;
 fault_master=2;
 assert(a733_isp0_trigger(&s)==-1&&s.fault&&s.attach_result==1&&scans==6&&!mmio[0x804/4]);
 s=armed;fault_master=scans=0;
 assert(a733_isp0_trigger(&s)==1&&scans==6&&mmio[0x804/4]==0x11);
 scans=0;
 mmio[0x804/4]=1;mmio[0x10002c/4]=12;mmio[0x110030/4]=0x100;
 DMA(0x254)=2;assert(!a733_isp0_complete(&s));
 DMA(0x254)=3;DMA(0x24c)=1;assert(!a733_isp0_complete(&s));
 DMA(0x24c)=0;DMA(8)=1;assert(!a733_isp0_complete(&s));
 DMA(8)=0x10001;DMA(12)=2;assert(!a733_isp0_complete(&s)&&!scans);
 const struct a733_isp0 pending=s;
 now=10;
 assert(a733_isp0_complete(&s)==-1&&s.attach_result==1&&a733_isp0_rearm(&s)==-1);
 now=1;s=pending;DMA(12)=0x20002;
 assert(a733_isp0_complete(&s)==1&&scans==6);
 const struct a733_isp0 complete=s;
 for(fault_master=1;fault_master<=2;++fault_master){
  scans=0;s=complete;
  assert(a733_isp0_rearm(&s)==-1&&s.fault&&s.attach_result==1&&scans==6);
  assert(mmio[0x10002c/4]==12&&mmio[0x110030/4]==0x100);
 }
 fault_master=0;s=complete;
 do result=a733_isp0_rearm(&s);while(!result);
 assert(result==1&&!s.started&&mmio[0x100024/4]==s.spans[A733_ISP0_LOAD].iova>>2);
 assert(a733_isp0_trigger(&s)==-1&&mmio[0x804/4]==1);
 /* The same observed word can come from inherited capture or a write
  * that fails to latch feedback. Both must stop before the trigger. */
 for(drop_feedback=0;drop_feedback<=1;++drop_feedback){
  cold();s=initial;
  if(!drop_feedback){
   s=untested;mmio[CTRL]=0x8201;
   result=a733_isp0_entry(&s);
  }else do result=a733_isp0_poll(&s);while(result==0);
  assert(result==-1&&s.fault&&!s.armed&&mmio[CTRL]==0x8201);
  assert(s.last_address==0x05900020&&s.last_read==0x8201);
  printf("%u x %u: %s refused at step %u, %#lx = %#x\\n",w,h,
         drop_feedback?"feedback":"entry",s.index,(unsigned long)s.last_address,s.last_read);
  assert(ready==drop_feedback&&a733_isp0_trigger(&s)==-1&&!mmio[0x804/4]);
  assert(attaches==drop_feedback&&s.entry_ok==drop_feedback&&s.attach_result==(int)drop_feedback);
 }
 ready=drop_feedback=0;
}
int main(void){
 compare(2592,1944,10);
 compare(640,480,12);
 FILE *f=fopen("load.bin","wb");assert(f);assert(fwrite(actual_load,1,sizeof(actual_load),f)==sizeof(actual_load));assert(!fclose(f));
 f=fopen("save-load.bin","wb");assert(f);assert(fwrite(actual_save_load,1,sizeof(actual_save_load),f)==sizeof(actual_save_load));assert(!fclose(f));
 puts("ISP600 A733 complete load/save-load images match original setters");return 0;
}
'''
 harness=preamble+texts['isp600_reg.h']+texts['isp600_reg_cfg.h']+texts['isp_default_tbl.h']+texts['isp600_reg_cfg.c']+main
 (out/'reference.c').write_text(harness)
 commands=[[cc,'-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-fsanitize=address,undefined','-I'+str(ROOT/'include'),'-I'+str(ROOT/'apps/os'),'-I'+str(ROOT/'drivers/camera'),
             out/'reference.c',ROOT/'drivers/camera/a733_isp0.c',ROOT/'apps/os/iommu-space.c',
             ROOT/'drivers/iommu/a733_iommu_owner.c','-o',out/'reference'],[out/'reference']]
 for i,c in enumerate(commands):
  r=subprocess.run(list(map(str,c)),cwd=out,capture_output=True,text=True);(out/f'step-{i}.log').write_text(r.stdout+r.stderr);r.check_returncode()
 (out/'result.json').write_text(json.dumps(dict(status='pass',physical_access=False,complete_load_bytes=0x7700,complete_save_load_bytes=0x3400,effective_defines=manifest['effective_defines'],commands=[[str(v) for v in c] for c in commands]),indent=2)+'\n')
if __name__=='__main__':
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True);p.add_argument('--cc',default='/usr/bin/clang-21');a=p.parse_args();run(a.output,a.cc)
