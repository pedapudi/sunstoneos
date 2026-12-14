/* The fan through the header PWM class (include/sunstone_pwm.h, SS_PWM_FAN): PWM0 channel 5 on PD5, active high, at
 * 40 kHz, a 600-tick period of the 24 MHz source, the rate the retired standalone fan image chose (docs/pwm.md). That
 * rate is not qualified for the board's single-transistor switch (Q2 through R89). The application runs the fan at half and at full duty for three seconds each, records what the
 * controller was programmed with, and closes, which returns the pad to its inherited state. The registers read back
 * are the evidence; whether the fan turns is observed, not measured. */
#include "sunstone_app.h"
#include "sunstone_pwm.h"

void fan_pwm_main(void);
void fan_pwm_init(void);

struct report {
    uint64_t magic;          /* "FAN_PWM5" */
    int32_t open, set, close, reserved;
    struct ss_pwm_info half, full;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

/* The class's calls return 0 while the owner works; repeat after the next pin event (include/sunstone_gpio.h). */
#define CALL(expr) ({int r_;while((r_=(expr))==0)ss_pin_wait(ss_pin_events(),2000);r_;})
static const struct ss_pwm_config half={.period_ns=25000,.duty_ns=12500,.flags=SS_PWM_ACTIVE_HIGH};
static void hold(void){ss_wait_until(ss_counter_ticks()/24u+3000000u);}

void fan_pwm_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
    ss_progress_window(10000000);
}
void fan_pwm_main(void)
{
    report.magic=UINT64_C(0x354d57505f4e4146);
    report.open=CALL(ss_pwm_open(SS_PWM_FAN,&half));
    if(report.open==1){
        (void)CALL(ss_pwm_info(SS_PWM_FAN,&report.half));
        hold();ss_progress();
        report.set=CALL(ss_pwm_set(SS_PWM_FAN,25000,25000));
        (void)CALL(ss_pwm_info(SS_PWM_FAN,&report.full));
        hold();ss_progress();
        report.close=CALL(ss_pwm_close(SS_PWM_FAN));
    }
    ss_finish(&report,sizeof(report));
}
