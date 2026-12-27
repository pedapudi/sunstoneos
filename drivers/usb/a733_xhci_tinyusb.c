/* SPDX-License-Identifier: GPL-2.0-only */
#include "a733_usb2_native.h"
#include "a733_range.h"
#include "tusb.h"
#include "host/hcd.h"
#include <string.h>
#include "usb-host-memory.h"
static struct a733_usb2_native *host;
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
/* Non-OS images may share this controller object library. */
#pragma weak os_obs_usb_attach
#pragma weak ss_obs_retire
static void retire_slot(struct a733_usb2_descriptor *desc)
{
    if(desc->observation.object&&ss_obs_retire)ss_obs_retire(&desc->observation);
}
void a733_usb2_host_forget_observations(struct a733_usb2_native *n)
{
    if(!n||n!=host)return;
    if(!n->descriptors)return;
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i)retire_slot(&n->descriptors[i]);
}
#endif
#include "sunstone_usb_hid.h"
#include "sunstone_usb_uvc.h"
#include "sunstone_usb_serial.h"
#ifdef SUNSTONE_USB_CAN
#include "host/gs-usb.h"
#endif
#ifdef SUNSTONE_USB_ECM
#include "host/ecm.h"
#endif
#include "host/usbh_pvt.h"
static struct sunstone_usb_hid *generic_hid;
static sunstone_hid_emit input_emit;
static void *input_context;
static uint64_t hid_generation;
extern bool a733_tinyusb_hid_receive(uint8_t,uint8_t,uint8_t *,uint16_t);
static struct {
    struct sunstone_uvc_catalog *catalog;
    struct sunstone_uvc stream;
    struct sunstone_uvc_negotiation negotiation;
    unsigned address,starting,active,failed,bulk_bytes,bulk_requested,dropped,control_pending;
    /* The selection (a733_usb2_camera_select; all 0, the camera's largest mode), and whether the selected mode was
     * refused for lack of a matching mode, retained pages or bus bandwidth. */
    unsigned want_format,want_width,want_height,want_fps,refused;
    uint64_t generation,bulk_token;
    uint8_t *bulk_buffer;
    struct sunstone_uvc_frame *frames;
    unsigned frame_count,isoch_depth;
} camera;
static void camera_poll(void);
#if CFG_TUH_AUDIO
#include "host/uac.h"
static struct {
    uint8_t address,ep;
    uint16_t bytes;
    uint8_t *buffer;
    uint32_t losses;
    bool draining;
} audio;
static void audio_poll(void);
#endif
static void transport_retire(void);
static int transport_notice(const struct a733_xhci_notice *);
static int transport_pending(void);
static void transport_cancels_run(void);
static void transport_completions(void);
static int halt_notice(const struct a733_xhci_notice *);
static void halt_submitted(unsigned address,unsigned endpoint,uint8_t *buffer,unsigned bytes,unsigned direct);
static void halt_forget(unsigned address);
static int halt_abort(unsigned address,unsigned endpoint,unsigned deliver);
static int halt_pending(uint64_t now);
static uint64_t halt_next(void);
static void halt_run(void);
static void camera_disconnect(uint8_t address);

static unsigned descriptor_index(unsigned address);
static unsigned le16(const uint8_t *);
static void bot_recovery_poll(void);
static struct a733_usb2_ss *ss_state(unsigned address)
{
    if(!host)return NULL;
    unsigned i=descriptor_index(address);
    return i<a733_xhci_device_count(&host->core)?&host->descriptors[i].ss:NULL;
}

/* Store endpoint descriptors before class drivers can open them. Resource and
 * DMA limits remain enforced by the controller; a descriptor grants no memory. */
static int generic_descriptors(struct a733_usb2_generic *g,const uint8_t *p,unsigned bytes)
{
    unsigned current=32,alt=0,expected=0,seen=0,interfaces=0,supported=0,video=0;
    for(unsigned at=9;at<bytes;at+=p[at]){
        unsigned n=p[at];
        const uint8_t *q=p+at;
        if(q[1]==4){
            if(n!=9||(current<32&&seen!=expected)||q[2]>=32||q[3]>=32||q[4]>30)return 0;
            current=q[2];alt=q[3];expected=q[4];seen=0;
            if(g->alternates[current]&(1u<<alt))return 0;
            g->alternates[current]|=1u<<alt;
            if(!alt){++interfaces;g->interfaces|=1u<<current;g->classes[current]=q[5];}
            video|=q[5]==14;
            supported|=q[5]==3||q[5]==2||q[5]==10||q[5]==255;
        }else if(q[1]==5){
            if(n<7||current>=32||++seen>expected||q[2]&0x70||!(q[2]&15)||!(q[3]&3)||!le16(q+4))return 0;
            for(unsigned i=0;i<g->endpoints;++i)
                if(g->endpoint[i].address==q[2]&&
                   (g->endpoint[i].interface!=current||g->endpoint[i].alternate==alt))return 0;
#if CFG_TUH_AUDIO
            /* An audio-only configuration needs an isochronous IN alternate.
             * TinyUSB checks the stream protocol and format before opening it. */
            supported|=g->classes[current]==TUSB_CLASS_AUDIO&&alt&&(q[2]&128)&&(q[3]&3)==1&&(q[3]&12);
#endif
            g->endpoint[g->endpoints++]=(struct a733_usb2_generic_endpoint){q[2],q[3]&3,q[6],current,alt,le16(q+4)};
        }else if(q[1]==0x21&&current<32&&g->classes[current]==3){
            if(n<9||q[5]!=1||q[6]!=0x22||!le16(q+7)||le16(q+7)>CFG_TUH_ENUMERATION_BUFSIZE)return 0;
            g->reports[current]=le16(q+7);
        }
    }
    if(current>=32||seen!=expected||interfaces!=p[4])return 0;
    for(unsigned i=0;i<32;++i)if(g->alternates[i]&&!(g->alternates[i]&1))return 0;
    if(video){
        _Static_assert(CFG_TUH_ENUMERATION_BUFSIZE<=SUNSTONE_UVC_CONFIG_BYTES,"UVC catalog size");
        struct sunstone_uvc_catalog *c=usb_host_alloc(sizeof(*c));
        if(!c)return 0;
        int result=sunstone_uvc_descriptors(c,p,bytes);
        if(!result){g->video=c;return 1;}
        usb_host_free(c);
        if(result<0)return 0;
    }
    return supported;
}
static int generic_configuration(struct a733_usb2_generic *out,const uint8_t *p,unsigned bytes)
{
    if(bytes<9||p[0]!=9||p[1]!=2||le16(p+2)!=bytes||!p[4]||p[4]>32||p[5]!=1)return 0;
    unsigned endpoints=0;
    for(unsigned at=9;at<bytes;at+=p[at]){
        if(p[at]<2||p[at]>bytes-at)return 0;
        endpoints+=p[at+1]==5;
    }
    struct a733_usb2_generic g={0};
    if(endpoints){
        g.endpoint=usb_host_alloc(endpoints*sizeof(*g.endpoint));
        if(!g.endpoint)return 0;
    }
    if(!generic_descriptors(&g,p,bytes)){usb_host_free(g.endpoint);return 0;}
    g.ready=1;*out=g;return 1;
}
static struct a733_usb2_generic *generic_at(unsigned address)
{
    if(!host||!host->descriptors)return NULL;
    const unsigned i=descriptor_index(address);
    if(i<a733_xhci_device_count(&host->core)&&host->descriptors[i].generic.ready)
        return &host->descriptors[i].generic;
    return NULL;
}
static struct a733_usb2_msc *msc_at(unsigned address)
{
    unsigned i=descriptor_index(address);
    if(i>=a733_xhci_device_count(&host->core)||host->descriptors[i].kind!=A733_USB2_DEVICE_MSC)return NULL;
    return &host->descriptors[i].msc;
}
static void mounted_update(void)
{
    host->mounted=host->msc_mounted=0;
    if(host->descriptors)for(unsigned i=0;i<a733_xhci_device_count(&host->core);++i){
        host->mounted|=host->descriptors[i].generic.mounted;
        host->msc_mounted+=!!host->descriptors[i].msc.attachment;
    }
    host->mounted|=!!host->msc_mounted;
}
/* A device that is still being enumerated and is not a hub. What it answers, or what the host cannot use in it, ends its
 * own enumeration: TinyUSB gives it up and closes it, and the other devices go on. */
static struct a733_usb2_descriptor *enumerating(unsigned record)
{
    struct a733_usb2_native *n=host;
    if(record>=a733_xhci_device_count(&n->core))return NULL;
    struct a733_usb2_descriptor *desc=&n->descriptors[record];
    return desc->generic.ready||desc->kind==A733_USB2_DEVICE_HUB?NULL:desc;
}
/* Hub state bound to a device record, to a logical address, or to the record
 * that owns a parent slot. */
static unsigned hub_count(const struct a733_usb2_native *n)
{
    return n->hubs?a733_xhci_device_count(&n->core):0;
}
static struct a733_usb2_hub *hub_record(unsigned record)
{
    for(unsigned i=0;i<hub_count(host);++i)if(host->hubs[i].present&&host->hubs[i].record==record+1)return &host->hubs[i];
    return NULL;
}
static struct a733_usb2_hub *hub_at(unsigned address)
{
    for(unsigned i=0;address&&i<hub_count(host);++i)if(host->hubs[i].present&&host->hubs[i].address==address)return &host->hubs[i];
    return NULL;
}
static struct a733_usb2_hub *parent_hub(unsigned record)
{
    unsigned slot=record<a733_xhci_device_count(&host->core)?host->core.devices[record].parent:0;
    for(unsigned i=0;slot&&i<a733_xhci_device_count(&host->core);++i)if(host->core.devices[i].slot==slot)return hub_record(i);
    return NULL;
}
/* USB 2.0 sections 11.13.4 and 11.23.2.1 include hub bit zero. */
static unsigned hub_bitmap_bytes(unsigned ports)
{return ports/8+1;}
static int hub_bit(const uint8_t *bitmap,unsigned port)
{return bitmap[port/8]&(1u<<(port%8));}
static void hub_set(uint8_t *bitmap,unsigned port)
{bitmap[port/8]|=(uint8_t)(1u<<(port%8));}
static void hub_clear(uint8_t *bitmap,unsigned port)
{bitmap[port/8]&=(uint8_t)~(1u<<(port%8));}
static uint8_t *hub_fixed_ports(const struct a733_usb2_hub *h)
{return h->port_bits+3*hub_bitmap_bytes(h->ports);}
static int hub_allocate_ports(struct a733_usb2_hub *h,unsigned ports,const uint8_t *fixed)
{
    const unsigned bytes=hub_bitmap_bytes(ports);
    h->port_bits=usb_host_zalloc((fixed?4:3)*bytes);
    if(!h->port_bits)return 0;
    h->ports=ports;
    if(fixed)memcpy(hub_fixed_ports(h),fixed,bytes);
    return 1;
}
/* USB 2.0 §§7.2.1 and 11.13. External sockets each have a reserved unit
 * load. Built-in functions share the remainder. A function included in the
 * hub's own declaration reports zero. Count pending configurations too,
 * skipping the candidate on the second read of its configuration. */
static unsigned hub_demand(const struct a733_usb2_hub *h,unsigned skip)
{
    unsigned ma=h->reserved_ma,slot=host->core.devices[h->record-1].slot;
    for(unsigned i=0;i<a733_xhci_device_count(&host->core);++i){
        const struct a733_xhci_device *d=&host->core.devices[i];
        if(i!=skip&&d->parent==slot&&!d->detach&&d->port_ready&&d->parent_port<=h->ports&&
           hub_bit(hub_fixed_ports(h),d->parent_port))
            ma+=2u*host->descriptors[i].configuration_prefix[8];
    }
    return ma;
}
static unsigned hub_supply(const struct a733_usb2_hub *h)
{
    /* PD is between the board and its direct partner only. */
    return host->core.devices[h->record-1].parent?500:host->root_ma;
}
static int usb2_power_fits(unsigned record,unsigned ma)
{
    const struct a733_xhci_device *d=&host->core.devices[record];
    if(!host->root_ma||ma>500)return 0; /* bMaxPower describes standard USB2, even under PD. */
    if(!d->parent)return ma<=host->root_ma;
    const struct a733_usb2_hub *h=parent_hub(record);
    if(!h||!d->parent_port||d->parent_port>h->ports)return 0;
    if(!h->bus_powered)return 1;
    if(!hub_bit(hub_fixed_ports(h),d->parent_port))return ma<=100;
    return hub_demand(h,record)+ma<=hub_supply(h);
}
/* A smaller agreement can invalidate a live configuration. Withdrawal
 * (zero) is a disconnect, handled by normal xHCI teardown. */
static int root_power_fits(struct a733_usb2_native *n)
{
    const struct a733_typec *tc=n->platform.typec;
    unsigned ma=atomic_load_explicit(&tc->usb2_ma,memory_order_acquire);
    if(ma>tc->config.source_ma)ma=tc->config.source_ma;
    if(ma==n->root_ma)return 1;
    unsigned previous=n->root_ma;n->root_ma=ma;
    if(!ma||ma>previous||!n->descriptors)return 1;
    const struct a733_xhci_device *d=&n->core.devices[0];
    if(!d->port_ready||d->detach||d->speed==4)return 1;
    const struct a733_usb2_hub *h=hub_record(0);
    return (h&&h->bus_powered&&h->ports?hub_demand(h,0):2u*n->descriptors[0].configuration_prefix[8])<=ma;
}
static int hub_connected(const struct a733_usb2_hub *hub,unsigned port)
{
    return hub->port_bits&&port&&port<=hub->ports&&
        hub_bit(hub->port_bits+2*hub_bitmap_bytes(hub->ports),port);
}
static void hub_release(struct a733_usb2_hub *hub)
{usb_host_free(hub->port_bits);memset(hub,0,sizeof(*hub));}
/* TinyUSB uses the status span for the attachment's lifetime. Only the HCD
 * releases it, after revoking its bounced completion destination. */
uint8_t *a733_tinyusb_hub_status_buffer(uint8_t address)
{
    struct a733_usb2_hub *hub=host?hub_at(address):NULL;
    return hub?hub->port_bits:NULL;
}
static uint32_t le32(const uint8_t *p)
{return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static int owner(void)
{return host&&host->self==host&&host->core_started&&!host->failed&&host->core.ops.current(host->core.context)==1;}
static int clock_now(uint64_t *v)
{
    return owner()&&host->core.ops.now(host->core.context,v)==1&&
        a733_monotonic_advance(*v,&host->last_now);
}
static uint64_t deadline(void)
{
    uint64_t now,later;if(!clock_now(&now)||!a733_deadline_after(now,1000000,&later))return 0;
    uint64_t d=later;
    if(host->read_device&&d>host->read_deadline)d=host->read_deadline;
    return d;
}
static int begin_loss(unsigned line)
{
    if(!host)return 0;
    if(!host->lost_line)host->lost_line=line;
#ifdef SUNSTONE_SYSINFO
    a733_usb2_host_forget_observations(host);
#endif
    return 1;
}
static void finish_loss(void)
{
    host->failed=1;host->read_failed=1;host->mounted=0;
    a733_usb2_platform_lost(&host->platform);
}
static void lost_at(unsigned line)
{
    if(!begin_loss(line))return;
    /* Direct core retention also serves the host fixture without native MMIO. */
    a733_xhci_lost(&host->core);
    finish_loss();
}
static void notice_lost_at(unsigned line)
{
    /* The xHCI core owns the notification and has disabled core reentry. */
    if(begin_loss(line))finish_loss();
}
#define lost() lost_at(__LINE__)
#define notice_lost() notice_lost_at(__LINE__)
/* The generic transport can also deliver a recovered transfer from its poll. */
#define delivery_lost_at lost_at
#define delivery_lost() delivery_lost_at(__LINE__)
extern uint32_t a733_tinyusb_next_timeout_ms(uint32_t now_ms);
int a733_usb2_host_work_pending(struct a733_usb2_native *n)
{
    if(!n||n!=host||!owner()||!n->stack_started)return 0;
    if(a733_xhci_work_pending(&n->core)||tuh_task_event_ready())return 1;
    /* Completed TDs not yet taken wait for the next batch's pass while the ring keeps half its cover outstanding
     * (ISOCH_BATCH_FRACTION in a733_xhci.c): the interrupt service consumes what has arrived before it ends, and a
     * pass for each such remainder doubled the passes of a stream (entry 1797291533429575068-57dbfa91). */
    if(camera.active&&camera.negotiation.alt.type==1&&n->core.isoch.done&&
       2*(n->core.isoch.count-n->core.isoch.done)<n->core.isoch.depth)return 1;
#if CFG_TUH_AUDIO
    if(audio.buffer&&n->core.isoch.done)return 1;
#endif
    if((transport_pending()||halt_pending(0)))return 1;
    return 0;
}
uint64_t a733_usb2_host_deadline(struct a733_usb2_native *n)
{
    if(!n||n->self!=n||n->failed)return 0;
    uint64_t now;
    if(n->core_started){if(!owner()||n!=host||n->core.ops.now(n->core.context,&now)!=1)return 0;}
    else if(!n->core_ops.now||n->core_ops.now(n,&now)!=1)return 0;
    /* Before the attachment there is nothing to poll: the provider notifies the owner when it publishes or fails. */
    if(!n->core_started&&a733_usb2_platform_attaching(&n->platform))return A733_USB2_NO_DEADLINE;
    if(!n->core_started||!n->stack_started){
        uint64_t retry=now>UINT64_MAX-50?UINT64_MAX:now+50;
        return retry;
    }
    if(n!=host||!owner())return 0;
    uint64_t next=a733_xhci_next_deadline(&n->core);if(!next)return 0;
#define EARLIER(d) do{uint64_t value=(d);if(value<next)next=value;}while(0)
    if(!n->core.irq_mode){uint64_t retry=now>UINT64_MAX-50?UINT64_MAX:now+50;EARLIER(retry);}
    if(n->read_device)EARLIER(n->read_deadline);
    EARLIER(halt_next());
    for(unsigned i=0;i<hub_count(n);++i){const struct a733_usb2_hub *h=&n->hubs[i];
        if(h->present&&h->status_deferred&&n->core.devices[h->record-1].hub_configured)EARLIER(h->power_good_deadline);}
    uint32_t ms=a733_tinyusb_next_timeout_ms((uint32_t)(now/1000));
    if(ms!=UINT32_MAX){uint64_t delay=(uint64_t)ms*1000;
        /* TinyUSB timers compare floor milliseconds; wake at their boundary. */
        delay=delay>now%1000?delay-now%1000:0;
        if(delay<=UINT64_MAX-now)EARLIER(now+delay);}
#undef EARLIER
    return next;
}
/* A removed leaf ends its outstanding request without a result or copy. The
 * core has revoked, or is about to revoke, the request's DMA destination. */
static void withdraw_msc(struct a733_usb2_msc *m)
{
    m->attachment=0;
    if(host->read_device==m){
        host->read_device=NULL;host->read_complete=host->bot_recovery=0;host->read_failed=1;
    }
}
/* Clear the adapter state that names a device whose slot teardown started.
 * Descriptor state follows core records that are detaching or unbound; the
 * core clears a record itself only after its Disable Slot completion. Address
 * 0 names no leaf or hub identity, so it clears only descriptor state. */
static void forget(unsigned address)
{
    struct a733_usb2_native *n=host;
    if(address)halt_forget(address);
#if CFG_TUH_AUDIO
    if(address==audio.address)memset(&audio,0,sizeof(audio));
#endif
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i)
        if(!n->core.devices[i].port_ready||n->core.devices[i].detach){
#ifdef SUNSTONE_SYSINFO
            retire_slot(&n->descriptors[i]);
#endif
            struct sunstone_uvc_catalog *video=n->descriptors[i].generic.video;
            if(video){camera_disconnect((uint8_t)video->address);usb_host_free(video);}
            withdraw_msc(&n->descriptors[i].msc);
#ifdef SUNSTONE_USB_CAN
            /* Only the first removal owns this address. A borrowed page
             * can retain the cleared slot after TinyUSB reuses its address. */
            if(n->descriptors[i].generic.ready)gs_usb_disconnect(n->core.devices[i].address);
#endif
#ifdef SUNSTONE_USB_ECM
            if(n->descriptors[i].generic.ready)usb_ecm_disconnect(n->core.devices[i].address);
#endif
            usb_host_free(n->descriptors[i].generic.endpoint);
            memset(&n->descriptors[i],0,sizeof(n->descriptors[i]));
        }
    for(unsigned i=0;i<hub_count(n);++i){
        struct a733_usb2_hub *h=&n->hubs[i];const struct a733_xhci_device *d=h->record?&n->core.devices[h->record-1]:NULL;
        if(h->present&&(!d||!d->port_ready||d->detach))hub_release(h);
    }
    if(n->control_buffer&&n->control_address==address){n->control_buffer=NULL;n->control_bytes=0;}
    mounted_update();
}
uint32_t tusb_time_millis_api(void)
{uint64_t now;if(!clock_now(&now)){lost();return host?(uint32_t)(host->last_now/1000):0;}return (uint32_t)(now/1000);}
unsigned a733_tinyusb_slot_count(void)
{
    return host?a733_xhci_device_count(&host->core):0;
}
int a733_usb2_host_bind(struct a733_usb2_native *n)
{
    if(host||!n||n->self!=n||!n->core_started||!n->core.self||n->core.ops.current(n->core.context)!=1)return 0;
    host=n;uint64_t now;if(!clock_now(&now)){lost();return 0;}
    n->transport.generation=n->core.generation;
    const tusb_rhport_init_t init={.role=TUSB_ROLE_HOST,.speed=n->core.require_ss?TUSB_SPEED_SUPER:TUSB_SPEED_HIGH};
    if(!tusb_init(0,&init)){lost();return 0;}return 1;
}
/* Once the core has read MaxSlots and created its records, size the
 * adapter's cached storage before hardware starts or classes attach. */
static int prepare_device_tables(struct a733_usb2_native *n)
{
    const unsigned count=a733_xhci_device_count(&n->core);
    struct a733_usb2_hub *hubs=usb_host_zalloc(count*sizeof(*hubs));
    struct a733_usb2_descriptor *descriptors=usb_host_zalloc(count*sizeof(*descriptors));
    generic_hid=usb_host_zalloc(CFG_TUH_HID*sizeof(*generic_hid));
    if(!hubs||!descriptors||!generic_hid){
        usb_host_free(hubs);usb_host_free(descriptors);usb_host_free(generic_hid);generic_hid=NULL;
        return 0;
    }
    n->hubs=hubs;n->descriptors=descriptors;
    return 1;
}
int a733_usb2_host_poll(struct a733_usb2_native *n)
{
    uint64_t now;if(n!=host||!clock_now(&now)){lost();return -1;}
    if(!root_power_fits(n)||(host->read_device&&now>=host->read_deadline)){lost();return -1;}
    for(unsigned i=0;i<hub_count(host);++i){
        struct a733_usb2_hub *h=&host->hubs[i];
        if(h->present&&h->status_deferred&&now>=h->power_good_deadline&&host->core.devices[h->record-1].hub_configured){
            if(!a733_xhci_transfer(&host->core,h->address,h->endpoint,h->status_buffer,h->status_bytes,
               A733_USB2_NO_DEADLINE)){
                lost();return -1;
            }
            h->status_deferred=0;
            halt_submitted(h->address,h->endpoint,h->status_buffer,h->status_bytes,0);
        }
    }
    enum a733_xhci_result r=a733_xhci_poll(&host->core);
    if(r==A733_XHCI_RETAINED||r==A733_XHCI_INVALID){lost();return -1;}
    if(!n->hubs&&n->core.dcbaa&&!prepare_device_tables(n)){lost();return -1;}
    /* Notice validation records metadata only. Apply it after core callbacks
     * return, before the queued TinyUSB completion can issue another request. */
    for(unsigned i=0;i<hub_count(host);++i){
        struct a733_usb2_hub *h=&host->hubs[i];
        if(!host->failed&&h->mark_pending){
            if(!a733_xhci_mark_hub(&host->core,h->mark_address))lost();
            h->mark_pending=0;
        }
        if(!host->failed&&h->configure_pending){
            if(!a733_xhci_hub_configure(&host->core,h->address,h->ports,h->ttt,h->alt_selected))lost();
            h->configure_pending=0;
        }
    }
    if(!host->failed&&r!=A733_XHCI_BUSY){tuh_task_ext(0,false);if(!host->failed)bot_recovery_poll();}
    if(!host->failed){transport_cancels_run();halt_run();transport_completions();transport_retire();camera_poll();
#ifdef SUNSTONE_USB_CAN
        if(!host->failed)gs_usb_poll(&host->transport);
#endif
#if CFG_TUH_AUDIO
        if(!host->failed)audio_poll();
#endif
        if(!host->failed&&a733_xhci_isoch_top_up(&host->core)<0){lost();return -1;}}
    if(host->failed)a733_xhci_lost(&host->core);
    return host->failed?-1:host->mounted?1:0;
}
/* BOT command/data/status ownership is checked before the TinyUSB class sees
 * an event. Its pinned MSC implementation does not itself verify CSW identity.
 * Only read-only SCSI commands needed by enumeration and READ10 are admitted. */
static int bot_submit(unsigned address,unsigned ep,uint8_t *buffer,unsigned bytes)
{
    struct a733_usb2_msc *m=msc_at(address);
    if(!m||m->stage||(host->read_device==m&&host->bot_recovery))return 0;
    if(!m->phase){
        if((ep&128)||bytes!=31||!buffer||le32(buffer)!=UINT32_C(0x43425355)||buffer[13]>=m->luns||
            (buffer[12]&127)||buffer[14]>16||!buffer[14])return 0;
        unsigned op=buffer[15],length=le32(buffer+8),cdb=buffer[14];
        if((length&&buffer[12]!=128)||length>A733_XHCI_TRANSFER_BYTES)return 0;
        if(!((op==0&&length==0&&cdb==6)||(op==3&&length==18&&cdb==6)||
            (op==0x12&&length==36&&cdb==6)||(op==0x25&&length==8&&cdb==10)||
            (op==0x28&&length==host->read_bytes&&cdb==10&&host->read_device==m&&buffer[13]==host->read_lun)))return 0;
        m->tag=le32(buffer+4);m->total=length;m->received=0;m->opcode=op;m->stage=1;
    }else if(m->phase==1){if(!(ep&128)||bytes!=m->total||!buffer)return 0;m->stage=2;}
    else if(m->phase==2){if(!(ep&128)||bytes!=13||!buffer)return 0;m->stage=3;}
    else return 0;
    m->endpoint=ep;m->requested=bytes;m->buffer=buffer;return 1;
}
static int bot_complete(const struct a733_xhci_notice *e)
{
    struct a733_usb2_msc *m=msc_at(e->address);
    if(!m||!m->stage||e->endpoint!=m->endpoint||e->bytes>m->requested)return 0;
    if(e->result){
        if(e->result!=1||e->bytes||host->bot_recovery||host->bot_retried||
           host->read_device!=m||host->read_complete||m->opcode!=0x28||m->total!=host->read_bytes)return 0;
        host->bot_retried=1;host->bot_recovery=1;m->buffer=NULL;return 1;
    }
    if(m->stage==1){if(e->bytes!=31)return 0;m->phase=m->total?1:2;}
    else if(m->stage==2){m->received=e->bytes;m->phase=2;}
    else {
        const uint8_t *p=m->buffer;
        if(e->bytes!=13||le32(p)!=UINT32_C(0x53425355)||le32(p+4)!=m->tag||
            le32(p+8)!=m->total-m->received||p[12]>1)return 0;
        if(!p[12]&&m->received!=m->total)return 0;
        m->status=p[12];m->phase=0;
    }
    m->stage=0;m->buffer=NULL;return 1;
}
/* The pinned MSC class preserves its CBW and callback while this adapter
 * restores the transport. No transfer from the failed command reaches a client. */
extern bool a733_tinyusb_msc_retry(uint8_t address);
static void bot_control_done(tuh_xfer_t *xfer)
{
    /* Pinned TinyUSB falls through SETUP to DATA for wLength=0 and reports
     * the eight SETUP bytes as actual_len. The core verified zero STATUS bytes. */
    if(!owner()||!host->read_device||xfer->daddr!=host->read_device->address||xfer->result!=XFER_RESULT_SUCCESS||
       xfer->actual_len!=8){lost();return;}
    unsigned phase=host->bot_recovery;
    if(phase==2){host->bot_recovery=3;return;}
    if(phase!=4&&phase!=6){lost();return;}
    unsigned ep=phase==4?host->read_device->in:host->read_device->out;
    if(!a733_xhci_clear_bulk(&host->core,host->read_device->address,ep,host->read_deadline)){lost();return;}
    host->bot_recovery=phase+1;
}
static bool bot_control(unsigned phase)
{
    tusb_control_request_t request={.bmRequestType=phase==2?0x21:0x02,
        .bRequest=phase==2?0xff:1,.wIndex=phase==2?0:phase==4?host->read_device->in:host->read_device->out};
    tuh_xfer_t xfer={.daddr=host->read_device->address,.setup=&request,
        .complete_cb=bot_control_done};
    host->bot_recovery=phase;
    if(!tuh_control_xfer(&xfer)){lost();return false;}return true;
}
bool a733_tinyusb_bot_recover(uint8_t address)
{
    if(!owner()||!host->read_device||address!=host->read_device->address||host->bot_recovery!=1){lost();return false;}
    return bot_control(2);
}
static void bot_recovery_poll(void)
{
    unsigned phase=host->bot_recovery;if(phase!=3&&phase!=5&&phase!=7)return;
    unsigned index=descriptor_index(host->read_device->address);
    if(index>=a733_xhci_device_count(&host->core)){lost();return;}
    if(host->core.devices[index].recovering)return;
    if(phase==3){(void)bot_control(4);return;}
    if(phase==5){(void)bot_control(6);return;}
    struct a733_usb2_msc *m=host->read_device;
    host->bot_recovery=m->stage=m->phase=m->received=m->status=0;
    /* A failed CSW can follow a complete private data copy. Discard it before
     * retry, and require another full validated READ10 before publication. */
    memset(host->read_data,0,host->read_bytes);
    if(!a733_tinyusb_msc_retry((uint8_t)host->read_device->address))lost();
}
static unsigned le16(const uint8_t *p){return p[0]|(unsigned)p[1]<<8;}
static int ss_bos(struct a733_usb2_ss *ssdata,const uint8_t *p,unsigned bytes)
{
    if(bytes<5||p[0]!=5||p[1]!=15||le16(p+2)<15||le16(p+2)>sizeof(ssdata->ss_bos)||!p[4])return 0;
    if(bytes==5){if(ssdata->ss_control)return 0;memcpy(ssdata->ss_bos_prefix,p,5);ssdata->ss_bos_bytes=le16(p+2);ssdata->ss_control=1;return 1;}
    if(ssdata->ss_control!=1||bytes!=ssdata->ss_bos_bytes||memcmp(ssdata->ss_bos_prefix,p,5))return 0;
    unsigned count=0,seen=0;
    for(unsigned at=5;at<bytes;){
        if(bytes-at<3||p[at]<3||p[at]>bytes-at||p[at+1]!=16)return 0;
        const uint8_t *c=p+at;
        if(c[2]==3){
            if(seen++||c[0]!=10||(c[3]&~2u)||!(le16(c+4)&8)||le16(c+4)&~15u||
               c[6]>3||!(le16(c+4)&(1u<<c[6]))||c[7]>10||le16(c+8)>2047)return 0;
            ssdata->ss_u1=c[7];ssdata->ss_u2=le16(c+8);
        }else if(c[2]==2){if(c[0]!=7||(le32(c+3)&1))return 0;}
        else if(c[2]==4&&c[0]!=20)return 0;
        ++count;at+=c[0];
    }
    if(seen!=1||count!=p[4])return 0;
    memcpy(ssdata->ss_bos,p,bytes);ssdata->ss_control=2;return 1;
}
bool a733_tinyusb_ss_direct(uint8_t address)
{
    unsigned i=descriptor_index(address);
    return owner()&&i<a733_xhci_device_count(&host->core)&&!host->core.devices[i].parent;
}
bool a733_tinyusb_ss_enumerate(uint8_t address,unsigned stage,uint8_t *buffer,tuh_xfer_cb_t callback,uintptr_t next)
{
    struct a733_usb2_ss *ssdata=ss_state(address);
    if(!ssdata||!owner()||a733_xhci_device_speed(&host->core,address)!=4||!address||!buffer||stage!=ssdata->ss_control||stage>3||
       host->core.ops.outside(host->core.context,buffer,256)!=1){lost();return false;}
    tusb_control_request_t request={0};request.bRequest=stage<2?6:stage==2?49:48;
    request.bmRequestType=stage<2?0x80:0;const struct a733_usb2_hub *parent=parent_hub(descriptor_index(address));
    request.wValue=stage<2?0x0f00:stage==2?(parent?80+parent->delay_ns:40):0;
    request.wLength=stage==0?5:stage==1?(uint16_t)ssdata->ss_bos_bytes:stage==3?6:0;
    if(stage==3){
        unsigned u1=ssdata->ss_u1>host->core.root_u1?ssdata->ss_u1:host->core.root_u1;
        unsigned u2=ssdata->ss_u2>host->core.root_u2?ssdata->ss_u2:host->core.root_u2;
        if(!u1)u1=1;if(!u2)u2=1;
        ssdata->ss_sel[0]=ssdata->ss_sel[1]=(uint8_t)u1;
        ssdata->ss_sel[2]=ssdata->ss_sel[4]=(uint8_t)u2;ssdata->ss_sel[3]=ssdata->ss_sel[5]=(uint8_t)(u2>>8);
        memcpy(buffer,ssdata->ss_sel,6);
    }
    ssdata->ss_request=stage;
    tuh_xfer_t xfer={.daddr=address,.ep_addr=0,.setup=&request,.buffer=request.wLength?buffer:NULL,.complete_cb=callback,.user_data=next};
    return tuh_control_xfer(&xfer);
}
static int control_response(const struct a733_xhci_notice *e)
{
    struct a733_usb2_native *n=host;
    if(n->control_device>=a733_xhci_device_count(&n->core)||e->address!=n->control_address)return 0;
    struct a733_usb2_descriptor *desc=&n->descriptors[n->control_device];
    struct a733_xhci_device *device=&n->core.devices[n->control_device];
    struct a733_usb2_hub *hub=hub_record(n->control_device);
    struct a733_usb2_ss *ssdata=&desc->ss;
    const uint8_t *p=n->control_buffer,*s=n->control_setup;unsigned bytes=n->control_bytes;
    if(e->result==2){
        /* A stage ended by a transaction error: the core has reset EP0 and moved its dequeue pointer past the TD.
         * TinyUSB sends the request again (USBH_CONTROL_RETRY_MAX) or completes it FAILED for its caller. */
        if((e->endpoint&15)||device->control_stage||device->endpoints[0].pending)return 0;
        n->control_buffer=NULL;n->control_bytes=0;return 1;
    }
    if(e->result==1&&desc->generic.ready){
        if((e->endpoint&15)||device->control_stage||device->endpoints[0].pending)return 0;
        n->control_buffer=NULL;n->control_bytes=0;return 1;
    }
    if(e->result==1){
        /* TinyUSB invokes the class fallback immediately on STALLED, without
         * hcd_edpt_clear_stall. The core has already completed Reset Endpoint
         * and Set TR Dequeue; the old stage/caller can now be forgotten. */
        static const uint8_t max_lun[8]={0xa1,0xfe,0,0,0,0,1,0};
        if((e->endpoint&15)||e->bytes||desc->kind!=A733_USB2_DEVICE_MSC||
           e->address!=desc->msc.address||memcmp(s,max_lun,8)||
           device->control_stage||device->endpoints[0].pending||
           device->endpoints[0].pending_trb||device->endpoints[0].caller)return 0;
        desc->msc.luns=1;n->control_buffer=NULL;n->control_bytes=0;return 1;
    }
    if(e->result)return 0;
    if(!p){
        if(device->speed==4&&device->control_stage==0&&e->bytes==0&&e->endpoint==128){
            if(s[1]==49){if(ssdata->ss_control!=2||ssdata->ss_request!=2)return 0;ssdata->ss_control=3;if(device->parent)ssdata->ss_ready=1;}
            if(s[1]==48){if(ssdata->ss_control!=3||ssdata->ss_request!=3)return 0;ssdata->ss_control=4;ssdata->ss_ready=1;}
        }
        if(device->control_stage==0&&e->bytes==0&&e->endpoint==128&&desc->kind==A733_USB2_DEVICE_HUB&&hub){
            uint64_t now;
            if(s[0]==1&&s[1]==11&&le16(s+2)==1)hub->alt_selected=1;
            if(s[0]==0x20&&s[1]==12&&device->speed==4)hub->depth_set=1;
            if(s[0]==0x23&&s[1]==3&&device->speed==4){
                if(le16(s+2)==23)hub->u1_disabled|=1u<<le16(s+4);
                if(le16(s+2)==24)hub->u2_disabled|=1u<<le16(s+4);
            }
            if(s[0]==0x23&&s[1]==3&&le16(s+2)==8){
                if(device->speed==4&&(!hub->depth_set||!(hub->u1_disabled&(1u<<le16(s+4)))||
                   !(hub->u2_disabled&(1u<<le16(s+4)))))return 0;
                unsigned port=le16(s+4);if(!port||port>hub->ports||!clock_now(&now))return 0;
                uint8_t *powered=hub->port_bits+hub_bitmap_bytes(hub->ports);
                if(!hub_bit(powered,port)){hub_set(powered,port);++hub->powered_ports;}
                if(hub->powered_ports==hub->ports){
                    uint64_t delay=(uint64_t)hub->power_good_2ms*2000;
                    if(delay)++delay; /* Guard floor-us sampling of a positive hold. */
                    if(!a733_deadline_after(now,delay,&hub->power_good_deadline))return 0;
                }
            }
        }
        return 1;
    }
    /* After mount a generic device's class may also read a string descriptor (the serial class reads the serial number).
     * The device returns at most wLength bytes and ends short at the descriptor's own length, so the completion may be
     * short; the class reads the length from the descriptor. */
    const int string=s[0]==0x80&&s[1]==6&&s[3]==3;
    if((desc->generic.ready&&((s[0]&0x60)||s[0]==0x81))||string){
        if(e->endpoint!=128||e->bytes>bytes||bytes!=le16(s+6))return 0;
        /* The pinned HID host mounts with wLength rather than actual_len.
         * A short report descriptor would include stale enumeration bytes. */
        if(s[0]==0x81&&s[1]==6&&s[3]==0x22&&e->bytes!=bytes)return 0;
        n->control_buffer=NULL;n->control_bytes=0;return 1;
    }
    if(e->endpoint!=128||e->result||e->bytes!=bytes||bytes!=le16(s+6))return 0;
    n->control_buffer=NULL;n->control_bytes=0;
    if(device->speed==4&&s[0]==0x80&&s[1]==6&&s[3]==15)return ss_bos(ssdata,p,bytes);
    if(desc->kind==A733_USB2_DEVICE_HUB){
        if(!hub)return 0;
        if(s[0]==0xa0&&s[1]==6&&le16(s+2)==0x2a00){
            unsigned chars=bytes>=5?le16(p+3):0,rem=bytes==12?le16(p+10):0;
            if(device->speed!=4||bytes!=12||p[0]!=12||p[1]!=0x2a||!p[2]||p[2]>15||
               chars&~31u||(chars&3)>1||((chars>>3)&3)>1||p[7]>10||le16(p+8)>400||
               rem&~((2u<<p[2])-2))return 0;
            if(hub_bitmap_bytes(p[2])>hub->packet||!hub_allocate_ports(hub,p[2],NULL))return 0;
            hub->ttt=0;hub->power_good_2ms=p[5];
            hub->hdr_latency=p[7];hub->delay_ns=le16(p+8);hub->configure_pending=1;return 1;
        }
        if(s[0]==0xa0&&s[1]==6&&le16(s+2)==0x2900){
            unsigned chars=bytes>=5?le16(p+3):0,bitmap=hub_bitmap_bytes(p[2]),total=7+2*bitmap;
            if(p[0]!=total||p[1]!=0x29||!p[2]||chars&~255u||(chars&3)>1||((chars>>3)&3)>1||
               bitmap>hub->packet||(p[7]&1))return 0;
            if(hub->protocol==2&&!hub->alt_selected)return 0;
            if(bytes==sizeof(hub->descriptor_prefix)&&bytes<total&&!hub->descriptor_bytes){
                memcpy(hub->descriptor_prefix,p,bytes);hub->descriptor_bytes=(uint8_t)total;return 1;
            }
            if(bytes!=total||(hub->descriptor_bytes&&memcmp(hub->descriptor_prefix,p,sizeof(hub->descriptor_prefix)))||
               (p[7+bitmap-1]&~((2u<<(p[2]%8))-1)))return 0;
            for(unsigned i=0;i<bitmap;++i)if(p[7+bitmap+i]!=UINT8_MAX)return 0;
            if(!hub_allocate_ports(hub,p[2],p+7))return 0;
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
            /* Keep bHubContrCurrent for the inventory even when one read returned the full descriptor. */
            hub->descriptor_prefix[6]=p[6];
#endif
            /* bHubContrCurrent and bMaxPower overlap. Reserve the larger
             * and a unit load for every external socket, occupied or not. */
            if(hub->reserved_ma<p[6])hub->reserved_ma=p[6];
            /* A source override can leave no declared draw. Reserve a
             * controller unit in that case rather than assuming zero. */
            if(hub->bus_powered&&!hub->reserved_ma)hub->reserved_ma=100;
            for(unsigned port=1;port<=hub->ports;++port)
                if(!hub_bit(p+7,port))hub->reserved_ma+=100;
            hub->ttt=(chars>>5)&3;hub->power_good_2ms=p[5];
            hub->configure_pending=1;return 1;
        }
        if(s[1]==0&&s[0]==0x80){
            if(bytes!=2||(le16(p)&~3u))return 0;
            const uint8_t *cfg=desc->configuration_prefix;
            /* Table 11-12: a bus-only hub's status bit has no meaning.
             * A dual-supply hub can run without local power. */
            if((cfg[7]&0x40)&&!(p[0]&1)){
                if(device->speed==4||!cfg[8])return 0;
                hub->bus_powered=1;
            }
            if(hub->bus_powered){
                const struct a733_usb2_hub *parent=parent_hub(n->control_device);
                if(!n->bus_powered_hubs||(parent&&parent->bus_powered)||hub->reserved_ma>hub_supply(hub))return 0;
            }
            hub->device_power=1;return 1;
        }
        if(s[1]==0&&s[0]==0xa0){
            /* Local Power Source describes a local supply, which a
             * bus-powered hub does not have; over-current must be clear. */
            if(bytes!=4||!hub->device_power||(p[0]&~(hub->bus_powered?1u:0u))||p[1]||p[3]||(p[2]&~1u))return 0;
            hub->local_power=1;return 1;
        }
        if(s[1]==0&&s[0]==0xa3){
            unsigned port=le16(s+4),status=bytes==4?le16(p):0,changes=bytes==4?le16(p+2):0;
            if(device->speed==4){
                if(bytes!=4||!port||port>hub->ports||!hub->depth_set||status&~0x3f3u||
                   changes&~17u||!(status&512u)||
                   ((status&2u)?(status&0x1e0u):((status&0x1e0u)!=0&&(status&0x1e0u)!=160&&(status&0x1e0u)!=224&&(status&0x1e0u)!=288))||
                   (status&2u&&status&16u))return 0;
            }else if(bytes!=4||!port||port>hub->ports||status&~0x1f1fu||changes&~31u||
               status&(8u|4u|2048u)||changes&8u||!(status&256u)||
               (status&1536u)==1536u)return 0;
            uint8_t *connected=hub->port_bits+2*hub_bitmap_bytes(hub->ports);
            if(status&1){
                if(!hub_bit(connected,port)){
                    hub_set(connected,port);++hub->connected_ports;hub->selected_port=port;
                }else if(device->speed==3&&(changes&3u)&&!(status&(2u|16u))){
                    /* A quick replug or a port error can leave a connected
                     * USB2 port disabled. TinyUSB retires the old child before
                     * resetting the port (USB 2.0 section 11.24.2.7.2). */
                    return 1;
                }
            }else if(hub_bit(connected,port)){
                /* Only a reported disconnect of a disabled port removes the
                 * child: TinyUSB then closes it and the core disables its slot. */
                if(!(changes&1)||(status&2))return 0;
                hub_clear(connected,port);--hub->connected_ports;return 1;
            }
            for(unsigned j=1;j<a733_xhci_device_count(&n->core);++j)
                if(n->core.devices[j].parent==device->slot&&n->core.devices[j].parent_port==port&&n->core.devices[j].zero_retired&&
                   !n->core.devices[j].detach&&(!(status&2)||(changes&2)))return 0;
            return 1;
        }
    }
    if(s[0]==0xa1&&s[1]==0xfe){
        if(desc->kind!=A733_USB2_DEVICE_MSC||bytes!=1||p[0]>15)return 0; /* BOT 1.0 section 3.2. */
        desc->msc.luns=(unsigned)p[0]+1;return 1;
    }
    if(s[0]!=0x80||s[1]!=6||bytes<2||p[1]!=s[3])return 0;
    if(s[3]==1){
        if(bytes!=8&&bytes!=18)return 0;
        unsigned speed=device->speed,is_hub=p[4]==9;
        /* A nested hub is a USB2 high-speed hub below another high-speed hub,
         * admitted while its tier stays within the configured hub_tiers. */
        unsigned nested=n->control_device&&device->tier>=1&&device->tier<n->hub_tiers&&
            device->tier<A733_XHCI_HUB_TIERS&&speed==3&&(p[6]==1||p[6]==2);
        if(!n->control_device&&n->platform.config.topology_mode&&
           is_hub!=(n->platform.config.topology_mode==2))return 0;
        /* The negotiated speed fixes the link and EP0 format. USB 3.x
         * device revisions can all describe a 5 Gb/s SuperSpeed device. */
        if(speed==4&&(p[3]!=3||(p[2]>>4)>9||(p[2]&15)>9||p[7]!=9))return 0;
        if(p[0]!=18||(is_hub&&!nested&&(n->control_device||(speed==4?p[6]!=3:(speed!=3||(p[6]!=1&&p[6]!=2)))))||
           (speed==2&&p[7]!=8)||(speed==3&&p[7]!=64)||
           (speed==1&&p[7]!=8&&p[7]!=16&&p[7]!=32&&p[7]!=64))return 0;
        if(bytes==8){
            if(desc->device_probe)return 0;memcpy(desc->device_prefix,p,8);desc->device_probe=1;
            if(is_hub){
                for(unsigned i=0;!hub&&i<hub_count(n);++i)if(!n->hubs[i].present)hub=&n->hubs[i];
                if(!hub)return 0;
                *hub=(struct a733_usb2_hub){.present=1,.record=n->control_device+1,.protocol=p[6],
                    .mark_pending=1,.mark_address=e->address};
                desc->kind=A733_USB2_DEVICE_HUB;
            }
            return 1;
        }
        if(!desc->device_probe||memcmp(desc->device_prefix,p,8)||!p[17]||(is_hub&&p[17]!=1))return 0;
        if(is_hub){
            if(!hub)return 0;
            hub->address=e->address;
            /* This hub reports self power even on an upstream-only supply.
             * Override only the source. Its descriptors still define the ports. */
            hub->bus_powered=speed==3&&le16(p+8)==0x17ef&&le16(p+10)==0x103a;
        }
#ifdef SUNSTONE_SYSINFO
        if(os_obs_usb_attach)os_obs_usb_attach(&desc->observation,n->core.usb2_port,device->route,p[4],le16(p+8),le16(p+10));
#endif
        return 1;
    }
    if(s[3]==2){
        unsigned total=bytes>=4?le16(p+2):0,is_hub=desc->kind==A733_USB2_DEVICE_HUB,ss=device->speed==4;
        if(bytes<9||p[0]!=9||!p[4]||p[4]>32||p[5]!=1||!(p[7]&128)||(p[7]&31)||
           total<9||total>CFG_TUH_ENUMERATION_BUFSIZE)return 0;
        if(ss&&(!ssdata->ss_ready||(p[8]*8u>900u||p[8]*8u>n->platform.typec->config.source_ma)))return 0;
        if(!ss&&!usb2_power_fits(n->control_device,p[8]*2u)){
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
            void os_usb_power_refused(unsigned port,uint8_t max_power);
            if(device->parent&&device->parent==n->core.devices[0].slot)
                os_usb_power_refused(device->parent_port,p[8]);
#endif
            return 0;
        }
        if(is_hub){
            if(!hub||p[4]!=1||total!=(ss?31u:hub->protocol==2?41u:25u))return 0;
            if(!(p[7]&0x40)){
                if(!p[8])return 0; /* Table 11-12 forbids a zero bus-only declaration. */
                hub->bus_powered=1;
            }
            if(hub->bus_powered&&(ss||!n->bus_powered_hubs))return 0;
        }
        if(bytes==9){if(desc->configuration_probe)return 0;memcpy(desc->configuration_prefix,p,9);desc->configuration_probe=1;return 1;}
        if(bytes!=total||!desc->configuration_probe||memcmp(desc->configuration_prefix,p,9))return 0;
        if(!is_hub){
            if(generic_configuration(&desc->generic,p,bytes)){
                if(desc->generic.video)desc->generic.video->address=e->address;
                return 1;
            }
            if(p[4]!=1||total!=(ss?44u:32u))return 0;
        }
        if(p[9]!=9||p[10]!=4||p[11]||p[12])return 0;
        if(is_hub){
            hub->reserved_ma=p[8]*2u;
            for(unsigned alt=0;alt<(hub->protocol==2?2u:1u);++alt){
                unsigned at=9+16*alt;const uint8_t *q=p+at;
                if(q[0]!=9||q[1]!=4||q[2]||q[3]!=alt||q[4]!=1||q[5]!=9||q[6]||q[7]!=(ss?0u:alt+1)||
                   q[9]!=7||q[10]!=5||q[11]&~0x8fu||!(q[11]&128)||!(q[11]&15)||q[12]!=3||
                   !le16(q+13)||le16(q+13)>64||!q[15]||q[15]>16)return 0;
                if(!alt){hub->endpoint=q[11];hub->packet=le16(q+13);hub->interval=q[15];}
                else if(q[11]!=hub->endpoint||le16(q+13)!=hub->packet||q[15]!=hub->interval)return 0;
            }
            if(ss&&(p[25]!=6||p[26]!=0x30||p[27]||p[28]||le16(p+29)!=hub->packet))return 0;
            return 1;
        }
        if(p[13]!=2||p[14]!=8||p[15]!=6||p[16]!=0x50)return 0;
        unsigned dirs=0,seen=0;
        for(unsigned at=18;at<total;at+=ss?13:7){unsigned ep=p[at+2];
            if(p[at]!=7||p[at+1]!=5||(ep&0x70)||!(ep&15)||p[at+3]!=2||!a733_xhci_bulk_packet(device->speed,le16(p+at+4)))return 0;
            if(ss){const uint8_t *c=p+at+7;if(c[0]!=6||c[1]!=0x30||c[2]>15||c[3]>16||le16(c+4))return 0;ssdata->ss_burst[!!(ep&128)]=c[2];}
            if(ep&128)desc->msc.in=ep;else desc->msc.out=ep;
            unsigned bit=1u<<((ep&15)+((ep&128)?16:0));if(seen&bit)return 0;seen|=bit;dirs|=(ep&128)?2:1;}
        if(dirs!=3||desc->msc.address)return 0;
        desc->msc.address=e->address;desc->kind=A733_USB2_DEVICE_MSC;return 1;
    }
    if(s[3]==3){
        if(p[0]<2||(p[0]&1)||(!s[2]&&p[0]<4))return 0;
        if(bytes==2){desc->string_bytes=p[0];desc->string_id=s[2];desc->string_language=le16(s+4);return 1;}
        return bytes==p[0]&&bytes==desc->string_bytes&&s[2]==desc->string_id&&le16(s+4)==desc->string_language&&
            (s[2]||bytes>=4);
    }
    return 0;
}
/* Hand a transfer's completion to its owner: a direct transport request, a hub, the HID or BOT owner, or TinyUSB. */
static void transfer_deliver(struct a733_usb2_native *n,const struct a733_xhci_notice *event)
{
    if(transport_notice(event))return;
    if(event->endpoint&15){
        struct a733_usb2_hub *h=hub_at(event->address);
        if(h){
            if(event->endpoint!=h->endpoint||!h->status_requested||h->status_deferred||
               !h->status_buffer||event->result||event->bytes!=h->status_bytes||
               (h->status_buffer[h->status_bytes-1]&~((2u<<(h->ports%8))-1))){delivery_lost();return;}
            h->status_requested=0;h->status_buffer=NULL;
        }else if(!generic_at(event->address)&&!bot_complete(event)){delivery_lost();return;}
    }else{
        struct a733_usb2_descriptor *one=event->address==n->control_address?enumerating(n->control_device):NULL;
        const int accepted=control_response(event);
        if(!accepted&&!one){
            if(!n->control_refused&&n->control_device<a733_xhci_device_count(&n->core)){
                const struct a733_xhci_device *d=&n->core.devices[n->control_device];
                n->control_refused=UINT32_C(0x80000000)|(event->result&3u)|(event->endpoint&15u)<<2|
                    !!n->descriptors[n->control_device].generic.ready<<6|(d->control_stage&3u)<<7|(d->endpoints[0].pending&7u)<<9|
                    (uint32_t)n->control_setup[1]<<12|(uint32_t)n->control_setup[2]<<20;
            }else if(!n->control_refused)n->control_refused=UINT32_C(0xc0000000)|(event->result&3u)|(event->endpoint&15u)<<2;
            delivery_lost();return;
        }
        if(!accepted){
            n->control_buffer=NULL;n->control_bytes=0;
            if(!event->result)one->declined=1;
        }
        /* A request whose data the host declined runs to its end on the bus and then counts as failed. */
        if(one&&one->declined&&!event->result&&!n->core.devices[n->control_device].control_stage){
            one->declined=0;
            hcd_event_xfer_complete((uint8_t)event->address,(uint8_t)event->endpoint,0,XFER_RESULT_FAILED,false);return;
        }
    }
    hcd_event_xfer_complete((uint8_t)event->address,(uint8_t)event->endpoint,event->bytes,
        event->result==0?XFER_RESULT_SUCCESS:event->result==1?XFER_RESULT_STALLED:
        event->result==3?XFER_RESULT_TIMEOUT:XFER_RESULT_FAILED,false);
}
void a733_usb2_host_notice(void *cookie,const struct a733_xhci_notice *event)
{
    struct a733_usb2_native *n=cookie;
    if(n!=host||!event||event->generation!=host->core.generation){notice_lost();return;}
    if(event->kind==A733_XHCI_ATTACH){
        /* The core announces a root attachment only with no slot bound, so no
         * device state from an earlier attachment can remain in use. */
        ++n->attach_notices;forget(0);
#ifdef SUNSTONE_USB_ECM
        usb_ecm_deinit();
#endif
        halt_forget(~0u); /* Every device of the earlier attachment is gone. */
        for(unsigned i=0;i<hub_count(n);++i)hub_release(&n->hubs[i]);
        n->control_buffer=NULL;n->control_bytes=0;
        hcd_event_device_attach(0,false);
    }else if(event->kind==A733_XHCI_REMOVE){
        /* Result 0 is an orderly root disconnect: the core is tearing down
         * every slot and has revoked every caller destination. */
        if(event->result){notice_lost();return;}
#ifdef SUNSTONE_SYSINFO
        a733_usb2_host_forget_observations(n);
#endif
        for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i)withdraw_msc(&n->descriptors[i].msc);
        n->control_buffer=NULL;n->control_bytes=0;
#ifdef SUNSTONE_USB_CAN
        gs_usb_deinit();
#endif
#ifdef SUNSTONE_USB_ECM
        usb_ecm_deinit();
#endif
#if CFG_TUH_AUDIO
        /* A packet completion may precede REMOVE in TinyUSB's queue. Keep
         * its identity until hcd_device_close so a late rearm fails locally. */
        audio.buffer=NULL;
#endif
        halt_forget(~0u);
        mounted_update();hcd_event_device_remove(0,false);
    }
    else if(event->kind==A733_XHCI_TRANSFER){
        uint64_t now,d=deadline();
        if(!d||!clock_now(&now)||host->core.ops.live(host->core.context,host->core.generation,d)!=1){notice_lost();return;}
        /* notify() sets core.notifying until the callback returns. Both
         * delivery paths can mark a loss; owner() bars a second notice. */
        if(halt_notice(event))return;
        transfer_deliver(n,event);
    }else notice_lost();
}
bool hcd_init(uint8_t port,const tusb_rhport_init_t *i)
{return owner()&&!port&&i&&i->role==TUSB_ROLE_HOST&&i->speed==(host->core.require_ss?TUSB_SPEED_SUPER:TUSB_SPEED_HIGH);}
bool hcd_deinit(uint8_t port){(void)port;lost();return false;}
bool hcd_configure(uint8_t port,uint32_t id,const void *p){(void)port;(void)id;(void)p;return false;}
void hcd_int_enable(uint8_t port){(void)port;}
void hcd_int_disable(uint8_t port){(void)port;}
void hcd_int_handler(uint8_t port,bool isr){(void)port;(void)isr;lost();}
uint32_t hcd_frame_number(uint8_t port)
{
    uint32_t v;uint64_t d=deadline();
    if(port||!d||!host->core.runtime||host->core.ops.live(host->core.context,host->core.generation,d)!=1||
        host->core.ops.read32(host->core.context,host->core.runtime,&v)!=1)return 0;
    return (v&0x3fff)>>3;
}
bool hcd_port_connect_status(uint8_t port){return owner()&&!port&&a733_xhci_port_connected(&host->core);}
void hcd_port_reset(uint8_t port)
{uint64_t d=deadline();if(port||!d||!a733_xhci_reset_port(&host->core,d))lost();}
void hcd_port_reset_end(uint8_t port){if(port||!owner())lost();}
tusb_speed_t hcd_port_speed_get(uint8_t port)
{return owner()&&!port?(host->core.speed==4?TUSB_SPEED_SUPER:host->core.speed==3?TUSB_SPEED_HIGH:host->core.speed==2?TUSB_SPEED_LOW:host->core.speed==1?TUSB_SPEED_FULL:TUSB_SPEED_INVALID):TUSB_SPEED_INVALID;}
/* TinyUSB closes a device that left, and one whose enumeration it gives up or starts again while it is still plugged
 * in. Both use the core's slot teardown. */
void hcd_device_close(uint8_t port,uint8_t address)
{
    if(!owner()||port){lost();return;}
    if(!address&&a733_xhci_retire_zero(&host->core))return;
    if(!a733_xhci_detach(&host->core,address)){lost();return;}
    forget(address);
    /* Detach revokes bounced caller destinations before freeing report storage.
     * TinyUSB's class-unmount callback runs before hcd_device_close. */
    if(address&&address<=a733_tinyusb_slot_count()){
        for(unsigned i=0;i<CFG_TUH_HID;++i){
            struct sunstone_usb_hid *state=&generic_hid[i];
            if(state->address==address)(void)sunstone_usb_hid_unmount(state,state->generation);
        }
    }
}

bool hcd_edpt_open(uint8_t port,uint8_t address,const tusb_desc_endpoint_t *e)
{
    uint64_t d=deadline();if(port||!e||!d)return false;
    if(!address&&host->hubs[0].present&&host->core.devices[0].zero_retired){
        tuh_bus_info_t bus;const struct a733_usb2_hub *parent;
        if(!tuh_bus_info_get(0,&bus)||bus.rhport||!(parent=hub_at(bus.hub_addr))||
           !hub_connected(parent,bus.hub_port)||
           !a733_xhci_bind_child(&host->core,bus.hub_addr,bus.hub_port,
             bus.speed==TUSB_SPEED_SUPER?4:bus.speed==TUSB_SPEED_HIGH?3:bus.speed==TUSB_SPEED_LOW?2:bus.speed==TUSB_SPEED_FULL?1:0,d)){lost();return false;}
    }
    struct a733_usb2_ss *ssdata=ss_state(address);if(!ssdata)return false;
    unsigned speed=a733_xhci_device_speed(&host->core,address);
    struct a733_usb2_generic *generic=generic_at(address);
    if(generic&&(e->bEndpointAddress&15)){
        const struct a733_usb2_generic_endpoint *found=NULL;
        for(unsigned i=0;i<generic->endpoints;++i){
            const struct a733_usb2_generic_endpoint *q=&generic->endpoint[i];
            if(q->address==e->bEndpointAddress&&q->type==e->bmAttributes.xfer&&
               q->packet==tu_unaligned_read16(&e->wMaxPacketSize)&&q->interval==e->bInterval){found=q;break;}
        }
        if(!found)return false;
        if(e->bmAttributes.xfer==TUSB_XFER_INTERRUPT)return a733_xhci_open_interrupt(&host->core,address,e->bEndpointAddress,tu_edpt_packet_size(e),e->bInterval,d);
        if(e->bmAttributes.xfer==TUSB_XFER_ISOCHRONOUS){
            if(!a733_xhci_open_isoch(&host->core,address,found->address,found->packet,found->interval,d))return false;
#if CFG_TUH_AUDIO
            if(generic->classes[found->interface]==TUSB_CLASS_AUDIO){
                audio.address=address;audio.ep=found->address;audio.bytes=tu_edpt_packet_size(e);
            }
#endif
            return true;
        }
        return a733_xhci_open(&host->core,address,found->address,found->type,found->packet,d);
    }
    if(e->bmAttributes.xfer==TUSB_XFER_ISOCHRONOUS)return false;
    if(e->bmAttributes.xfer==TUSB_XFER_INTERRUPT){
        const struct a733_usb2_hub *hub=hub_at(address);
        if(hub)
            return e->bEndpointAddress==hub->endpoint&&tu_unaligned_read16(&e->wMaxPacketSize)==hub->packet&&
              e->bInterval==hub->interval&&a733_xhci_open_interrupt(&host->core,address,e->bEndpointAddress,hub->packet,e->bInterval,d);
        return false;
    }
    int ok=a733_xhci_open(&host->core,address,e->bEndpointAddress,e->bmAttributes.xfer,tu_edpt_packet_size(e),d);
    if(ok&&speed==4&&(e->bEndpointAddress&15))
        ok=ssdata->ss_ready&&msc_at(address)&&
           a733_xhci_set_burst(&host->core,address,e->bEndpointAddress,ssdata->ss_burst[!!(e->bEndpointAddress&128)]);
    return ok;
}

bool hcd_edpt_close(uint8_t port,uint8_t address,uint8_t ep)
{(void)port;(void)address;(void)ep;lost();return false;}
static unsigned descriptor_index(unsigned address)
{
    if(!address)return host->core.default_device;
    for(unsigned i=0;i<a733_xhci_device_count(&host->core);++i)
        if(host->core.devices[i].address==address&&!host->core.devices[i].detach)return i;
    return A733_XHCI_DEVICES;
}
bool hcd_setup_send(uint8_t port,uint8_t address,const uint8_t setup[8])
{
    uint64_t d=deadline();if(port||!d||!setup||host->control_buffer)return false;
    unsigned di=descriptor_index(address);if(di>=a733_xhci_device_count(&host->core))return false;
    struct a733_usb2_descriptor *desc=&host->descriptors[di];
    struct a733_usb2_hub *hub=hub_record(di);const struct a733_usb2_hub *parent=parent_hub(di);
    struct a733_usb2_ss *ssdata=&desc->ss;
    unsigned speed=host->core.devices[di].speed;
    unsigned iso=parent?80+parent->delay_ns:40;
    unsigned len=le16(setup+6),value=le16(setup+2),index=le16(setup+4);int valid=0;
    if(setup[0]==0x80&&setup[1]==6){
        valid=(setup[3]==1&&!setup[2]&&!index&&(len==8||len==18))||
            (setup[3]==2&&!setup[2]&&!index&&(len==9||(desc->configuration_probe&&len==le16(desc->configuration_prefix+2))))||
            (speed==4&&setup[3]==15&&!setup[2]&&!index&&(len==5||(ssdata->ss_bos_bytes&&len==ssdata->ss_bos_bytes)))||
            (setup[3]==3&&len>=2&&len<=254&&!(len&1));
    }else if(speed==4&&!setup[0]&&!index&&((setup[1]==49&&value==iso&&!len&&ssdata->ss_control==2)||(setup[1]==48&&!value&&len==6&&ssdata->ss_control==3)))valid=1;
    else if(!setup[0]&&!index&&!len)valid=(setup[1]==5&&value&&value<=127)||(setup[1]==9&&value==1&&(speed!=4||ssdata->ss_ready));
    else if(desc->kind==A733_USB2_DEVICE_HUB&&hub&&address==hub->address){
        valid=(setup[0]==1&&setup[1]==11&&!index&&value==1&&!len&&hub->protocol==2&&!hub->alt_selected)||
          (setup[0]==0xa0&&setup[1]==6&&value==(speed==4?0x2a00:0x2900)&&!index&&len==(speed==4?12u:hub->descriptor_bytes?hub->descriptor_bytes:9u)&&!hub->ports)||
          (speed==4&&setup[0]==0x20&&setup[1]==12&&!index&&!value&&!len&&hub->ports&&!hub->depth_set)||
          (setup[0]==0x80&&setup[1]==0&&!value&&!index&&len==2&&hub->ports)||
          (setup[0]==0xa0&&setup[1]==0&&!value&&!index&&len==4&&hub->device_power)||
          (setup[0]==0xa3&&setup[1]==0&&!value&&index&&index<=hub->ports&&len==4&&hub->local_power)||
          (setup[0]==0x23&&index&&index<=hub->ports&&!len&&hub->local_power&&
            ((setup[1]==3&&(value==4||value==8||(speed==4&&hub->depth_set&&(value==23||value==24))))||(setup[1]==1&&value>=16&&value<=20)))||
          (setup[0]==0x20&&setup[1]==1&&!index&&!len&&value==0&&hub->local_power)||
          (setup[0]==2&&setup[1]==1&&!value&&!len&&index==hub->endpoint); /* The halt recovery's clear. */
    }else if(desc->kind==A733_USB2_DEVICE_MSC){
        valid=setup[0]==0xa1&&setup[1]==0xfe&&!value&&!index&&len==1;
        if(host->read_device==&desc->msc&&!value&&!len){
            valid|=host->bot_recovery==2&&setup[0]==0x21&&setup[1]==0xff&&!index;
            valid|=setup[0]==2&&setup[1]==1&&
                ((host->bot_recovery==4&&index==desc->msc.in)||(host->bot_recovery==6&&index==desc->msc.out));
        }
    }
    if(!valid&&desc->generic.ready&&len<=A733_XHCI_TRANSFER_BYTES){
        unsigned recipient=setup[0]&31,type=setup[0]&0x60,endpoint_known=0;
        for(unsigned i=0;i<desc->generic.endpoints;++i)endpoint_known|=desc->generic.endpoint[i].address==index;
        /* CLEAR_FEATURE(ENDPOINT_HALT) to one of its endpoints, from the halt recovery below (USB 2.0 section 9.4.1). */
        valid=(setup[0]==2&&setup[1]==1&&!value&&!len&&endpoint_known&&(index&15))||((type==0x20||type==0x40)&&
            (recipient==0||(recipient==1&&(index&255)<32&&(desc->generic.interfaces&(1u<<(index&255))))||
             (recipient==2&&endpoint_known)))||
            (setup[0]==1&&setup[1]==11&&!len&&index<32&&value<32&&(desc->generic.alternates[index]&(1u<<value)))||
            (setup[0]==0x81&&setup[1]==6&&value==0x2200&&index<32&&desc->generic.classes[index]==3&&len==desc->generic.reports[index]);
    }
    /* The Type-C owner may have published a smaller contract since the
     * poll began. Recheck before SET_CONFIGURATION or PORT_POWER. */
    if(valid&&speed!=4&&((!setup[0]&&setup[1]==9)||(setup[0]==0x23&&setup[1]==3&&value==8))){
        if(!root_power_fits(host)){lost();return false;}
        if(!host->root_ma)return false;
    }
    if(!valid){if(!enumerating(di))lost();return false;}
    if(!a733_xhci_setup(&host->core,address,setup,d))return false;
    host->control_address=address;host->control_device=di;memcpy(host->control_setup,setup,8);return true;
}
#if CFG_TUH_AUDIO
int usb_audio_ready(void)
{
    return a733_xhci_isoch_ready(&host->core,audio.address,audio.ep);
}
/* TinyUSB requests one packet at a time. Only controller pages go on the
 * ring. Complete one request per class dispatch so the next packet cannot
 * overwrite the previous one before TinyUSB takes it. */
static void audio_poll(void)
{
    struct a733_xhci *x=&host->core;
    if(!audio.buffer||!generic_at(audio.address)||tuh_task_event_ready())return;
    while(x->isoch.done){
        const uint8_t *data;unsigned bytes;uint64_t token;
        int got=a733_xhci_isoch_acquire(x,audio.address,audio.ep,&data,&bytes,&token);
        if(got<0){lost();return;}
        if(!got)break;
        if(bytes>audio.bytes){lost();return;}
        /* A later TD in this interrupt may have failed. Deliver the
         * contiguous prefix and keep post-gap packets out of the FIFO. */
        bool deliver=!audio.draining&&audio.losses==x->isoch.acquired_losses;
        if(deliver)memcpy(audio.buffer,data,bytes);
        if(!a733_xhci_isoch_release(x,audio.address,audio.ep,token)){lost();return;}
        if(!deliver)continue;
        audio.buffer=NULL;
        hcd_event_xfer_complete(audio.address,audio.ep,bytes,XFER_RESULT_SUCCESS,false);
        return;
    }
    if(!audio.draining&&audio.losses!=x->isoch.dropped+x->isoch.overruns){
        usb_audio_lost();
        audio.draining=true;
        if(a733_xhci_isoch_pause(x,audio.address,audio.ep)<0)lost();
    }
}

/* Keep the alternate active while the controller finishes scheduled TDs.
 * A queued class completion must reach TinyUSB before its final, software-only
 * IN request can be revoked. The endpoint remains open until slot teardown. */
int usb_audio_drain(void)
{
    if(!owner()||!audio.address)return -1;
    audio.draining=true;
    int r=a733_xhci_isoch_pause(&host->core,audio.address,audio.ep);
    if(r!=1)return r;
    if(usbh_edpt_busy(audio.address,audio.ep)){
        if(!audio.buffer)return 0;
        if(!tuh_edpt_abort_xfer(audio.address,audio.ep))return -1;
    }
    audio.draining=false;
    return 1;
}
#endif
bool hcd_edpt_xfer(uint8_t port,uint8_t address,uint8_t ep,uint8_t *buffer,uint16_t bytes)
{
    uint64_t d=deadline();if(port||!d)return false;
    if(ep&15){
#if CFG_TUH_AUDIO
        if(address==audio.address&&ep==audio.ep){
            if(!generic_at(address)||audio.buffer||!buffer||bytes!=audio.bytes||host->core.ops.outside(host->core.context,buffer,bytes)!=1)return false;
            if(!audio.draining&&!host->core.isoch.requested){
                /* Eight intervals cover 1 ms even at high speed. With this
                 * depth each TD interrupts, including the final drain. */
                if(!a733_xhci_isoch_start_depth(&host->core,address,ep,8))return false;
                audio.losses=host->core.isoch.dropped+host->core.isoch.overruns;
            }
            audio.buffer=buffer;
            return true;
        }
#endif
        struct a733_usb2_hub *hub=hub_at(address);
        if(hub){
            if(ep!=hub->endpoint||bytes!=hub_bitmap_bytes(hub->ports)||buffer!=hub->port_bits||
               hub->status_requested||!hub->local_power||hub->powered_ports!=hub->ports||
               host->core.ops.outside(host->core.context,buffer,bytes)!=1){lost();return false;}
            hub->status_requested=hub->status_deferred=1;hub->status_buffer=buffer;hub->status_bytes=bytes;
            return true;
        }
        if(!generic_at(address)&&!bot_submit(address,ep,buffer,bytes)){lost();return false;}
    }
    if(!generic_at(address)&&a733_xhci_device_speed(&host->core,address)==4&&ep==0&&bytes&&
       (host->control_setup[1]!=48||bytes!=6||!buffer||memcmp(buffer,host->descriptors[host->control_device].ss.ss_sel,6))){lost();return false;}
    int ok=a733_xhci_transfer(&host->core,address,ep,buffer,bytes,d);
    if(!ok&&(ep&15))lost();
    if(ok&&(ep&15)&&generic_at(address))halt_submitted(address,ep,buffer,bytes,0);
    if(ok&&ep==128&&bytes){host->control_buffer=buffer;host->control_bytes=bytes;}
    return ok;
}
bool hcd_edpt_abort_xfer(uint8_t port,uint8_t address,uint8_t ep)
{
    if(!owner()||port)return false;
#if CFG_TUH_AUDIO
    if(audio.address==address&&ep==audio.ep&&audio.draining&&!host->core.isoch.count){
        audio.buffer=NULL;return true;
    }
#endif
    /* TinyUSB completes the aborted control request itself; a data stage's destination is revoked by the core. */
    if(!(ep&15)&&address==host->control_address){host->control_buffer=NULL;host->control_bytes=0;}
    if((ep&15)&&halt_abort(address,ep,0))return true; /* Its transfer is off the ring. */
    return a733_xhci_abort(&host->core,address,ep);
}
/* Generic class clear-halt has no asynchronous completion contract here. The
 * bounded BOT owner calls the core only after each control request completes. */
bool hcd_edpt_clear_stall(uint8_t port,uint8_t address,uint8_t ep)
{(void)port;(void)address;(void)ep;lost();return false;}
bool hcd_dcache_clean(const void *p,uint32_t z){(void)p;(void)z;return owner();}
bool hcd_dcache_invalidate(const void *p,uint32_t z){(void)p;(void)z;return owner();}
bool hcd_dcache_clean_invalidate(const void *p,uint32_t z){(void)p;(void)z;return owner();}
static int unit_info(struct a733_usb2_msc *m,unsigned lun,struct a733_usb2_unit *out)
{
    if(lun>=m->luns)return 0;
    uint32_t blocks=tuh_msc_get_block_count(m->address,lun),bytes=tuh_msc_get_block_size(m->address,lun);
    if(!blocks||!bytes||bytes>A733_XHCI_TRANSFER_BYTES)return 0;
    /* BOT assigns four bits to the LUN. Keep the attachment across reads,
     * independent of device address reuse or changes in enumeration order. */
    if(out)*out=(struct a733_usb2_unit){m->attachment<<4|lun,blocks,bytes,m->address,lun};
    return 1;
}
void tuh_msc_mount_cb(uint8_t address)
{
    struct a733_usb2_msc *m=owner()?msc_at(address):NULL;
    if(!m||m->attachment||m->phase||m->stage||!m->luns||tuh_msc_get_maxlun(address)!=m->luns){lost();return;}
    for(unsigned lun=0;lun<m->luns;++lun)if(unit_info(m,lun,NULL)){
        if(host->msc_generation==UINT64_MAX>>4){lost();return;}
        m->attachment=++host->msc_generation;mounted_update();return;
    }
}
void tuh_msc_umount_cb(uint8_t address)
{
    if(!owner()){lost();return;}
    /* Root teardown can already have marked the entire subtree detached. */
    for(unsigned i=0;i<a733_xhci_device_count(&host->core);++i){
        struct a733_usb2_msc *m=&host->descriptors[i].msc;
        if(m->address==address){withdraw_msc(m);mounted_update();return;}
    }
}
static bool read_complete(uint8_t address,const tuh_msc_complete_data_t *d)
{
    struct a733_usb2_msc *m=owner()?host->read_device:NULL;
    if(!m||address!=m->address||!d||d->user_arg!=(uintptr_t)host||
        d->scsi_data!=host->read_data||d->cbw->lun!=host->read_lun||m->phase||m->stage||m->opcode!=0x28||
        m->received!=host->read_bytes||m->status||d->csw->status){lost();return false;}
    host->read_complete=1;return true;
}
int a733_usb2_unit(struct a733_usb2_native *n,unsigned index,struct a733_usb2_unit *out)
{
    if(n!=host||!owner()||!n->msc_mounted||!out)return 0;
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i){
        struct a733_usb2_msc *m=&n->descriptors[i].msc;
        if(!m->attachment||n->core.devices[i].detach)continue;
        for(unsigned lun=0;lun<m->luns;++lun)if(unit_info(m,lun,index?NULL:out)){
            if(!index)return 1;
            --index;
        }
    }
    return 0;
}
int a733_usb2_read_blocks(struct a733_usb2_native *n,uint64_t id,uint32_t lba,unsigned count,size_t bytes,uint64_t d)
{
    uint64_t now;
    if(n!=host||!clock_now(&now)||!n->msc_mounted||n->read_device||!count||!(id>>4)||d<=now)return 0;
    unsigned lun=id&15;
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i){
        struct a733_usb2_msc *m=&n->descriptors[i].msc;
        if(m->attachment!=(id>>4)||n->core.devices[i].detach)continue;
        struct a733_usb2_unit unit;
        if(!unit_info(m,lun,&unit)||lba>=unit.blocks||count>unit.blocks-lba||
           count>sizeof(n->read_data)/unit.block_bytes||bytes!=count*unit.block_bytes)return 0;
        if(n->core.ops.live(n->core.context,n->core.generation,d)!=1||!a733_xhci_read_recovery(&n->core,m->address))return 0;
        n->read_deadline=d;n->read_device=m;n->bot_retried=n->read_failed=0;n->read_lun=lun;n->read_bytes=bytes;
        if(!tuh_msc_read10(m->address,lun,n->read_data,lba,count,read_complete,(uintptr_t)n)){lost();return 0;}
        return 1;
    }
    return 0;
}
int a733_usb2_read_result(struct a733_usb2_native *n,uint8_t *out,size_t capacity)
{
    uint64_t now;if(n!=host||!clock_now(&now)||n->read_failed)return -1;
    if(!n->read_device||!n->read_complete)return 0;
    if(now>=n->read_deadline){lost();return -1;}
    if(!out||capacity<n->read_bytes||!a733_usb2_platform_outside(&n->platform,out,n->read_bytes))return -1;
    int live=n->core.ops.live(n->core.context,n->core.generation,n->read_deadline);
    if(live<0){lost();return -1;}if(!live)return 0;
    memcpy(out,n->read_data,n->read_bytes);n->read_device=NULL;n->read_complete=0;return 1;
}
void tuh_hid_mount_cb(uint8_t address,uint8_t instance,const uint8_t *descriptor,uint16_t bytes)
{
    if(owner()&&generic_at(address)){
        if(!address||address>a733_tinyusb_slot_count()||instance>=CFG_TUH_HID||hid_generation==UINT64_MAX){lost();return;}
        struct sunstone_usb_hid *state=&generic_hid[instance];
        if(sunstone_usb_hid_mount(state,address,instance,++hid_generation,descriptor,bytes,
            A733_XHCI_TRANSFER_BYTES,input_emit,input_context))
            (void)a733_tinyusb_hid_receive(address,instance,state->input,(uint16_t)state->input_bytes);
        return;
    }
    lost();
}
void tuh_hid_umount_cb(uint8_t address,uint8_t instance)
{
    if(!owner()||!address||address>a733_tinyusb_slot_count()||instance>=CFG_TUH_HID)lost();
}
void tuh_hid_report_received_cb(uint8_t address,uint8_t instance,const uint8_t *report,uint16_t bytes)
{
    if(!owner()){lost();return;}
    if(generic_at(address)&&address&&address<=a733_tinyusb_slot_count()&&instance<CFG_TUH_HID){
        struct sunstone_usb_hid *state=&generic_hid[instance];
        if(!state->mounted||state->address!=address){lost();return;}
        (void)sunstone_usb_hid_report(state,state->generation,report,bytes);
        (void)a733_tinyusb_hid_receive(address,instance,state->input,(uint16_t)state->input_bytes);return;
    }
    lost();
}
enum a733_usb2_device_kind a733_usb2_device_kind(struct a733_usb2_native *n)
{return n==host&&owner()&&n->msc_mounted?A733_USB2_DEVICE_MSC:A733_USB2_DEVICE_NONE;}
struct transport_request {
    unsigned used,address,endpoint,direct,done,result,actual;
    uintptr_t ticket;
    sunstone_usb_complete complete;
    void *context;
    tusb_control_request_t setup;
};
static struct transport_request transport_requests[32];
static uintptr_t transport_ticket;
static int transport_notice(const struct a733_xhci_notice *event)
{
    for(unsigned i=0;i<32;++i){struct transport_request *r=&transport_requests[i];
        if(!r->used||!r->direct||r->address!=event->address||r->endpoint!=event->endpoint)continue;
        if(r->done){lost();return 1;}
        r->result=event->result;r->actual=event->bytes;r->done=1;return 1;
    }
    return 0;
}
static void transport_completions(void)
{
    for(unsigned i=0;i<32;++i){struct transport_request *r=&transport_requests[i];
        if(!r->used||!r->direct||!r->done)continue;
        sunstone_usb_complete complete=r->complete;void *context=r->context;
        unsigned result=r->result,actual=r->actual;r->used=0;
        if(complete)complete(context,result,actual);
    }
}
static void transport_retire(void)
{
    /* CDC RX is submitted by its upstream class, outside transport_requests.
     * Disable Slot (detach 3) proves drain even while application leases keep
     * the record reserved; no missing callback is treated as DMA completion. */
    bool live[128]={0}; /* USB addresses are seven bits, independent of the slot count. */
    for(unsigned j=0;j<a733_xhci_device_count(&host->core);++j){
        const struct a733_xhci_device *d=&host->core.devices[j];
        if(d->slot&&d->detach!=3)live[d->address]=true;
    }
    os_usb_serial_native_quiesce(live);
    for(unsigned i=0;i<32;++i){
        struct transport_request *r=&transport_requests[i];
        if(!r->used||live[r->address])continue;
        sunstone_usb_complete complete=r->complete;void *context=r->context;r->used=0;if(complete)complete(context,2,0);
    }
}

/* Cancels wait for the host step, after TinyUSB has drained its events, so a control request is never between
 * stages when the core sees it. One transfer per endpoint is outstanding, so one cancel per endpoint bounds the list. */
#define TRANSPORT_CANCELS A733_XHCI_DMA_ENDPOINTS
static struct { unsigned used,address,endpoint; } transport_cancels[TRANSPORT_CANCELS];
/* TinyUSB has one active control transfer across all addresses. Its event
 * loop can complete it and start a queued peer before the abort runs. */
static const bool *control_cancel;
static uint8_t control_address;
extern bool a733_tinyusb_control_idle(void);
static bool transport_control_ready(struct sunstone_usb_transport *t,uint8_t address)
{
    if(!owner()||t!=&host->transport||!a733_tinyusb_control_idle())return false;
    /* TinyUSB releases its slot on abort. xHCI still has to stop EP0
     * and advance its dequeue pointer before accepting another setup. */
    unsigned i=descriptor_index(address);
    if(i>=a733_xhci_device_count(&host->core))return false;
    const struct a733_xhci_device *d=&host->core.devices[i];
    /* A late TD can clear pending before the Stop command clears quiet. */
    return !d->control_stage&&!d->endpoints[0].pending&&!d->endpoints[0].quiet;
}
static int transport_cancel(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep,const bool *control_busy)
{
    if(!owner()||t!=&host->transport)return 0;
    if(!ep){
        if(!control_busy||!*control_busy)return 0;
        control_cancel=control_busy;control_address=address;return 1;
    }
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(transport_cancels[i].used&&transport_cancels[i].address==address&&transport_cancels[i].endpoint==ep)return 1;
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(!transport_cancels[i].used){
        transport_cancels[i].used=1;transport_cancels[i].address=address;transport_cancels[i].endpoint=ep;return 1;}
    return 0;
}
/* Owner work the host step must run: queued cancels, an abort to deliver, or direct completions. */
static int transport_pending(void)
{
    if(control_cancel)return 1;
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(transport_cancels[i].used)return 1;
    for(unsigned i=0;i<32;++i)if(transport_requests[i].used&&transport_requests[i].direct&&transport_requests[i].done)return 1;
    return 0;
}
static void transport_cancels_run(void)
{
    if(control_cancel){
        if(*control_cancel)(void)tuh_edpt_abort_xfer(control_address,0);
        control_cancel=NULL;
    }
    for(unsigned i=0;i<TRANSPORT_CANCELS&&!host->failed;++i)if(transport_cancels[i].used){
        transport_cancels[i].used=0;const uint8_t address=(uint8_t)transport_cancels[i].address;
        if(!halt_abort(address,transport_cancels[i].endpoint,1))(void)a733_xhci_cancel(&host->core,address,transport_cancels[i].endpoint);
    }
}

/* Halt recovery for the bulk and interrupt endpoints of generic devices and hubs. A TD that ended by a transaction error, babble
 * or a STALL halts its endpoint; the core resets it and moves past the TD before it reports the error (halted() in
 * a733_xhci.c). Reset Endpoint returns the host's data toggle or sequence number to 0, so the device's must be
 * cleared too before the endpoint carries data again: CLEAR_FEATURE(ENDPOINT_HALT) (USB 2.0 section 9.4.5), as
 * pinned Linux usb_clear_halt does for cdc-acm and usb-serial. The transfer is then submitted again on the caller's
 * behalf, so no class sees an error a device recovers from:
 * - an IN that moved no data is armed again; one that moved data completes with it;
 * - an OUT is sent again from the first byte the device did not take, and completes with the whole count.
 * A device that cannot take the clear yet (it may still be ignoring the bus, as the ESP32-S3 does while it tunes
 * PSRAM) is asked again after a wait that starts at one millisecond and doubles to one second: a device that stays
 * silent costs one request a second, one that returns waits at most about as long again as it was away. A STALLed
 * clear means the device refuses it; the caller then gets the error. A cancel or abort ends the recovery and the
 * caller's transfer; a disconnect ends both with the device. */
enum { HALT_IDLE,HALT_CLEAR_DUE,HALT_CLEARING,HALT_REARM_DUE,HALT_REARMED };
#define HALT_RECORDS A733_XHCI_DMA_ENDPOINTS
#define HALT_RETRY_MAX_MS 1000u
static struct halt_record {
    unsigned used,state,address,endpoint,direct,bytes,moved,retry_ms,cancelled;
    uint8_t *buffer;
    uint64_t retry_at,ticket;
    struct a733_xhci_notice event;
    tusb_control_request_t setup;
} halt_records[HALT_RECORDS];
static uint64_t halt_tickets;
static struct halt_record *halt_find(unsigned address,unsigned endpoint)
{
    for(unsigned i=0;i<HALT_RECORDS;++i)
        if(halt_records[i].used&&halt_records[i].address==address&&halt_records[i].endpoint==endpoint)return &halt_records[i];
    return NULL;
}
/* Record every bulk or interrupt submission of a generic device: its buffer is what a recovery submits again. */
static void halt_submitted(unsigned address,unsigned endpoint,uint8_t *buffer,unsigned bytes,unsigned direct)
{
    struct halt_record *h=halt_find(address,endpoint);
    if(h&&h->state==HALT_REARMED)return; /* The recovery's own submission. */
    if(!h)for(unsigned i=0;i<HALT_RECORDS&&!h;++i)if(!halt_records[i].used)h=&halt_records[i];
    if(!h){lost();return;} /* One transfer per endpoint: a record always exists for each open endpoint. */
    *h=(struct halt_record){.used=1,.address=address,.endpoint=endpoint,.direct=direct,.bytes=bytes,.buffer=buffer};
}
static void halt_forget(unsigned address)
{for(unsigned i=0;i<HALT_RECORDS;++i)if(halt_records[i].used&&(address==~0u||halt_records[i].address==address))halt_records[i].used=0;}
static unsigned halt_endpoint_kind(unsigned address,unsigned endpoint)
{
    const struct a733_usb2_hub *hub=hub_at(address);
    if(hub&&hub->endpoint==endpoint)return TUSB_XFER_INTERRUPT;
    const struct a733_usb2_generic *g=generic_at(address);
    if(g)for(unsigned i=0;i<g->endpoints;++i)if(g->endpoint[i].address==endpoint)return g->endpoint[i].type;
    return 0;
}
/* End the recovery: the caller's transfer completes with result and the bytes moved in all its attempts. */
static void halt_finish(struct halt_record *h,unsigned result)
{
    struct a733_xhci_notice event=h->event;event.result=result;event.bytes=h->moved;
    h->state=HALT_IDLE;h->moved=0;h->retry_ms=0;transfer_deliver(host,&event);
}
/* A transfer's completion. A halt starts or continues a recovery; any other ends one and carries its earlier bytes. */
static int halt_notice(const struct a733_xhci_notice *event)
{
    if(!(event->endpoint&15))return 0;
    struct halt_record *h=halt_find(event->address,event->endpoint);
    if(!h)return 0;
    if(event->result!=1&&event->result!=2){
        if(h->state!=HALT_REARMED)return 0;
        struct a733_xhci_notice total=*event;total.bytes+=h->moved;h->state=HALT_IDLE;h->moved=0;h->retry_ms=0;
        transfer_deliver(host,&total);return 1;
    }
    const unsigned kind=halt_endpoint_kind(event->address,event->endpoint);
    if(kind!=TUSB_XFER_BULK&&kind!=TUSB_XFER_INTERRUPT)return 0;
    if(h->state!=HALT_IDLE&&h->state!=HALT_REARMED){lost();return 1;}
    if(event->bytes>h->bytes-h->moved){lost();return 1;}
    h->moved+=event->bytes;h->event=*event;
    if(h->cancelled){halt_finish(h,3);return 1;}
    h->state=HALT_CLEAR_DUE;h->retry_at=0;return 1;
}
static void halt_cleared(tuh_xfer_t *xfer)
{
    struct halt_record *h=NULL;
    for(unsigned i=0;i<HALT_RECORDS;++i)if(halt_records[i].used&&halt_records[i].ticket==xfer->user_data)h=&halt_records[i];
    if(!h||h->state!=HALT_CLEARING||h->address!=xfer->daddr)return; /* Ended by a cancel, an abort or a disconnect. */
    if(xfer->result==XFER_RESULT_SUCCESS){
        struct a733_usb2_generic *g=generic_at(h->address);if(g)++g->halt_clears;
        const unsigned in=!!(h->endpoint&128);
        if((in&&h->moved)||(!in&&h->moved==h->bytes)){halt_finish(h,0);return;}
        h->state=HALT_REARM_DUE;h->retry_ms=0;return;
    }
    if(xfer->result==XFER_RESULT_STALLED){halt_finish(h,h->event.result);return;}
    uint64_t now;if(!clock_now(&now)){lost();return;}
    h->retry_ms=h->retry_ms?(h->retry_ms*2<HALT_RETRY_MAX_MS?h->retry_ms*2:HALT_RETRY_MAX_MS):1;
    h->retry_at=now+(uint64_t)h->retry_ms*1000;h->state=HALT_CLEAR_DUE;
}
/* A cancel (deliver: the caller gets result 3) or a TinyUSB abort (it completes the transfer itself) of an endpoint
 * whose transfer is off the ring in recovery. 0 when no recovery holds it. */
static int halt_abort(unsigned address,unsigned endpoint,unsigned deliver)
{
    struct halt_record *h=halt_find(address,endpoint);
    if(!h)return 0;
    if(h->state==HALT_IDLE||h->state==HALT_REARMED){
        /* An error can beat Stop Endpoint. The core reports that error
         * after reset. Never rearm a transfer its caller cancelled. */
        if(deliver)h->cancelled=1;
        return 0;
    }
    if(deliver)halt_finish(h,3);else {h->state=HALT_IDLE;h->moved=0;h->retry_ms=0;}
    return 1;
}
static int halt_pending(uint64_t now)
{
    if(!now&&!clock_now(&now))return 1;
    for(unsigned i=0;i<HALT_RECORDS;++i){const struct halt_record *h=&halt_records[i];
        if(h->used&&(h->state==HALT_REARM_DUE||(h->state==HALT_CLEAR_DUE&&h->retry_at<=now)))return 1;}
    return 0;
}
static uint64_t halt_next(void)
{
    uint64_t next=UINT64_MAX;
    for(unsigned i=0;i<HALT_RECORDS;++i){const struct halt_record *h=&halt_records[i];
        if(h->used&&h->state==HALT_CLEAR_DUE&&h->retry_at<next)next=h->retry_at;}
    return next;
}
static void halt_run(void)
{
    uint64_t now;if(!clock_now(&now)){lost();return;}
    for(unsigned i=0;i<HALT_RECORDS&&!host->failed;++i){struct halt_record *h=&halt_records[i];
        if(!h->used)continue;
        if(h->state==HALT_CLEAR_DUE&&h->retry_at<=now){
            if(!tuh_mounted((uint8_t)h->address)){halt_finish(h,h->event.result);continue;}
            h->setup=(tusb_control_request_t){.bmRequestType=2,.bRequest=1,.wValue=0,.wIndex=(uint16_t)h->endpoint,.wLength=0};
            h->ticket=++halt_tickets;
            tuh_xfer_t xfer={.daddr=(uint8_t)h->address,.ep_addr=0,.setup=&h->setup,.buffer=NULL,.complete_cb=halt_cleared,.user_data=h->ticket};
            h->state=HALT_CLEARING;
            /* Endpoint zero carries one request at a time, for example of another device's enumeration: ask again. */
            if(!tuh_control_xfer(&xfer)){h->state=HALT_CLEAR_DUE;h->retry_at=now+1000;}
        }else if(h->state==HALT_REARM_DUE){
            /* The rest of the transfer: all of an IN, an OUT from its first byte not taken. */
            const unsigned skip=(h->endpoint&128)?0:h->moved;uint64_t d=deadline();
            if(!d){lost();return;}
            const int ok=h->direct?a733_xhci_transfer_now(&host->core,h->address,h->endpoint,h->buffer+skip,h->bytes-skip,d):
                a733_xhci_transfer(&host->core,h->address,h->endpoint,h->buffer+skip,h->bytes-skip,d);
            if(ok)h->state=HALT_REARMED; /* Else another endpoint's recovery holds the device: the next step tries again. */
        }
    }
}
static void transport_done(tuh_xfer_t *xfer)
{
    struct transport_request *r=NULL;
    for(unsigned i=0;i<32;++i)if(transport_requests[i].used&&transport_requests[i].ticket==xfer->user_data)r=&transport_requests[i];
    if(!r)return; /* A drained/disconnected submission cannot complete a newer one. */
    if(r->address!=xfer->daddr||r->endpoint!=xfer->ep_addr){lost();return;}
    size_t actual=xfer->actual_len;
    /* The pinned TinyUSB SETUP fallthrough records the eight setup bytes
     * when wLength is zero. This interface reports data-stage bytes. */
    if(!r->endpoint&&!r->setup.wLength){
        if(xfer->result==XFER_RESULT_SUCCESS&&actual&&actual!=8){lost();return;}
        actual=0;
    }
    sunstone_usb_complete complete=r->complete;void *context=r->context;r->used=0;
    if(complete)complete(context,xfer->result==XFER_RESULT_SUCCESS?0:xfer->result==XFER_RESULT_STALLED?1:
        xfer->result==XFER_RESULT_TIMEOUT||xfer->result==XFER_RESULT_ABORTED?3:2,actual);
}
static struct transport_request *transport_request(struct sunstone_usb_transport *t,uint8_t address,sunstone_usb_complete complete,void *context)
{
    if(address>127||!owner()||t!=&host->transport||transport_ticket==UINTPTR_MAX)return NULL;
    for(unsigned i=0;i<32;++i)if(!transport_requests[i].used){
        transport_requests[i]=(struct transport_request){.used=1,.address=address,.ticket=++transport_ticket,.complete=complete,.context=context};return &transport_requests[i];}
    return NULL;
}
static int transport_control(struct sunstone_usb_transport *t,uint8_t address,const uint8_t setup[8],uint8_t *buffer,sunstone_usb_complete complete,void *context)
{
    if(!setup)return 0;
    struct transport_request *r=transport_request(t,address,complete,context);if(!r)return 0;
    memcpy(&r->setup,setup,8);
    tuh_xfer_t xfer={.daddr=address,.ep_addr=0,.setup=&r->setup,.buffer=buffer,.complete_cb=transport_done,.user_data=r->ticket};
    if(!tuh_control_xfer(&xfer)){r->used=0;return 0;}return 1;
}
static int transport_open(struct sunstone_usb_transport *t,uint8_t address,const struct sunstone_usb_endpoint *e)
{
    if(!owner()||t!=&host->transport||!e)return 0;
    tusb_desc_endpoint_t ep={.bLength=7,.bDescriptorType=5,.bEndpointAddress=e->address,.wMaxPacketSize=e->packet,.bInterval=e->interval};
    ep.bmAttributes.xfer=e->attributes&3;return tuh_edpt_open(address,&ep);
}
static int transport_submit(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep,uint8_t *buffer,size_t bytes,sunstone_usb_complete complete,void *context)
{
    if(bytes>UINT16_MAX)return 0;
    struct transport_request *r=transport_request(t,address,complete,context);if(!r)return 0;
    r->endpoint=ep;
    tuh_xfer_t xfer={.daddr=address,.ep_addr=ep,.buffer=buffer,.buflen=(uint16_t)bytes,.complete_cb=transport_done,.user_data=r->ticket};
    if(!tuh_edpt_xfer(&xfer)){r->used=0;return 0;}return 1;
}
static int transport_acquire(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep,uint8_t **buffer,size_t *capacity,uint64_t *token)
{
    unsigned bytes=0;
    if(!owner()||t!=&host->transport||!capacity)return 0;
    if(a733_xhci_dma_acquire(&host->core,address,ep,buffer,&bytes,token)!=1)return 0;
    *capacity=bytes;return 1;
}
static int transport_release(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep,uint64_t token)
{return owner()&&t==&host->transport&&a733_xhci_dma_release(&host->core,address,ep,token)==1;}
static int transport_submit_direct(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep,uint8_t *buffer,size_t bytes,sunstone_usb_complete complete,void *context)
{
    if(!ep||(ep&128)||bytes>A733_XHCI_TRANSFER_BYTES)return 0;
    struct transport_request *r=transport_request(t,address,complete,context);if(!r)return 0;
    r->endpoint=ep;r->direct=1;
    uint64_t d=deadline();
    if(!d||!a733_xhci_transfer_now(&host->core,address,ep,buffer,(unsigned)bytes,d)){r->used=0;return 0;}
    halt_submitted(address,ep,buffer,(unsigned)bytes,1);return 1;
}
static int transport_halts(struct sunstone_usb_transport *t,uint8_t address,uint32_t out[5])
{
    if(!owner()||t!=&host->transport||!out)return 0;
    const struct a733_usb2_generic *g=generic_at(address);
    for(unsigned i=0;i<a733_xhci_device_count(&host->core)&&g;++i){const struct a733_xhci_device *d=&host->core.devices[i];
        if(d->address!=address||!d->slot||d->detach)continue;
        out[0]=d->halts;out[1]=d->halt_code;out[2]=d->halt_endpoint;out[3]=d->halt_state;out[4]=g->halt_clears;return 1;}
    return 0;
}
static const struct sunstone_usb_transport_ops transport_ops={transport_control,transport_open,transport_submit,transport_acquire,transport_release,transport_submit_direct,transport_cancel,transport_control_ready,transport_halts};
void a733_usb2_set_input(struct a733_usb2_native *n,sunstone_hid_emit emit,void *context)
{if(n&&n->self==n){input_emit=emit;input_context=context;}}
int a733_usb2_transport_init(struct a733_usb2_native *n)
{
    if(!n||n->self!=n||n->stack_started)return 0;
    n->transport=(struct sunstone_usb_transport){&transport_ops,n,n->platform.config.identity};return 1;
}
struct sunstone_usb_transport *a733_usb2_transport(struct a733_usb2_native *n)
{return n&&n->self==n&&n->transport.ops?&n->transport:NULL;}
int a733_usb2_device_report(const struct a733_usb2_native *n,unsigned index,struct a733_usb2_device_report *out)
{
    if(!n||n->self!=n||!n->descriptors||index>=a733_xhci_device_count(&n->core)||!out)return 0;
    const struct a733_usb2_generic *g=&n->descriptors[index].generic;const struct a733_xhci_device *d=&n->core.devices[index];
    tusb_desc_device_t device;
    const int configured=d->hub?d->hub_configured&&tuh_mounted(d->address):g->ready&&g->mounted;
    if(!configured||d->detach||!tuh_descriptor_get_device_local(d->address,&device))return 0;
    *out=(struct a733_usb2_device_report){.address=d->address,.speed=(uint8_t)d->speed,.interface_mask=g->interfaces};
    memcpy(out->device,&device,sizeof(out->device));
    for(unsigned i=0;i<32;++i)if(g->interfaces&(1u<<i)){++out->interfaces;if(i<8)out->classes[i]=g->classes[i];}
    for(unsigned i=0;i<g->endpoints&&i<6;++i){
        const struct a733_usb2_generic_endpoint *e=&g->endpoint[i];
        out->endpoint[i].address=e->address;out->endpoint[i].type=e->type;out->endpoint[i].interface=e->interface;
        out->endpoint[i].alternate=e->alternate;out->endpoint[i].packet=e->packet;++out->endpoints;
    }
    return 1;
}

void tuh_mount_cb(uint8_t address)
{
    if(owner()&&generic_at(address)){
        generic_at(address)->mounted=1;mounted_update();
#ifdef SUNSTONE_USB_ECM
        usb_ecm_mount(address);
#endif
#ifdef SUNSTONE_USB_CAN
        gs_usb_mount(address);
#endif
    }
}
void tuh_umount_cb(uint8_t address)
{
    camera_disconnect(address);
    (void)address;
    if(owner()){
        struct a733_usb2_generic *g=generic_at(address);if(g)g->mounted=0;
        mounted_update();
    }
}

static void camera_release_packet(void *context,void *lease)
{
    (void)context;
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
    uint64_t token=(uint64_t)(uintptr_t)lease;
    if(!token)return;
    if(a->type==1)(void)a733_xhci_isoch_release(&host->core,camera.address,a->endpoint,token);
    else (void)a733_xhci_dma_release(&host->core,camera.address,a->endpoint,token);
}
static void camera_disconnect(uint8_t address)
{
    struct sunstone_uvc_catalog **link=&camera.catalog;
    while(*link&&(*link)->address!=address)link=&(*link)->next;
    if(!*link)return;
    *link=(*link)->next;
    ++host->camera_revision;
    if(camera.address!=address)return;
    camera.starting=camera.active=camera.failed=camera.refused=0;
    camera.negotiation.catalog=NULL;
    /* Keep the old address and endpoint until the last packet lease returns. */
    sunstone_uvc_disconnect(&camera.stream);
}
/* Even full payloads occupy one retained page each. Reserve the assembler
 * and at least one active transfer when testing the negotiated page budget. */
static int camera_depth_fits(const struct sunstone_uvc_negotiation *n,unsigned frames,unsigned *isoch_depth)
{
    const unsigned limit=n->alt.type==1?n->alt.capacity:A733_XHCI_TRANSFER_BYTES;
    unsigned payload=n->payload<limit?n->payload:limit;
    if(n->alt.type==1){
        if(payload<=2)return 0;
        payload-=2; /* Every isochronous payload has at least a two-byte UVC header. */
    }
    uint64_t bytes=n->mode.format==SUNSTONE_UVC_YUYV?
        (uint64_t)n->mode.width*n->mode.height*2:n->maximum;
    if(!payload||!bytes||bytes>n->maximum)return 0;
    const uint64_t pages=(bytes+payload-1)/payload;
    /* Each payload is one slice of the assembled frame (sunstone_uvc), so a frame also takes at most SUNSTONE_UVC_SLICES. */
    if(pages>(A733_XHCI_ISOCH_BUFFERS-1u)/frames||pages>SUNSTONE_UVC_SLICES)return 0;
    unsigned depth=(unsigned)pages;
    const unsigned available=A733_XHCI_ISOCH_BUFFERS-(unsigned)pages*frames;
    if(depth>available)depth=available;
    if(depth>A733_XHCI_ISOCH_MAX_TDS)depth=A733_XHCI_ISOCH_MAX_TDS;
    *isoch_depth=n->alt.type==1?depth:0;
    return 1;
}
static int camera_open_endpoint(void)
{
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
    struct a733_usb2_generic *g=generic_at(camera.address);
    const struct a733_usb2_generic_endpoint *selected=NULL;
    for(unsigned i=0;g&&i<g->endpoints;++i)if(g->endpoint[i].interface==a->interface&&
       g->endpoint[i].alternate==a->alt&&g->endpoint[i].address==a->endpoint)selected=&g->endpoint[i];
    if(!selected)return 0;
    struct sunstone_usb_endpoint ep={selected->address,selected->type,selected->interval,selected->packet};
    return transport_open(&host->transport,(uint8_t)camera.address,&ep);
}
static void camera_control_done(void *context,unsigned result,size_t actual);
static void camera_control(void)
{
    camera.control_pending=1;
    if(!transport_control(&host->transport,(uint8_t)camera.address,camera.negotiation.setup,
        camera.negotiation.data,camera_control_done,NULL)){camera.control_pending=0;camera.failed=1;camera.starting=0;}
}
static void camera_control_done(void *context,unsigned result,size_t actual)
{
    (void)context;
    camera.control_pending=0;
    if(!camera.starting)return;
    int next=sunstone_uvc_negotiate_complete(&camera.negotiation,(int)result,actual);
    if(next<0){camera.failed=1;camera.starting=0;return;}
    if(next){
        if(camera.negotiation.phase==3){ /* GET_CUR PROBE is complete. */
            if(!camera_depth_fits(&camera.negotiation,camera.frame_count,&camera.isoch_depth)){
                camera.refused=1;camera.failed=1;camera.starting=0;return;
            }
            if(!camera.frames)camera.frames=usb_host_zalloc((size_t)camera.frame_count*sizeof(*camera.frames));
            if(!camera.frames||!camera_open_endpoint()){camera.failed=1;camera.starting=0;return;}
            /* Wait for the controller's bandwidth decision before COMMIT
             * and SET_INTERFACE. The camera stays on alternate zero. */
            if(camera.negotiation.alt.type==1)return;
        }
        camera_control();
        return;
    }
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
    struct sunstone_uvc_ops ops={.release=camera_release_packet,.now_us=clock_now};
    if(sunstone_uvc_init(&camera.stream,&ops,camera.generation,camera.negotiation.maximum,
        camera.frames,camera.frame_count)<0){camera.failed=1;camera.starting=0;return;}
    if(a->type==1&&!a733_xhci_isoch_start_depth(&host->core,camera.address,a->endpoint,camera.isoch_depth)){
        camera.failed=1;camera.starting=0;return;
    }
    sunstone_uvc_expect_mode(&camera.stream,&camera.negotiation.mode);
    camera.starting=0;camera.active=1;camera.bulk_bytes=0;camera.dropped=host->core.isoch.dropped+host->core.isoch.overruns;
}
int a733_usb2_camera_select(struct a733_usb2_native *n,unsigned format,unsigned width,unsigned height,unsigned fps)
{
    if(n!=host||!owner()||(format&&format!=SUNSTONE_UVC_MJPEG&&format!=SUNSTONE_UVC_YUYV))return 0;
    if(camera.refused)camera.refused=camera.failed=0; /* The refusal was of the mode selected before. */
    camera.want_format=format;camera.want_width=width;camera.want_height=height;camera.want_fps=fps;return 1;
}
const struct sunstone_uvc_catalog *a733_usb2_camera_catalog(struct a733_usb2_native *n)
{return n==host&&owner()?camera.catalog:NULL;}
const struct sunstone_uvc_negotiation *a733_usb2_camera_negotiation(struct a733_usb2_native *n)
{return n==host&&owner()&&(camera.active||(camera.refused&&camera.negotiation.maximum))?&camera.negotiation:NULL;}
int a733_usb2_camera_start_depth(struct a733_usb2_native *n,unsigned retained)
{
    if(n!=host||!owner()||camera.failed||!retained||
       retained>=A733_XHCI_ISOCH_BUFFERS)return -1;
    const unsigned count=retained+1; /* One slot assembles a frame. */
    if(camera.frame_count&&camera.frame_count!=count)return -1;
    if(camera.active||camera.starting)return 1;
    if(!camera.catalog||camera.bulk_token||camera.control_pending)return 0;
    for(unsigned i=0;i<camera.stream.frames;++i)if(camera.stream.frame[i].state==2)return 0;
    if(camera.generation==UINT64_MAX)return -1;
    ++camera.generation;
    struct sunstone_uvc_mode mode;
    const struct sunstone_uvc_catalog *selected=sunstone_uvc_choose(camera.catalog,camera.want_format,
        camera.want_width,camera.want_height,camera.want_fps,&mode);
    if(!selected){
        camera.negotiation.maximum=0;
        camera.refused=1;camera.failed=1;return -1;
    }
    camera.address=selected->address;
    camera.bulk_bytes=0;
    if(sunstone_uvc_negotiate_begin(&camera.negotiation,selected,&mode)!=1)return -1;
    camera.frame_count=count;
    camera.starting=1;
    camera_control();
    return camera.failed?-1:1;
}
int a733_usb2_camera_start(struct a733_usb2_native *n)
{return a733_usb2_camera_start_depth(n,1);}
const struct sunstone_uvc_mode *a733_usb2_camera_mode(struct a733_usb2_native *n)
{return n==host&&owner()&&camera.active?&camera.negotiation.mode:NULL;}
unsigned a733_usb2_camera_stage(struct a733_usb2_native *n)
{
    if(n!=host)return 0;
    if(camera.refused)return 8;
    if(camera.failed)return camera.active?7:6;
    return camera.active?(camera.stream.sequence?5:4):camera.starting?3:camera.catalog?2:0;
}
const struct sunstone_uvc_frame *a733_usb2_camera_acquire(struct a733_usb2_native *n)
{return n==host&&owner()&&camera.active?sunstone_uvc_acquire(&camera.stream):NULL;}
int a733_usb2_camera_release(struct a733_usb2_native *n,const struct sunstone_uvc_frame *frame,uint64_t generation,uint64_t sequence)
{return n==host&&owner()&&sunstone_uvc_release_ticket(&camera.stream,frame,generation,sequence)==0;}
static void camera_bulk_done(void *context,unsigned result,size_t actual)
{
    (void)context;
    uint64_t token=camera.bulk_token;uint8_t *buffer=camera.bulk_buffer;
    camera.bulk_token=0;camera.bulk_buffer=NULL;
    unsigned start=camera.bulk_bytes==0;
    camera.bulk_bytes+=(unsigned)actual;
    unsigned end=actual<camera.bulk_requested||camera.bulk_bytes>=camera.negotiation.payload;
    (void)sunstone_uvc_payload_fragment(&camera.stream,camera.generation,buffer,actual,(void *)(uintptr_t)token,(int)result,start,end);
    if(end)camera.bulk_bytes=0;
}
static void camera_poll(void)
{
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
    if(camera.starting&&!camera.control_pending){
        int ready=a733_xhci_isoch_ready(&host->core,camera.address,a->endpoint);
        if(ready<0){camera.refused=camera.failed=1;camera.starting=0;}
        else if(ready)camera_control();
        return;
    }
    if(!camera.active)return;
    if(a->type==1){
        /* Every completed TD in one pass: a TD returns to the ring only once its payload is taken here, and the core's
         * poll consumes a run of completions at once (a733_xhci_poll, P_ACTIVE), several per pass when the controller
         * completes one per 125 us service interval. Taking one per pass would leave the rest holding ring entries. */
        for(unsigned taken=0;taken<A733_XHCI_ISOCH_MAX_TDS;++taken){
            const uint8_t *buffer;unsigned bytes;uint64_t token;
            int got=a733_xhci_isoch_acquire(&host->core,camera.address,a->endpoint,&buffer,&bytes,&token);
            if(got<0){camera.failed=1;camera.active=0;break;}
            if(!got)break;
            /* Intervals lost since the last payload break the frame being assembled: TDs that ended without data, and
             * the ring running empty (Ring Overrun, xHCI 1.2 section 4.10.3.1: the endpoint left the schedule, so the
             * camera's packets for those intervals were never received). */
            const uint32_t lost=host->core.isoch.acquired_losses;
            unsigned gap=camera.dropped!=lost;
            camera.dropped=lost;
            (void)sunstone_uvc_payload(&camera.stream,camera.generation,buffer,bytes,(void *)(uintptr_t)token,(int)gap);
        }
    }else if(!camera.bulk_token){
        unsigned bytes;uint8_t *buffer;uint64_t token;
        if(a733_xhci_dma_acquire(&host->core,camera.address,a->endpoint,&buffer,&bytes,&token)!=1)return;
        unsigned remaining=camera.negotiation.payload-camera.bulk_bytes;
        if(bytes>remaining)bytes=remaining;
        camera.bulk_token=token;camera.bulk_buffer=buffer;camera.bulk_requested=bytes;
        if(!transport_submit(&host->transport,(uint8_t)camera.address,a->endpoint,buffer,bytes,camera_bulk_done,NULL)){
            (void)a733_xhci_dma_release(&host->core,camera.address,a->endpoint,token);camera.bulk_token=0;camera.bulk_buffer=NULL;
        }
    }
}
static bool host_class_init(void){return true;}
static bool host_class_deinit(void){return true;}
static uint16_t camera_class_open(uint8_t rhport,uint8_t address,const tusb_desc_interface_t *itf,uint16_t bytes)
{
    struct a733_usb2_generic *g=generic_at(address);
    if(rhport||itf->bInterfaceClass!=14||!g||!g->video)return 0;
    unsigned at=0;
    while(at<bytes){const uint8_t *q=(const void *)((const uint8_t *)itf+at);unsigned length=q[0];
        if(length<2||length>bytes-at)break;
        if((q[1]==4&&(length<9||q[5]!=14))||(q[1]==11&&at))break;
        at+=length;
    }
    return (uint16_t)at;
}
extern void usbh_driver_set_config_complete(uint8_t,uint8_t);
static bool camera_class_config(uint8_t address,uint8_t interface)
{
    struct a733_usb2_generic *g=generic_at(address);
    if(!g||!g->video)return false;
    struct sunstone_uvc_catalog **link=&camera.catalog;
    while(*link&&*link!=g->video)link=&(*link)->next;
    if(!*link){
        *link=g->video;
        ++host->camera_revision;
        if(camera.refused)camera.refused=camera.failed=0;
    }
    usbh_driver_set_config_complete(address,interface);return true;
}
static bool host_class_transfer(uint8_t address,uint8_t ep,xfer_result_t result,uint32_t bytes)
{(void)address;(void)ep;(void)result;(void)bytes;return false;}
#ifdef SUNSTONE_USB_CAN
static uint16_t can_class_open(uint8_t port,uint8_t address,const tusb_desc_interface_t *itf,uint16_t bytes)
{
    uint16_t vid,pid;
    if(port||itf->bInterfaceClass!=255||!tuh_vid_pid_get(address,&vid,&pid))return 0;
    return gs_usb_open(&host->transport,address,vid,pid,(const uint8_t *)itf,bytes);
}
static bool can_class_config(uint8_t address,uint8_t interface)
{
    usbh_driver_set_config_complete(address,interface);return true;
}
static bool can_class_deinit(void)
{
    gs_usb_deinit();return true;
}
#endif
#ifdef SUNSTONE_USB_ECM
static uint16_t ecm_class_open(uint8_t port,uint8_t address,const tusb_desc_interface_t *itf,uint16_t bytes)
{
    return port ? 0 : usb_ecm_open(address,(const uint8_t *)itf,bytes);
}
static bool ecm_class_config(uint8_t address,uint8_t interface)
{
    usbh_driver_set_config_complete(address,interface+1);
    return true;
}
#endif
usbh_class_driver_t const *usbh_app_driver_get_cb(uint8_t *count)
{
    static const usbh_class_driver_t drivers[]={
#ifdef SUNSTONE_USB_ECM
        {.name="CDC ECM",.init=host_class_init,.deinit=usb_ecm_deinit,.open=ecm_class_open,
         .set_config=ecm_class_config,.xfer_cb=host_class_transfer,.close=usb_ecm_disconnect},
#endif
        {.name="UVC",.init=host_class_init,.deinit=host_class_deinit,.open=camera_class_open,
         .set_config=camera_class_config,.xfer_cb=host_class_transfer,.close=camera_disconnect},
#ifdef SUNSTONE_USB_CAN
        {.name="gs_usb",.init=host_class_init,.deinit=can_class_deinit,.open=can_class_open,
         .set_config=can_class_config,.xfer_cb=host_class_transfer,.close=gs_usb_disconnect},
#endif
    };
    *count=host?sizeof(drivers)/sizeof(drivers[0]):0;return drivers;
}
