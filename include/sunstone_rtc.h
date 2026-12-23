#ifndef SUNSTONE_RTC_H
#define SUNSTONE_RTC_H
/* Calendar and one shared alarm. The owner handles hardware calls in arrival order.
 * Each returns 1 on success or -1 on refusal or failure. A measurement holds the
 * owner for the interval it times. Tasks can check and wait for the alarm independently. */
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct ss_rtc_time {uint32_t day, hour, minute, second, year, month, date;}; /* day 1 is 1970-01-01 */
/* The crystal selection (a733_rtc_select_crystal): result 1 switched, 2 fell back to the RC, 0 not attempted. */
struct ss_rtc_switch {
    uint32_t result, control_before, status_before, control_after, status_after, samples, healthy_run, writes;
    struct ss_rtc_time before, after;
    uint64_t before_us, after_us;
};
struct ss_rtc_info {
    struct ss_rtc_time initial;       /* the calendar when the RTC was opened */
    uint32_t clock_control, clock_status, prescaler, calibration, oscillator;
    uint32_t source;                  /* 1 external 32.768 kHz, 2 normal internal RC */
    uint64_t opened_ticks;            /* system counter at the open read */
    struct ss_rtc_switch crystal;     /* the selection made at open, if any */
};
enum {SS_RTC_ALARM_FIRED = 1, SS_RTC_ALARM_TIMEOUT = 2};
struct ss_rtc_alarm {
    int32_t status;
    uint32_t seconds;                 /* requested delay in RTC seconds */
    struct ss_rtc_time armed, terminal;
    uint32_t target_day, target_hms;
    uint64_t arm_ticks;               /* counter when the alarm was armed */
    uint64_t irq_ticks;               /* counter in the alarm interrupt handler */
    uint64_t done_ticks;              /* counter when the owner finished the alarm */
    uint32_t irq_count, reserved;
};
/* Open the RTC. Unless SS_RTC_KEEP_RC is set, the OS selects the external 32.768 kHz crystal when it is healthy and
 * stays on the RC otherwise; info reports the source and the selection record. */
#define SS_RTC_KEEP_RC 1u
int ss_rtc_open_with(struct ss_rtc_info *info, uint32_t flags);
int ss_rtc_open(struct ss_rtc_info *info);
/* Select the crystal on an RC-opened RTC (after SS_RTC_KEEP_RC). The calendar is read before and after. */
int ss_rtc_select_crystal(struct ss_rtc_switch *record);
/* Time n RTC seconds against the system counter: the owner finds a calendar-second edge by sleeping in 20 us steps,
 * waits most of n - 1 seconds on the precise timer, then finds the n-th later edge the same way. n is 1 to 20. */
struct ss_rtc_rate {
    uint32_t status, seconds, source, polls;
    uint64_t edge_a_ticks, edge_b_ticks; /* system counter (24 MHz) at the first and the n-th later edge */
};
int ss_rtc_measure(unsigned seconds, struct ss_rtc_rate *rate);
/* Set the calendar to day (1 = 1970-01-01) and hms (hour << 16 | minute << 8 | second). */
int ss_rtc_set(uint32_t day, uint32_t hms);
int ss_rtc_read(struct ss_rtc_time *time, uint64_t *ticks);
/* Arm the alarm that many RTC seconds ahead (at least 1; hours or days work, up to the calendar's 65535-day counter);
 * it returns once armed. -1 while an alarm is armed (one at a time), or when the target day is beyond the counter. */
int ss_rtc_arm(unsigned seconds);
/* Copy the last completed alarm and return 1, or return 0 while armed and -1 when
 * there is no alarm. Close and service faults discard the alarm. A successful arm
 * replaces the previous result, so collect it before another task rearms. */
int ss_rtc_alarm(struct ss_rtc_alarm *alarm);
/* Any task may wait up to wait_us. Completion, close or failure wakes all waiting
 * tasks. Returns immediately unless armed. Recheck ss_rtc_alarm after each wake. */
void ss_rtc_wait(uint32_t wait_us);
/* 1 with the first failure step since open, 0 otherwise. Close preserves the step. */
int ss_rtc_fault(uint32_t *step);
int ss_rtc_close(void);
#ifdef __cplusplus
}
#endif
#endif
