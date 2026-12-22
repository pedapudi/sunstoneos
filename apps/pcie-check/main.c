/* Train the link and report the endpoint identity and PCIe capability. Only /input/nvme-read requests
 * a read of namespace 1. Without that file the probe never enables endpoint bus mastering.
 * No link can mean an empty connector or a device that failed to train. */
#include "sunstone_app.h"
#include "sunstone_nvme.h"
#include "sunstone_pcie.h"
#include <errno.h>

void pcie_check_main(void);
void pcie_check_init(void);

struct report {
    uint64_t magic;                 /* "PCIE_CHK" */
    int32_t open_status, close_status;
    struct ss_pcie_info info;
    uint32_t pcie_capability[2];    /* the device's first two dwords of its PCI Express capability, 0 when none */
    uint64_t open_ticks, close_ticks;
    int32_t nvme_open_status, nvme_read_status;
    struct ss_nvme_info nvme;
    uint32_t blocks_read, reserved;
    uint64_t digest;                /* FNV-1a 64 of the bytes read, to compare with a host's read of the same blocks */
    uint64_t nvme_open_ticks, read_ticks;
};
static struct report report;
#define READ_BLOCKS 8u               /* "a few": eight blocks from LBA 0, the partition table on most drives */
static uint8_t blocks[READ_BLOCKS*4096u];
const uint32_t ss_result_bytes = sizeof(struct report);

void pcie_check_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    /* The longest call is the NVMe open: the port (1.1 s with nothing attached), the controller's disable and enable
     * (CAP.TO each, typically under a few seconds) and five admin commands. 60 s is chosen to cover a typical drive; a
     * drive at the service's own bounds (CAP.TO or CRTO up to 127.5 s or more, 10 s an admin command) would outlast it. */
    ss_progress_window(60000000);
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
static void nvme(void)
{
    uint64_t t=ss_counter_ticks();
    report.nvme_open_status=ss_nvme_open(1);
    report.nvme_open_ticks=ss_counter_ticks()-t;
    (void)ss_nvme_info(&report.nvme);
    ss_progress();
    if(report.nvme_open_status!=1)return;
    uint32_t n=(uint32_t)(sizeof blocks/report.nvme.block_bytes);
    if(n>READ_BLOCKS)n=READ_BLOCKS;
    if(n>report.nvme.blocks)n=(uint32_t)report.nvme.blocks;
    t=ss_counter_ticks();
    report.nvme_read_status=ss_nvme_read(0,n,blocks);
    report.read_ticks=ss_counter_ticks()-t;
    (void)ss_nvme_info(&report.nvme);
    if(report.nvme_read_status!=1)return;
    report.blocks_read=n;
    uint64_t h=UINT64_C(0xcbf29ce484222325);
    for(size_t i=0;i<(size_t)n*report.nvme.block_bytes;++i){h^=blocks[i];h*=UINT64_C(0x100000001b3);}
    report.digest=h;
}
void pcie_check_main(void)
{
    int directory = 0;
    const int marker = ss_file_stat("/input/nvme-read", NULL, &directory);
    if((marker && marker!=-ENOENT) || directory)ss_fail(0x9c20);
    const int read_requested = !marker;
    report.magic=UINT64_C(0x4b48435f45494350);
    uint64_t t=ss_counter_ticks();
    report.open_status=ss_pcie_open();
    report.open_ticks=ss_counter_ticks()-t;
    (void)ss_pcie_info(&report.info);
    if(report.open_status==1)express();
    ss_progress();
    if(read_requested && report.open_status==1 && (report.info.class_revision>>8)==UINT32_C(0x010802))
        nvme();
    t=ss_counter_ticks();
    report.close_status=ss_pcie_close();
    report.close_ticks=ss_counter_ticks()-t;
    if(report.open_status<0||report.close_status!=1)
        ss_fail_value(0x9c1e,report.info.fault|report.info.fault_detail<<8);
    if(read_requested && (report.nvme_open_status!=1 || report.nvme_read_status!=1))
        ss_fail_value(0x9c1f,report.nvme.fault|report.nvme.fault_detail<<8);
    ss_finish(&report,sizeof(report));
}
