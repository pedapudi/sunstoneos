#ifndef SUNSTONE_RTC_H
#define SUNSTONE_RTC_H
/* RTC class: absolute time and one non-waking alarm. Every image starts the RTC owner, and every application may call it.
 * The RTC runs from the internal RC oscillator the board starts with; the OS never changes the clock source, and the
 * RC rate is not asserted: ss_rtc_alarm reports the system-counter ticks across the alarm interval, from which the
 * caller derives the measured RTC second. Every call except ss_rtc_alarm and ss_rtc_wait runs on the RTC's owner task and
 * returns when it has run: 1 done, -1 refused or failed; none returns 0 any more, and a caller that repeats a call while
 * it returns 0 works unchanged. Calls of several tasks queue in the order they arrive; ss_rtc_measure holds the owner for the
 * n RTC seconds it times. The alarm interrupt (INTID 228) is taken by the OS owner task, which acknowledges it and wakes the
 * task that armed the alarm. */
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
/* 1 once the alarm has fired (or timed out) and the RTC is restored; 0 while armed; -1 when none is armed, or when a fault
 * ended the armed one (the service is closed or retained; ss_rtc_fault gives the step). The fault also wakes the task that
 * armed it, so ss_rtc_wait returns. */
int ss_rtc_alarm(struct ss_rtc_alarm *alarm);
/* Sleep until the armed alarm has ended, at most wait_us. It returns at once when the last alarm has ended already. */
void ss_rtc_wait(uint32_t wait_us);
/* The service's first failure since the image started: 1 with its step, 0 none, -1 not declared. A failure whose
 * close succeeded leaves the service CLOSED, so the application reads the step here and returns it in its record. */
int ss_rtc_fault(uint32_t *step);
int ss_rtc_close(void);
#ifdef __cplusplus
}
#endif
#endif
