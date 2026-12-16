/* Reuse provider/card fixtures; no previous test main executes. */
#include "mmc-platform-fixture.h"
static unsigned pf_writes,fail_pf;
static int observed_pin_write(void *v,uintptr_t a,uint32_t value)
{
 if(a>=0x02000300&&a<=0x02000324){
  assert(!(*pmic_model_word(&m.power,m.platform.module)&(1u<<31)));   /* the module clock gated (its factors may be set) */
  assert(!*pmic_model_word(&m.power,m.platform.bus));
  if(a!=0x02000300)assert((*pmic_model_word(&m.power,0x02000300)&0xfffffff)==0xfffffff);
  ++pf_writes;
 }
 int r=pmic_model_pin_write(v,a,value);
 return fail_pf&&a==0x02000300?0:r;
}
static void setup_rom(void)
{
 storage_setup(SUNXI_MMC_SD);pf_writes=fail_pf=0;
 struct a733_mmc_platform_config c=m.platform.config;
 struct a733_mmc_platform_ops ops=m.platform.ops;
 const unsigned rom[]={3,3,15,3,15,3,15};
 for(unsigned i=0;i<7;++i)c.expected[i].function=rom[i];
 memset(&m.platform,0,sizeof(m.platform));
 atomic_store(&m.power.provider.busy,1);
 assert(a733_mmc_platform_init_reason(&m.platform,&c,&ops,&m,&m.power.clocks,&m.power.pins,
     &m.power.rails,&m.power.provider)==A733_MMC_INIT_OK);
 assert(m.platform.initialized&&!m.accesses&&atomic_load(&m.power.provider.busy));
 atomic_store(&m.power.provider.busy,0);
 *pmic_model_word(&m.power,0x02000300)=0x0f3f3f33;
 m.power.pins.operations.write=observed_pin_write;
}
/* boot0's SD transfer route after a card boot: PF0..PF5 in the SD function, PF6 an input, the bus open with the module
 * clock gated at boot0's identification setting. The open must reset the controller (the bus gate passing with the
 * reset asserted) before it touches it. The same holds for any bus state found and for any route: the open takes the
 * pins and the controller from whatever state they are in. */
static unsigned bus_reset_seen;
static int boot0_write(void *v,uintptr_t a,uint32_t value)
{
 if(a==m.platform.bus&&(value&0x10001u)==1u)++bus_reset_seen;
 return storage_write(v,a,value);
}
static void setup_boot0(uint32_t bus)
{
 storage_setup(SUNXI_MMC_SD);bus_reset_seen=0;
 struct a733_mmc_platform_config c=m.platform.config;
 struct a733_mmc_platform_ops ops=m.platform.ops;ops.write=boot0_write;
 for(unsigned i=0;i<7;++i)c.expected[i].function=i<6?2:0;
 memset(&m.platform,0,sizeof(m.platform));
 assert(a733_mmc_platform_init_reason(&m.platform,&c,&ops,&m,&m.power.clocks,&m.power.pins,
     &m.power.rails,&m.power.provider)==A733_MMC_INIT_OK);
 *pmic_model_word(&m.power,0x02000300)=0x00222222;
 *pmic_model_word(&m.power,m.platform.module)=0x0000011d;
 *pmic_model_word(&m.power,m.platform.bus)=bus;
}
int main(int argc,char **argv)
{
 (void)argv;enum a733_mmc_platform_result r=A733_MMC_PENDING;
 if(argc==1){
 setup_rom();ready_storage();assert(pf_writes);
 assert(m.platform.pin.masks[A733_PIN_F]==0x7f);
 assert((*pmic_model_word(&m.power,0x02000300)&0xfffffff)==0x2220);
 uint8_t buffer[512];assert(a733_mmc_platform_read(&m.platform,0,1,buffer,sizeof(buffer),1000000)==A733_MMC_PENDING);
 r=A733_MMC_PENDING;
 for(unsigned i=0;i<200&&r!=A733_MMC_COMPLETE;++i)r=step();
 assert(r==A733_MMC_COMPLETE&&!m.platform.core.result.write_started);
 }
 if(argc==1||!strcmp(argv[1],"--mismatch")){
 /* A pin field other than the one the configuration names is replaced by the pin manager: the platform starts. */
 setup_rom();*pmic_model_word(&m.power,0x02000300)^=1;
 ready_storage();assert(pf_writes&&m.platform.pin.id);
 assert((*pmic_model_word(&m.power,0x02000300)&0xfffffff)==0x2220);
 }
 if(argc==1||!strcmp(argv[1],"--remaining")){
 /* A running module clock left by an earlier stage: ENABLE gates it before the controller's reset, and the open completes. */
 setup_rom();*pmic_model_word(&m.power,m.platform.module)=1u<<31;
 ready_storage();assert(pf_writes&&(*pmic_model_word(&m.power,m.platform.module)&0x87001f1f)==0x8000001d);
 setup_rom();fail_pf=1;r=A733_MMC_PENDING;
 for(unsigned i=0;i<1000&&r!=A733_MMC_RETAINED;++i)r=step();
 assert(r==A733_MMC_RETAINED&&m.power.pins.pins[A733_PIN_F][2].failed&&m.platform.pin.id&&!m.card.command_count);retained();
 /* A route that is neither the ROM's nor boot0's (PF2 in JTAG too): admitted, and the pin manager replaces it. */
 setup_rom();struct a733_mmc_platform_config c=m.platform.config;
 struct a733_mmc_platform_ops ops=m.platform.ops;c.expected[2].function=3;
 memset(&m.platform,0,sizeof(m.platform));
 assert(a733_mmc_platform_init_report(&m.platform,&c,&ops,&m,&m.power.clocks,&m.power.pins,
     &m.power.rails,&m.power.provider)==0&&m.platform.initialized);
 m.power.pins.operations.write=observed_pin_write;
 ready_storage();assert(pf_writes&&(*pmic_model_word(&m.power,0x02000300)&0xfffffff)==0x2220);
 }
 if(argc==1){
 /* The card-boot route: admitted, the controller reset from boot0's open bus, then a read completes. */
 setup_boot0(0x10001);ready_storage();
 assert(bus_reset_seen&&(*pmic_model_word(&m.power,m.platform.bus)&0x10001)==0x10001);
 assert((*pmic_model_word(&m.power,0x02000300)&0xfffffff)==0x2220);   /* the fixture's desired pins (no UHS profile: PF1..PF3) */
 uint8_t buffer[512];assert(a733_mmc_platform_read(&m.platform,0,1,buffer,sizeof(buffer),1000000)==A733_MMC_PENDING);
 r=A733_MMC_PENDING;
 for(unsigned i=0;i<200&&r!=A733_MMC_COMPLETE;++i)r=step();
 assert(r==A733_MMC_COMPLETE);
 /* A half-open bus (gate closed, reset deasserted): the open resets the controller from it. */
 setup_boot0(0x10000);ready_storage();
 assert(bus_reset_seen&&(*pmic_model_word(&m.power,m.platform.bus)&0x10001)==0x10001);
 /* An open bus on the ROM's route: reset the same way. */
 setup_boot0(0x10001);{struct a733_mmc_platform_config c=m.platform.config;struct a733_mmc_platform_ops ops=m.platform.ops;
 const unsigned rom[]={3,3,15,3,15,3,15};for(unsigned i=0;i<7;++i)c.expected[i].function=rom[i];
 memset(&m.platform,0,sizeof(m.platform));
 assert(a733_mmc_platform_init_reason(&m.platform,&c,&ops,&m,&m.power.clocks,&m.power.pins,&m.power.rails,&m.power.provider)==A733_MMC_INIT_OK);}
 bus_reset_seen=0;ready_storage();assert(bus_reset_seen);
 /* PF6 in the SD function too: admitted, and PF6 is replaced by its desired function. */
 storage_setup(SUNXI_MMC_SD);{struct a733_mmc_platform_config c=m.platform.config;struct a733_mmc_platform_ops ops=m.platform.ops;
 for(unsigned i=0;i<7;++i)c.expected[i].function=2;memset(&m.platform,0,sizeof(m.platform));
 assert(a733_mmc_platform_init_reason(&m.platform,&c,&ops,&m,&m.power.clocks,&m.power.pins,&m.power.rails,&m.power.provider)==A733_MMC_INIT_OK);}
 puts("PASS card-boot (boot0) SD route cases");
 }
 puts("PASS selected ROM JTAG pin handoff cases");
}
