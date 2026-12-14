/* The radio client's wait (board_radio_client_wait and task_ready from apps/os/board-radio.c) on the real FreeRTOS kernel
 * and deadline runtime. The client is an OS service task: the owner's answers (owner_answer) and the network task's ring
 * publications (aic8800_netdev.c wake_app) wake it with xTaskNotifyGive on index 0, and its deadline waits take index 0.
 * The check shows that it sleeps until one of those or its own timers, never on the tick, and that ready work needs no
 * wait. */
#include "host_rtos.h"
#include "sunstone_deadline.h"
#include "sunstone_notify.h"
#include "a733_range.h"
#include "radio.h"
#include <assert.h>
#include <stdio.h>
static struct board_radio radio;
static TaskHandle_t client;
static unsigned waits,observed;
/* The socket's shared page and rings, and the network task's side of them. */
static struct ss_shared shared;
static struct ss_kernel kernel;
static uint8_t tx_ring[4096],rx_ring[4096];
int os_radio_client_blocked_until(uint64_t until) __attribute__((weak));
int os_radio_client_blocked_until(uint64_t until){return until>host_time_us();}
int __real_sunstone_deadline_wait_until(uint64_t);
int __wrap_sunstone_deadline_wait_until(uint64_t until)
{if(xTaskGetCurrentTaskHandle()==client)++waits;return __real_sunstone_deadline_wait_until(until);}
#include "radio-client-events.inc"
static void kernel_call(void *unused){(void)unused;assert(0);} /* the network task is never asleep here */
static void observe(void *unused)
{(void)unused;assert(waits==1&&eTaskGetState(client)==eBlocked);++observed;}
static void give(void *unused){(void)unused;xTaskNotifyGive(client);}
/* owner_answer: the answer for operation 5, then the notification. */
static void answer(void *unused)
{(void)unused;atomic_store_explicit(&radio.net_done,5u<<8|1u,memory_order_release);xTaskNotifyGive(client);}
/* The network task's pass: received bytes published; the client's wait flag asks for the wake. */
static void deliver(void *unused)
{
    (void)unused;ss_ring_write(kernel.rx,kernel.rx_size,kernel.rx_prod,"data",4);kernel.rx_prod+=4;
    assert(ss_kernel_publish(&kernel));xTaskNotifyGive(client);
}
static void test(void *unused)
{
    (void)unused;client=xTaskGetCurrentTaskHandle();
    radio.constructed=1;radio.config.scan_only=1;radio.config.network.clients[0]=client;
    radio.platform.config.lifetime_deadline_us=6000000;
    /* A full station has no client exchange. */
    radio.config.scan_only=0;assert(board_radio_client_wait(&radio)==-1&&!waits);radio.config.scan_only=1;
    /* Idle: no address stage. The client sleeps through 1 s until the notification at 2 s. */
    host_run_at(1000000,observe,NULL);host_run_at(2000000,give,NULL);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==2000000&&observed==1&&waits==1);
    /* A posted operation: the owner's answer at 2.5 s ends the wait, before the operation's bound at 3 s. */
    radio.config.address=1;atomic_store(&radio.network_started,1);
    radio.client_pending=1;radio.net_posted=1;radio.net_number=5;radio.net_until=3000000;
    host_run_at(2500000,answer,NULL);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==2500000&&waits==2);
    /* A ready answer needs no wait. */
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==2500000&&waits==2);
    /* A wait on the rings: the network task's publication at 3.2 s wakes the client. */
    ss_kernel_init(&kernel,&shared,tx_ring,sizeof(tx_ring),rx_ring,sizeof(rx_ring));
    ss_sock_attach(&radio.net_sock,&shared,tx_ring,rx_ring,kernel_call,NULL);
    radio.net_posted=0;radio.net_wait=SS_WAIT_RX;radio.net_until=4000000;
    host_run_at(3200000,deliver,NULL);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==3200000&&waits==3);
    /* Bytes already in the ring need no wait. */
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==3200000&&waits==3);
    ss_sock_wait_done(&radio.net_sock);
    /* An operation the owner never answers: its bound at 4.5 s ends the wait, and then needs no other. */
    radio.net_posted=1;radio.net_number=6;radio.net_until=4500000;radio.net_wait=0;
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==4500000&&waits==4);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==4500000&&waits==4);
    /* The frame stream's next slot at 5 s. */
    radio.client_pending=0;radio.net_posted=0;atomic_store(&radio.address_result,1);radio.lan_step=3;
    radio.lan_until=5000000;radio.client_ticket=6;
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==5000000&&waits==5);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==5000000&&waits==5);
    /* A failed radio: the client sleeps to its own bound, which then ends it. */
    atomic_store(&radio.failed,1);
    assert(board_radio_client_wait(&radio)==1&&host_time_us()==6000000&&waits==6);
    assert(board_radio_client_wait(&radio)==-1&&waits==6);
}
int main(void)
{
    host_timer_handler(sunstone_deadline_irq);
    host_rtos_run(test,NULL,4,7000000);
    puts("PASS radio client sleeps until an answer, a ring publication, a slot or its bound, and preserves ready work");
}
