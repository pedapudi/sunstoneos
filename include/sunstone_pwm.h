#ifndef SUNSTONE_PWM_H
#define SUNSTONE_PWM_H
/* Header PWM class (docs/designs/header-gpio-pwm.md). An application opens a PWM output on a pin of the 40-pin header by its
 * physical position; the board description lists the positions that reach a PWM0 channel. The OS owner task takes the PWM0
 * controller (the clock lease), the pin lease and the channel, programs the 24 MHz source and the period, and closes them all,
 * with the pad back in the state it inherited, at close. Calls return like the GPIO class's: 1 done, -1 refused or
 * failed (include/sunstone_gpio.h). */
#include "sunstone_gpio.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The fan connector's switch (PD5, PWM0 channel 5), which is not on the header; the board's other pins are named by their header
 * position. The pad drives the switch transistor's gate: active high turns the fan on (docs/pwm.md). */
#define SS_PWM_FAN 0u
#define SS_PWM_ACTIVE_HIGH 1u
#define SS_PWM_CAPTURE 2u      /* also run the channel's capture input on the same pad (the pad's own input path) */
struct ss_pwm_config {
    uint32_t period_ns;        /* the controller counts 24 MHz ticks, prescaled by 1 to 256, in 1 to 65535 steps: 83 ns to 699 ms */
    uint32_t duty_ns;          /* the active time within the period */
    uint32_t flags;            /* SS_PWM_ACTIVE_HIGH, SS_PWM_CAPTURE */
};
/* The programmed waveform in controller ticks: what the open rounded the request to. */
struct ss_pwm_info {
    uint32_t channel, prescale, period_ticks, active_ticks;   /* the tick is prescale / 24 MHz */
    uint32_t period_ns, duty_ns;                              /* the programmed period and active time, rounded to the tick */
    uint32_t per, pcr, ppr, pcgr;                             /* the controller's registers as read back */
};
/* Start the output at once. The pad is idle (inactive level) until the open's last step.
 * On an open channel, only the current request (before rounding, including flags) returns 1.
 * One close releases the channel. */
int ss_pwm_open(unsigned header, const struct ss_pwm_config *config);
/* An invalid period or duty leaves the output unchanged. If programming
 * fails, the owner disables the channel and holds its leases. Close and
 * reopen before another set, timing query or capture. An unconfirmed
 * stop faults the service and prevents release. */
int ss_pwm_set(unsigned header, uint32_t period_ns, uint32_t duty_ns);
int ss_pwm_info(unsigned header, struct ss_pwm_info *info);
/* The capture input, SS_PWM_CAPTURE only: the channel's capture counter, fed from the pad's input path (manual 18.7.5.4, Figure
 * 18-17), measures the low time of the waveform in ticks of the channel's clock (24 MHz divided by the prescale): a falling edge
 * restarts the counter and the next rising edge latches it. The owner task waits, at most timeout_ticks of the system counter
 * (24 MHz) for each edge. The caller can set the wait from the expected input period.
 * After the reload the owner also stops before the 16-bit capture counter can wrap. Status bit 0 reports a missing falling edge. Bit 1 reports a missing rising edge before the deadline. This
 * diagnostic occupies the owner task on core 0 while waiting. The latch reads the programmed low time plus 3 ticks. */
struct ss_pwm_capture {
    uint32_t low_lock, status, cer, cier;
};
int ss_pwm_capture(unsigned header, struct ss_pwm_capture *capture, uint32_t timeout_ticks);
/* Stop the output, restore the pad and release the controller. Refuses a GPIO pin. */
int ss_pwm_close(unsigned header);

#ifdef __cplusplus
}
#endif
#endif
