#ifndef SUNSTONE_PWM_H
#define SUNSTONE_PWM_H
/* Header PWM class (docs/designs/header-gpio-pwm.md). An application opens a PWM output on a pin of the 40-pin header by its
 * physical position; the board description lists the positions that reach a PWM0 channel. The OS owner task takes the PWM0
 * controller (the clock lease), the pin lease and the channel, programs the 24 MHz source and the period, and closes them all,
 * with the pad back in the state it inherited, at close. Calls return like the GPIO class's: 1 done, 0 repeat after
 * ss_pin_wait (include/sunstone_gpio.h), -1 refused or failed. */
#include "sunstone_gpio.h"
#ifdef __cplusplus
extern "C" {
#endif

#define SS_PWM_ACTIVE_HIGH 1u
#define SS_PWM_CAPTURE 2u      /* also run the channel's capture input on the same pad (the pad's own input path) */
struct ss_pwm_config {
    uint32_t period_ns;        /* the controller counts 24 MHz ticks, prescaled by 1 to 256, in 1 to 65536 steps: 83 ns to 700 ms */
    uint32_t duty_ns;          /* the active time within the period */
    uint32_t flags;            /* SS_PWM_ACTIVE_HIGH, SS_PWM_CAPTURE */
};
/* The programmed waveform in controller ticks: what the open rounded the request to. */
struct ss_pwm_info {
    uint32_t channel, prescale, period_ticks, active_ticks;   /* the tick is prescale / 24 MHz */
    uint32_t period_ns, duty_ns;                              /* the programmed period and active time, rounded to the tick */
    uint32_t per, pcr, ppr, pcgr;                             /* the controller's registers as read back */
};
/* Start the output at once. The pad is idle (inactive level) until the open's last step. */
int ss_pwm_open(unsigned header, const struct ss_pwm_config *config);
/* Change the period and active time of the open channel. */
int ss_pwm_set(unsigned header, uint32_t period_ns, uint32_t duty_ns);
int ss_pwm_info(unsigned header, struct ss_pwm_info *info);
/* The capture input, SS_PWM_CAPTURE only: the channel's own capture counter, fed from the pad's input path (manual 18.7.5.4, Figure
 * 18-17), measures the waveform in ticks of the channel's clock (24 MHz divided by the prescale). The owner task waits, at most
 * timeout_ticks of the system counter (24 MHz) for each edge, and measures the low time (a falling edge restarts the counter, the
 * next rising edge latches it), then the high time and the period (a rising edge restarts it; the falling edge, then the next
 * rising edge, latch them). status: bit 0 no falling edge, 1 no rising edge after it, 2 no rising edge, 3 no falling edge after
 * it, 4 no second rising edge, 5 fewer than eight latches in the free-running measurement. The call holds the owner task (core 0) for the waits: a diagnostic. */
/* One latch of the free-running measurement: kind 1 rising edge, 2 falling edge; lock is the capture latch and counter the channel's
 * counter register read when the flag was seen. */
struct ss_pwm_latch { uint32_t kind, lock, counter; };
#define SS_PWM_CAPTURE_SEQ 8u
struct ss_pwm_capture {
    uint32_t low_lock, high_lock, period_lock, status, cer, cier;
    struct ss_pwm_latch seq[SS_PWM_CAPTURE_SEQ];   /* the first latches with no restart edge enabled, in the order they came (status bit 5: fewer) */
};
int ss_pwm_capture(unsigned header, struct ss_pwm_capture *capture, uint32_t timeout_ticks);
/* Stop the output, return the pad to its inherited state and release the controller. */
int ss_pwm_close(unsigned header);

#ifdef __cplusplus
}
#endif
#endif
