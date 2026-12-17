/* GPADC read: open channels 0 to 4 of GPADC0 through the OS service (include/sunstone_adc.h), take two reads of every
 * channel, close, and report the codes with the converter's configuration and the time the open took. Channels 0 to 3
 * observe the board's selection dividers and channel 4 the display connector (docs/adc-application.md); the report
 * is the record below, which the host decodes by its layout. */
#include "sunstone_app.h"
#include "sunstone_adc.h"

void adc_read_main(void);
void adc_read_init(void);

#define CHANNELS 0x1fu
/* The largest source resistance among the board's dividers (docs/adc-application.md: at most 10.1 kOhm). */
#define SOURCE_OHMS 10100u
struct report {
    uint64_t magic;                 /* "ADC_READ" */
    int32_t open_status, read_status[2], close_status;
    struct ss_adc_info info;
    uint16_t code[2][SS_ADC_CHANNELS];
    uint64_t open_ticks, read_ticks[2], close_ticks;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

void adc_read_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(2000000);
}
void adc_read_main(void)
{
    report.magic=UINT64_C(0x444145525f434441);
    uint64_t t=ss_counter_ticks();
    report.open_status=ss_adc_open(CHANNELS,SOURCE_OHMS);
    report.open_ticks=ss_counter_ticks()-t;
    (void)ss_adc_info(&report.info);
    for(unsigned i=0;i<2&&report.open_status==1;++i){
        t=ss_counter_ticks();
        report.read_status[i]=ss_adc_read(CHANNELS,report.code[i]);
        report.read_ticks[i]=ss_counter_ticks()-t;
        ss_progress();
    }
    t=ss_counter_ticks();
    report.close_status=ss_adc_close();
    report.close_ticks=ss_counter_ticks()-t;
    if(report.open_status!=1||report.read_status[0]!=1||report.read_status[1]!=1||report.close_status!=1)
        ss_fail_value(0xadc1,(uint32_t)report.info.fault|report.info.fault_detail<<8);
    ss_finish(&report,sizeof(report));
}
