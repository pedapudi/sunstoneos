/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <stdint.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <unistd.h>
#include "a733_usb_memory.h"
static unsigned generic_control_data(uint8_t *,unsigned);
static void generic_wire(void);
#define main legacy_fixture_main
#include "usb-generic-base.c"
#undef main
uint64_t ss_counter_ticks(void){return 24*m.now;}
#include "sunstone_usb_service.h"
#include "os_obs_devices.h"
#include "sunstone_usb_hid.h"
#include "sunstone_usb_serial.h"
#include "sunstone_usb_uvc.h"
#include "uac.h"
#include "sunstone_usb_mic.h"
#include "sunstone_uvc_camera.h"
#include "../apps/os/owner-memory.h"
#if SUNSTONE_USB_OS_HOST
#define MODEL_PHYSICAL A733_USB_MEMORY_BASE
#else
#define MODEL_PHYSICAL UINT64_C(0x79000000)
#endif

/* Track publication ownership across removal, reattachment and a retained controller.
 * This model enumerates one physical device. The registry tests cover sample contents. */
static struct ss_obs_object { unsigned generation; } observed_device;
static struct ss_obs_writer *usb_writer;
void os_obs_usb_attach(struct ss_obs_writer *w,unsigned root_port,unsigned route,unsigned class_code,unsigned vendor,unsigned product)
{
    (void)class_code;(void)vendor;(void)product;
    assert(root_port==n.core.usb2_port&&!route);
    if(w->object){assert(w==usb_writer);return;}
    assert(!usb_writer);
    w->id=++observed_device.generation;w->object=&observed_device;usb_writer=w;
}
void ss_obs_retire(struct ss_obs_writer *w)
{
    assert(w==usb_writer&&w->object==&observed_device);
    *w=(struct ss_obs_writer){0};usb_writer=NULL;
}

/* These inherited helpers belong to the legacy main, which is not run. */
void usb2_native_mapping_check(void){assert(0);}
void usb2_source_reference(uint32_t *p){(void)p;assert(0);}
/* No input queue is opened: the classes reach this fixture's own input callback. */
static unsigned camera_opened,changes,wakes;
static void changed(void *context){(void)context;++changes;}
static void wake(void *context){(void)context;++wakes;}
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{(void)access;assert(camera_opened);*base=calloc(1,bytes);assert(*base);return 0;}
int os_memory_held_release(void *base){(void)base;assert(0);return -1;}
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned attributes){(void)align;(void)attributes;return camera_opened?calloc(1,bytes):0;}
int ss_live(void){return 1;}
#include "../apps/os/os-services.h"
/* The application is live, no stop has begun, and the USB host service opens on the first class call. */
int os_application_live(void){return 1;}
int os_stop_requested(void){return 0;}
static int usb_host_opened;
int os_service_open(enum os_service s){assert(s==OS_SERVICE_USB_HOST);usb_host_opened=1;return 1;}
int os_service_started(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return usb_host_opened;}
int os_service_failed(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return 0;}
static unsigned hid_large,hid_error,hid_alternates,fixture_class,inputs,packets,payload_bytes,control_count,serial_echoes;
static uint64_t tx_ready_at,completed_tx;
static unsigned completed_dci,completed_slot;
static uint64_t received_pa;
static unsigned frame_sent,bulk_sent,hold_data,hold_control;
/* Transaction errors the device causes: bulk IN TDs, and CLEAR_FEATURE(ENDPOINT_HALT) setups, it leaves unanswered
 * through all three of the controller's retries (xHCI 1.2 section 4.10.2.3: code 4, the endpoint Halted). */
static unsigned in_errors,clear_errors,clear_halts,clear_endpoint;
static unsigned bandwidth_case,bandwidth_refused;
static unsigned camera_refuses; /* The camera answers a stream's PROBE with a STALL. */
static unsigned refuse_clears; /* Endpoint zero is in use, for another device's request, for so many CLEAR_FEATUREs. */
bool __real_tuh_control_xfer(tuh_xfer_t *);
bool __wrap_tuh_control_xfer(tuh_xfer_t *);
bool __wrap_tuh_control_xfer(tuh_xfer_t *xfer)
{
    if(refuse_clears&&xfer->setup->bRequest==1){--refuse_clears;return false;}
    return __real_tuh_control_xfer(xfer);
}
static uint64_t seen_iso[A733_XHCI_ISOCH_MAX_TDS];
static uint8_t configuration[4096],probe[48];
static unsigned configuration_bytes;
static unsigned strange;   /* a device the host cannot use: 1 a second configuration value, 2 an unknown class,
                           * 3 it refuses its configuration descriptor, 4 it refuses its address */
static uint8_t extended_hid[2048];
static unsigned extended_hid_bytes;
static void hid_append(const uint8_t *bytes,size_t n)
{
    assert(n<=sizeof(extended_hid)-extended_hid_bytes);
    memcpy(extended_hid+extended_hid_bytes,bytes,n);
    extended_hid_bytes+=n;
}
static void make_extended_hid(void)
{
#define ITEM(...) hid_append((const uint8_t[]){__VA_ARGS__},sizeof((const uint8_t[]){__VA_ARGS__}))
    ITEM(5,1,9,6,0xa1,1,5,7,0x15,0,0x25,1);
    for(unsigned i=0;i<5;++i)ITEM(0xa4);
    for(unsigned i=0;i<5;++i)ITEM(0xb4);
    for(unsigned i=0;i<8;++i)ITEM(0xa1,0);
    for(unsigned i=1;i<=9;++i)ITEM(0x85,(uint8_t)i,0x75,1,0x95,1,9,4,0x81,2);
    for(unsigned i=0;i<33;++i)ITEM(9,(uint8_t)(4+i));
    ITEM(0x95,33,0x81,2,0x95,1);
    for(unsigned i=0;i<49;++i)ITEM(9,4,0x81,2);
    ITEM(0x96,0xbd,1,0x81,1); /* Pad to 528 bits plus the ID byte. */
    for(unsigned i=0;i<480;++i)ITEM(0x35,0); /* Physical ranges with no effect on input. */
    for(unsigned i=0;i<9;++i)ITEM(0xc0);
#undef ITEM
}
/* The last field has its maximum before its minimum and an Input item of no data bytes (HID 1.11, 6.2.2.2: value 0). */
static const uint8_t keyboard_descriptor[]={
  5,1,9,6,0xa1,1,5,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,
  0x75,1,0x95,8,0x81,2,0x95,1,0x75,8,0x81,1,0x95,6,0x75,8,
  0x25,0x65,0x15,0,5,7,0x19,0,0x29,0x65,0x80,0xc0};
/* UAC1 microphone terminal -> USB streaming terminal. Alternate 1 offers
 * 8 kHz and 16 kHz. Asynchronous input allows one extra sample per ms. */
static const uint8_t microphone[] = {
    9,4,0,0,0,1,1,0,0,
    9,0x24,1,0,1,30,0,1,1,
    12,0x24,2,1,1,2,0,1,0,0,0,0,
    9,0x24,3,2,1,1,0,1,0,
    9,4,1,0,0,1,2,0,0,
    9,4,1,1,1,1,2,0,0,
    7,0x24,1,2,1,1,0,
    14,0x24,2,1,1,2,16,2,0x40,0x1f,0,0x80,0x3e,0,
    9,5,0x82,5,34,0,1,0,0,
    7,0x25,1,1,0,0,0
};

static unsigned mic_alt,mic_rate;
static void append(const uint8_t *p,unsigned bytes)
{assert(configuration_bytes+bytes<=sizeof(configuration));memcpy(configuration+configuration_bytes,p,bytes);configuration_bytes+=bytes;}
static void make_configuration(void)
{
    const uint8_t config[]={9,2,0,0,1,1,0,0x80,50};append(config,sizeof(config));
    if(fixture_class==1){
        unsigned bytes=hid_large?extended_hid_bytes:sizeof(keyboard_descriptor);
        uint8_t hid[]={9,4,0,0,1,3,1,1,0,9,0x21,0x11,1,0,1,0x22,(uint8_t)bytes,(uint8_t)(bytes>>8),7,5,0x81,3,8,0,4};
        /* A high-speed interrupt endpoint takes packets of up to 1024 bytes (USB 2.0, 5.7.3). */
        if(hid_large){hid[sizeof(hid)-3]=0;hid[sizeof(hid)-2]=4;}
        append(hid,sizeof(hid));
        if(hid_alternates){
            configuration[4]=2;
            for(unsigned i=0;i<24;++i){
                const uint8_t alt[]={9,4,1,(uint8_t)i,3,0xfe,0,0,0,
                    7,5,0x82,3,8,0,4,7,5,0x83,3,8,0,4,7,5,0x84,3,8,0,4};
                append(alt,sizeof(alt));
            }
        }
    }else if(fixture_class==2){
        /* Public CP2102 RPLIDAR interface facts; see usb-serial-sources.json. */
        const uint8_t serial[]={9,4,0,0,2,255,0,0,0,7,5,0x81,2,64,0,0,7,5,1,2,64,0,0};
        append(serial,sizeof(serial));
    }else if(fixture_class==7){
        configuration[4]=2;
        append(microphone,sizeof(microphone));
    }else{
        configuration[4]=2;
        const uint8_t vc[]={9,4,0,0,0,14,1,0,0,13,0x24,1,0x10,1,13,0,0,0,0,0,1,1};
        const uint8_t vs[]={9,4,1,0,0,14,2,0,0};
        const uint8_t format[]={27,0x24,4,1,fixture_class==3?2:1,'Y','U','Y','2',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71,16,1,0,0,0,0};
        uint8_t frame[30]={30,0x24,5,1,0,0x80,2,0xe0,1};
        put32(frame+9,147456000);put32(frame+13,147456000);
        put32(frame+17,614400);put32(frame+21,400000); /* A default interval that the list does not have. */frame[25]=1;put32(frame+26,333333);
        uint8_t endpoint[]={9,4,1,1,1,14,2,0,0,7,5,0x81,1,0,0x14,1};
        if(fixture_class==4){endpoint[3]=0;endpoint[12]=2;endpoint[13]=0;endpoint[14]=2;}
        append(vc,sizeof(vc));append(vs,sizeof(vs));
        if(fixture_class==5){
            const uint8_t mjpeg[]={11,0x24,6,1,1,1,1,0,0,0,0};
            frame[2]=7;append(mjpeg,sizeof(mjpeg));
        }else append(format,sizeof(format));
        append(frame,sizeof(frame));
        if(fixture_class==3){
            frame[3]=2;put32(frame+5,320u|(240u<<16));
            put32(frame+9,36864000);put32(frame+13,36864000);put32(frame+17,153600);
            append(frame,sizeof(frame));
        }
        if(fixture_class==4){
            /* Keep descriptor order: remove the final alternate-zero interface
             * by rebuilding the stream section, preserving its class facts. */
            configuration_bytes=9+sizeof(vc);append(endpoint,9);append(format,sizeof(format));append(frame,sizeof(frame));append(endpoint+9,7);
        }else append(endpoint,sizeof(endpoint));
        if(bandwidth_case){
            /* A smaller alternate and a keyboard on the same device. */
            endpoint[3]=2;endpoint[14]=4;append(endpoint,sizeof(endpoint));
            const uint8_t hid[]={9,4,2,0,1,3,1,1,0,9,0x21,0x11,1,0,1,0x22,sizeof(keyboard_descriptor),0,7,5,0x83,3,8,0,4};
            append(hid,sizeof(hid));configuration[4]=3;
        }
    }
    if(strange==1)configuration[5]=2;
    if(strange==2)configuration[14]=0x11;
    configuration[2]=(uint8_t)configuration_bytes;configuration[3]=(uint8_t)(configuration_bytes>>8);
}
/* The bytes the device returns: all requested, except a string descriptor, which ends short as a device's does. */
static unsigned generic_control_data(uint8_t *p,unsigned count)
{
    memset(p,0,count);
    if(request[1]==6&&request[3]==3&&request[2]==3){
        /* The serial device's serial-number string (iSerialNumber 3) in language 0x0409: TinyUSB reads its length and
         * then the string while it enumerates, and the serial class reads it again after mount with a larger wLength,
         * which the device ends short. */
        static const uint8_t serial[]={10,3,'0',0,'0',0,'0',0,'1',0};
        assert(fixture_class==2&&request[0]==0x80&&request[4]==9&&request[5]==4);
        const unsigned bytes=count<sizeof(serial)?count:sizeof(serial);
        memcpy(p,serial,bytes);return bytes;
    }
    if(request[1]==6){
        uint8_t dev[]={18,1,0,2,0,0,0,64,0x34,0x12,0x78,0x56,0,1,0,0,0,1};
        if(fixture_class==2){dev[8]=0xc4;dev[9]=0x10;dev[10]=0x60;dev[11]=0xea;dev[16]=3;}
        const uint8_t language[]={4,3,9,4};
        const uint8_t *src=request[3]==1?dev:request[3]==2?configuration:request[3]==0x22?(hid_large?extended_hid:keyboard_descriptor):language;
        unsigned size=request[3]==1?sizeof(dev):request[3]==2?configuration_bytes:request[3]==0x22?(hid_large?extended_hid_bytes:sizeof(keyboard_descriptor)):sizeof(language);
        assert(count<=size);memcpy(p,src,count);
    }else if(fixture_class>=3&&request[0]==0xa1&&request[1]==0x81){
        assert(count==34);memcpy(p,probe,count);put32(p+18,probe[3]==2?153600:614400);
        put32(p+4,333330); /* The interval it will use, rounded from the one asked for. */
        put32(p+22,fixture_class==4?4096:bandwidth_case&&probe[3]==2?1024:3072);
    }else if(fixture_class==2){
        /* CP210x's initialization reads flow control and part identity. */
        if(request[1]==0xff&&count)p[0]=2;
    }else assert(0);
    return count;
}
static unsigned camera_payload(uint8_t *p,unsigned capacity)
{
    unsigned total=fixture_class==5?4:get32(probe+18);
    assert(capacity>=2);unsigned left=total-payload_bytes,bytes=capacity-2;
    if(bytes>left)bytes=left;p[0]=2;p[1]=(uint8_t)(bytes==left?2:0);
    for(unsigned i=0;i<bytes;++i)p[2+i]=(uint8_t)((payload_bytes+i)*17+3);
    payload_bytes+=bytes;++packets;if(payload_bytes==total)frame_sent=1;return bytes+2;
}
static void generic_wire(void)
{
    struct a733_xhci *x=&n.core;
    if(x->command_kind&&x->command_pointer!=last_command){
        unsigned j=x->command_device-1;assert(j<a733_xhci_device_count(x));struct a733_xhci_device *d=&x->devices[j];
        if(d->detach&&(x->command_kind==10||x->command_kind==14||x->command_kind==15)){teardown_command(j);return;}
        /* A cancel's Stop Endpoint and a recovery's Reset Endpoint on a live device behave as under teardown. */
        if(x->command_kind==14||x->command_kind==15){teardown_command(j);return;}
        last_command=x->command_pointer;++commands;
        if(x->command_kind==16){
            /* Set TR Dequeue Pointer: the Stopped endpoint takes the command's dequeue pointer and cycle state. */
            const struct a733_xhci_trb *cmd=&x->commands[(x->command_pointer-x->command_pa)/16];
            uint8_t *c=d->device+((cmd->control>>16)&31)*x->context_bytes;
            assert((get32(c)&7)==3);put32(c+8,cmd->parameter_lo);put32(c+12,cmd->parameter_hi);
            event(33,x->command_pointer,1,0,0,j+1);return;
        }
        if(x->command_kind==11&&strange==4&&d->pending_address){event(33,x->command_pointer,4,0,0,j+1);return;}
        if(x->command_kind==11){
            memcpy(d->device,d->input+x->context_bytes,2*x->context_bytes);running(d->device+x->context_bytes);
            put32(d->device+12,((d->pending_address?2u:1u)<<27)|(d->pending_address?7u:0));
        }else if(x->command_kind==12){
            if(bandwidth_case&&fixture_class==7){
                assert(!bandwidth_refused&&d->command_mask==(1u<<5));
                ++bandwidth_refused;
                event(33,x->command_pointer,8,0,0,d->slot);return;
            }
            if(bandwidth_case&&d->command_mask==(1u<<3)&&(get32(d->input+4*x->context_bytes+16)>>16)>1024){
                /* Refuse the new endpoint while the keyboard IN is on its ring.
                 * The existing output contexts remain unchanged. */
                assert(!bandwidth_refused&&d->endpoints[1].number==7&&d->endpoints[1].pending==2);
                ++bandwidth_refused;
                event(33,x->command_pointer,8,0,0,d->slot);return;
            }
            memcpy(d->device,d->input+x->context_bytes,x->context_bytes);put32(d->device+12,(3u<<27)|7);
            for(unsigned i=2;i<32;++i)if(get32(d->input+4)&(1u<<i)){
                memcpy(d->device+i*x->context_bytes,d->input+(i+1)*x->context_bytes,x->context_bytes);running(d->device+i*x->context_bytes);}
        }else if(x->command_kind==13){
            memcpy(d->device+x->context_bytes,d->input+2*x->context_bytes,x->context_bytes);running(d->device+x->context_bytes);
        }else assert(x->command_kind==9);
        event(33,x->command_pointer,1,0,0,j+1);return;
    }
    if((fixture_class==3||fixture_class==5||fixture_class==7)&&x->isoch.count&&!frame_sent&&!hold_data){
        struct a733_xhci_isoch *s=&x->isoch;unsigned k=(s->head+s->done)%s->depth;
        if(s->done<s->count&&s->td[k].state==1){
            uint8_t *p=dma+A733_XHCI_DATA_OFFSET+s->td[k].buffer*4096;
            struct a733_xhci_device *d=&x->devices[s->device-1];
            const struct a733_xhci_endpoint *e=&d->endpoints[s->endpoint];
            const struct a733_xhci_trb *td=&e->ring[(s->td[k].trb-e->ring_pa)/16];
            const uint64_t key=s->td[k].trb|(td->control&1);
            if(seen_iso[k]==key)return;
            seen_iso[k]=key;
            unsigned requested=td->status&0x1ffff,count;
            if(fixture_class==7){
                assert(mic_alt==1&&mic_rate==16000&&requested==34);
                count=packets++%2?34:30;
                for(unsigned i=0;i<count;i++)p[i]=(uint8_t)(0x81+i);
                if(in_errors){--in_errors;event(32,s->td[k].trb,4,requested,e->number,d->slot);return;}
            }else count=camera_payload(p,requested);
            event(32,s->td[k].trb,count==requested?1:13,requested-count,
                  e->number,d->slot);return;
        }
    }
    for(unsigned j=0;j<a733_xhci_device_count(x);++j)for(unsigned i=0;i<a733_xhci_endpoint_count(&x->devices[j]);++i){
        struct a733_xhci_device *d=&x->devices[j];struct a733_xhci_endpoint *e=&d->endpoints[i];
        /* A doorbell restarts a Stopped endpoint (xHCI 1.2 section 4.6.9): a new TD after a cancel. Nothing else does,
         * so a teardown's Stop holds until its completion is consumed. */
        if(d->slot&&e->number&&rung[d->slot][e->number]){
            uint8_t *c=d->device+e->number*x->context_bytes;rung[d->slot][e->number]=0;
            if((get32(c)&7)==3)put32(c,(get32(c)&~7u)|1);
        }
        if((e->pending!=2&&e->pending!=10&&e->pending!=11)||!e->pending_trb||transfer_key(e)==last_transfer[j][i])continue;
        /* The device NAKs a held request's status stage. */
        if(!i&&hold_control&&e->kind==4)continue;
        if(e->pending==11)continue; /* Stopping: the stop ends this TD. */
        if(bandwidth_case&&i&&(!bandwidth_refused||hid_reports))continue;
        if(i&&(hold_data||(fixture_class==1&&hid_reports)||(fixture_class==2&&bulk_sent&&e->direction)||(fixture_class==4&&frame_sent)))continue;
        if(hid_error&&((i&&e->direction&&e->transfer_type==3&&in_errors)||
           (!i&&e->kind==2&&clear_errors&&d->setup[0]==2&&d->setup[1]==1))){
            if(i)--in_errors;else --clear_errors;
            uint8_t *c=d->device+e->number*x->context_bytes;put32(c,(get32(c)&~7u)|2);
            last_transfer[j][i]=transfer_key(e);event(32,e->pending_trb,i?4:6,i?e->length:8,e->number,d->slot);return;
        }
        if((i&&e->direction&&e->transfer_type==2&&in_errors)||
           (!i&&e->kind==2&&clear_errors&&d->setup[0]==2&&d->setup[1]==1)){
            if(i)--in_errors;else --clear_errors;
            uint8_t *c=d->device+e->number*x->context_bytes;put32(c,(get32(c)&~7u)|2);
            last_transfer[j][i]=transfer_key(e);event(32,e->pending_trb,4,i?e->length:8,e->number,d->slot);return;
        }
        if(!i&&camera_refuses&&e->kind==3&&request[0]==0x21&&request[1]==1){
            uint8_t *c=d->device+e->number*x->context_bytes;put32(c,(get32(c)&~7u)|2);
            last_transfer[j][i]=transfer_key(e);event(32,e->pending_trb,6,e->length,e->number,d->slot);return;
        }
        if(!i&&strange==3&&e->kind==3&&request[1]==6&&request[3]==2){
            uint8_t *c=d->device+e->number*x->context_bytes;put32(c,(get32(c)&~7u)|2);
            last_transfer[j][i]=transfer_key(e);event(32,e->pending_trb,6,e->length,e->number,d->slot);return;
        }
        if(!i&&e->kind==4&&fixture_class==4&&request[0]==1&&request[1]==11){
            /* USB 2.0 section 9.4.10 permits this STALL on a default-only interface. */
            uint8_t *c=d->device+e->number*x->context_bytes;put32(c,(get32(c)&~7u)|2);
            last_transfer[j][i]=transfer_key(e);event(32,e->pending_trb,6,0,e->number,d->slot);return;
        }
        if(!i&&e->kind==2&&d->setup[0]==2&&d->setup[1]==1){
            /* CLEAR_FEATURE(ENDPOINT_HALT) reaches the device only once the host has reset its endpoint. */
            assert(!d->setup[2]&&!d->setup[3]&&!d->setup[5]&&!d->setup[6]&&!d->setup[7]);
            clear_endpoint=d->setup[4];++clear_halts;
            for(unsigned k=1;k<a733_xhci_endpoint_count(d);++k)if(d->endpoints[k].address==clear_endpoint)
                assert((get32(d->device+d->endpoints[k].number*x->context_bytes)&7)==3);
        }
        last_transfer[j][i]=transfer_key(e);++transfers;unsigned actual=e->length;
        if(!i){
            if(e->kind==2){memcpy(request,d->setup,8);++control_count;}
            else if(fixture_class==7&&e->kind==4&&request[0]==1&&request[1]==11){
                assert(request[4]==1&&request[2]<=1&&!x->isoch.count);
                mic_alt=request[2];mic_rate=0;
            }
            else if(fixture_class==7&&e->kind==3&&!e->direction){
                assert(mic_alt&&e->length==3&&request[0]==0x22&&request[1]==1&&request[3]==1&&request[4]==0x82);
                mic_rate=e->bounce[0]|e->bounce[1]<<8|e->bounce[2]<<16;
            }
            else if(e->kind==3&&e->direction)actual=generic_control_data(e->bounce,e->length);
            else if(e->kind==3&&!e->direction&&fixture_class>=3&&request[0]==0x21&&request[1]==1){assert(e->length==34);memcpy(probe,e->bounce,34);}
        }else{
            const struct a733_xhci_trb *td=&e->ring[(e->pending_trb-e->ring_pa)/16];
            uint64_t destination=td->parameter_lo|((uint64_t)td->parameter_hi<<32);
            assert(destination>=MODEL_PHYSICAL&&destination+e->length<=MODEL_PHYSICAL+sizeof(dma));
            uint8_t *p=dma+(destination-MODEL_PHYSICAL);
            if(fixture_class==1||bandwidth_case){
                assert(e->length==(hid_large?67u:8u));memset(p,0,e->length);
                if(hid_large){p[0]=9;p[1]=1;}else p[2]=4;
                ++hid_reports;
            }
            else if(fixture_class==2&&e->direction){actual=64;for(unsigned k=0;k<actual;++k)p[k]=(uint8_t)(k*17+3);received_pa=destination;++bulk_sent;}
            else if(fixture_class==2){
                if(tx_ready_at&&m.now<tx_ready_at){last_transfer[j][i]=0;return;}
                assert(destination==received_pa&&e->length==64);for(unsigned k=0;k<64;++k)assert(p[k]==(uint8_t)(k*17+3));++serial_echoes;
                completed_tx=e->pending_trb;completed_dci=e->number;completed_slot=d->slot;
            }
            else if(fixture_class==4)actual=camera_payload(p,e->length);
            else assert(0);
        }
        event(32,e->pending_trb,actual==e->length?1:13,e->length-actual,e->number,d->slot);return;
    }
}
static void input(void *context,const struct sunstone_hid_event *e)
{(void)context;if(e->type==SUNSTONE_HID_KEY){assert(e->usage==4&&e->value==1);++inputs;}}
static unsigned usb_failures;
static void usb_fail(void){++usb_failures;}
#define board (*(struct{struct a733_usb2_native host;} *)&n)
static void os_usb_camera_native_release(uint64_t);
#include "usb-client-camera.inc"
#undef board
static void released(void *context,unsigned device,uint64_t token)
{
    (void)context;
    if(device==OS_USB_CAMERA)os_usb_camera_native_release(token);
    else {assert(device==OS_USB_SERIAL);os_usb_serial_native_release(token);}
}
extern bool model_usb_address_space(unsigned slots);
extern uint32_t a733_tinyusb_next_timeout_ms(uint32_t);
/* The host's owner loop for model time span_us, in 10 ms steps: the device answers nothing it holds meanwhile. */
static void serial_idle(uint64_t span_us)
{
    const uint64_t until=m.now+span_us;
    while(m.now<until&&!n.failed){m.now+=9900;poll();os_usb_serial_native_poll();os_usb_service_dispatch();}
}
static unsigned successor_done;
static void successor(tuh_xfer_t *x)
{assert(x->result==XFER_RESULT_SUCCESS);successor_done=1;}
static void serial_step(void){poll();os_usb_serial_native_poll();os_usb_service_dispatch();}
/* The serial device's bulk IN TD on the ring, or 0. */
static uint64_t serial_in_trb(void)
{
    for(unsigned i=1;i<a733_xhci_endpoint_count(&n.core.devices[0]);++i){const struct a733_xhci_endpoint *e=&n.core.devices[0].endpoints[i];
        if(e->direction&&e->transfer_type==2&&e->pending==2)return e->pending_trb;}
    return 0;
}
/* The OS return's USB shutdown, as usb_return_poll in apps/os/client.c runs it: retire the service, stop the
 * controller with the interrupt service around it while it drains, then let the service finish. 1 when it ends
 * within 2 s of model time. */
static int serial_return(void)
{
    const unsigned before=wakes;
    unsigned halt_waits=0;
    int done=0;
    const uint64_t deadline=m.now+2000000;
    int h=0;
    for(unsigned k=0;k<100000&&!done&&!n.failed&&m.now<deadline;++k){
        /* Each stop pass requests retirement. Only entry may wake the owner,
         * including while the controller delays HCHalted. */
        os_usb_service_retire();
        assert(wakes==before+1);
        if(run_effect.pending)++halt_waits;
        m.now+=100;signal_irq();observe_role();wire();
        const int draining=a733_xhci_stop_draining(&n.core);
        if(draining&&n.core.irq_mode&&!n.core.irq_service&&(registers[0x1020/4]&1))assert(a733_xhci_interrupt_begin(&n.core)==1);
        h=a733_xhci_stop(&n.core,deadline);
        if(h<0)fprintf(stderr,"stop failed: fault line %u guard %u phase %u\n",n.core.fault_line,n.core.guard_fault,n.core.stop_phase);
        assert(h>=0);
        if(draining&&a733_xhci_stop_draining(&n.core)&&n.core.irq_service)assert(a733_xhci_interrupt_finish(&n.core)>=0);
        if(!h)continue;
        os_usb_serial_native_stopped();os_usb_service_stopped();os_usb_service_dispatch();
        done=os_usb_service_idle();
    }
    if(!done)fprintf(stderr,"return waits: stop%d core_stop%u fault%u failed%u\n",h,n.core.stop_phase,n.core.fault_line,n.failed);
    return done&&!n.failed&&halt_waits>1;
}
/* Transfers carry no host deadline: a device may NAK for as long as it likes, a caller's cancel ends its own
 * transfer only, and a device that leaves mid-request fails that request, not the host. */
static int serial_deadlines(const char *name,const struct ss_usb_serial_buffer *b)
{
    size_t actual=0;int r=0;
    if(!strcmp(name,"serial-nak-in")){
        /* The bulk IN stays on the ring, unanswered, for six seconds: the host neither fails nor re-arms it. */
        for(unsigned k=0;k<10000&&!serial_in_trb()&&!n.failed;++k)serial_step();
        const uint64_t in=serial_in_trb();assert(in&&!n.failed);
        serial_idle(6000000);assert(!n.failed&&serial_in_trb()==in);
        assert(ss_usb_serial_write_to(b->attachment,1,b->data,b->bytes)==1);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_write_result(1,&actual);}
        assert(r==1&&actual==64&&serial_echoes==1&&!n.failed&&serial_in_trb()==in);
        puts("PASS bulk IN NAKs for 6 s without a host deadline; the port still writes");return 0;
    }
    if(!strcmp(name,"serial-nak-out")||!strcmp(name,"serial-host-loss")){
        /* The device NAKs the OUT for 5 s, as the ESP32 ROM does while it erases flash, then takes it. */
        const uint64_t start=m.now;tx_ready_at=start+5000000;
        assert(ss_usb_serial_write_to(b->attachment,1,b->data,b->bytes)==1);
        /* Return the view before dispatch. The OUT must still use the IN page. */
        assert(ss_usb_serial_release(b->token)==1);
        os_usb_service_dispatch();
        struct ss_usb_serial_stats stats;
        assert(ss_usb_serial_stats(0,&stats)&&!stats.released);
        if(!strcmp(name,"serial-host-loss")){
            assert(ss_usb_serial_control_on(b->attachment,1,3)==1);
            assert((os_usb_service_busy()&15)==(2|1<<2)); /* Submitted TX, queued control. */
            a733_xhci_lost(&n.core);
            os_usb_service_lost();
            const unsigned before=wakes;
            assert(ss_usb_serial_write_cancel(1)==1&&ss_usb_serial_config_cancel(1)==1&&wakes==before);
            actual=99;
            assert(ss_usb_serial_write_result(1,&actual)==-1&&!actual&&ss_usb_serial_config_result(1)==-1);
            assert(ss_usb_serial_control_on(b->attachment,2,0)==-1);
            assert(ss_usb_serial_write_to(b->attachment,2,b->data,b->bytes)==-1);
            assert(ss_usb_serial_stats(0,&stats)&&!stats.released&&parent_state()==DEVICE_MEMORY_RETAINED);
            puts("PASS host loss ends pending serial calls and retains the borrowed page");return 0;
        }
        while(!r&&!n.failed&&m.now<tx_ready_at+100000){m.now+=9900;serial_step();r=ss_usb_serial_write_result(1,&actual);}
        assert(r==1&&actual==64&&serial_echoes==1&&!n.failed&&m.now>=start+5000000);
        assert(ss_usb_serial_stats(0,&stats)&&stats.released==64);
        puts("PASS bulk OUT NAKed for 5 s completes without a host deadline");return 0;
    }
    if(!strcmp(name,"serial-cancel")){
        /* A write the device never takes ends by its caller's cancel: result 2 with nothing sent, the bulk IN
         * untouched, and the next write goes through. */
        tx_ready_at=UINT64_MAX;
        assert(ss_usb_serial_write_to(b->attachment,1,b->data,b->bytes)==1);serial_idle(1500000);
        const uint64_t in=serial_in_trb();
        assert(!n.failed&&in&&ss_usb_serial_write_result(1,&actual)==0);
        assert(ss_usb_serial_write_cancel(1)==1);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_write_result(1,&actual);}
        assert(r==2&&actual==0&&!serial_echoes&&!n.failed&&serial_in_trb()==in);
        tx_ready_at=0;r=0;assert(ss_usb_serial_write_to(b->attachment,2,b->data,b->bytes)==1);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_write_result(2,&actual);}
        assert(r==1&&actual==64&&serial_echoes==1&&!n.failed);
        /* The same for a control request whose status stage the device NAKs. */
        hold_control=1;r=0;assert(ss_usb_serial_control_on(b->attachment,1,3)==1);serial_idle(1500000);
        assert(!n.failed&&ss_usb_serial_config_result(1)==0);
        assert(ss_usb_serial_config_cancel(1)==1);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_config_result(1);}
        /* TinyUSB completes the request at its abort; the controller's stop and dequeue follow. */
        assert(r==2&&!n.failed);
        assert(n.core.devices[0].endpoints[0].pending);
        hold_control=0;r=0;assert(ss_usb_serial_control_on(b->attachment,2,1)==1);
        os_usb_service_dispatch();assert(ss_usb_serial_config_result(2)==0);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_config_result(2);}
        assert(r==1&&!n.failed);
        /* The serial status completes before the delayed abort runs. A
         * queued request to the same address must survive the old cancel. */
        hold_control=1;assert(ss_usb_serial_control_on(b->attachment,3,3)==1);serial_idle(100000);
        uint8_t string[32];
        assert(tuh_descriptor_get_string(1,3,0x0409,string,sizeof(string),successor,0));
        assert(ss_usb_serial_config_cancel(3)==1);os_usb_service_dispatch();
        hold_control=0;
        for(unsigned k=0;k<1000&&!successor_done&&!n.failed;++k)serial_step();
        assert(successor_done&&!n.failed&&ss_usb_serial_config_result(3)==1);
        puts("PASS cancelled bulk OUT and control requests end for their callers only; the port keeps working");return 0;
    }
    if(!strcmp(name,"serial-in-error")||!strcmp(name,"serial-in-error-return")){
        /* The device leaves a bulk IN unanswered through the controller's retries, as the ESP32 does while it tunes
         * PSRAM with its caches off: the TD ends with a transaction error and the endpoint halts. The host resets the
         * endpoint, moves its dequeue pointer past the TD, clears the device's halt and re-arms the IN, which then
         * receives (entries 1796810022730254936-a52ad5c7 and 1796810266533320890-dc3698b6: IN stayed dead). The device
         * still ignores the first CLEAR_FEATURE and TinyUSB's three resends of it; the host asks again a millisecond
         * later. */
        assert(ss_usb_serial_release(b->token)==1);os_usb_service_dispatch();
        for(unsigned k=0;k<10000&&!serial_in_trb()&&!n.failed;++k)serial_step();
        assert(serial_in_trb()&&!n.failed);
        in_errors=1;clear_errors=!strcmp(name,"serial-in-error")?4:0;refuse_clears=2;bulk_sent=0;const uint64_t halted_at=m.now;
        if(!strcmp(name,"serial-in-error-return")){
            /* The return after such an error (entry 1796810436316088341-ab725f6e failed in usb_return_wait). */
            for(unsigned k=0;k<100&&in_errors&&!n.failed;++k)serial_step();
            assert(!in_errors&&!n.failed);
            assert(serial_return());
            puts("PASS the return after a bulk IN transaction error completes");return 0;
        }
        struct ss_usb_serial_buffer again;int got=0;
        for(unsigned k=0;k<20000&&got!=1&&!n.failed;++k){m.now+=100;serial_step();got=ss_usb_serial_acquire(&again);}
        assert(got==1&&again.bytes==64&&!n.failed&&!in_errors&&!clear_errors&&clear_halts==1&&clear_endpoint==0x81);
        assert(m.now>=halted_at+3000&&!refuse_clears);
        /* The halt record reaches the application: five halts (the IN, then the CLEAR_FEATURE four times), each a
         * transaction error on a Halted endpoint, the last on EP0, and one clear accepted. */
        struct ss_usb_serial_identity id={0};
        for(unsigned k=0;k<100&&id.clears!=1;++k){serial_step();assert(ss_usb_serial_identity(&id)==1);}
        assert(id.halts==5&&id.halt_code==4&&id.halt_endpoint==0&&id.halt_state==2&&id.clears==1);
        for(unsigned k=0;k<64;++k)assert(again.data[k]==(uint8_t)(k*17+3));
        puts("PASS a bulk IN halted by a transaction error is reset, cleared on the device and re-armed");return 0;
    }
    if(!strcmp(name,"serial-return-held")){
        /* The return while a write and a control request wait on a device that NAKs both. */
        tx_ready_at=UINT64_MAX;hold_control=1;
        assert(ss_usb_serial_write_to(b->attachment,1,b->data,b->bytes)==1&&ss_usb_serial_control_on(b->attachment,1,3)==1);serial_idle(100000);
        assert(!n.failed&&ss_usb_serial_write_result(1,&actual)==0&&ss_usb_serial_config_result(1)==0);
        assert(serial_return());
        puts("PASS the return ends a write and a control request the device holds");return 0;
    }
    if(!strcmp(name,"serial-lost-control")){
        /* The device leaves while its control request's status stage is NAKed, as the ESP32 does when DTR/RTS reset
         * it: the request fails when the port reports the disconnect, and the host enumerates the device again. */
        hold_control=1;assert(ss_usb_serial_control_on(b->attachment,1,3)==1);serial_idle(1500000);
        assert(!n.failed&&ss_usb_serial_config_result(1)==0);
        hold_data=1;registers[0x440/4]=(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<10000&&!r&&!n.failed;++k){serial_step();r=ss_usb_serial_config_result(1);}
        assert(r==-1&&!n.failed);
        assert(ss_usb_serial_release(b->token)==1);os_usb_service_dispatch();
        for(unsigned k=0;k<10000&&(n.core.devices[0].slot||n.core.announced||n.core.detaching)&&!n.failed;++k)serial_step();
        assert(!n.failed&&removals==1&&disables==1);
        hold_control=0;hold_data=0;bulk_sent=0;registers[0x440/4]=1|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<18000&&!tuh_mounted(1)&&!n.failed;++k)poll();assert(tuh_mounted(1)&&!n.failed);
        struct ss_usb_serial_buffer again;int got=0;
        for(unsigned k=0;k<10000&&got!=1&&!n.failed;++k){serial_step();got=ss_usb_serial_acquire(&again);}
        assert(got==1&&!n.failed);
        puts("PASS a control request to a device lost mid-request fails at the disconnect; the host re-enumerates");return 0;
    }
    return -1;
}
int main(int argc,char **argv)
{
#if SUNSTONE_USB_OS_HOST
    int fd=memfd_create("sunstone-usb-model",MFD_CLOEXEC);assert(fd>=0);
    assert(ftruncate(fd,A733_XHCI_MEMORY_BYTES)==0);
    dma_pages=mmap((void *)A733_USB_MEMORY_BASE,A733_XHCI_MEMORY_BYTES,PROT_READ|PROT_WRITE,
                   MAP_SHARED|MAP_FIXED_NOREPLACE,fd,0);
    assert((void *)dma_pages==(void *)A733_USB_MEMORY_BASE);
#endif
    assert(argc==2);hid_large=!strcmp(argv[1],"hid-large");
    hid_error=!strcmp(argv[1],"hid-error");
    hid_alternates=!strcmp(argv[1],"hid-alternates");
    if(hid_error)in_errors=clear_errors=1;
    if(hid_large){
        make_extended_hid();
        struct sunstone_usb_hid state={0};
        assert(!sunstone_usb_hid_mount(&state,1,0,1,extended_hid,extended_hid_bytes,66,input,NULL));
        assert(!state.layout&&!state.input&&!state.mounted);
    }
    fixture_class=!strncmp(argv[1],"hid",3)?1:!strncmp(argv[1],"serial",6)?2:!strncmp(argv[1],"iso",3)?3:!strcmp(argv[1],"bulk")?4:!strcmp(argv[1],"mjpeg")?5:!strncmp(argv[1],"audio",5)?7:6;
    const struct os_usb_service_ops ops={.release=released,.write=os_usb_serial_native_write,.changed=changed,.wake=wake,
        .control=os_usb_serial_native_control,.configured=os_usb_serial_native_configured,.cancel=os_usb_serial_native_cancel};os_usb_service_init(&ops,NULL);
    strange=!strcmp(argv[1],"serial-strange-value")?1:!strcmp(argv[1],"serial-strange-class")?2:
        !strcmp(argv[1],"serial-strange-stall")?3:!strcmp(argv[1],"serial-strange-address")?4:0;
    bandwidth_case=!strcmp(argv[1],"iso-bandwidth")||!strcmp(argv[1],"audio-bandwidth");
    make_configuration();device_speed=fixture_class==2||fixture_class==7?1:3;irq_model=1;setup();prepare();assert(a733_usb2_transport_init(&n));
    a733_usb2_set_input(&n,input,NULL);start_core();assert(os_usb_serial_native_start(a733_usb2_transport(&n))==1);
    if(!strcmp(argv[1],"address-space")){
        registers[0x440/4]=0; /* Keep the root port empty while testing admission. */
        registers[1]=(1u<<24)|(1u<<8)|127;
        for(unsigned i=0;i<1000&&!n.failed&&registers[0x78/4]!=127;++i)poll();
        assert(!n.failed&&registers[0x78/4]==127&&a733_xhci_device_count(&n.core)==127);
        assert(n.hubs&&n.descriptors&&model_usb_address_space(127));
        puts("PASS MaxSlots enables 127 real records and functions and hubs share the highest wire address");
        return 0;
    }
    if(strange){
        /* The host gives such a device up and goes on: after it is unplugged, the next device on the port works. */
        for(unsigned k=0;k<60000&&!n.failed;++k)poll();
        if(n.failed)fprintf(stderr,"host failed: refused 0x%x controls %u line %u core %u guard %u\n",n.control_refused,control_count,n.lost_line,n.core.fault_line,n.core.guard_fault);
        assert(!n.failed&&!tuh_mounted(1)&&control_count&&disables==(strange==3?1u:2u)); /* A refusal is final; anything else is tried once more. */
        registers[0x440/4]=(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<10000&&(n.core.devices[0].slot||n.core.announced||n.core.detaching)&&!n.failed;++k)poll();
        assert(!n.failed&&!n.core.devices[0].slot);
        strange=0;configuration_bytes=0;make_configuration();
        registers[0x440/4]=1|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<18000&&!tuh_mounted(1)&&!n.failed;++k)poll();
        assert(!n.failed&&tuh_mounted(1));
        puts("PASS a device the host cannot use is given up; the next one on the port works");
        return 0;
    }
    unsigned deferred_timers=0,ready_batches=0;
    for(unsigned k=0;k<18000&&!tuh_mounted(1)&&!n.failed;++k){
        poll();
        if(!n.failed){
            uint64_t next=a733_usb2_host_deadline(&n);assert(next&&next<=A733_USB2_NO_DEADLINE);
            ready_batches+=a733_usb2_host_work_pending(&n)!=0;
            uint32_t ms=a733_tinyusb_next_timeout_ms((uint32_t)(m.now/1000));
            if(ms!=UINT32_MAX){uint64_t at=m.now-m.now%1000+(uint64_t)ms*1000;
                if(at<m.now)at=m.now;
                assert(next<=at);++deferred_timers;
            }
        }
    }
    if(n.failed||!tuh_mounted(1))fprintf(stderr,"enumeration failed class%u phase%u controls%u time%llu\n",fixture_class,n.core.phase,control_count,(unsigned long long)m.now);
    assert(!n.failed&&tuh_mounted(1)&&a733_xhci_device_count(&n.core)==1);
    assert(usb_writer&&usb_writer->id==1);
    assert(deferred_timers&&ready_batches); /* Removing either timer or ready export fails. */
    if(fixture_class==7){
        int16_t pcm[USB_AUDIO_FRAMES];uint64_t ticks;int received=0;
        struct ss_usb_mic_identity id;
        assert(ss_usb_mic_next(0,&id)==1&&id.vid==0x1234&&id.pid==0x5678);
        assert(usb_audio_start(0,44100)==-1&&!n.core.isoch.device);
        assert(usb_audio_start(0,16000)==1);
        if(bandwidth_case){
            unsigned before=control_count;
            for(unsigned k=0;k<1000&&!received;++k){assert(poll()>=0);received=usb_audio_read(pcm,&ticks);}
            assert(bandwidth_refused&&received==-1&&!mic_alt&&control_count==before);
            assert(!n.core.isoch.device&&usb_audio_stop()==1&&!n.failed);
            puts("PASS a refused microphone stays idle without SET_INTERFACE");return 0;
        }
        for(unsigned k=0;k<10000&&received<32;k++){
            assert(poll()>=0);
            int r=usb_audio_read(pcm,&ticks);assert(r>=0);
            if(r){
                assert(ticks&&ticks<=ss_counter_ticks());
                for(int i=0;i<r;++i){
                    unsigned frame=(received+i)%32;
                    if(frame>=15)frame-=15;
                    assert(pcm[i]==(int16_t)(0x8281+frame*0x202));
                }
                received+=r;
            }
        }
        assert(received>=32);
        in_errors=1;
        int r=0;
        for(unsigned k=0;k<1000&&r>=0;k++){assert(poll()>=0);r=usb_audio_read(pcm,&ticks);}
        assert(r==USB_AUDIO_LOST&&n.core.isoch.count);
        assert(usb_audio_stop()==0&&!n.core.isoch.requested&&mic_alt);
        for(unsigned k=0;k<1000&&usb_audio_stop()==0;k++)assert(poll()>=0);
        assert(usb_audio_stop()==1&&!mic_alt&&!n.core.isoch.count);
        assert(usb_audio_start(0,16000)==1);
        r=0;
        for(unsigned k=0;k<1000&&!r;k++){assert(poll()>=0);r=usb_audio_read(pcm,&ticks);}
        assert(r>0&&mic_alt&&n.core.isoch.count&&n.core.isoch.requested);
        hold_data=1;
        registers[0x440/4]=(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<10000&&(n.core.devices[0].slot||n.core.announced||n.core.detaching);k++)assert(poll()>=0);
        assert(disables==1&&ss_usb_mic_next(0,&id)==SS_USB_NO_DEVICE&&usb_audio_read(pcm,&ticks)==-1);
        assert(!n.core.isoch.device&&!n.core.isoch.td&&n.core.isoch.free_count==n.core.isoch.fresh);
        registers[0x440/4]=1|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<18000&&!tuh_mounted(1);++k)assert(poll()>=0);
        assert(ss_usb_mic_start(id.attachment,16000)==-1);
        assert(ss_usb_mic_next(id.attachment,&id)==1&&ss_usb_mic_start(id.attachment,16000)==1);
        /* One interrupt carries a valid packet, a missed interval and
         * another packet. The loan must end just before the gap. */
        struct a733_xhci_isoch *s=&n.core.isoch;
        for(unsigned k=0;k<1000&&!s->count;++k){assert(poll()>=0);os_usb_service_dispatch();}
        assert(mic_alt==1&&mic_rate==16000&&s->count>=3&&!s->done);
        const struct a733_xhci_device *d=&n.core.devices[s->device-1];
        const struct a733_xhci_endpoint *e=&d->endpoints[s->endpoint];
        for(unsigned i=0;i<3;++i){
            const struct a733_xhci_isoch_td *td=&s->td[(s->head+i)%s->depth];
            uint8_t *p=dma+A733_XHCI_DATA_OFFSET+td->buffer*A733_XHCI_ISOCH_PACKET;
            for(unsigned j=0;j<32;++j)p[j]=(uint8_t)(0x81+i+j);
            event(32,td->trb,i==1?4:13,e->packet-32,e->number,d->slot);
        }
        struct ss_usb_mic_period period;
        r=0;
        for(unsigned k=0;k<1000&&!r;++k){
            assert(poll()>=0);os_usb_service_dispatch();r=ss_usb_mic_read(&period);
        }
        assert(r==1&&period.frames==16&&!period.first_frame&&period.samples[0]==(int16_t)0x8281);
        assert(period.ticks&&period.ticks<=ss_counter_ticks()&&ss_usb_mic_release()==1);
        os_usb_service_dispatch();
        assert(ss_usb_mic_read(&period)==SS_USB_MIC_LOST&&!s->requested);
        puts("PASS UAC1 16 kHz capture, drain, restart, removal during DMA and PCM before a gap after reconnect");
        return 0;
    }
    if(fixture_class==1){
        for(unsigned k=0;k<10000&&!inputs&&!n.failed;++k)poll();assert(inputs==1&&!n.failed);
        if(hid_error)assert(!in_errors&&!clear_errors);
        if(hid_alternates)assert(n.descriptors[0].generic.endpoints==73);
        puts("PASS generic TinyUSB HID enumeration, report parsing and IRQ completion");
    }else if(fixture_class==2){
        struct ss_usb_serial_buffer b;int got=0;
        /* Until the port has connected (its identity read) the call answers SS_USB_NO_DEVICE; it is retried. */
        for(unsigned k=0;k<10000&&got!=1&&!n.failed;++k){poll();os_usb_serial_native_poll();os_usb_service_dispatch();got=ss_usb_serial_acquire(&b);}
        if(n.failed||got!=1)fprintf(stderr,"serial failed result%d failed%u controls%u packets%u phase%u time%llu\n",got,n.failed,control_count,bulk_sent,n.core.phase,(unsigned long long)m.now);
        assert(!n.failed&&got==1&&b.bytes==64);
        /* The port connected only after the host read the serial number, which ended short (entry
         * 1796804818953652501-f8b3176c: the stack refused that read on the board). */
        struct ss_usb_serial_identity id;
        assert(ss_usb_serial_identity(&id)==1&&id.vid==0x10c4&&id.pid==0xea60&&id.attachment==1&&!strcmp(id.serial,"0001"));
#if SUNSTONE_USB_OS_HOST
        /* The application reads the payload where the controller wrote it: every task runs at EL1 in the kernel's table. */
        assert((uintptr_t)b.data>=A733_USB_MEMORY_BASE+A733_USB_MEMORY_DATA_OFFSET&&
               (uintptr_t)b.data+64<=A733_USB_MEMORY_BASE+A733_USB_MEMORY_DATA_OFFSET+A733_USB_MEMORY_DATA_BYTES);
#else
        assert(b.data>=dma&&b.data<dma+sizeof(dma));
#endif
        for(unsigned k=0;k<64;++k)assert(b.data[k]==(uint8_t)(k*17+3));
        {int deadlines=serial_deadlines(argv[1],&b);if(deadlines>=0)return deadlines;}
        tx_ready_at=m.now+3500;
        assert(ss_usb_serial_write_to(b.attachment,1,b.data,b.bytes)==1);
        assert((os_usb_service_busy()&3)==1);
        os_usb_service_dispatch();size_t actual=0;
        assert((os_usb_service_busy()&3)==2);
        for(unsigned k=0;m.now<tx_ready_at&&k<1000;++k){
            assert(ss_usb_serial_write_result(1,&actual)==0);poll();}
        for(unsigned k=0;k<10000&&(os_usb_service_busy()&3)!=3&&!n.failed;++k)serial_step();
        assert((os_usb_service_busy()&3)==3&&serial_echoes==1&&!n.failed);
        if(!strcmp(argv[1],"serial-stale")){
            /* Replay the hardware record only after its real callback. It must
             * retain the session, never complete another ticket or reuse DMA. */
            event(32,completed_tx,1,0,completed_dci,completed_slot);
            if(m.now<imod_at)m.now=imod_at; /* The next interrupt follows the moderation interval. */
            poll();
            os_usb_service_lost();
            assert(ss_usb_serial_write_result(1,&actual)==1&&actual==64);
            assert(n.failed&&serial_echoes==1&&!usb_writer);puts("PASS stale direct TX record retains after delayed matched completion");return 0;
        }
        assert(ss_usb_serial_write_result(1,&actual)==1&&actual==64);
        hold_data=1;registers[0x440/4]=(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<10000&&(!removals||!disables)&&!n.failed;++k){poll();os_usb_serial_native_poll();os_usb_service_dispatch();}
        assert(removals==1&&disables==1&&!n.failed&&!usb_writer);
        for(unsigned k=0;k<64;++k)assert(b.data[k]==(uint8_t)(k*17+3));
        assert(ss_usb_serial_release(b.token)==1);os_usb_service_dispatch();
        for(unsigned k=0;k<10000&&(n.core.devices[0].slot||n.core.announced||n.core.detaching)&&!n.failed;++k)poll();
        assert(!n.failed&&!n.core.devices[0].slot&&!n.core.announced&&!n.core.detaching);
        hold_data=0;bulk_sent=0;registers[0x440/4]=1|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        for(unsigned k=0;k<18000&&!tuh_mounted(1)&&!n.failed;++k)poll();assert(tuh_mounted(1)&&!n.failed);
        for(unsigned k=0;k<10000&&!tuh_cdc_mounted(0)&&!n.failed;++k)poll();assert(tuh_cdc_mounted(0)&&!n.failed);
        /* Acquire reports the disconnect (-1) until the reattached port is identified and connected again. */
        got=0;for(unsigned k=0;k<10000&&got!=1&&!n.failed;++k){poll();os_usb_serial_native_poll();os_usb_service_dispatch();got=ss_usb_serial_acquire(&b);}
        struct ss_usb_serial_identity again;
        assert(ss_usb_serial_identity(&again)==1&&again.attachment==2&&!strcmp(again.serial,"0001"));
        assert(usb_writer&&usb_writer->id==2);
        assert(ss_usb_serial_release(b.token)==1);os_usb_service_dispatch();
        /* A device that resets itself and returns before the port is read: CCS stays set, CSC is set and the port is
         * disabled. The host tears the old device down and enumerates the new connection. The device first stays
         * attached past the deadline of the port reset that enumerated it, which no longer bounds anything. */
        {const uint64_t idle=n.core.reset_deadline+1000;while(m.now<idle&&!n.failed){poll();os_usb_serial_native_poll();os_usb_service_dispatch();}}
        assert(!n.failed);
        registers[0x440/4]=1|(1u<<9)|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
        /* The host task sleeps when the host reports no work and no event waits (board_host_irq_wait), so from the
         * removal until the new connection is announced every step must be one or the other. */
        for(unsigned k=0;k<10000&&(removals<2||n.core.detaching||!n.core.announced)&&!n.failed;++k){
            const struct a733_xhci *x=&n.core;
            if(removals==2)assert(a733_usb2_host_work_pending(&n)||x->command_kind||
                (x->events[x->event_index].control&1)==x->event_cycle);
            poll();os_usb_serial_native_poll();os_usb_service_dispatch();
        }
        assert(removals==2&&disables==2&&!n.core.detaching&&n.core.announced&&!n.failed);
        for(unsigned k=0;k<18000&&!tuh_mounted(1)&&!n.failed;++k)poll();assert(tuh_mounted(1)&&!n.failed);
        for(unsigned k=0;k<10000&&!tuh_cdc_mounted(0)&&!n.failed;++k)poll();assert(tuh_cdc_mounted(0)&&!n.failed);
        bulk_sent=0;got=0;for(unsigned k=0;k<10000&&got!=1&&!n.failed;++k){poll();os_usb_serial_native_poll();os_usb_service_dispatch();got=ss_usb_serial_acquire(&b);}
        assert(ss_usb_serial_identity(&again)==1&&again.attachment==3);
        assert(usb_writer&&usb_writer->id==3);
        assert(got==1&&b.bytes==64&&!n.failed);assert(ss_usb_serial_release(b.token)==1);os_usb_service_dispatch();
        puts("PASS generic TinyUSB CP2102 zero-copy app echo, held detach lease and reattachment");
    }else{
        if(fixture_class==5||fixture_class==6)assert(a733_usb2_camera_select(&n,SUNSTONE_UVC_MJPEG,0,0,0));
        camera_refuses=!strcmp(argv[1],"iso-camera-refuses");
        if(camera_refuses){
            /* The OS's camera owner: the stream ends for the application, and the host goes on. */
            struct ss_usb_camera_frame frame;
            camera_opened=1;assert(ss_usb_camera_open(4)==1);
            for(unsigned k=0;k<20000&&!camera_ended;++k){poll();camera_poll();}
            assert(camera_ended==1&&!usb_failures&&!n.failed&&ss_usb_camera_acquire(&frame)==-1);
            struct ss_usb_camera_mode chosen,want={.width=320};
            assert(ss_usb_camera_select(&want,&chosen)==1&&ss_usb_camera_acquire(&frame)==-1);
            camera_poll();assert(!usb_failures&&a733_usb2_camera_stage(&n)==6);
            puts("PASS a camera that refuses its stream ends for its application only");return 0;
        }
        if(fixture_class==6){assert(a733_usb2_camera_start(&n)==-1&&!n.failed);puts("PASS explicit MJPEG selection refuses an unsupported encoding");return 0;}
        assert(a733_usb2_camera_start_depth(&n,A733_XHCI_ISOCH_BUFFERS)==-1);
        if(bandwidth_case||!strcmp(argv[1],"iso-depth-refused")){
            struct ss_usb_camera_frame frame;
            struct ss_usb_camera_mode chosen,want={.width=320};
            camera_poll();assert(changes==1&&ss_usb_camera_modes(NULL,0)==2);
            if(bandwidth_case){
                for(unsigned k=0;k<1000&&!n.core.devices[0].endpoints[1].pending_trb;++k)assert(poll()>=0);
            }
            unsigned before=control_count;
            camera_opened=1;assert(ss_usb_camera_open(bandwidth_case?4:6)==1);
            for(unsigned k=0;k<20000&&!camera_ended&&!n.failed;++k){poll();camera_poll();}
            /* The larger mode ends after SET_CUR and GET_CUR. No COMMIT or second PROBE. */
            assert(camera_ended==2&&!n.failed&&!packets&&control_count==before+2);
            assert(changes==2&&ss_usb_camera_acquire(&frame)==-1&&a733_usb2_camera_stage(&n)==8);
            if(bandwidth_case){
                for(unsigned k=0;k<1000&&!inputs;++k)assert(poll()>=0);
                assert(bandwidth_refused==1&&inputs==1&&!n.core.isoch.device&&!n.core.isoch.td);
            }
            before=wakes;
            assert(ss_usb_camera_select(&want,&chosen)==1&&wakes==before+1);
            assert(ss_usb_camera_acquire(&frame)==0);
            for(unsigned k=0;k<20000&&!frame_sent&&!n.failed;++k){poll();camera_poll();}
            assert(!n.failed&&!usb_failures&&ss_usb_camera_acquire(&frame)==1);
            assert(frame.width==320&&frame.height==240&&frame.bytes==153600);
            assert(frame.generation&&frame.generation==camera_lease[0].frame->generation);
            assert(frame.slices==camera_lease[0].frame->slice&&frame.sequence==1);
            if(!bandwidth_case){
                /* Unplug with the first frame held, then reuse its slot on reconnect. */
                const uint64_t token=frame.token,generation=frame.generation;
                registers[0x440/4]=(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
                for(unsigned k=0;k<10000&&!removals&&!n.failed;++k){poll();camera_poll();}
                assert(removals==1&&ss_usb_camera_acquire(&frame)==-1&&frame.slices[0].data[0]==3);
                assert(ss_usb_camera_release(token)==1);os_usb_service_dispatch();
                for(unsigned k=0;k<10000&&(n.core.devices[0].slot||n.core.announced||n.core.detaching);++k)assert(poll()>=0);
                assert(!n.core.devices[0].slot&&!n.core.announced&&!n.core.detaching);
                frame_sent=payload_bytes=0;
                memset(seen_iso,0,sizeof seen_iso);
                registers[0x440/4]=1|(1u<<17);event(34,UINT64_C(1)<<24,1,0,0,0);
                for(unsigned k=0;k<20000&&!frame_sent&&!n.failed;++k){poll();camera_poll();}
                assert(!n.failed&&!usb_failures&&ss_usb_camera_acquire(&frame)==1);
                assert(frame.generation>generation&&frame.sequence==1&&frame.slices==camera_lease[0].frame->slice);
                assert(ss_usb_camera_release(token)==-1&&frame.slices[0].data[0]==3);
            }
            assert(ss_usb_camera_release(frame.token)==1);os_usb_service_dispatch();assert(!usb_failures);
            os_usb_service_camera_catalog(NULL);assert(ss_usb_camera_acquire(&frame)==-1);
            if(bandwidth_case)assert(n.core.devices[0].endpoint_count==3&&n.core.isoch.endpoint==2);
            puts("PASS a refused VGA stream wakes the application and a smaller mode delivers a frame");
            return 0;
        }
        assert(a733_usb2_camera_start_depth(&n,4)==1);
        const struct sunstone_uvc_frame *f=NULL;
        if(fixture_class==5)assert(a733_usb2_camera_select(&n,SUNSTONE_UVC_MJPEG,0,0,0));
        for(unsigned k=0;k<20000&&!f&&!n.failed;++k){poll();f=a733_usb2_camera_acquire(&n);}
        if(!f||n.failed)fprintf(stderr,"camera failed class%u phase%u controls%u packets%u bytes%u time%llu\n",fixture_class,n.core.phase,control_count,packets,payload_bytes,(unsigned long long)m.now);
        unsigned total=fixture_class==5?4:614400;
        assert(!n.failed&&f&&f->bytes==total);unsigned count=0;
        assert(f->completed_us&&f->completed_us<=m.now&&!f->no_slot_drops);
        for(unsigned i=0;i<f->slices;++i){assert(f->slice[i].data>=dma&&f->slice[i].data<dma+sizeof(dma));
            for(size_t k=0;k<f->slice[i].bytes;++k)assert(f->slice[i].data[k]==(uint8_t)(count++*17+3));}
        if(fixture_class==5){
            /* One interrupt covers an intact frame, a frame with a transaction error in the
             * middle and another intact frame. Keep the original DMA page borrowed throughout. */
            struct a733_xhci_isoch *s=&n.core.isoch;
            const struct a733_xhci_device *d=&n.core.devices[s->device-1];
            const struct a733_xhci_endpoint *e=&d->endpoints[s->endpoint];
            const uint8_t flags[]={3,0,0,2,3}; /* FID 1, 0, 1 with EOF on each last packet. */
            assert(!s->done&&s->count>=sizeof flags);
            for(unsigned i=0;i<sizeof flags;++i){
                const struct a733_xhci_isoch_td *td=&s->td[(s->head+i)%s->depth];
                uint8_t *p=dma+A733_XHCI_DATA_OFFSET+td->buffer*A733_XHCI_ISOCH_PACKET;
                p[0]=2;p[1]=flags[i];p[2]=(uint8_t)i;
                event(32,td->trb,i==2?4:13,e->packet*(e->burst+1)-3,e->number,d->slot);
            }
            for(unsigned k=0;k<1000&&!n.failed&&!s->dropped;++k)poll();
            assert(!n.failed&&s->dropped==1);
            for(unsigned i=0;i<=4;i+=4){
                const struct sunstone_uvc_frame *good=a733_usb2_camera_acquire(&n);
                assert(good&&good->bytes==1&&good->slice[0].data[0]==i);
                assert(a733_usb2_camera_release(&n,good,good->generation,good->sequence)==1);
            }
            assert(!a733_usb2_camera_acquire(&n)&&f->slice[0].data[0]==3);
        }
        assert(count==total&&a733_usb2_camera_release(&n,f,f->generation,f->sequence)==1);
        puts(fixture_class==5?"PASS zero-copy MJPEG frames before and after a lost packet in one interrupt":
            "PASS generic TinyUSB UVC probe/commit and zero-copy VGA YUYV frame");
    }
    assert(irq_begins&&irq_releases);return 0;
}
