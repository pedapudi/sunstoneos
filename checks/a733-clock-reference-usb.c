#include "usb-platform-fixture.h"
static void actual(struct fixture *f)
{
 init(f);memset(&f->p,0,sizeof(f->p));
 f->config.fabric[0]=0x03000002;f->config.fabric[1]=0x83000000;f->config.fabric[2]=0x81000000;
 f->config.rate_hz[0]=200000000;f->config.rate_hz[1]=f->config.rate_hz[2]=600000000;
 *reg(f,0x07090160)=0x983fb0f7;*reg(f,C)=0xf8675f00;
 *reg(f,C+0x500)=f->config.fabric[0];*reg(f,C+0x580)=0xc3000000;*reg(f,C+0x588)=f->config.fabric[2];
 *reg(f,C+0x1340)=0x80000000;
 *reg(f,C+0xa0)=0xff126310;*reg(f,C+0xa8)=0;*reg(f,C+0xac)=0x30000000;
 *reg(f,C+0x1908)=0x8fff0fff;*reg(f,C+0x1988)=0x0fff0000;
 assert(a733_usb_platform_init(&f->p,&f->config,&ops,f,&f->registry));
}
/* Polls until the start has programmed and enabled the reference (REF_ENABLE). */
static void until_reference_on(struct fixture *f)
{
 while(!f->ref_enabled){assert(a733_usb_platform_poll(&f->p)==A733_USB_PLATFORM_PENDING);f->now+=100;}
}
int main(void)
{
 /* A 26 MHz DCXO: the start programs SYS24 (selector 0), whatever the reference was. */
 struct fixture f;actual(&f);assert(run(&f)==A733_USB_PLATFORM_PREPARED&&!f.retains);
 assert((*reg(&f,C+0x1340)&0x87000000)==0x80000000 && f.ref_enabled);
 actual(&f);*reg(&f,C+0x1340)=0x81000000;assert(run(&f)==A733_USB_PLATFORM_PREPARED);
 assert((*reg(&f,C+0x1340)&0x87000000)==0x80000000);
 /* DCXO enable or stability lost: the start stops at its baseline, after the block reset. */
 for(unsigned loss=0;loss<2;++loss){
  actual(&f);*reg(&f,0x07090160)&=~(loss?(1u<<28):2u);
  assert(run(&f)==A733_USB_PLATFORM_RETAINED&&!f.ref_enabled);terminal(&f);
 }
 /* The selected reference changes after it is chosen, before final verification. */
 actual(&f);until_reference_on(&f);
 *reg(&f,C+0x1340)=0x81000000;
 assert(run(&f)==A733_USB_PLATFORM_RETAINED);terminal(&f);
 /* A reference chosen as raw24 may not become raw26, even with valid REF24. */
 init(&f);until_reference_on(&f);
 *reg(&f,0x07090160)=0x10008002;*reg(&f,C)=0xf8675f00;
 assert(run(&f)==A733_USB_PLATFORM_RETAINED);terminal(&f);
 puts("PASS USB reference programmed SYS24 from 26 MHz, retained selector/raw-rate/enable/stability loss");
}
