/* Run the fan application (apps/fan-pwm/main.c) against a model of the header PWM class's call rule (apps/os/hio.c call()):
 * the owner holds one command; a call submits it and returns 0, the identical call after ss_pin_wait collects the result,
 * and any other call while a result waits uncollected returns 0. An application that drops a 0 therefore blocks every later
 * call, which is how the board run 1797255074957936276-f638c2ed ended (its supervision window expired). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../apps/fan-pwm/main.c"

enum { NONE, OPEN, SET, INFO, CLOSE };
static int held=NONE;
static unsigned waits, progress;
static uint32_t period_ns=25000, duty_ns;
static int command(int op)
{
    if(held==op){held=NONE;return 1;}
    if(held!=NONE)return 0;
    held=op;return 0;
}
int ss_pwm_open(unsigned header,const struct ss_pwm_config *c)
{assert(header==SS_PWM_FAN&&c->period_ns==25000&&c->flags==SS_PWM_ACTIVE_HIGH);duty_ns=c->duty_ns;return command(OPEN);}
int ss_pwm_set(unsigned header,uint32_t p,uint32_t d)
{assert(header==SS_PWM_FAN);const int r=command(SET);if(r==1){period_ns=p;duty_ns=d;}return r;}
int ss_pwm_info(unsigned header,struct ss_pwm_info *info)
{
    assert(header==SS_PWM_FAN);
    const int r=command(INFO);
    if(r==1)*info=(struct ss_pwm_info){.channel=5,.prescale=1,.period_ticks=period_ns*24u/1000u,
                                       .active_ticks=duty_ns*24u/1000u,.period_ns=period_ns,.duty_ns=duty_ns};
    return r;
}
int ss_pwm_close(unsigned header){assert(header==SS_PWM_FAN);return command(CLOSE);}
uint32_t ss_pin_events(void){return 0;}
void ss_pin_wait(uint32_t seen,uint32_t wait_us){(void)seen;(void)wait_us;assert(++waits<100);}
static uint64_t ticks;
uint64_t ss_counter_ticks(void){return ticks;}
void ss_wait_until(uint64_t us){ticks=us*24u;}
void ss_progress(void){++progress;}
int ss_main_task(unsigned priority,uint32_t stack,uint32_t cores){(void)priority;(void)stack;(void)cores;return 1;}
int ss_progress_window(uint64_t us){(void)us;return 1;}
void ss_finish(const void *result,size_t bytes)
{
    const struct report *r=result;
    assert(bytes==sizeof *r&&r->open==1&&r->set==1&&r->close==1&&held==NONE&&progress==2);
    assert(r->half.period_ticks==600&&r->half.active_ticks==300&&r->full.period_ticks==600&&r->full.active_ticks==600);
    puts("PASS fan-pwm-app");
    exit(0);
}
int main(void){fan_pwm_init();fan_pwm_main();}
