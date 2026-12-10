#define _POSIX_C_SOURCE 200112L
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a733_usb2_native.h"
#include "sunstone_usb_hid.h"
#include "tusb.h"
#include "../drivers/usb/a733_xhci_tinyusb.c"

static struct a733_usb2_native native;
static struct sunstone_usb_hid (*allocated)[CFG_TUH_HID];
static unsigned mode,allocations,initializations,clock_calls,mounted,receives,lost_calls,check_tables;
static unsigned slots;
static struct a733_xhci_device devices[CFG_TUH_DEVICE_MAX];
void *__real_malloc(size_t bytes);

static size_t taken;
static unsigned marker;
static const uint8_t descriptor[]={
    5,1,9,6,0xa1,1,5,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,
    0x75,1,0x95,8,0x81,2,0x95,1,0x75,8,0x81,1,0x95,6,0x75,8,
    0x15,0,0x25,0x65,5,7,0x19,0,0x29,0x65,0x81,0,0xc0};

static int current(void *ctx) { assert(ctx==&native);return mode!=4; }
static int now(void *ctx,uint64_t *value)
{ assert(ctx==&native);++clock_calls;*value=1000000;return mode!=5; }
static void emit(void *ctx,const struct sunstone_hid_event *event)
{
    assert(ctx==&marker&&(event->type==SUNSTONE_HID_ATTACH||event->type==SUNSTONE_HID_DETACH)&&event->address==slots&&
           event->instance==CFG_TUH_HID-1&&event->generation==1);
    if(event->type==SUNSTONE_HID_ATTACH)++mounted;
}
void *__wrap_malloc(size_t bytes)
{
    if(!check_tables)return __real_malloc(bytes);
    ++allocations;
    if(allocations==1)assert(bytes==slots*sizeof(struct a733_usb2_hub));
    if(allocations==2)assert(bytes==slots*sizeof(struct a733_usb2_descriptor));
    if(allocations==3){
        assert(native.generic_host&&bytes==slots*sizeof(*allocated));
        taken=bytes;
        if(mode==1)return NULL;
    }
    assert(allocations<=3);
    void *memory=__real_malloc(bytes);assert(memory);
    memset(memory,0xa5,bytes);
    if(allocations==3)allocated=memory;
    return memory;
}
bool tusb_rhport_init(uint8_t port,const tusb_rhport_init_t *init)
{
    assert(port==0&&init&&init->role==TUSB_ROLE_HOST&&++initializations==1);
    assert(!allocations&&!native.hubs&&!native.descriptors);
    return mode!=2;
}
bool a733_tinyusb_hid_receive(uint8_t address,uint8_t instance,uint8_t *buffer,uint16_t bytes)
{ assert(address==slots&&instance==CFG_TUH_HID-1&&buffer&&bytes==8);++receives;return true; }
bool tuh_hid_receive_report(uint8_t address,uint8_t instance)
{(void)address;(void)instance;assert(0);return false;}
unsigned a733_xhci_device_speed(const struct a733_xhci *core,unsigned address)
{ (void)core;(void)address;assert(0);return 0; }
void a733_xhci_lost(struct a733_xhci *core) { assert(core==&native.core);++lost_calls; }
void a733_usb2_platform_lost(struct a733_usb2_platform *platform)
{ assert(platform==&native.platform);++lost_calls; }

int main(int argc,char **argv)
{
    assert(argc==2);
    if(!strcmp(argv[1],"allocation-failure"))mode=1;
    else if(!strcmp(argv[1],"stack-failure"))mode=2;
    else if(!strcmp(argv[1],"nongeneric"))mode=3;
    else if(!strcmp(argv[1],"wrong-owner"))mode=4;
    else if(!strcmp(argv[1],"clock-failure"))mode=5;
    else assert(!strcmp(argv[1],"normal"));
    native.self=&native;native.core_started=1;native.core.self=&native.core;
    native.core.context=&native;native.core.ops.current=current;native.core.ops.now=now;
    native.core.generation=7;native.generic_host=mode!=3;
    native.platform.config.deadline=2000000;native.platform.config.lifetime_deadline=3000000;
    slots=CFG_TUH_DEVICE_MAX==127?127:1;
    native.core.device_count=slots;
    native.core.devices=devices;
    native.core.devices[slots-1].address=slots;
    a733_usb2_set_input(&native,emit,&marker);
    int bound=a733_usb2_host_bind(&native);
    assert(bound==(mode==0||mode==1||mode==3));
    if(mode!=4)assert(!a733_usb2_host_bind(&native));
    if(!bound){
        assert(!allocations&&!allocated&&!mounted);
        if(mode==4)assert(!initializations&&!clock_calls&&!lost_calls);
        if(mode==5)assert(!initializations&&native.failed&&lost_calls==2);
        if(mode==2)assert(initializations==1&&native.failed&&lost_calls==2);
    }else{
        check_tables=1;
        assert(prepare_device_tables(&native)==(mode!=1));
        check_tables=0;
        assert(allocations==(mode==3?2:3));
        if(mode==1)assert(!native.hubs&&!native.descriptors&&!generic_hid&&!allocated);
        if(mode==3)assert(!generic_hid&&!allocated);
        if(mode==0){
            assert(allocated==generic_hid);
            for(size_t i=0;i<taken;++i)assert(!((unsigned char *)allocated)[i]);
            native.descriptors[slots-1].generic.ready=1;
            tuh_hid_mount_cb((uint8_t)slots,CFG_TUH_HID-1,descriptor,sizeof descriptor);
            struct sunstone_usb_hid *h=&allocated[slots-1][CFG_TUH_HID-1];
            assert(h->mounted&&h->address==slots&&h->instance==CFG_TUH_HID-1&&h->generation==1);
            assert(mounted==1&&receives==1);
            tuh_hid_umount_cb((uint8_t)slots,CFG_TUH_HID-1);
            assert(h->mounted); /* The HCD retires the destination after the class callback. */
            assert(sunstone_usb_hid_unmount(h,h->generation));
        }
    }
    free(native.hubs);free(native.descriptors);free(allocated);
    printf("{\"case\":\"%s\",\"devices\":%u,\"hid_bytes\":%zu,\"allocations\":%u,\"initializations\":%u,\"mounted\":%u}\n",
           argv[1],slots,taken,allocations,initializations,mounted);
    return 0;
}
