/* PCIe check: open the PCIe port through the OS service (include/sunstone_pcie.h) and report whether a device is
 * attached, with its identity and the negotiated link, then close. A board with nothing on the FPC connector passes with
 * attached 0. The report is the record below, which the host decodes by its layout. */
#include "sunstone_app.h"
#include "sunstone_pcie.h"

void pcie_check_main(void);
void pcie_check_init(void);

struct report {
    uint64_t magic;                 /* "PCIE_CHK" */
    int32_t open_status, close_status;
    struct ss_pcie_info info;
    uint32_t pcie_capability[2];    /* the device's first two dwords of its PCI Express capability, 0 when none */
    uint64_t open_ticks, close_ticks;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

void pcie_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
    /* An open with nothing attached waits 1 s for the link (ss_pcie_open), after 100 ms of PERST# hold. */
    ss_progress_window(3000000);
}
/* The device's PCI Express capability, found by walking its list from 0x34 (at most 48 entries). */
static void express(void)
{
    uint32_t v=0;
    if(ss_pcie_config_read(0,0x34,&v)!=1)return;
    unsigned at=v&0xfcu;
    for(unsigned n=0;at>=0x40&&n<48;++n){
        if(ss_pcie_config_read(0,at,&v)!=1)return;
        if((v&0xffu)==0x10u){
            report.pcie_capability[0]=v;
            (void)ss_pcie_config_read(0,at+4,&report.pcie_capability[1]);
            return;
        }
        at=(v>>8)&0xfcu;
    }
}
void pcie_check_main(void)
{
    report.magic=UINT64_C(0x4b48435f45494350);
    uint64_t t=ss_counter_ticks();
    report.open_status=ss_pcie_open();
    report.open_ticks=ss_counter_ticks()-t;
    (void)ss_pcie_info(&report.info);
    if(report.open_status==1)express();
    ss_progress();
    t=ss_counter_ticks();
    report.close_status=ss_pcie_close();
    report.close_ticks=ss_counter_ticks()-t;
    if(report.open_status<0||report.close_status!=1)
        ss_fail_value(0x9c1e,report.info.fault|report.info.fault_detail<<8);
    ss_finish(&report,sizeof(report));
}
