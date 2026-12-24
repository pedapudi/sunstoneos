/* SPDX-License-Identifier: Apache-2.0 */
/* The USB task alone runs the transfers, lwIP and the socket queue. */
#include "usb-net.h"
#include "../../drivers/usb/host/ecm.h"
#include "sunstone_deadline.h"
#include "sunstone_net_memory.h"
#include <string.h>
#include <stdatomic.h>

extern int os_ce_entropy_want(TaskHandle_t);
extern int os_ce_entropy_failed(void);
extern int os_ce_entropy_bytes(void *,uint8_t *,size_t);

static struct net *net;
static struct net_dev device;
static bool attached,up,stopping,entropy;
static atomic_bool ended;
static atomic_uint lease;

int os_usb_net_address(uint32_t *ipv4)
{
    if(!os_usb_net_owner())return 0;
    const bool stopped=atomic_load_explicit(&ended,memory_order_acquire);
    *ipv4=atomic_load_explicit(&lease,memory_order_relaxed);
    return stopped?-1:1;
}

static void *allocate(void *ctx,size_t bytes)
{
    (void)ctx;
    void *p=sunstone_net_memory(bytes);
    return p?memset(p,0,bytes):NULL;
}
static void release(void *ctx,void *p,size_t bytes)
{
    (void)ctx;(void)bytes;
    sunstone_net_memory_release(p);
}
static void wake_task(void *ctx){xTaskNotifyGive((TaskHandle_t)ctx);}
static void wake_app(void *ctx,struct net_sock *s)
{
    (void)ctx;
    TaskHandle_t app=net_sock_app(s);
    if(app)xTaskNotifyGive(app);
}

static int link_up(const struct net_dev *dev,uint64_t now)
{
    if(net){
        /* lwIP retains the MAC and listener bindings across link loss.
         * Only resume the same adapter, including after USB re-enumeration. */
        if(memcmp(device.mac,dev->mac,sizeof device.mac))return -1;
        device=*dev;
        net_link_up(net,now);
    }else{
        TaskHandle_t owner=xTaskGetCurrentTaskHandle();
        if(!entropy)entropy=os_ce_entropy_want(owner);
        if(!entropy||os_ce_entropy_failed())return -1;
        struct net_env env={.alloc=allocate,.release=release,.wake_app=wake_app,.wake_task=wake_task,.ctx=owner};
        if(!os_ce_entropy_bytes(NULL,env.secret,sizeof env.secret))return 0;
        device=*dev;
        net=net_create(&env,&device,NULL);
        memset(env.secret,0,sizeof env.secret);
        if(!net)return -1;
    }
    net_dhcp_start(net,now);
    up=true;
    return 1;
}
static void link_down(void)
{
    if(up){
        atomic_store_explicit(&lease,0,memory_order_relaxed);
        net_link_down(net,sunstone_deadline_now_us());
    }
    up=false;
}
void os_usb_net_stop(void)
{
    /* On host failure the controller may no longer accept cancellation.
     * Its halt/containment owns DMA. Socket rings outlive their last user. */
    link_down();
    os_usb_net_calls(net,-1);
    atomic_store_explicit(&ended,true,memory_order_release);
}

uint64_t os_usb_net_poll(struct sunstone_usb_transport *usb)
{
    if(stopping){
        if(!usb_ecm_stop())return os_usb_net_calls(net,0);
        stopping=attached=false;
    }
    if(atomic_load_explicit(&ended,memory_order_relaxed))return UINT64_MAX;
    if(!attached){
        uint64_t id=os_usb_net_attachment();
        if(!id)return os_usb_net_calls(net,0);
        if(!usb_ecm_start(usb,id)){os_usb_net_stop();return UINT64_MAX;}
        attached=true;
    }
    struct net_dev *dev;
    const uint8_t *frame;
    size_t bytes;
    int status=usb_ecm_poll(&dev,&frame,&bytes);
    uint64_t now=sunstone_deadline_now_us();
    if(status>0&&!up){
        status=link_up(dev,now);
        if(status<0)os_usb_net_stop();
    }
    if(status>0&&bytes) {
        net_rx(net,frame,bytes,now);
        net_rx_end(net,now);
    }
    /* The completed buffer is valid until rearm. Also rearm when waiting
     * for the first entropy refill and dropping pre-DHCP traffic. */
    if(status>=0&&bytes&&usb_ecm_poll(&dev,&frame,&bytes)<0)status=-1;
    if(status<=0){
        link_down();
        if(status<0){
            stopping=true;
            /* A synchronous stop needs another pass to find a fresh attachment. */
            return now;
        }
        return os_usb_net_calls(net,0);
    }
    uint64_t next=net_pass(net,now);
    const uint32_t addr=net_address(net);
    if(addr!=atomic_load_explicit(&lease,memory_order_relaxed))
        atomic_store_explicit(&lease,addr,memory_order_relaxed);
    uint64_t call=os_usb_net_calls(net,1);
    if(!call)return now; /* The call produced work for the next pass. */
    return call<next?call:next;
}
