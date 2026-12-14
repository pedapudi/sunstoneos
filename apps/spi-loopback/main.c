/* SPI loopback on the header's SPI3 (include/sunstone_spi.h): with MOSI (pin 19) wired to MISO (pin 21), as the board
 * manual's own SPI3 test does (V1.0 section 3.16.3), every byte sent full duplex comes back. The application exchanges
 * a 16-byte and a 4096-byte pattern at 1 MHz and at the fastest rate the divider gives (24 MHz), compares what came
 * back, and reports each transfer's status, mismatches and time. With nothing wired, MISO floats and the comparison
 * fails while the transfers themselves still complete, which the report separates. */
#include "sunstone_app.h"
#include "sunstone_spi.h"
#include <string.h>

void spi_loopback_main(void);
void spi_loopback_init(void);

#define PORT 3u
struct record { uint32_t rate_request, rate, bytes, status, mismatches, first_mismatch; uint64_t ticks; };
struct report {
    uint64_t magic;            /* "SPI_LOOP" */
    int32_t open_status[2], close_status, reserved;
    struct record record[4];
    struct ss_spi_info info;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);
static uint8_t tx[4096], rx[4096];

void spi_loopback_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(2000000);
}
void spi_loopback_main(void)
{
    report.magic=UINT64_C(0x504f4f4c5f495053);
    for(unsigned i=0;i<sizeof tx;++i)tx[i]=(uint8_t)(i*7u+(i>>8));
    static const uint32_t rates[2]={1000000,24000000};
    static const uint32_t sizes[2]={16,4096};
    unsigned n=0;
    for(unsigned r=0;r<2;++r){
        const struct ss_spi_config config={.max_hz=rates[r],.mode=0,.cs=0};
        report.open_status[r]=ss_spi_open(PORT,&config);
        if(report.open_status[r]!=1)continue;
        for(unsigned s=0;s<2;++s,++n){
            struct record *rec=&report.record[n];
            memset(rx,0,sizeof rx);
            rec->rate_request=rates[r];rec->bytes=sizes[s];
            /* The wire time at the slowest rate is 4096 * 8 / 1 MHz = 33 ms; the bound is ten times that. */
            const uint64_t t=ss_counter_ticks();
            rec->status=(uint32_t)ss_spi_transfer(PORT,tx,sizes[s],rx,sizes[s],SS_SPI_DUPLEX,330000);
            rec->ticks=ss_counter_ticks()-t;
            rec->first_mismatch=UINT32_MAX;
            for(uint32_t i=0;i<sizes[s];++i)if(rx[i]!=tx[i]){if(!rec->mismatches)rec->first_mismatch=i;++rec->mismatches;}
            struct ss_spi_info info;
            if(ss_spi_info(PORT,&info)==1)rec->rate=info.rate_hz;
            ss_progress();
        }
    }
    (void)ss_spi_info(PORT,&report.info);
    report.close_status=ss_spi_close(PORT);
    ss_finish(&report,sizeof(report));
}
