/* SPDX-License-Identifier: GPL-2.0-only */
#include "a733_usb2_native.h"
#include "sunstone_stack_callbacks.h"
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
#if SUNSTONE_USB_HOST_GENERIC
    if(!n->descriptors)return;
#endif
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i)retire_slot(&n->descriptors[i]);
}
#endif
#if SUNSTONE_USB_HOST_GENERIC
#include "sunstone_usb_hid.h"
#include "sunstone_usb_uvc.h"
#include "sunstone_usb_serial.h"
#include "host/usbh_pvt.h"
static struct sunstone_usb_hid (*generic_hid)[CFG_TUH_HID];
static sunstone_hid_emit input_emit;
static void *input_context;
static uint64_t hid_generation;
extern bool a733_tinyusb_hid_receive(uint8_t,uint8_t,uint8_t *,uint16_t);
static struct {
    struct sunstone_uvc_catalog catalog;
    struct sunstone_uvc stream;
    struct sunstone_uvc_negotiation negotiation;
    unsigned address,interface,ready,starting,active,failed,bulk_bytes,bulk_requested,dropped,control_pending;
    /* The selection (a733_usb2_camera_select; all 0, the camera's largest mode), and whether the selected mode was
     * refused: none listed, or its negotiated frames do not fit the retained pages. */
    unsigned want_format,want_width,want_height,want_fps,refused;
    uint64_t generation,bulk_token;
    uint8_t *bulk_buffer;
    struct sunstone_uvc_frame *frames;
    unsigned frame_count,isoch_depth;
} camera;
static void camera_poll(void);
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

#endif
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
    unsigned current=32,alt=0,expected=0,seen=0,interfaces=0,supported=0;
    for(unsigned at=9;at<bytes;at+=p[at]){
        unsigned n=p[at];
        const uint8_t *q=p+at;
        if(q[1]==4){
            if(n!=9||(current<32&&seen!=expected)||q[2]>=32||q[3]>=32||q[4]>30)return 0;
            current=q[2];alt=q[3];expected=q[4];seen=0;
            if(g->alternates[current]&(1u<<alt))return 0;
            g->alternates[current]|=1u<<alt;
            if(!alt){++interfaces;g->interfaces|=1u<<current;g->classes[current]=q[5];}
            supported|=q[5]==3||q[5]==2||q[5]==10||q[5]==14||q[5]==255;
        }else if(q[1]==5){
            if(n<7||current>=32||++seen>expected||q[2]&0x70||!(q[2]&15)||!(q[3]&3)||!le16(q+4))return 0;
            for(unsigned i=0;i<g->endpoints;++i)
                if(g->endpoint[i].address==q[2]&&
                   (g->endpoint[i].interface!=current||g->endpoint[i].alternate==alt))return 0;
            g->endpoint[g->endpoints++]=(struct a733_usb2_generic_endpoint){q[2],q[3]&3,q[6],current,alt,le16(q+4)};
        }else if(q[1]==0x21&&current<32&&g->classes[current]==3){
            if(n<9||q[5]!=1||q[6]!=0x22||!le16(q+7)||le16(q+7)>CFG_TUH_ENUMERATION_BUFSIZE)return 0;
            g->reports[current]=le16(q+7);
        }
    }
    if(current>=32||seen!=expected||interfaces!=p[4]||!supported)return 0;
    for(unsigned i=0;i<32;++i)if(g->alternates[i]&&!(g->alternates[i]&1))return 0;
    return 1;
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
#if SUNSTONE_USB_HOST_GENERIC
    if(!host||!host->generic_host||!host->descriptors)return NULL;
    const unsigned i=descriptor_index(address);
    if(i<a733_xhci_device_count(&host->core)&&host->descriptors[i].generic.ready)
        return &host->descriptors[i].generic;
#else
    (void)address;
#endif
    return NULL;
}
static void mounted_update(void)
{
    host->mounted=host->dual_leaf?(host->msc_mounted&&host->hid_mounted):
        (host->msc_mounted||host->hid_mounted||host->audio_mounted);
#if SUNSTONE_USB_HOST_GENERIC
    if(host->generic_host&&host->descriptors)for(unsigned i=0;i<a733_xhci_device_count(&host->core);++i)
        host->mounted|=host->descriptors[i].generic.mounted;
#endif
}
/* A device that is still being enumerated and is not a hub. What it answers, or what the host cannot use in it, ends its
 * own enumeration: TinyUSB gives it up and closes it, and the other devices go on. */
static struct a733_usb2_descriptor *enumerating(unsigned record)
{
    struct a733_usb2_native *n=host;
    if(!n->generic_host||record>=a733_xhci_device_count(&n->core))return NULL;
    struct a733_usb2_descriptor *desc=&n->descriptors[record];
    return desc->generic.ready||desc->kind==A733_USB2_DEVICE_HUB?NULL:desc;
}
/* Hub state bound to a device record, to a logical address, or to the record
 * that owns a parent slot. */
static unsigned hub_count(const struct a733_usb2_native *n)
{
#if SUNSTONE_USB_HOST_GENERIC
    return n->hubs?a733_xhci_device_count(&n->core):0;
#else
    (void)n;
    return A733_USB2_HUBS;
#endif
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
/* USB 2.0 section 7.2.1: a root or self-powered hub port supplies five unit
 * loads (500 mA), a bus-powered hub port one. The root is also bounded by the
 * qualified Type-C source. */
static unsigned upstream_ma(unsigned record)
{
    const struct a733_usb2_hub *h=parent_hub(record);
    unsigned source=host->platform.typec->config.source_ma;
    if(!host->core.devices[record].parent)return source<500?source:500;
    return !h?0:h->bus_powered?100:500;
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
static int hub_allocate_ports(struct a733_usb2_hub *hub,unsigned ports)
{
    hub->port_bits=usb_host_zalloc(3*hub_bitmap_bytes(ports));
    if(!hub->port_bits)return 0;
    hub->ports=ports;
    return 1;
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
{return host&&host->self==host&&host->core_started&&!host->failed&&SS_STACK_CALL(a733_xhci.current, host->core.ops.current)(host->core.context)==1;}
static int clock_now(uint64_t *v)
{
    return owner()&&SS_STACK_CALL(a733_xhci.now, host->core.ops.now)(host->core.context,v)==1&&
        a733_monotonic_advance(*v,&host->last_now);
}
static uint64_t deadline(void)
{
    uint64_t now,later;if(!clock_now(&now)||!a733_deadline_after(now,1000000,&later))return 0;
    uint64_t d=host->hid.pending?host->hid.deadline:later;
    if(host->read_pending&&d>host->read_deadline)d=host->read_deadline;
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
#if SUNSTONE_USB_HOST_GENERIC
#define delivery_lost_at lost_at
#else
#define delivery_lost_at notice_lost_at
#endif
#define delivery_lost() delivery_lost_at(__LINE__)
extern uint32_t a733_tinyusb_next_timeout_ms(uint32_t now_ms);
int a733_usb2_host_work_pending(struct a733_usb2_native *n)
{
    if(!n||n!=host||!owner()||!n->stack_started)return 0;
    if(a733_xhci_work_pending(&n->core)||tuh_task_event_ready())return 1;
#if SUNSTONE_USB_HOST_GENERIC
    /* Completed TDs not yet taken wait for the next batch's pass while the ring keeps half its cover outstanding
     * (ISOCH_BATCH_FRACTION in a733_xhci.c): the interrupt service consumes what has arrived before it ends, and a
     * pass for each such remainder doubled the passes of a stream (entry 1797291533429575068-57dbfa91). */
    if(n->generic_host&&camera.active&&camera.negotiation.alt.type==1&&n->core.isoch.done&&
       2*(n->core.isoch.count-n->core.isoch.done)<n->core.isoch.depth)return 1;
    if(n->generic_host&&(transport_pending()||halt_pending(0)))return 1;
#endif
    return 0;
}
uint64_t a733_usb2_host_deadline(struct a733_usb2_native *n)
{
    if(!n||n->self!=n||n->failed)return 0;
    uint64_t now;
    if(n->core_started){if(!owner()||n!=host||SS_STACK_CALL(a733_xhci.now, n->core.ops.now)(n->core.context,&now)!=1)return 0;}
    else if(!n->core_ops.now||SS_STACK_LOAD(a733_xhci.now, n->core_ops.now)(n,&now)!=1)return 0;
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
    if(n->read_pending)EARLIER(n->read_deadline);
    if(n->hid.pending)EARLIER(n->hid.deadline);
    if(n->audio.starting)EARLIER(n->audio.start_deadline);
#if SUNSTONE_USB_HOST_GENERIC
    if(n->generic_host)EARLIER(halt_next());
#endif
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
static void withdraw_msc(void)
{host->msc_mounted=0;host->read_pending=host->read_complete=0;host->read_failed=1;}
static void withdraw_hid(void)
{
    struct a733_usb2_hid *h=&host->hid;host->hid_mounted=0;
    h->pending=h->complete=h->event_seen=h->event_bytes=h->requested=0;h->pending_buffer=NULL;
}
static void withdraw_audio(void)
{
    struct a733_usb2_audio *a=&host->audio;host->audio_mounted=0;
    a->starting=a->started=0;a->pending_buffer=NULL;a->pending_bytes=0;
}
static void leaf_kind(void)
{
    host->kind=host->msc_seen&&host->hid_seen?A733_USB2_DEVICE_DUAL:host->msc_seen?A733_USB2_DEVICE_MSC:
        host->hid_seen?A733_USB2_DEVICE_HID:host->audio_seen?A733_USB2_DEVICE_AUDIO:A733_USB2_DEVICE_NONE;
    mounted_update();
}
/* Clear the adapter state that names a device whose slot teardown started.
 * Descriptor state follows core records that are detaching or unbound; the
 * core clears a record itself only after its Disable Slot completion. Address
 * 0 names no leaf or hub identity, so it clears only descriptor state. */
static void forget(unsigned address)
{
    struct a733_usb2_native *n=host;
#if SUNSTONE_USB_HOST_GENERIC
    if(address)halt_forget(address);
#endif
    for(unsigned i=0;i<a733_xhci_device_count(&n->core);++i)
        if(!n->core.devices[i].port_ready||n->core.devices[i].detach){
#ifdef SUNSTONE_SYSINFO
            retire_slot(&n->descriptors[i]);
#endif
            usb_host_free(n->descriptors[i].generic.endpoint);
            memset(&n->descriptors[i],0,sizeof(n->descriptors[i]));
        }
    for(unsigned i=0;i<hub_count(n);++i){
        struct a733_usb2_hub *h=&n->hubs[i];const struct a733_xhci_device *d=h->record?&n->core.devices[h->record-1]:NULL;
        if(h->present&&(!d||!d->port_ready||d->detach))hub_release(h);
    }
    if(n->control_buffer&&n->control_address==address){n->control_buffer=NULL;n->control_bytes=0;}
    if(!address)return;
    if(n->msc_seen&&address==n->address){
        withdraw_msc();n->msc_seen=n->msc_in=n->msc_out=n->msc_luns=n->blocks=n->block_bytes=0;
        n->bot_tag=n->bot_total=n->bot_received=0;n->bot_buffer=NULL;
        n->bot_recovery=n->bot_retried=0;
        n->bot_phase=n->bot_opcode=n->bot_stage=n->bot_endpoint=n->bot_requested=n->bot_status=0;
    }
    if(n->hid_seen&&address==n->hid_address){
        /* Report sequence numbers stay monotonic across devices. */
        uint64_t sequence=n->hid.sequence;memset(&n->hid,0,sizeof(n->hid));n->hid.sequence=sequence;
        n->hid_seen=n->hid_mounted=n->hid_address=0;
    }
    if(n->audio_seen&&address==n->audio.address){
        uint64_t sequence=n->audio.sequence;memset(&n->audio,0,sizeof(n->audio));n->audio.sequence=sequence;
        n->audio_seen=n->audio_mounted=0;
    }
    if(address==n->address)n->address=0;
    leaf_kind();
}
uint32_t tusb_time_millis_api(void)
{uint64_t now;if(!clock_now(&now)){lost();return host?(uint32_t)(host->last_now/1000):0;}return (uint32_t)(now/1000);}
#if SUNSTONE_USB_HOST_GENERIC
unsigned a733_tinyusb_slot_count(void)
{
    return host?a733_xhci_device_count(&host->core):0;
}
#endif
int a733_usb2_host_bind(struct a733_usb2_native *n)
{
    if(host||!n||n->self!=n||!n->core_started||!n->core.self||SS_STACK_CALL(a733_xhci.current, n->core.ops.current)(n->core.context)!=1)return 0;
    host=n;uint64_t now;if(!clock_now(&now)){lost();return 0;}
    if(n->generic_host)n->transport.generation=n->core.generation;
    const tusb_rhport_init_t init={.role=TUSB_ROLE_HOST,.speed=n->core.require_ss?TUSB_SPEED_SUPER:TUSB_SPEED_HIGH};
    if(!tusb_init(0,&init)){lost();return 0;}return 1;
}
#if SUNSTONE_USB_HOST_GENERIC
/* Once the core has read MaxSlots and created its records, size the
 * adapter's cached storage before hardware starts or classes attach. */
static int prepare_device_tables(struct a733_usb2_native *n)
{
    const unsigned count=a733_xhci_device_count(&n->core);
    struct a733_usb2_hub *hubs=usb_host_zalloc(count*sizeof(*hubs));
    struct a733_usb2_descriptor *descriptors=usb_host_zalloc(count*sizeof(*descriptors));
    if(n->generic_host)generic_hid=usb_host_zalloc(count*sizeof(*generic_hid));
    if(!hubs||!descriptors||(n->generic_host&&!generic_hid)){
        usb_host_free(hubs);usb_host_free(descriptors);usb_host_free(generic_hid);generic_hid=NULL;
        return 0;
    }
    n->hubs=hubs;n->descriptors=descriptors;
    return 1;
}
#endif
int a733_usb2_host_poll(struct a733_usb2_native *n)
{
    uint64_t now;if(n!=host||!clock_now(&now)){lost();return -1;}
    if((host->read_pending&&now>=host->read_deadline)||
        (host->hid.pending&&now>=host->hid.deadline)){lost();return -1;}
    if(host->audio.starting&&now>=host->audio.start_deadline){lost();return -1;}
    for(unsigned i=0;i<hub_count(host);++i){
        struct a733_usb2_hub *h=&host->hubs[i];
        if(h->present&&h->status_deferred&&now>=h->power_good_deadline&&host->core.devices[h->record-1].hub_configured){
            if(!a733_xhci_transfer(&host->core,h->address,h->endpoint,h->status_buffer,h->status_bytes,
               A733_USB2_NO_DEADLINE)){
                lost();return -1;
            }
            h->status_deferred=0;
#if SUNSTONE_USB_HOST_GENERIC
            if(host->generic_host)halt_submitted(h->address,h->endpoint,h->status_buffer,h->status_bytes,0);
#endif
        }
    }
    enum a733_xhci_result r=a733_xhci_poll(&host->core);
    if(r==A733_XHCI_RETAINED||r==A733_XHCI_INVALID){lost();return -1;}
#if SUNSTONE_USB_HOST_GENERIC
    if(!n->hubs&&n->core.dcbaa&&!prepare_device_tables(n)){lost();return -1;}
#endif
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
#if SUNSTONE_USB_HOST_GENERIC
    if(!host->failed&&host->generic_host){transport_cancels_run();halt_run();transport_completions();transport_retire();camera_poll();
        if(!host->failed&&a733_xhci_isoch_top_up(&host->core)<0){lost();return -1;}}
#endif
#if CFG_TUH_AUDIO
    /* Hand completed isochronous packets to the pending class request. Each
     * completion lets the class queue its next request in the same poll. */
    struct a733_usb2_audio *a=&host->audio;
    for(unsigned k=0;k<host->core.isoch.depth&&!host->failed&&a->pending_buffer;++k){
        unsigned bytes=0;int got=a733_xhci_isoch_take(&host->core,a->address,a->endpoint,a->pending_buffer,a->pending_bytes,&bytes);
        if(got<0){lost();break;}
        if(!got)break;
        a->pending_buffer=NULL;a->pending_bytes=0;
        hcd_event_xfer_complete((uint8_t)a->address,(uint8_t)a->endpoint,bytes,XFER_RESULT_SUCCESS,false);
        tuh_task_ext(0,false);
    }
#endif
    if(host->failed)a733_xhci_lost(&host->core);
    return host->failed?-1:host->mounted?1:0;
}
/* BOT command/data/status ownership is checked before the TinyUSB class sees
 * an event. Its pinned MSC implementation does not itself verify CSW identity.
 * Only read-only SCSI commands needed by enumeration and READ10 are admitted. */
static int bot_submit(unsigned ep,uint8_t *buffer,unsigned bytes)
{
    struct a733_usb2_native *n=host;if(n->bot_stage||n->bot_recovery)return 0;
    if(!n->bot_phase){
        if((ep&128)||bytes!=31||!buffer||le32(buffer)!=UINT32_C(0x43425355)||buffer[13]>=n->msc_luns||
            (buffer[12]&127)||buffer[14]>16||!buffer[14])return 0;
        unsigned op=buffer[15],length=le32(buffer+8),cdb=buffer[14];
        if((length&&buffer[12]!=128)||length>A733_XHCI_TRANSFER_BYTES)return 0;
        if(!((op==0&&length==0&&cdb==6)||(op==3&&length==18&&cdb==6)||
            (op==0x12&&length==36&&cdb==6)||(op==0x25&&length==8&&cdb==10)||
            (op==0x28&&length==512&&cdb==10&&n->read_pending&&buffer[13]==n->read_lun)))return 0;
        n->bot_tag=le32(buffer+4);n->bot_total=length;n->bot_received=0;n->bot_opcode=op;n->bot_stage=1;
    }else if(n->bot_phase==1){if(!(ep&128)||bytes!=n->bot_total||!buffer)return 0;n->bot_stage=2;}
    else if(n->bot_phase==2){if(!(ep&128)||bytes!=13||!buffer)return 0;n->bot_stage=3;}
    else return 0;
    n->bot_endpoint=ep;n->bot_requested=bytes;n->bot_buffer=buffer;return 1;
}
static int bot_complete(const struct a733_xhci_notice *e)
{
    struct a733_usb2_native *n=host;
    if(!n->bot_stage||e->endpoint!=n->bot_endpoint||e->bytes>n->bot_requested)return 0;
    if(e->result){
        if(e->result!=1||e->bytes||n->bot_recovery||n->bot_retried||
           !n->msc_mounted||!n->read_pending||n->read_complete||n->bot_opcode!=0x28||n->bot_total!=512)return 0;
        n->bot_retried=1;n->bot_recovery=1;n->bot_buffer=NULL;return 1;
    }
    if(n->bot_stage==1){if(e->bytes!=31)return 0;n->bot_phase=n->bot_total?1:2;}
    else if(n->bot_stage==2){n->bot_received=e->bytes;n->bot_phase=2;}
    else {
        const uint8_t *p=n->bot_buffer;
        if(e->bytes!=13||le32(p)!=UINT32_C(0x53425355)||le32(p+4)!=n->bot_tag||
            le32(p+8)!=n->bot_total-n->bot_received||p[12]>1)return 0;
        if(!p[12]&&n->bot_received!=n->bot_total)return 0;
        n->bot_status=p[12];n->bot_phase=0;
    }
    n->bot_stage=0;n->bot_buffer=NULL;return 1;
}
/* The pinned MSC class preserves its CBW and callback while this adapter
 * restores the transport. No transfer from the failed command reaches a client. */
extern bool a733_tinyusb_msc_retry(uint8_t address);
static void bot_control_done(tuh_xfer_t *xfer)
{
    /* Pinned TinyUSB falls through SETUP to DATA for wLength=0 and reports
     * the eight SETUP bytes as actual_len. The core verified zero STATUS bytes. */
    if(!owner()||xfer->daddr!=host->address||xfer->result!=XFER_RESULT_SUCCESS||
       xfer->actual_len!=8||!host->read_pending){lost();return;}
    unsigned phase=host->bot_recovery;
    if(phase==2){host->bot_recovery=3;return;}
    if(phase!=4&&phase!=6){lost();return;}
    unsigned ep=phase==4?host->msc_in:host->msc_out;
    if(!a733_xhci_clear_bulk(&host->core,host->address,ep,host->read_deadline)){lost();return;}
    host->bot_recovery=phase+1;
}
static bool bot_control(unsigned phase)
{
    tusb_control_request_t request={.bmRequestType=phase==2?0x21:0x02,
        .bRequest=phase==2?0xff:1,.wIndex=phase==2?0:phase==4?host->msc_in:host->msc_out};
    tuh_xfer_t xfer={.daddr=host->address,.setup=&request,
        .complete_cb=USBH_STACK_BIND(control_complete, bot_control_done)};
    host->bot_recovery=phase;
    if(!tuh_control_xfer(&xfer)){lost();return false;}return true;
}
bool a733_tinyusb_bot_recover(uint8_t address)
{
    if(!owner()||address!=host->address||host->bot_recovery!=1||!host->read_pending){lost();return false;}
    return bot_control(2);
}
static void bot_recovery_poll(void)
{
    unsigned phase=host->bot_recovery;if(phase!=3&&phase!=5&&phase!=7)return;
    unsigned index=descriptor_index(host->address);
    if(index>=a733_xhci_device_count(&host->core)){lost();return;}
    if(host->core.devices[index].recovering)return;
    if(phase==3){(void)bot_control(4);return;}
    if(phase==5){(void)bot_control(6);return;}
    host->bot_recovery=host->bot_stage=host->bot_phase=host->bot_received=host->bot_status=0;
    /* A failed CSW can follow a complete private data copy. Discard it before
     * retry, and require another full validated READ10 before publication. */
    memset(host->sector,0,sizeof(host->sector));
    if(!a733_tinyusb_msc_retry((uint8_t)host->address))lost();
}
static unsigned le16(const uint8_t *p){return p[0]|(unsigned)p[1]<<8;}
static uint32_t le24(const uint8_t *p){return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16;}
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
       SS_STACK_CALL(a733_xhci.outside, host->core.ops.outside)(host->core.context,buffer,256)!=1){lost();return false;}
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
/* One USB Audio Class 1 function: an Audio Control interface (optionally with
 * its interrupt endpoint) followed by Audio Streaming interfaces whose alternate
 * 0 has no endpoint. Every capture alternate setting uses the same isochronous
 * IN data endpoint; playback interfaces may exist and are never opened. Only
 * capture alternates with at most A733_XHCI_ISOCH_PACKET bytes per packet and
 * a 1 ms or shorter service interval are recorded. TinyUSB's audio class
 * parses the class-specific descriptors themselves; only the Feature Unit IDs
 * of the Audio Control interface are recorded here, for its control requests. */
static int audio_configuration(unsigned address,const uint8_t *p,unsigned total,unsigned speed)
{
    struct a733_usb2_audio a={0};
    unsigned interfaces=0,control=0,current=0,alternate=0,subclass=0,expected=0,seen=0,open=0;
    for(unsigned at=9;at<total;){
        unsigned length=p[at],type=at+1<total?p[at+1]:0;
        if(length<2||length>total-at)return 0;
        if(type==4){
            if(length!=9||(open&&seen!=expected))return 0;
            current=p[at+2];alternate=p[at+3];expected=p[at+4];subclass=p[at+6];seen=0;open=1;
            if(p[at+5]!=1||p[at+7]||current>=32)return 0;
            if(subclass==1){
                if(control||alternate||expected>1)return 0;
                control=1;a.control_interface=current;++interfaces;
            }else if(subclass==2){
                if(!control||current==a.control_interface)return 0;
                if(!alternate){if(expected||(a.streaming&(1u<<current)))return 0;a.streaming|=1u<<current;++interfaces;}
                else if(!(a.streaming&(1u<<current))||!expected||expected>2)return 0;
            }else return 0;
        }else if(type==5){
            if((length!=7&&length!=9)||!open||++seen>expected)return 0;
            unsigned ep=p[at+2],attributes=p[at+3],size=le16(p+at+4),interval=p[at+6];
            if(subclass==1){if((attributes&3)!=3||!(ep&128))return 0;}
            else if((attributes&3)!=1||(ep&0x70)||!(ep&15))return 0;
            /* UAC1 marks a data endpoint by a synchronization type; an IN
             * endpoint without one is a playback feedback endpoint. */
            else if((ep&128)&&(attributes&12)){
                if(a.endpoint&&(a.endpoint!=ep||a.interface!=current))return 0;
                a.endpoint=ep;a.interface=current;
                if(!(size&~0x7ffu)&&size&&size<=A733_XHCI_ISOCH_PACKET&&interval&&interval<=(speed==3?4u:1u)){
                    if(a.alternates==A733_USB2_AUDIO_ALTERNATES)return 0;
                    a.alternate[a.alternates++]=(struct a733_usb2_audio_alternate){current,alternate,size,interval};
                }
            }
        }else if(type==0x24&&open&&subclass==1&&length>=7&&p[at+2]==6&&p[at+3])
            a.features[p[at+3]>>5]|=UINT32_C(1)<<(p[at+3]&31);
        else if(type!=0x24&&type!=0x25)return 0;
        at+=length;
    }
    if(!control||(open&&seen!=expected)||interfaces!=p[4]||!a.alternates)return 0;
    a.address=address;host->audio=a;return 1;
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
           !n->msc_seen||e->address!=n->address||memcmp(s,max_lun,8)||
           device->control_stage||device->endpoints[0].pending||
           device->endpoints[0].pending_trb||device->endpoints[0].caller)return 0;
        n->msc_luns=1;n->control_buffer=NULL;n->control_bytes=0;return 1;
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
    if((desc->generic.ready&&((s[0]&0x60)||s[0]==0x81))||((desc->generic.ready||n->generic_host)&&string)){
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
            if(hub_bitmap_bytes(p[2])>hub->packet||!hub_allocate_ports(hub,p[2]))return 0;
            hub->ttt=0;hub->power_good_2ms=p[5];
            hub->hdr_latency=p[7];hub->delay_ns=le16(p+8);hub->configure_pending=1;return 1;
        }
        if(s[0]==0xa0&&s[1]==6&&le16(s+2)==0x2900){
            unsigned chars=bytes>=5?le16(p+3):0,bitmap=hub_bitmap_bytes(p[2]),total=7+2*bitmap;
            if(p[0]!=total||p[1]!=0x29||!p[2]||chars&~255u||(chars&3)>1||((chars>>3)&3)>1||
               bitmap>hub->packet||(p[7]&1))return 0;
            if(hub->protocol==2&&!hub->alt_selected)return 0;
            /* A bus-powered hub's configuration current excludes its ports,
             * each of which may draw one unit load (USB 2.0 section 11.13). */
            if(hub->bus_powered&&hub->max_power_ma+100u*p[2]>upstream_ma(n->control_device))return 0;
            if(bytes==sizeof(hub->descriptor_prefix)&&bytes<total&&!hub->descriptor_bytes){
                memcpy(hub->descriptor_prefix,p,bytes);hub->descriptor_bytes=(uint8_t)total;return 1;
            }
            if(bytes!=total||(hub->descriptor_bytes&&memcmp(hub->descriptor_prefix,p,sizeof(hub->descriptor_prefix)))||
               (p[7+bitmap-1]&~((2u<<(p[2]%8))-1)))return 0;
            for(unsigned i=0;i<bitmap;++i)if(p[7+bitmap+i]!=UINT8_MAX)return 0;
            if(!hub_allocate_ports(hub,p[2]))return 0;
            hub->ttt=(chars>>5)&3;hub->power_good_2ms=p[5];
            hub->configure_pending=1;return 1;
        }
        if(s[1]==0&&s[0]==0x80){
            if(bytes!=2||(le16(p)&~3u)||(p[0]&1)==hub->bus_powered)return 0;hub->device_power=1;return 1;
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
                    if(!n->generic_host&&hub->connected_ports>=(n->dual_leaf?2u:1u))return 0;
                    hub_set(connected,port);++hub->connected_ports;hub->selected_port=port;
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
        n->msc_luns=(unsigned)p[0]+1;return 1;
    }
    /* UAC1 Feature Unit GET_CUR/MIN/MAX/RES values; hcd_setup_send bounded
     * the request and the length matched it exactly. */
    if(s[0]==0xa1&&s[1]>=0x81&&s[1]<=0x84)return desc->kind==A733_USB2_DEVICE_AUDIO;
    if(s[0]==0x81&&s[1]==6&&s[3]==0x22)return desc->kind==A733_USB2_DEVICE_HID&&bytes==n->hid.descriptor_bytes;
    if(s[0]!=0x80||s[1]!=6||bytes<2||p[1]!=s[3])return 0;
    if(s[3]==1){
        unsigned speed=device->speed,is_hub=p[4]==9;
        /* A nested hub is a USB2 high-speed hub below another high-speed hub,
         * admitted while its tier stays within the configured hub_tiers. */
        unsigned nested=n->control_device&&device->tier>=1&&device->tier<n->hub_tiers&&speed==3&&(p[6]==1||p[6]==2);
        if(!n->control_device&&n->platform.config.topology_mode&&
           is_hub!=(n->platform.config.topology_mode==2))return 0;
        /* The negotiated speed fixes the link and EP0 format. USB 3.x
         * device revisions can all describe a 5 Gb/s SuperSpeed device. */
        if(speed==4&&(p[3]!=3||(p[2]>>4)>9||(p[2]&15)>9||p[7]!=9))return 0;
        if(p[0]!=18||(!n->generic_host&&(p[5]||(!is_hub&&(p[4]||p[6]))))||
           (is_hub&&!nested&&(n->control_device||(speed==4?p[6]!=3:(speed!=3||(p[6]!=1&&p[6]!=2)))))||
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
        if(bytes!=18||!desc->device_probe||memcmp(desc->device_prefix,p,8)||p[17]!=1)return 0;
        if(is_hub){if(!hub)return 0;hub->address=e->address;}
#ifdef SUNSTONE_SYSINFO
        if(os_obs_usb_attach)os_obs_usb_attach(&desc->observation,n->core.usb2_port,device->route,p[4],le16(p+8),le16(p+10));
#endif
        return 1;
    }
    if(s[3]==2){
        unsigned total=bytes>=4?le16(p+2):0,is_hub=desc->kind==A733_USB2_DEVICE_HUB,ss=device->speed==4;
        /* Self power (bmAttributes 0xc0), or bus power (0x80) when admitted. */
        unsigned powered=(p[7]&0xc0)==0xc0||(n->bus_powered_hubs&&!ss&&(p[7]&0xc0)==0x80);
        unsigned audio=CFG_TUH_AUDIO&&n->audio_capture&&!is_hub&&(device->speed==1||device->speed==3)&&
            bytes>=9&&p[4]>=2&&p[4]<=4&&total>9&&total<=CFG_TUH_ENUMERATION_BUFSIZE;
        if(ss&&(!ssdata->ss_ready||(p[8]*8u>900u||p[8]*8u>n->platform.typec->config.source_ma)))return 0;
        if(!ss&&p[8]*2u>upstream_ma(n->control_device))return 0;
        if(is_hub&&!hub)return 0;
        if(n->generic_host&&!is_hub){
            if(bytes<9||p[0]!=9||!p[4]||p[4]>32||p[5]!=1||!(p[7]&128)||
               total<9||total>CFG_TUH_ENUMERATION_BUFSIZE||(p[7]&31))return 0;
            if(bytes==9){if(desc->configuration_probe)return 0;memcpy(desc->configuration_prefix,p,9);desc->configuration_probe=1;return 1;}
            if(bytes!=total||!desc->configuration_probe||memcmp(desc->configuration_prefix,p,9))return 0;
            if(generic_configuration(&desc->generic,p,bytes)){
#if SUNSTONE_USB_HOST_GENERIC
                unsigned video=0;
                for(unsigned i=0;i<32;++i)video|=desc->generic.classes[i]==14;
                if(video){
                    if(camera.address&&camera.address!=e->address){
                        if(camera.active||camera.starting||camera.bulk_token||camera.control_pending)return 0;
                        for(unsigned i=0;i<camera.stream.frames;++i)if(camera.stream.frame[i].state==2)return 0;
                    }
                    camera.failed=camera.refused=camera.bulk_bytes=0;
                    if(sunstone_uvc_descriptors(&camera.catalog,p,bytes)!=0)return 0;
                    camera.address=e->address;
                }
#endif
                return 1;
            }
            /* Existing storage/audio profiles retain their class-specific checks. */
        }
        if(bytes<9||p[0]!=9||(!audio&&p[4]!=1)||p[5]!=1||!(p[7]&128)||p[8]>250||
           (is_hub?(total!=(ss?31u:hub->protocol==2?41u:25u)||!powered||(p[7]&31)):
            audio?0:(ss?(total!=40&&total!=44):(total!=32&&total!=34))))return 0;
        if(bytes==9){if(desc->configuration_probe)return 0;memcpy(desc->configuration_prefix,p,9);desc->configuration_probe=1;return 1;}
        if(bytes!=total||!desc->configuration_probe||memcmp(desc->configuration_prefix,p,9)||p[9]!=9||p[10]!=4||p[11]||p[12])return 0;
        if(audio){
            if(n->audio_seen||n->msc_seen||n->hid_seen||!audio_configuration(e->address,p,total,device->speed))return 0;
            n->audio_seen=1;desc->kind=A733_USB2_DEVICE_AUDIO;n->kind=A733_USB2_DEVICE_AUDIO;return 1;
        }
        if(is_hub){
            hub->bus_powered=!(p[7]&0x40);hub->max_power_ma=p[8]*2u;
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
        if(bytes==(ss?40u:34u)){
            unsigned ep=p[29],packet=le16(p+31),interval=p[33];
            if(p[13]!=1||p[14]!=3||p[15]>1||p[16]>2||(!p[15]&&p[16])||
               (p[15]&&!p[16])||p[18]!=9||p[19]!=0x21||p[23]!=1||p[24]!=0x22||
               !le16(p+25)||le16(p+25)>256||p[27]!=7||p[28]!=5||
               ep&~0x8fu||!(ep&128)||!(ep&15)||p[30]!=3||!packet||
               packet>(device->speed==2?8u:64u)||!interval||interval>(device->speed>=3?16u:255u))return 0;
            if(ss&&(p[15]!=1||p[16]!=1||p[34]!=6||p[35]!=0x30||p[36]||p[37]||le16(p+38)!=packet))return 0;
            if(n->hid_seen||n->audio_seen||(n->msc_seen&&!n->dual_leaf))return 0;
            n->hid_seen=1;n->hid_address=e->address;
            desc->kind=A733_USB2_DEVICE_HID;n->kind=n->msc_seen?A733_USB2_DEVICE_DUAL:A733_USB2_DEVICE_HID;n->hid.endpoint=ep;n->hid.packet=packet;n->hid.interval=interval;
            n->hid.subclass=p[15];n->hid.protocol=p[16];n->hid.descriptor_bytes=le16(p+25);return 1;
        }
        if((device->speed!=3&&device->speed!=4)||p[13]!=2||p[14]!=8||p[15]!=6||p[16]!=0x50)return 0;
        unsigned dirs=0,seen=0;
        for(unsigned at=18;at<total;at+=ss?13:7){unsigned ep=p[at+2];
            if(p[at]!=7||p[at+1]!=5||(ep&0x70)||!(ep&15)||p[at+3]!=2||le16(p+at+4)!=(ss?1024u:512u))return 0;
            if(ss){const uint8_t *c=p+at+7;if(c[0]!=6||c[1]!=0x30||c[2]>15||c[3]>16||le16(c+4))return 0;ssdata->ss_burst[!!(ep&128)]=c[2];}
            if(ep&128)n->msc_in=ep;else n->msc_out=ep;
            unsigned bit=1u<<((ep&15)+((ep&128)?16:0));if(seen&bit)return 0;seen|=bit;dirs|=(ep&128)?2:1;}
        if(dirs!=3||n->msc_seen||n->audio_seen||(n->hid_seen&&!n->dual_leaf))return 0;
        n->msc_seen=1;n->address=e->address;desc->kind=A733_USB2_DEVICE_MSC;
        n->kind=n->hid_seen?A733_USB2_DEVICE_DUAL:A733_USB2_DEVICE_MSC;return 1;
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
#if SUNSTONE_USB_HOST_GENERIC
    if(host->generic_host&&transport_notice(event))return;
#endif
    if(event->endpoint&15){
        struct a733_usb2_hub *h=hub_at(event->address);
        if(h){
            if(event->endpoint!=h->endpoint||!h->status_requested||h->status_deferred||
               !h->status_buffer||event->result||event->bytes!=h->status_bytes||
               (h->status_buffer[h->status_bytes-1]&~((2u<<(h->ports%8))-1))){delivery_lost();return;}
            h->status_requested=0;h->status_buffer=NULL;
        }else if(n->hid_seen&&event->address==n->hid_address){
            if(!n->hid.pending||n->hid.event_seen||event->endpoint!=n->hid.endpoint||
               event->address!=n->hid_address||event->result||event->bytes>n->hid.requested){delivery_lost();return;}
            n->hid.event_seen=1;n->hid.event_bytes=event->bytes;
        }else if(!generic_at(event->address)&&(!n->msc_seen||event->address!=n->address||!bot_complete(event))){delivery_lost();return;}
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
#if SUNSTONE_USB_HOST_GENERIC
        halt_forget(~0u); /* Every device of the earlier attachment is gone. */
#endif
        if(n->msc_seen)forget(n->address);if(n->hid_seen)forget(n->hid_address);
        if(n->audio_seen)forget(n->audio.address);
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
        withdraw_msc();withdraw_hid();withdraw_audio();n->control_buffer=NULL;n->control_bytes=0;
#if SUNSTONE_USB_HOST_GENERIC
        halt_forget(~0u);
#endif
        mounted_update();hcd_event_device_remove(0,false);
    }
    else if(event->kind==A733_XHCI_TRANSFER){
        uint64_t now,d=deadline();
        if(!d||!clock_now(&now)||SS_STACK_CALL(a733_xhci.live, host->core.ops.live)(host->core.context,host->core.generation,d)!=1){notice_lost();return;}
#if SUNSTONE_USB_HOST_GENERIC
        /* notify() sets core.notifying until the callback returns. Both
         * delivery paths can mark a loss; owner() bars a second notice. */
        SS_STACK_BOUND_CALLS(a733_usb2_host_notice, halt_notice, 1);
        SS_STACK_BOUND_CALLS(a733_usb2_host_notice, transfer_deliver, 1);
        if(host->generic_host&&halt_notice(event))return;
#endif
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
    if(port||!d||!host->core.runtime||SS_STACK_CALL(a733_xhci.live, host->core.ops.live)(host->core.context,host->core.generation,d)!=1||
        SS_STACK_CALL(a733_xhci.read32, host->core.ops.read32)(host->core.context,host->core.runtime,&v)!=1)return 0;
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
#if SUNSTONE_USB_HOST_GENERIC
    /* Detach revokes bounced caller destinations before freeing report storage.
     * TinyUSB's class-unmount callback runs before hcd_device_close. */
    if(host->generic_host&&address&&address<=a733_tinyusb_slot_count()){
        for(unsigned i=0;i<CFG_TUH_HID;++i){
            struct sunstone_usb_hid *state=&generic_hid[address-1][i];
            (void)sunstone_usb_hid_unmount(state,state->generation);
        }
    }
#endif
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
        unsigned found=0;
        for(unsigned i=0;i<generic->endpoints;++i){const struct a733_usb2_generic_endpoint *q=&generic->endpoint[i];
            found|=q->address==e->bEndpointAddress&&q->type==e->bmAttributes.xfer&&q->packet==tu_unaligned_read16(&e->wMaxPacketSize)&&q->interval==e->bInterval;}
        if(!found)return false;
        if(e->bmAttributes.xfer==TUSB_XFER_INTERRUPT)return a733_xhci_open_interrupt(&host->core,address,e->bEndpointAddress,tu_edpt_packet_size(e),e->bInterval,d);
        if(e->bmAttributes.xfer==TUSB_XFER_ISOCHRONOUS)return a733_xhci_open_isoch(&host->core,address,e->bEndpointAddress,tu_unaligned_read16(&e->wMaxPacketSize),e->bInterval,d);
        return a733_xhci_open(&host->core,address,e->bEndpointAddress,e->bmAttributes.xfer,tu_edpt_packet_size(e),d);
    }
    if(e->bmAttributes.xfer==TUSB_XFER_ISOCHRONOUS){
        /* Only an admitted audio capture alternate setting, as TinyUSB's audio
         * class opens it for the selected configuration. */
        const struct a733_usb2_audio *a=&host->audio;unsigned packet=tu_edpt_packet_size(e);
        if(!host->audio_mounted||address!=a->address||e->bEndpointAddress!=a->endpoint||!a->starting)return false;
        for(unsigned i=0;i<a->alternates;++i)
            if(a->alternate[i].interface==a->interface&&a->alternate[i].packet==packet&&a->alternate[i].interval==e->bInterval)
                return a733_xhci_open_isoch(&host->core,address,e->bEndpointAddress,packet,e->bInterval,d);
        return false;
    }
    if(e->bmAttributes.xfer==TUSB_XFER_INTERRUPT){
        const struct a733_usb2_hub *hub=hub_at(address);
        if(hub)
            return e->bEndpointAddress==hub->endpoint&&tu_unaligned_read16(&e->wMaxPacketSize)==hub->packet&&
              e->bInterval==hub->interval&&a733_xhci_open_interrupt(&host->core,address,e->bEndpointAddress,hub->packet,e->bInterval,d);
        return (speed!=4||ssdata->ss_ready)&&host->hid_seen&&address==host->hid_address&&e->bEndpointAddress==host->hid.endpoint&&
          tu_unaligned_read16(&e->wMaxPacketSize)==host->hid.packet&&e->bInterval==host->hid.interval&&
          a733_xhci_open_interrupt(&host->core,address,e->bEndpointAddress,host->hid.packet,e->bInterval,d);
    }
    int ok=a733_xhci_open(&host->core,address,e->bEndpointAddress,e->bmAttributes.xfer,tu_edpt_packet_size(e),d);
    if(ok&&speed==4&&(e->bEndpointAddress&15))
        ok=ssdata->ss_ready&&host->msc_seen&&address==host->address&&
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
    }else if(desc->kind==A733_USB2_DEVICE_HID&&!index){
        valid=(setup[0]==0x81&&setup[1]==6&&value==0x2200&&len==host->hid.descriptor_bytes)||
          (setup[0]==0x21&&!len&&!value&&(setup[1]==0x0a||(setup[1]==0x0b&&host->hid.subclass==1)));
    }else if(desc->kind==A733_USB2_DEVICE_AUDIO&&address==host->audio.address){
        /* SET_INTERFACE to a streaming alternate, Feature Unit volume or mute
         * GET requests (UAC1 section 5.2.2.4) and the endpoint sampling
         * frequency SET_CUR (section 5.2.3.2.3.1). */
        const struct a733_usb2_audio *a=&host->audio;unsigned alternate=0;
        for(unsigned i=0;i<a->alternates;++i)alternate|=a->alternate[i].interface==index&&a->alternate[i].alternate==value;
        valid=(setup[0]==1&&setup[1]==11&&!len&&index<32&&(a->streaming&(1u<<index))&&(!value||alternate))||
          (setup[0]==0xa1&&setup[1]>=0x81&&setup[1]<=0x84&&(index&255)==a->control_interface&&
            ((a->features[index>>13]>>((index>>8)&31))&1)&&
            ((value>>8)==1||(value>>8)==2)&&(len==1||len==2))||
          (setup[0]==0x22&&setup[1]==1&&value==0x0100&&index==a->endpoint&&len==3&&a->starting);
    }else if(desc->kind==A733_USB2_DEVICE_MSC){
        valid=setup[0]==0xa1&&setup[1]==0xfe&&!value&&!index&&len==1;
        if(address==host->address&&host->read_pending&&!value&&!len){
            valid|=host->bot_recovery==2&&setup[0]==0x21&&setup[1]==0xff&&!index;
            valid|=setup[0]==2&&setup[1]==1&&
                ((host->bot_recovery==4&&index==host->msc_in)||(host->bot_recovery==6&&index==host->msc_out));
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
    if(!valid){if(!enumerating(di))lost();return false;}
    if(!a733_xhci_setup(&host->core,address,setup,d))return false;
    host->control_address=address;host->control_device=di;memcpy(host->control_setup,setup,8);return true;
}
bool hcd_edpt_xfer(uint8_t port,uint8_t address,uint8_t ep,uint8_t *buffer,uint16_t bytes)
{
    uint64_t d=deadline();if(port||!d)return false;
    if(ep&15){
        struct a733_usb2_hub *hub=hub_at(address);
        if(hub){
            if(ep!=hub->endpoint||bytes!=hub_bitmap_bytes(hub->ports)||buffer!=hub->port_bits||
               hub->status_requested||!hub->local_power||hub->powered_ports!=hub->ports||
               SS_STACK_CALL(a733_xhci.outside, host->core.ops.outside)(host->core.context,buffer,bytes)!=1){lost();return false;}
            hub->status_requested=hub->status_deferred=1;hub->status_buffer=buffer;hub->status_bytes=bytes;
            return true;
        }
        if(host->hid_seen&&address==host->hid_address){
            if(!host->hid.pending||host->hid.pending_buffer||ep!=host->hid.endpoint||bytes!=host->hid.packet||!buffer){lost();return false;}
            host->hid.pending_buffer=buffer;host->hid.requested=bytes;
        }else if(host->audio_seen&&address==host->audio.address){
            /* One class request per packet; the poll copies the oldest
             * completed packet into it. */
            struct a733_usb2_audio *a=&host->audio;
            if(!host->audio_mounted||(!a->starting&&!a->started)||a->pending_buffer||ep!=a->endpoint||bytes!=a->packet||
               !buffer||SS_STACK_CALL(a733_xhci.outside, host->core.ops.outside)(host->core.context,buffer,bytes)!=1||
               !a733_xhci_isoch_start(&host->core,address,ep)){lost();return false;}
            a->pending_buffer=buffer;a->pending_bytes=bytes;return true;
        }else if(!generic_at(address)&&(!host->msc_seen||address!=host->address||!bot_submit(ep,buffer,bytes))){lost();return false;}
    }
    if(host->audio_seen&&address==host->audio.address&&ep==0&&bytes&&
       (host->control_setup[0]!=0x22||bytes!=3||!buffer||le24(buffer)!=host->audio.rate)){lost();return false;}
    if(!generic_at(address)&&a733_xhci_device_speed(&host->core,address)==4&&ep==0&&bytes&&
       (host->control_setup[1]!=48||bytes!=6||!buffer||memcmp(buffer,host->descriptors[host->control_device].ss.ss_sel,6))){lost();return false;}
    int ok=a733_xhci_transfer(&host->core,address,ep,buffer,bytes,d);
    if(!ok&&(ep&15))lost();
#if SUNSTONE_USB_HOST_GENERIC
    if(ok&&(ep&15)&&host->generic_host&&generic_at(address))halt_submitted(address,ep,buffer,bytes,0);
#endif
    if(ok&&ep==128&&bytes){host->control_buffer=buffer;host->control_bytes=bytes;}
    return ok;
}
bool hcd_edpt_abort_xfer(uint8_t port,uint8_t address,uint8_t ep)
{
    if(!owner()||port)return false;
    /* TinyUSB completes the aborted control request itself; a data stage's destination is revoked by the core. */
    if(!(ep&15)&&address==host->control_address){host->control_buffer=NULL;host->control_bytes=0;}
#if SUNSTONE_USB_HOST_GENERIC
    if((ep&15)&&host->generic_host&&halt_abort(address,ep,0))return true; /* Its transfer is off the ring. */
#endif
    return a733_xhci_abort(&host->core,address,ep);
}
/* Generic class clear-halt has no asynchronous completion contract here. The
 * bounded BOT owner calls the core only after each control request completes. */
bool hcd_edpt_clear_stall(uint8_t port,uint8_t address,uint8_t ep)
{(void)port;(void)address;(void)ep;lost();return false;}
bool hcd_dcache_clean(const void *p,uint32_t z){(void)p;(void)z;return owner();}
bool hcd_dcache_invalidate(const void *p,uint32_t z){(void)p;(void)z;return owner();}
bool hcd_dcache_clean_invalidate(const void *p,uint32_t z){(void)p;(void)z;return owner();}
void tuh_msc_mount_cb(uint8_t address)
{
    if(!owner()||!host->msc_seen||address!=host->address||host->msc_mounted||host->bot_phase||host->bot_stage){lost();return;}
    host->blocks=tuh_msc_get_block_count(address,0);host->block_bytes=tuh_msc_get_block_size(address,0);
    if(!host->msc_luns||tuh_msc_get_maxlun(address)!=host->msc_luns){lost();return;}
    unsigned readable=0;
    for(unsigned i=0;i<host->msc_luns;++i)
        readable|=tuh_msc_get_block_count(address,(uint8_t)i)&&tuh_msc_get_block_size(address,(uint8_t)i)==512;
    if(!readable){lost();return;}
    host->address=address;host->msc_mounted=1;host->read_failed=host->read_pending=host->read_complete=0;mounted_update();
}
/* TinyUSB closes a class only while removing its device; the device close
 * that follows decides whether its slot can be torn down. */
void tuh_msc_umount_cb(uint8_t address)
{
    if(!owner()||!host->msc_seen||address!=host->address){lost();return;}
    withdraw_msc();mounted_update();
}
static bool read_complete(uint8_t address,const tuh_msc_complete_data_t *d)
{
    if(!owner()||address!=host->address||!host->read_pending||!d||d->user_arg!=(uintptr_t)host||
        d->scsi_data!=host->sector||d->cbw->lun!=host->read_lun||host->bot_phase||host->bot_stage||host->bot_opcode!=0x28||
        host->bot_received!=512||host->bot_status||d->csw->status){lost();return false;}
    host->read_complete=1;return true;
}
unsigned a733_usb2_luns(struct a733_usb2_native *n)
{return n==host&&owner()&&n->msc_mounted?n->msc_luns:0;}
uint32_t a733_usb2_lun_sectors(struct a733_usb2_native *n,unsigned lun)
{
    if(lun>=a733_usb2_luns(n)||tuh_msc_get_block_size((uint8_t)n->address,(uint8_t)lun)!=512)return 0;
    return tuh_msc_get_block_count((uint8_t)n->address,(uint8_t)lun);
}
int a733_usb2_read_lun_sector(struct a733_usb2_native *n,unsigned lun,uint32_t lba,uint64_t d)
{
    uint64_t now;if(n!=host||!clock_now(&now)||!n->msc_mounted||n->read_pending||n->read_complete||
        n->read_failed||lba>=a733_usb2_lun_sectors(n,lun)||d<=now)return 0;
    if(SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,d)!=1)return 0;
    if(!a733_xhci_read_recovery(&n->core,n->address))return 0;
    n->read_deadline=d;n->read_pending=1;n->bot_retried=0;n->read_lun=lun;
    if(!tuh_msc_read10((uint8_t)n->address,(uint8_t)lun,n->sector,lba,1,
                      USBH_STACK_BIND(msc_complete, read_complete),(uintptr_t)n)){lost();return 0;}
    return 1;
}
int a733_usb2_read_sector(struct a733_usb2_native *n,uint32_t lba,uint64_t d)
{return a733_usb2_read_lun_sector(n,0,lba,d);}
int a733_usb2_read_result(struct a733_usb2_native *n,uint8_t out[512])
{
    uint64_t now;if(n!=host||!clock_now(&now)||n->read_failed)return -1;
    if(!n->read_pending||!n->read_complete)return 0;
    if(now>=n->read_deadline){lost();return -1;}
    if(!out||!a733_usb2_platform_outside(&n->platform,out,512))return -1;
    int live=SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,n->read_deadline);
    if(live<0){lost();return -1;}if(!live)return 0;
    memcpy(out,n->sector,512);n->read_pending=0;n->read_complete=0;return 1;
}
void tuh_hid_mount_cb(uint8_t address,uint8_t instance,const uint8_t *descriptor,uint16_t bytes)
{
#if SUNSTONE_USB_HOST_GENERIC
    if(owner()&&generic_at(address)){
        if(!address||address>a733_tinyusb_slot_count()||instance>=CFG_TUH_HID||hid_generation==UINT64_MAX){lost();return;}
        struct sunstone_usb_hid *state=&generic_hid[address-1][instance];
        if(sunstone_usb_hid_mount(state,address,instance,++hid_generation,descriptor,bytes,
            A733_XHCI_TRANSFER_BYTES,input_emit,input_context))
            (void)a733_tinyusb_hid_receive(address,instance,state->input,(uint16_t)state->input_bytes);
        return;
    }
#endif
    uint64_t now;
    if(!owner()||!host->hid_seen||address!=host->hid_address||host->hid_mounted||instance||
       !a733_xhci_device_speed(&host->core,address)||!descriptor||bytes!=host->hid.descriptor_bytes||
       !bytes||bytes>sizeof(host->hid.descriptor)||!clock_now(&now)||
       SS_STACK_CALL(a733_xhci.live, host->core.ops.live)(host->core.context,host->core.generation,A733_USB2_NO_DEADLINE)!=1){lost();return;}
    memcpy(host->hid.descriptor,descriptor,bytes);if(!host->dual_leaf)host->address=address;host->hid_mounted=1;mounted_update();
}
void tuh_hid_umount_cb(uint8_t address,uint8_t instance)
{
#if SUNSTONE_USB_HOST_GENERIC
    if(owner()&&host->generic_host&&address&&address<=a733_tinyusb_slot_count()&&instance<CFG_TUH_HID)return;
#endif
    if(!owner()||!host->hid_seen||address!=host->hid_address||instance){lost();return;}
    withdraw_hid();mounted_update();
}
void tuh_hid_report_received_cb(uint8_t address,uint8_t instance,const uint8_t *report,uint16_t bytes)
{
    if(!owner()){lost();return;}
#if SUNSTONE_USB_HOST_GENERIC
    if(generic_at(address)&&address&&address<=a733_tinyusb_slot_count()&&instance<CFG_TUH_HID){
        struct sunstone_usb_hid *state=&generic_hid[address-1][instance];
        (void)sunstone_usb_hid_report(state,state->generation,report,bytes);
        (void)a733_tinyusb_hid_receive(address,instance,state->input,(uint16_t)state->input_bytes);return;
    }
#endif
    uint64_t now;struct a733_usb2_hid *h=&host->hid;
    /* Pinned TinyUSB ignores result in hidh_xfer_cb. Only the HCD's validated
     * successful event may reach this callback, including actual short/ZLP. */
    if(!owner()||!host->hid_mounted||address!=host->hid_address||instance||
       !h->pending||h->complete||!h->event_seen||report!=h->pending_buffer||
       bytes!=h->event_bytes||bytes>sizeof(h->copied)||h->sequence==UINT64_MAX||
       !clock_now(&now)||now>=h->deadline||
       SS_STACK_CALL(a733_xhci.live, host->core.ops.live)(host->core.context,host->core.generation,h->deadline)!=1){lost();return;}
    memset(h->copied,0,sizeof(h->copied));memcpy(h->copied,report,bytes);
    h->pending_buffer=NULL;++h->sequence;h->complete=1;
}
enum a733_usb2_device_kind a733_usb2_device_kind(struct a733_usb2_native *n)
{return n==host&&owner()&&n->mounted?n->kind:A733_USB2_DEVICE_NONE;}
int a733_usb2_hid_receive(struct a733_usb2_native *n,uint64_t d)
{
    uint64_t now;
    if(n!=host||!clock_now(&now)||!n->hid_mounted||
       n->hid.pending||n->hid.complete||d<=now)return 0;
    if(SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,d)!=1)return 0;
    n->hid.deadline=d;n->hid.pending=1;n->hid.event_seen=0;n->hid.event_bytes=0;
    if(!tuh_hid_receive_report((uint8_t)n->hid_address,0)){lost();return 0;}return 1;
}
int a733_usb2_hid_result(struct a733_usb2_native *n,struct a733_usb2_hid_report *out)
{
    uint64_t now;
    if(n!=host||!clock_now(&now)||!n->hid_mounted)return -1;
    if(!n->hid.pending||!n->hid.complete)return 0;
    if(now>=n->hid.deadline){lost();return -1;}
    if(!out||!a733_usb2_platform_outside(&n->platform,out,sizeof(*out)))return -1;
    int live=SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,n->hid.deadline);
    if(live<0){lost();return -1;}if(!live)return 0;
    struct a733_usb2_hid_report value={.generation=n->core.generation,.sequence=n->hid.sequence,
      .bytes=n->hid.event_bytes,.address=(uint8_t)n->hid_address,.interface=0,.protocol=(uint8_t)n->hid.protocol,
      .endpoint=(uint8_t)n->hid.endpoint,.speed=(uint8_t)a733_xhci_device_speed(&n->core,n->hid_address)};
    memcpy(value.data,n->hid.copied,value.bytes);
    if(!clock_now(&now)||now>=n->hid.deadline||
       SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,n->hid.deadline)!=1){lost();return -1;}
    memcpy(out,&value,sizeof(value));n->hid.pending=n->hid.complete=n->hid.event_seen=0;return 1;
}
#if CFG_TUH_AUDIO
/* The single audio function is TinyUSB audio index 0. */
static unsigned capture_stream(void)
{
    for(unsigned i=0;i<tuh_audio_stream_count(0);++i)
        if(tuh_audio_stream_direction(0,(uint8_t)i)==TUH_AUDIO_STREAM_CAPTURE)return i;
    return 0xff;
}
void tuh_audio_mount_cb(uint8_t index)
{
    struct a733_usb2_audio *a=&host->audio;
    if(!owner()||index||!host->audio_seen||host->audio_mounted||tuh_audio_get_dev_addr(0)!=a->address||
       capture_stream()==0xff||SS_STACK_CALL(a733_xhci.live, host->core.ops.live)(host->core.context,host->core.generation,A733_USB2_NO_DEADLINE)!=1){lost();return;}
    a->stream=capture_stream();host->audio_mounted=1;mounted_update();
}
void tuh_audio_umount_cb(uint8_t index)
{
    if(!owner()||index||!host->audio_seen){lost();return;}
    withdraw_audio();mounted_update();
}
void tuh_audio_capture_cb(uint8_t index,uint8_t stream,uint16_t bytes)
{
    struct a733_usb2_audio *a=&host->audio;
    if(!owner()||index||stream!=a->stream||!a->started||!a->channels){lost();return;}
    a->written+=bytes/(2u*a->channels);
}
/* Start completes after SET_INTERFACE, the optional sampling-frequency
 * SET_CUR and the first packet request. Any failure ends the session. */
void tuh_audio_event_cb(uint8_t index,uint8_t stream,tuh_audio_event_t event,tusb_xfer_result_t result)
{
    struct a733_usb2_audio *a=&host->audio;
    if(!owner()||index||stream!=a->stream||event!=TUH_AUDIO_EVENT_START_COMPLETE||
       result!=XFER_RESULT_SUCCESS||!a->starting){lost();return;}
    a->starting=0;a->started=1;
}
int a733_usb2_audio_start(struct a733_usb2_native *n,uint32_t rate,unsigned channels,uint64_t d)
{
    uint64_t now;struct a733_usb2_audio *a=&n->audio;
    if(n!=host||!clock_now(&now)||!n->audio_mounted||a->starting||a->started||!rate||!channels||
       d<=now||SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,d)!=1)return 0;
    unsigned config=0xff;
    for(unsigned i=0;i<tuh_audio_config_count(0,(uint8_t)a->stream);++i){
        tuh_audio_stream_config_t c;
        if(tuh_audio_config_get(0,(uint8_t)a->stream,(uint8_t)i,&c)&&c.dir==TUH_AUDIO_STREAM_CAPTURE&&
           c.format==TUH_AUDIO_FORMAT_S16_LE&&c.sample_rate==rate&&c.channels==channels){config=i;break;}
    }
    if(config==0xff)return 0;
    a->rate=rate;a->channels=channels;a->start_deadline=d;a->starting=1;a->written=a->read=0;
    if(!tuh_audio_configure(0,(uint8_t)a->stream,(uint8_t)config)){lost();return 0;}
    a->packet=0;
    const struct a733_xhci_isoch *iso=&n->core.isoch;
    if(iso->device){
        const struct a733_xhci_device *dev=&n->core.devices[iso->device-1];
        if(dev->address==a->address)a->packet=dev->endpoints[iso->endpoint].packet;
    }
    if(!a->packet||!tuh_audio_start(0,(uint8_t)a->stream)){lost();return 0;}
    return 1;
}
int a733_usb2_audio_read(struct a733_usb2_native *n,struct a733_usb2_audio_block *out)
{
    uint64_t now;struct a733_usb2_audio *a=&n->audio;
    if(n!=host||!clock_now(&now)||!n->audio_mounted||!a->started)return -1;
    if(!out||!a733_usb2_platform_outside(&n->platform,out,sizeof(*out)))return -1;
    uint32_t available=tuh_audio_read_available(0,(uint8_t)a->stream),limit=A733_USB2_AUDIO_BLOCK_BYTES/(2u*a->channels);
    if(!available)return 0;
    int live=SS_STACK_CALL(a733_xhci.live, n->core.ops.live)(n->core.context,n->core.generation,A733_USB2_NO_DEADLINE);
    if(live<0){lost();return -1;}if(!live)return 0;
    memset(out,0,sizeof(*out));
    uint32_t frames=tuh_audio_read(0,(uint8_t)a->stream,out->data,available<limit?available:limit);
    if(!frames||frames>available){lost();return -1;}
    a->read+=frames;
    uint64_t held=a->read+tuh_audio_read_available(0,(uint8_t)a->stream),overwritten=a->written>held?a->written-held:0;
    out->generation=n->core.generation;out->sequence=++a->sequence;out->rate=a->rate;out->frames=frames;
    out->dropped=n->core.isoch.dropped;out->overruns=n->core.isoch.overruns;
    out->overwritten=overwritten>UINT32_MAX?UINT32_MAX:(uint32_t)overwritten;
    out->address=(uint8_t)a->address;out->interface=(uint8_t)a->interface;out->endpoint=(uint8_t)a->endpoint;
    out->speed=(uint8_t)a733_xhci_device_speed(&n->core,a->address);out->channels=(uint8_t)a->channels;out->sample_bytes=2;
    return 1;
}
#else
int a733_usb2_audio_start(struct a733_usb2_native *n,uint32_t rate,unsigned channels,uint64_t d)
{(void)n;(void)rate;(void)channels;(void)d;return 0;}
int a733_usb2_audio_read(struct a733_usb2_native *n,struct a733_usb2_audio_block *out){(void)n;(void)out;return -1;}
#endif

#if SUNSTONE_USB_HOST_GENERIC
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
        if(complete)SS_STACK_CALL(sunstone_usb_transport.complete, complete)(context,result,actual);
    }
}
static void transport_retire(void)
{
    /* CDC RX is submitted by its upstream class, outside transport_requests.
     * Disable Slot (detach 3) proves drain even while application leases keep
     * the record reserved; no missing callback is treated as DMA completion. */
    for(unsigned address=1;address<=a733_tinyusb_slot_count();++address){
        unsigned active=0;
        for(unsigned j=0;j<a733_xhci_device_count(&host->core);++j){const struct a733_xhci_device *d=&host->core.devices[j];
            if(d->address==address&&d->slot&&d->detach!=3)active=1;}
        if(!active)os_usb_serial_native_quiesce((uint8_t)address);
    }
    for(unsigned i=0;i<32;++i){
        struct transport_request *r=&transport_requests[i];if(!r->used)continue;
        unsigned live=0;
        for(unsigned j=0;j<a733_xhci_device_count(&host->core);++j){const struct a733_xhci_device *d=&host->core.devices[j];
            if(d->address==r->address&&d->slot&&d->detach!=3)live=1;}
        if(!live){sunstone_usb_complete complete=r->complete;void *context=r->context;r->used=0;if(complete)SS_STACK_CALL(sunstone_usb_transport.complete, complete)(context,2,0);}
    }
}

/* Cancels wait for the host step, after TinyUSB has drained its events, so a control request is never between
 * stages when the core sees it. One transfer per endpoint is outstanding, so one cancel per endpoint bounds the list. */
#define TRANSPORT_CANCELS A733_XHCI_DMA_ENDPOINTS
static struct { unsigned used,address,endpoint; } transport_cancels[TRANSPORT_CANCELS];
static int transport_cancel(struct sunstone_usb_transport *t,uint8_t address,uint8_t ep)
{
    if(!owner()||t!=&host->transport||!host->generic_host)return 0;
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(transport_cancels[i].used&&transport_cancels[i].address==address&&transport_cancels[i].endpoint==ep)return 1;
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(!transport_cancels[i].used){
        transport_cancels[i].used=1;transport_cancels[i].address=address;transport_cancels[i].endpoint=ep;return 1;}
    return 0;
}
/* Owner work the host step must run: queued cancels, an abort to deliver, or direct completions. */
static int transport_pending(void)
{
    for(unsigned i=0;i<TRANSPORT_CANCELS;++i)if(transport_cancels[i].used)return 1;
    for(unsigned i=0;i<32;++i)if(transport_requests[i].used&&transport_requests[i].direct&&transport_requests[i].done)return 1;
    return 0;
}
static void transport_cancels_run(void)
{
    for(unsigned i=0;i<TRANSPORT_CANCELS&&!host->failed;++i)if(transport_cancels[i].used){
        transport_cancels[i].used=0;const uint8_t address=(uint8_t)transport_cancels[i].address;
        /* TinyUSB owns a control request's stages: its abort completes the request (ABORTED) and cancels the stage on
         * the ring quietly. A data transfer completes through the core's notice with result 3. */
        if(!transport_cancels[i].endpoint)(void)tuh_edpt_abort_xfer(address,0);
        else if(!halt_abort(address,transport_cancels[i].endpoint,1))(void)a733_xhci_cancel(&host->core,address,transport_cancels[i].endpoint);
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
    unsigned used,state,address,endpoint,direct,bytes,moved,retry_ms;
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
    h->moved+=event->bytes;h->event=*event;h->state=HALT_CLEAR_DUE;h->retry_at=0;return 1;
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
    if(!h||h->state==HALT_IDLE||h->state==HALT_REARMED)return 0;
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
            tuh_xfer_t xfer={.daddr=(uint8_t)h->address,.ep_addr=0,.setup=&h->setup,.buffer=NULL,.complete_cb=USBH_STACK_BIND(control_complete, halt_cleared),.user_data=h->ticket};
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
    if(complete)SS_STACK_CALL(sunstone_usb_transport.complete, complete)(context,xfer->result==XFER_RESULT_SUCCESS?0:xfer->result==XFER_RESULT_STALLED?1:
        xfer->result==XFER_RESULT_TIMEOUT||xfer->result==XFER_RESULT_ABORTED?3:2,actual);
}
static struct transport_request *transport_request(struct sunstone_usb_transport *t,sunstone_usb_complete complete,void *context)
{
    if(!owner()||t!=&host->transport||!host->generic_host||transport_ticket==UINTPTR_MAX)return NULL;
    for(unsigned i=0;i<32;++i)if(!transport_requests[i].used){
        transport_requests[i]=(struct transport_request){.used=1,.ticket=++transport_ticket,.complete=complete,.context=context};return &transport_requests[i];}
    return NULL;
}
static int transport_control(struct sunstone_usb_transport *t,uint8_t address,const uint8_t setup[8],uint8_t *buffer,sunstone_usb_complete complete,void *context)
{
    if(!setup)return 0;
    struct transport_request *r=transport_request(t,complete,context);if(!r)return 0;
    r->address=address;memcpy(&r->setup,setup,8);
    tuh_xfer_t xfer={.daddr=address,.ep_addr=0,.setup=&r->setup,.buffer=buffer,.complete_cb=USBH_STACK_BIND(control_complete, transport_done),.user_data=r->ticket};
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
    struct transport_request *r=transport_request(t,complete,context);if(!r)return 0;
    r->address=address;r->endpoint=ep;
    tuh_xfer_t xfer={.daddr=address,.ep_addr=ep,.buffer=buffer,.buflen=(uint16_t)bytes,.complete_cb=USBH_STACK_BIND(endpoint_complete, transport_done),.user_data=r->ticket};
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
    struct transport_request *r=transport_request(t,complete,context);if(!r)return 0;
    r->address=address;r->endpoint=ep;r->direct=1;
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
static const struct sunstone_usb_transport_ops transport_ops={transport_control,transport_open,transport_submit,transport_acquire,transport_release,transport_submit_direct,transport_cancel,transport_halts};
void a733_usb2_set_input(struct a733_usb2_native *n,sunstone_hid_emit emit,void *context)
{if(n&&n->self==n){input_emit=emit;input_context=context;}}
int a733_usb2_generic_enable(struct a733_usb2_native *n)
{
    if(!n||n->self!=n||n->stack_started)return 0;
    SS_STACK_TABLE(sunstone_usb_transport_ops.control, transport_ops, control);
    SS_STACK_TABLE(sunstone_usb_transport_ops.open, transport_ops, open);
    SS_STACK_TABLE(sunstone_usb_transport_ops.submit, transport_ops, submit);
    SS_STACK_TABLE(sunstone_usb_transport_ops.acquire, transport_ops, acquire);
    SS_STACK_TABLE(sunstone_usb_transport_ops.release, transport_ops, release);
    SS_STACK_TABLE(sunstone_usb_transport_ops.submit_direct, transport_ops, submit_direct);
    SS_STACK_TABLE(sunstone_usb_transport_ops.cancel, transport_ops, cancel);
    SS_STACK_TABLE(sunstone_usb_transport_ops.halts, transport_ops, halts);
    n->generic_host=1;n->transport=(struct sunstone_usb_transport){&transport_ops,n,n->platform.config.identity};return 1;
}
struct sunstone_usb_transport *a733_usb2_transport(struct a733_usb2_native *n)
{return n&&n->self==n&&n->generic_host?&n->transport:NULL;}
int a733_usb2_device_report(const struct a733_usb2_native *n,unsigned index,struct a733_usb2_device_report *out)
{
    if(!n||n->self!=n||!n->generic_host||!n->descriptors||index>=a733_xhci_device_count(&n->core)||!out)return 0;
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
#else
int a733_usb2_generic_enable(struct a733_usb2_native *n){(void)n;return 0;}
struct sunstone_usb_transport *a733_usb2_transport(struct a733_usb2_native *n){(void)n;return NULL;}
int a733_usb2_device_report(const struct a733_usb2_native *n,unsigned index,struct a733_usb2_device_report *out)
{(void)n;(void)index;(void)out;return 0;}
#endif

void tuh_mount_cb(uint8_t address)
{
    if(owner()&&generic_at(address)){generic_at(address)->mounted=1;mounted_update();}
}
void tuh_umount_cb(uint8_t address)
{
#if SUNSTONE_USB_HOST_GENERIC
    camera_disconnect(address);
#endif
    (void)address;
    if(owner()&&host->generic_host){
        struct a733_usb2_generic *g=generic_at(address);if(g)g->mounted=0;
        mounted_update();
    }
}

#if SUNSTONE_USB_HOST_GENERIC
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
    if(camera.address!=address)return;
    camera.ready=camera.starting=camera.active=0;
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
            if(!camera.frames){camera.failed=1;camera.starting=0;return;}
        }
        camera.control_pending=1;
        if(!transport_control(&host->transport,(uint8_t)camera.address,camera.negotiation.setup,
            camera.negotiation.data,SS_STACK_BIND(sunstone_usb_transport.complete, camera_control_done),NULL)){camera.failed=1;camera.starting=0;}
        return;
    }
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
    struct a733_usb2_generic *g=generic_at(camera.address);
    const struct a733_usb2_generic_endpoint *selected=NULL;
    for(unsigned i=0;g&&i<g->endpoints;++i)if(g->endpoint[i].interface==a->interface&&
       g->endpoint[i].alternate==a->alt&&g->endpoint[i].address==a->endpoint)selected=&g->endpoint[i];
    if(!selected){camera.failed=1;camera.starting=0;return;}
    struct sunstone_usb_endpoint ep={selected->address,selected->type,selected->interval,selected->packet};
    if(!transport_open(&host->transport,(uint8_t)camera.address,&ep)){
        camera.failed=1;camera.starting=0;return;
    }
    struct sunstone_uvc_ops ops={.release=SS_STACK_BIND(sunstone_uvc_ops.release, camera_release_packet)};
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
    if(n!=host||!owner()||!n->generic_host||(format&&format!=SUNSTONE_UVC_MJPEG&&format!=SUNSTONE_UVC_YUYV))return 0;
    if(camera.refused)camera.refused=camera.failed=0; /* The refusal was of the mode selected before. */
    camera.want_format=format;camera.want_width=width;camera.want_height=height;camera.want_fps=fps;return 1;
}
const struct sunstone_uvc_catalog *a733_usb2_camera_catalog(struct a733_usb2_native *n)
{return n==host&&owner()&&camera.ready?&camera.catalog:NULL;}
const struct sunstone_uvc_negotiation *a733_usb2_camera_negotiation(struct a733_usb2_native *n)
{return n==host&&owner()&&(camera.active||(camera.refused&&camera.negotiation.maximum))?&camera.negotiation:NULL;}
int a733_usb2_camera_start_depth(struct a733_usb2_native *n,unsigned retained)
{
    if(n!=host||!owner()||!n->generic_host||camera.failed||!retained||
       retained>=A733_XHCI_ISOCH_BUFFERS)return -1;
    const unsigned count=retained+1; /* One slot assembles a frame. */
    if(camera.frame_count&&camera.frame_count!=count)return -1;
    if(camera.active||camera.starting)return 1;
    if(!camera.ready||!camera.catalog.modes||camera.bulk_token||camera.control_pending)return 0;
    for(unsigned i=0;i<camera.stream.frames;++i)if(camera.stream.frame[i].state==2)return 0;
    if(camera.generation==UINT64_MAX)return -1;
    ++camera.generation;
    uint32_t interval;
    const int selected=sunstone_uvc_select(&camera.catalog,camera.want_format,camera.want_width,camera.want_height,
        camera.want_fps,&interval);
    if(selected<0){camera.refused=1;camera.failed=1;return -1;}
    struct sunstone_uvc_mode mode=camera.catalog.mode[selected];mode.interval=interval;
    if(sunstone_uvc_negotiate_begin(&camera.negotiation,&camera.catalog,&mode)!=1)return -1;
    camera.frame_count=count;
    camera.starting=1;camera.control_pending=1;
    if(!transport_control(&n->transport,(uint8_t)camera.address,camera.negotiation.setup,camera.negotiation.data,SS_STACK_BIND(sunstone_usb_transport.complete, camera_control_done),NULL)){
        camera.starting=0;camera.control_pending=0;camera.failed=1;return -1;
    }
    return 1;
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
    return camera.active?(camera.stream.sequence?5:4):camera.starting?3:camera.ready?2:camera.address?1:0;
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
    if(!camera.active)return;
    const struct sunstone_uvc_alt *a=&camera.negotiation.alt;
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
            const uint32_t lost=host->core.isoch.dropped+host->core.isoch.overruns;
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
        if(!transport_submit(&host->transport,(uint8_t)camera.address,a->endpoint,buffer,bytes,SS_STACK_BIND(sunstone_usb_transport.complete, camera_bulk_done),NULL)){
            (void)a733_xhci_dma_release(&host->core,camera.address,a->endpoint,token);camera.bulk_token=0;camera.bulk_buffer=NULL;
        }
    }
}
static bool camera_class_init(void){return true;}
static bool camera_class_deinit(void){return true;}
static uint16_t camera_class_open(uint8_t rhport,uint8_t address,const tusb_desc_interface_t *itf,uint16_t bytes)
{
    if(rhport||!host->generic_host||itf->bInterfaceClass!=14||camera.address!=address)return 0;
    unsigned at=0;
    while(at<bytes){const uint8_t *q=(const void *)((const uint8_t *)itf+at);unsigned length=q[0];
        if(length<2||length>bytes-at)break;
        if((q[1]==4&&(length<9||q[5]!=14))||(q[1]==11&&at))break;
        at+=length;
    }
    return (uint16_t)at;
}
extern void sunstone_usbh_config_continue(uint8_t,uint8_t);
static bool camera_class_config(uint8_t address,uint8_t interface)
{
    if(camera.address!=address)return false;
    camera.interface=interface;camera.ready=1;
    sunstone_usbh_config_continue(address,interface);return true;
}
static bool camera_class_transfer(uint8_t address,uint8_t ep,xfer_result_t result,uint32_t bytes)
{(void)address;(void)ep;(void)result;(void)bytes;return false;}
usbh_class_driver_t const *usbh_app_driver_get_cb(uint8_t *count)
{
    static const usbh_class_driver_t driver={.name="UVC",.init=camera_class_init,.deinit=camera_class_deinit,
        .open=camera_class_open,.set_config=camera_class_config,.xfer_cb=camera_class_transfer,.close=camera_disconnect};
    SS_STACK_TABLE(tinyusb_host.class.init, driver, init);
    SS_STACK_TABLE(tinyusb_host.class.deinit, driver, deinit);
    SS_STACK_TABLE(tinyusb_host.class.open, driver, open);
    SS_STACK_TABLE(tinyusb_host.class.set_config, driver, set_config);
    SS_STACK_TABLE(tinyusb_host.class.xfer_cb, driver, xfer_cb);
    SS_STACK_TABLE(tinyusb_host.class.close, driver, close);
    *count=host&&host->generic_host?1:0;return &driver;
}
#else
void a733_usb2_set_input(struct a733_usb2_native *n,a733_usb2_input_emit emit,void *context){(void)n;(void)emit;(void)context;}
int a733_usb2_camera_start(struct a733_usb2_native *n){(void)n;return -1;}
int a733_usb2_camera_start_depth(struct a733_usb2_native *n,unsigned retained)
{(void)n;(void)retained;return -1;}
int a733_usb2_camera_select(struct a733_usb2_native *n,unsigned f,unsigned w,unsigned h,unsigned r)
{(void)n;(void)f;(void)w;(void)h;(void)r;return 0;}
const struct sunstone_uvc_catalog *a733_usb2_camera_catalog(struct a733_usb2_native *n){(void)n;return NULL;}
const struct sunstone_uvc_negotiation *a733_usb2_camera_negotiation(struct a733_usb2_native *n){(void)n;return NULL;}
const struct sunstone_uvc_mode *a733_usb2_camera_mode(struct a733_usb2_native *n){(void)n;return NULL;}
unsigned a733_usb2_camera_stage(struct a733_usb2_native *n){(void)n;return 0;}
const struct sunstone_uvc_frame *a733_usb2_camera_acquire(struct a733_usb2_native *n){(void)n;return NULL;}
int a733_usb2_camera_release(struct a733_usb2_native *n,const struct sunstone_uvc_frame *f,uint64_t g,uint64_t s){(void)n;(void)f;(void)g;(void)s;return 0;}
#endif
