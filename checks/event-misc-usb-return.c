/* The production USB owner's stop wait (apps/os/client.c usb_return_wait) on the host kernel and deadline runtime. */
#include "../apps/os/board-slots.h"
#include "host_rtos.h"
#include "sunstone_deadline.h"
#include <assert.h>
#include <stdio.h>
static TaskHandle_t task;
static unsigned waits;
static uint32_t usb_return_state;
static void usb_fail_value(uint32_t v){(void)v;assert(0);}
/* The Type-C owners a failed return asks to stop: the waits here end in time, so none is asked. */
struct a733_typec_native;
static struct {TaskHandle_t handles[BOARD_SLOT_COUNT];struct a733_typec_native *typec;} board;
static int a733_typec_native_stop_request(struct a733_typec_native **t,uint64_t d){(void)t;(void)d;assert(0);return 0;}
int __real_sunstone_deadline_wait_until(uint64_t);
int __wrap_sunstone_deadline_wait_until(uint64_t until)
{++waits;return __real_sunstone_deadline_wait_until(until);}
#include "usb-return-events.inc"
static void observe(void *unused)
{(void)unused;assert(waits==1&&eTaskGetState(task)==eBlocked);}
static void publish(void *unused)
{(void)unused;xTaskNotifyGive(task);}
static void owner(void *unused)
{
    (void)unused;task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());
    host_run_at(500000,observe,NULL);host_run_at(1000000,publish,NULL);
    usb_return_wait(0);
    assert(host_time_us()==1000000&&waits==1);
    usb_return_wait(1001000);
    assert(host_time_us()==1000050&&waits==2);
}
int main(void)
{
    host_timer_handler(sunstone_deadline_irq);host_rtos_run(owner,NULL,4,6000000);
    puts("PASS USB stop wait before the published bound sleeps for publication and retirement retries in 50 us");
}
