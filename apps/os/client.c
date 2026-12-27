/* USB2 owner and the application's storage and keyboard mailboxes. */
#include "os.h"
#include "os_priority_order.h"
#include "application.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "board.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "host_irq.h"
#include "sunstone_usb_service.h"
#include <string.h>
#ifndef SUNSTONE_OMIT_RADIO
#include "usb-net.h"
#include "../../drivers/usb/host/ecm.h"

extern const unsigned ss_usb_ethernet __attribute__((weak));
static atomic_uint network_requested;
static uint64_t network_deadline=UINT64_MAX;
TaskHandle_t os_usb_net_owner(void)
{
    return &ss_usb_ethernet&&ss_usb_ethernet?board.handles[BOARD_SLOT_USB2]:NULL;
}
int os_usb_net_open(void)
{
    if(os_stop_requested()||os_service_open(OS_SERVICE_USB_HOST)<0)return 0;
    atomic_store_explicit(&network_requested,1,memory_order_release);
    return 1;
}
uint64_t os_usb_net_attachment(void)
{
    for(unsigned i=0;i<a733_xhci_device_count(&board.host.core);++i){
        struct a733_usb2_device_report report;
        if(!a733_usb2_device_report(&board.host,i,&report))continue;
        uint64_t id=usb_ecm_attachment(report.address);
        if(id)return id;
    }
    return 0;
}
#endif
static enum os_quiesce_result usb_quiesce_step(struct os_quiesce *);
static int usb_stop_fault(unsigned detail,unsigned value);
static void usb_quiesce_expired(struct os_quiesce *);
static struct os_quiesce usb_quiesce={
    .owner=OS_QUIESCE_USB,.order=OS_QUIESCE_DEVICES,.step=usb_quiesce_step,.expired=usb_quiesce_expired,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_USB_HOST)
};
/* Called before the board creates its host, Type-C and power tasks. */
int os_usb_quiesce_start(void)
{
    return os_quiesce_register(&usb_quiesce);
}
/* The stop's bound passed with the USB step still pending, whatever it waited on: the Type-C provider must still end its
 * S_TWI1 transfer with a STOP before the reset (a warm reset does not power-cycle the FUSB302). Its stop is requested
 * (an atomic store) and the provider revoked, which wakes both Type-C owners from any context that allows it
 * (platform/a733/typec_native.c revoked); neither waits or touches hardware here. */
static void usb_quiesce_expired(struct os_quiesce *q)
{
    (void)q;
    const uint64_t deadline=os_stop_deadline_us();
    if(deadline)(void)a733_typec_native_stop_request(&board.typec,deadline);
    a733_typec_revoke(&board.typec.provider);
}
static enum os_quiesce_result usb_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_DONE)return OS_QUIESCE_DONE;
    /* A USB host that no call opened has touched nothing: its owners still wait for the open (board_host_task), and a
     * stop refuses later opens (apps/os/usb-service.c allowed), so there is nothing to stop. */
    if(!os_service_started(OS_SERVICE_USB_HOST)){os_quiesce_complete(q);return OS_QUIESCE_DONE;}
    /* A parked application releases nothing: the service ends its pending requests and returns its borrowed serial and
     * camera pages on its behalf (apps/os/usb-service.c os_usb_service_dispatch), as ss_finish asks of a finishing one. */
    if(os_application_stopped())os_usb_service_retire();
    /* A host that failed outside the stop has contained itself (board_host_task: a733_usb2_native_lost, then the result
     * 2) and its task is suspended, so there is nothing of it to wait on. Only the Type-C stop is left: the reset must not
     * land on a transfer to the FUSB302, which a warm reset does not power-cycle. The step requests it, waits only for it
     * (S_TWI1 idle after a STOP, or contained), and completes; a failed Type-C stop is recorded as at step 6. */
    if(atomic_load_explicit(&board.result,memory_order_acquire)==2){
        const uint64_t deadline=os_stop_deadline_us();
        if(!deadline)return OS_QUIESCE_PENDING;
        if(a733_typec_native_stop_request(&board.typec,deadline)!=1){(void)usb_stop_fault(0x804,1);return os_quiesce_result(q);}
        const int typec=a733_typec_native_stop_result(&board.typec);
        if(!typec){
            if(board.handles[BOARD_SLOT_TYPEC])xTaskNotifyGive(board.handles[BOARD_SLOT_TYPEC]);
            if(board.handles[BOARD_SLOT_POWER])xTaskNotifyGive(board.handles[BOARD_SLOT_POWER]);
            return OS_QUIESCE_PENDING;
        }
        if(typec<0){(void)usb_stop_fault(0x804,2);return os_quiesce_result(q);}
        os_quiesce_complete(q);return OS_QUIESCE_DONE;
    }
    if(board.handles[BOARD_SLOT_USB2])xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
    return os_quiesce_result(q);
}
/* Both of the USB host's blocks are off: the host stopped (native stop phase 3) or failed with its own gates and reset
 * written or never opened (a733_usb2_platform.c block_off), and Type-C stopped, failed with S_TWI1 gated, or never
 * opened it (platform/a733/typec_native.c). A fault then leaves nothing of the USB host running. */
static int usb_contained(void)
{
    const int host=board.host.stop_phase==3||(board.host.platform.failed&&board.host.platform.block!=A733_FAULT_BLOCK_UNKNOWN);
    const int typec=!board.typec.opened||board.typec.block==A733_FAULT_BLOCK_OFF||a733_typec_native_stop_result(&board.typec)==1;
    return host&&typec;
}
static void usb_fail_at(uint32_t site,uint32_t value,const void *caller)
{
    /* The host platform's number, if it took one, is the record's; Type-C's is noted inside it. */
    const uint32_t host=board.host.platform.fault_order,typec=board.typec.fault_order;
    os_quiesce_order_noted(typec);
    if(usb_contained())os_quiesce_contained(&usb_quiesce);
    if(os_quiesce_fault_at(&usb_quiesce,host?host:typec,site,value,caller))return;
    board_fail_at(site,value,caller);
}
#define usb_fail() usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),0,SUNSTONE_CRUMB_HERE())
#define usb_fail_value(v) usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),(v),SUNSTONE_CRUMB_HERE())
/* The failure claimant closes admission before the supervisor publishes D. */
static int usb_return_unpublished(void)
{return os_stop_requested()&&!os_stop_deadline_us();}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
static atomic_uint usb_failure_checkpoints;
void os_usb_failure_checkpoint(unsigned bits)
{
    const unsigned previous=atomic_fetch_or_explicit(&usb_failure_checkpoints,bits,memory_order_release);
    if((previous|bits)!=previous)os_application_wake_main();
}
/* Bits: 1 the host waits in ATTACH, 2 the Type-C provider waits on its toggle interrupt (an empty port), 4 the host
 * started its controller after an attachment, 8 the host mounted a device and took the port report, 16 the host failed. */
unsigned os_usb_failure_state(void){return atomic_load_explicit(&usb_failure_checkpoints,memory_order_acquire);}
int os_usb_failure_ready(void)
{const unsigned v=os_usb_failure_state();return (v&3u)==3u||(v&(4u|16u));}
#endif
static int usb_stop_fault(unsigned detail,unsigned value)
{usb_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|detail,value,SUNSTONE_CRUMB_HERE());return -1;}
void os_application_usb_changed(void);
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
#include "owner-wakes.h"
struct os_usb_owner_wakes os_usb_owner_wakes;
void os_usb_empty_observe(uint64_t out[5])
{
    out[0]=atomic_load_explicit(&os_usb_owner_wakes.typec,memory_order_relaxed);
    out[1]=atomic_load_explicit(&os_usb_owner_wakes.power,memory_order_relaxed);
    out[2]=atomic_load_explicit(&os_usb_owner_wakes.host,memory_order_relaxed);
    out[3]=board.typec.provider.device_id;
    /* The provider task writes these in CLASSIFY and keeps them in LOOK; a diagnostic read of aligned words. */
    const struct a733_typec *s=&board.typec.provider;
    out[4]=(s->cc[0]&3u)|(s->cc[1]&3u)<<2|(s->candidate&3u)<<4;
}
/* The port report the host task takes when it first mounts a device: a version byte (1), the device count, the FUSB302
 * Device ID, the attachment's CC polarity, the DWC_usb31 release read, then one a733_usb2_device_report per device. */
static struct { uint8_t version,count,device_id,polarity; uint32_t revision;
    struct a733_usb2_device_report device[3]; } port_report;
static void port_snapshot(void)
{
    port_report.version=1;port_report.count=0;port_report.device_id=board.typec.provider.device_id;
    port_report.polarity=(uint8_t)board.host.platform.attachment.polarity;port_report.revision=board.host.platform.revision;
    const unsigned capacity=sizeof(port_report.device)/sizeof(port_report.device[0]);
    for(unsigned i=0;i<a733_xhci_device_count(&board.host.core)&&port_report.count<capacity;++i)
        port_report.count+=(uint8_t)a733_usb2_device_report(&board.host,i,&port_report.device[port_report.count]);
}
size_t os_usb_port_report(void *out,size_t max)
{
    const size_t bytes=offsetof(__typeof__(port_report),device)+port_report.count*sizeof(port_report.device[0]);
    if(!(os_usb_failure_state()&8u)||bytes>max)return 0;
    memcpy(out,&port_report,bytes);return bytes;
}

static atomic_uint inventory_state;
static struct {
    uint32_t version,flags,revision,max_slots,max_ports,slots,root_port,portsc,event_trbs;
    uint32_t slot_capacity,endpoint_contexts,dma_endpoints,isoch_tds,count;
    struct { uint32_t route; uint8_t slot,address,speed,device_class,vendor[2],product[2]; } devices[127]; /* USB address space, independent of the image slot limit. */
    /* Root hub only. Connected ports can exceed the number of usable children. */
    uint32_t hub_ports,powered,connected,selected,bus_powered,status_pending,child_slots;
    uint8_t last_setup[8];
    /* USB2 root hub only. Index zero names the hub, 1..255 its direct ports.
     * bMaxPower is in 2 mA units. 255 exceeds the USB2 limit and marks an unread configuration. */
    uint32_t root_ma,reserved_ma;
    uint8_t connected_bits[32],fixed_bits[32],controller_ma,max_power[256];
    struct { uint8_t seen,max_power; } refused[256];
} inventory;

/* The host owner keeps the first power refusal on each direct port even after the child slot disappears.
 * Once it publishes the inventory, the launcher can read it while the host continues enumerating. */
void os_usb_power_refused(unsigned port,uint8_t max_power);
void os_usb_power_refused(unsigned port,uint8_t max_power)
{
    if(port&&port<=255&&!inventory.refused[port].seen&&atomic_load_explicit(&inventory_state,memory_order_relaxed)!=2){
        inventory.refused[port].seen=1;
        inventory.refused[port].max_power=max_power;
    }
}

void os_usb_inventory_request(void)
{
    atomic_store_explicit(&inventory_state,1,memory_order_release);
    if(board.handles[BOARD_SLOT_USB2])xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
}
int os_usb_inventory_ready(void)
{return atomic_load_explicit(&inventory_state,memory_order_acquire)==2||(os_usb_failure_state()&16u);}
/* The owner publishes a single report. Its failure checkpoint also releases the
 * waiter if containment stops the owner before the requested snapshot. */
_Static_assert(sizeof(inventory)==2460,"usb-empty-fail result size");
const void *os_usb_inventory_result(size_t *bytes)
{
    *bytes=sizeof(inventory);
    if(os_usb_failure_state()&16u){
        static const __typeof__(inventory) failed={.version=5,.flags=8};
        return &failed;
    }
    return &inventory;
}
static void usb_inventory_snapshot(void)
{
    if(atomic_load_explicit(&inventory_state,memory_order_acquire)!=1)return;
    const struct a733_xhci *x=&board.host.core;
    inventory.version=5;
    memset(inventory.max_power,0xff,sizeof(inventory.max_power));
    inventory.flags=(board.host.platform.attachment.generation?1u:0u)|(x->cap_slots&&x->cap_ports?2u:0u);
    /* One sample of both class services. Bit 3 marks failure and bits 4..14 hold Type-C diagnostics. */
    const unsigned attached=os_usb_service_attached();
    if(attached&OS_USB_KEYBOARD)inventory.flags|=4u;
    if(attached&OS_USB_SERIAL)inventory.flags|=0x8000u;
    if(!inventory.flags)inventory.flags=atomic_load_explicit(&os_usb_owner_wakes.look,memory_order_acquire);
    inventory.revision=board.host.platform.revision;
    inventory.max_slots=x->cap_slots;inventory.max_ports=x->cap_ports;
    inventory.slots=x->event_trbs?a733_xhci_device_count(x):0;inventory.root_port=x->usb2_port;
    inventory.portsc=x->last_portsc;inventory.event_trbs=x->event_trbs;
    inventory.slot_capacity=A733_XHCI_DEVICES;inventory.endpoint_contexts=A733_XHCI_ENDPOINTS;
    inventory.dma_endpoints=A733_XHCI_DMA_ENDPOINTS;inventory.isoch_tds=A733_XHCI_ISOCH_MAX_TDS;
    for(unsigned i=0;i<inventory.slots;++i){
        const struct a733_usb2_hub *h=board.host.hubs?&board.host.hubs[i]:NULL;
        if(h&&h->present&&h->record==1){
            inventory.hub_ports=h->ports;inventory.powered=h->powered_ports;
            inventory.connected=h->connected_ports;inventory.selected=h->selected_port;
            inventory.bus_powered=h->bus_powered;inventory.status_pending=h->status_requested;
            memcpy(inventory.last_setup,board.host.control_setup,sizeof(inventory.last_setup));
            if(h->ports&&h->port_bits&&x->devices[0].speed==3){
                const unsigned bytes=h->ports/8+1;
                inventory.root_ma=board.host.root_ma;
                inventory.reserved_ma=h->reserved_ma;
                inventory.controller_ma=h->descriptor_prefix[6];
                memcpy(inventory.connected_bits,h->port_bits+2*bytes,bytes);
                memcpy(inventory.fixed_bits,h->port_bits+3*bytes,bytes);
            }
        }
        const struct a733_xhci_device *d=&x->devices[i];
        if(i&&d->slot)++inventory.child_slots;
        if(board.host.descriptors&&d->port_ready&&!d->detach&&d->speed!=4&&
           (!i||(d->parent==x->devices[0].slot&&d->parent_port&&d->parent_port<=255))&&
           board.host.descriptors[i].configuration_probe)
            inventory.max_power[i?d->parent_port:0]=board.host.descriptors[i].configuration_prefix[8];
        struct a733_usb2_device_report report;
        if(!a733_usb2_device_report(&board.host,i,&report))continue;
        __typeof__(inventory.devices[0]) *entry=&inventory.devices[inventory.count++];
        entry->route=d->route;entry->slot=(uint8_t)d->slot;entry->address=report.address;
        entry->speed=report.speed;entry->device_class=report.device[4];
        memcpy(entry->vendor,report.device+8,sizeof(entry->vendor));
        memcpy(entry->product,report.device+10,sizeof(entry->product));
    }
    atomic_store_explicit(&inventory_state,2,memory_order_release);
    os_application_wake_main();
}
uint32_t os_usb_host_state(void);
#endif
#include "sunstone_usb_service.h"
#include "sunstone_usb_serial.h"
#include "sunstone_usb_hid.h"
#include "sunstone_usb_transport.h"
#include "a733_usb_memory.h"
#include "sunstone_usb_uvc.h"
#include "sunstone_uvc_camera.h"
#include "owner-memory.h"
static int usb_serial_depth(void *unused,unsigned retained)
{(void)unused;return os_usb_serial_native_depth(retained);}
static void os_usb_camera_native_release(uint64_t);
/* A failed stream stays closed until reattachment. A mode refusal also
 * allows the application to select another mode on the same camera. */
static int camera_started,camera_ended;
static unsigned camera_published;
static struct ss_usb_camera_mode camera_selected;
static uint64_t camera_token;
static struct camera_lease {
    const struct sunstone_uvc_frame *frame;
    uint64_t token,generation,sequence;
    struct ss_usb_frame_slice slice[SUNSTONE_UVC_SLICES];
} *camera_lease;
static void camera_poll(void)
{
    /* Publish all configured cameras before open. A second camera can
     * satisfy a pending request but cannot replace a running stream. */
    const struct sunstone_uvc_catalog *catalog=board.host.core_started?a733_usb2_camera_catalog(&board.host):NULL;
    if(camera_published!=board.host.camera_revision){
        if(os_usb_service_camera_catalog(catalog))camera_published=board.host.camera_revision;
        else if(!catalog&&camera_started)os_usb_service_disconnected(OS_USB_CAMERA);
        if(catalog&&a733_usb2_camera_stage(&board.host)==2){
            if(camera_started)os_usb_service_disconnected(OS_USB_CAMERA);
            camera_started=camera_ended=0;
        }
    }
    if(!catalog){
        camera_started=camera_ended=0;return;
    }
    const unsigned depth=os_usb_service_camera_depth();
    if(!depth||camera_ended==1)return;
    if(!camera_lease){
        camera_lease=os_owner_memory((uint64_t)depth*sizeof(*camera_lease),0,OS_MEMORY_CACHED);
        if(!camera_lease){usb_fail();return;}
    }
    if(!camera_started){
        /* Reapplying a selection clears its asynchronous PROBE refusal.
         * Let the pending negotiation finish before considering a new one. */
        if(a733_usb2_camera_stage(&board.host)==3)return;
        struct ss_usb_camera_mode want;os_usb_service_camera_want(&want);
        if(memcmp(&want,&camera_selected,sizeof want)){
            if(!a733_usb2_camera_select(&board.host,want.format==SS_USB_FRAME_MJPEG?SUNSTONE_UVC_MJPEG:
               want.format==SS_USB_FRAME_YUYV?SUNSTONE_UVC_YUYV:0,want.width,want.height,want.fps_max)){usb_fail();return;}
            camera_selected=want;camera_ended=0;
        }
        if(camera_ended)return;
        int r=a733_usb2_camera_start_depth(&board.host,depth);
        if(r<0){
            /* Stage 8 lets the caller choose another mode after a catalog,
             * memory or bandwidth refusal. Other failures end this stream. */
            camera_ended=a733_usb2_camera_stage(&board.host)==8?2:1;
            if(camera_ended==2)os_usb_service_camera_refused(&camera_selected);
            else os_usb_service_disconnected(OS_USB_CAMERA);
            return;
        }
    }
    const struct sunstone_uvc_mode *mode=a733_usb2_camera_mode(&board.host);
    if(!mode){if(camera_started)os_usb_service_disconnected(OS_USB_CAMERA);camera_started=0;return;}
    struct sunstone_camera_mode camera_mode;
    if(sunstone_uvc_camera_mode(mode,&camera_mode)!=1){usb_fail();return;}
    if(!camera_started){os_usb_service_connected(OS_USB_CAMERA);camera_started=1;}
    for(unsigned slot=0;slot<depth;++slot)if(!camera_lease[slot].frame){
        const struct sunstone_uvc_frame *frame=a733_usb2_camera_acquire(&board.host);if(!frame)return;
        struct camera_lease *lease=&camera_lease[slot];
        lease->frame=frame;lease->generation=frame->generation;lease->sequence=frame->sequence;lease->token=++camera_token;
        struct sunstone_camera_frame shared;
        if(sunstone_uvc_camera_view(frame,mode,lease->token,&shared)!=1){
            os_usb_camera_native_release(lease->token);usb_fail();return;
        }
        for(size_t i=0;i<shared.span_count;++i)lease->slice[i]=(struct ss_usb_frame_slice){shared.spans[i].data,shared.spans[i].bytes};
        struct ss_usb_camera_frame view={.token=lease->token,.sequence=shared.sequence,.slices=lease->slice,
            .completed_us=shared.completed_us,.no_slot_drops=shared.dropped,
            .slice_count=shared.span_count,.bytes=shared.bytes[0],.width=camera_mode.width,.height=camera_mode.height,
            .format=camera_mode.format==SUNSTONE_CAMERA_YUYV?SS_USB_FRAME_YUYV:SS_USB_FRAME_MJPEG,
            .max_bytes=a733_usb2_camera_negotiation(&board.host)?a733_usb2_camera_negotiation(&board.host)->maximum:0};
        if(os_usb_service_frame(&view)!=1){os_usb_camera_native_release(lease->token);return;}
    }
}
static void os_usb_camera_native_release(uint64_t token)
{
    for(unsigned i=0;i<os_usb_service_camera_depth();++i){struct camera_lease *lease=&camera_lease[i];
        if(lease->frame&&lease->token==token){
            if(a733_usb2_camera_release(&board.host,lease->frame,lease->generation,lease->sequence)!=1)usb_fail();
            else lease->frame=NULL;return;
        }
    }
    usb_fail();
}
static void usb_changed(void *unused)
{(void)unused;void os_application_usb_changed(void);os_application_usb_changed();}
static void usb_request_wake(void *unused)
{
    (void)unused;
    if(board.handles[BOARD_SLOT_USB2]){
        /* During a stop, usb_quiesce_step() calls os_usb_service_retire() from board-watchdog (priority 6) as a
         * non-blocking retirement wake; client calls are already refused by os_stop_requested(). */
        if(!os_stop_requested())os_owner_priority_check(OS_PRIORITY_BOARD_USB2);
        xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
    }
}
static void usb_release(void *unused,unsigned device,uint64_t token)
{(void)unused;if(device==OS_USB_SERIAL)os_usb_serial_native_release(token);
 else if(device==OS_USB_CAMERA)os_usb_camera_native_release(token);}
static void usb_input(void *unused,const struct sunstone_hid_event *e);
enum { STORAGE_IDLE,STORAGE_POSTED,STORAGE_READING,STORAGE_DONE,STORAGE_FAILED,STORAGE_ABSENT };
static struct {
    atomic_uint state;
    uint64_t id;
    uint32_t lba;
    unsigned count;
    size_t bytes;
    struct a733_usb2_unit unit;
    uint8_t data[A733_XHCI_TRANSFER_BYTES];
} storage;
/* A deferred report or detach needs a host wake when the reader releases the slot. */
enum { KEY_EMPTY, KEY_PUBLISHED, KEY_READING, KEY_PUBLISHING, KEY_STATE=3u, KEY_DEFERRED=4u };
static struct {atomic_uint ready;struct ss_key_report report;} keyboard;
/* Keep the first unread snapshot. Each HID interface coalesces changes
 * into its own pending snapshot so a second keyboard cannot overwrite a
 * release. Only the USB owner changes this state and retries from serve(). */
enum { HID_INTERFACES=A733_XHCI_HID_INTERFACES };
static struct {
    struct ss_key_report report;
    uint32_t buttons;
    uint8_t capabilities,dirty;
} hid[HID_INTERFACES];
static struct {uint64_t attachment;unsigned dirty,invalidate;} keyboard_pending;
static void keyboard_publish(void)
{
    if(!keyboard_pending.dirty&&!keyboard_pending.invalidate)return;
    unsigned state=atomic_load_explicit(&keyboard.ready,memory_order_acquire);
    for(;;){
        /* Either claim the slot or pass the wake to its reader. If the reader
         * releases first, the retry claims the empty slot here. */
        const int claim=state==KEY_EMPTY||((state&KEY_STATE)==KEY_PUBLISHED&&keyboard_pending.invalidate);
        const unsigned next=claim?KEY_PUBLISHING:state|KEY_DEFERRED;
        if(state==next)return;
        if(atomic_compare_exchange_weak_explicit(&keyboard.ready,&state,next,
                memory_order_acq_rel,memory_order_acquire)){
            if(!claim)return;
            break;
        }
    }
    keyboard_pending.invalidate=0;
    unsigned next=KEY_EMPTY;
    if(keyboard_pending.dirty){
        /* Deliver retained snapshots in event order even if a newer
         * update replaced the oldest pending snapshot. */
        unsigned first=HID_INTERFACES;
        for(unsigned i=0,left=keyboard_pending.dirty;i<HID_INTERFACES&&left;++i){
            if(!hid[i].dirty)continue;
            if(first==HID_INTERFACES||hid[i].report.sequence<hid[first].report.sequence)first=i;
            --left;
        }
        keyboard.report=hid[first].report;
        keyboard_pending.attachment=keyboard.report.attachment;
        hid[first].dirty=0;--keyboard_pending.dirty;
        next=KEY_PUBLISHED|(keyboard_pending.dirty?KEY_DEFERRED:0u);
    }else keyboard_pending.attachment=0;
    atomic_store_explicit(&keyboard.ready,next,memory_order_release);
    if(next)os_application_usb_changed();
}
/* A zero count queries by index. A read names a logical unit on a specific attachment. */
static int storage_request(uint64_t id,uint32_t lba,unsigned count,void *data,size_t bytes)
{
    if(!data||bytes>sizeof(storage.data)||os_application_live()<0||os_stop_requested())return -1;
    const int host=os_service_open(OS_SERVICE_USB_HOST);
    unsigned state=atomic_load_explicit(&storage.state,memory_order_acquire);
    if(state==STORAGE_IDLE){
        if(host<0)return SS_USB_HOST_FAILED;
        if(!(os_usb_service_attached()&OS_USB_STORAGE))return SS_USB_NO_DEVICE;
        storage.id=id;storage.lba=lba;storage.count=count;storage.bytes=bytes;
        atomic_store_explicit(&storage.state,STORAGE_POSTED,memory_order_release);
        if(board.handles[BOARD_SLOT_USB2])xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
        return 0;
    }
    if(storage.id!=id||storage.lba!=lba||storage.count!=count||storage.bytes!=bytes)return -1;
    if(state==STORAGE_POSTED||state==STORAGE_READING){
        if(host>=0)return 0;
        state=STORAGE_FAILED;
    }
    if(state==STORAGE_DONE){
        if(count)memcpy(data,storage.data,bytes);
        else{
            const struct a733_usb2_unit *u=&storage.unit;
            *(struct ss_usb_storage_unit *)data=(struct ss_usb_storage_unit){
                u->id,u->blocks,u->block_bytes,sizeof(storage.data)/u->block_bytes,u->address,u->lun};
        }
    }
    atomic_store_explicit(&storage.state,STORAGE_IDLE,memory_order_release);
    return state==STORAGE_DONE?1:state==STORAGE_ABSENT?SS_USB_NO_DEVICE:-1;
}
int ss_usb_storage_info(unsigned index,struct ss_usb_storage_unit *unit)
{return storage_request(0,index,0,unit,0);}
int ss_usb_storage_read(uint64_t id,uint32_t lba,unsigned count,void *data,size_t bytes)
{return id&&count&&bytes?storage_request(id,lba,count,data,bytes):-1;}
int ss_key_report(struct ss_key_report *report)
{
    if(!report||os_application_live()<0||os_stop_requested())return -1;
    (void)os_service_open(OS_SERVICE_USB_HOST);
    unsigned state=atomic_load_explicit(&keyboard.ready,memory_order_acquire);
    for(;;){
        if((state&KEY_STATE)!=KEY_PUBLISHED)
            return os_usb_service_attached()&OS_USB_KEYBOARD?0:os_usb_service_no_device();
        const unsigned next=KEY_READING|(state&KEY_DEFERRED);
        if(atomic_compare_exchange_weak_explicit(&keyboard.ready,&state,next,
            memory_order_acq_rel,memory_order_acquire))break;
    }
    *report=keyboard.report;
    const unsigned prev=atomic_exchange_explicit(&keyboard.ready,KEY_EMPTY,memory_order_acq_rel);
    if((prev&KEY_DEFERRED)&&board.handles[BOARD_SLOT_USB2])
        xTaskNotifyGive(board.handles[BOARD_SLOT_USB2]);
    return 1;
}
static void usb_input(void *unused,const struct sunstone_hid_event *e)
{
    (void)unused;static uint64_t sequence;
    const unsigned slot=e->instance;
    if(slot>=HID_INTERFACES){usb_fail();return;}
    if(e->type==SUNSTONE_HID_ATTACH){
        if(hid[slot].capabilities){usb_fail();return;}
        hid[slot].capabilities=e->usage;hid[slot].buttons=0;
        hid[slot].report=(struct ss_key_report){.attachment=e->generation,
            .address=e->address,.interface=e->instance,.protocol=1,.bytes=8};
        unsigned connected=0;for(unsigned i=0;i<HID_INTERFACES;++i)connected|=hid[i].capabilities;
        os_usb_service_connected((connected&1?OS_USB_KEYBOARD:0)|(connected&2?OS_USB_MOUSE:0));return;
    }
    if(!hid[slot].capabilities||hid[slot].report.address!=e->address||hid[slot].report.attachment!=e->generation)return;
    if(e->type==SUNSTONE_HID_DETACH){
        if(os_usb_service_input(e->instance,NULL)!=1)usb_fail();
        hid[slot].capabilities=0;
        unsigned connected=0;for(unsigned i=0;i<HID_INTERFACES;++i)connected|=hid[i].capabilities;
        if(hid[slot].dirty){hid[slot].dirty=0;--keyboard_pending.dirty;}
        if(keyboard_pending.attachment==e->generation)keyboard_pending.invalidate=1;
        keyboard_publish();
        unsigned lost=e->usage&~connected;
        os_usb_service_disconnected((lost&1?OS_USB_KEYBOARD:0)|(lost&2?OS_USB_MOUSE:0));return;
    }
    uint8_t *keys=hid[slot].report.data;
    struct ss_input_event event={.attachment=e->generation,.sequence=++sequence,
        .usage=e->usage,.value=e->value,.x=e->x,.y=e->y,.wheel=e->wheel};
    if(e->type==SUNSTONE_HID_KEY){
        event.kind=SS_INPUT_KEY;
        if(e->usage>=0xe0&&e->usage<=0xe7){
            if(e->value)keys[0]|=1u<<(e->usage-0xe0);else keys[0]&=~(1u<<(e->usage-0xe0));
        }else if(e->usage<=255){
            unsigned i;for(i=2;i<8;++i)if(keys[i]==e->usage)break;
            if(!e->value&&i<8)keys[i]=0;
            if(e->value&&i==8)for(i=2;i<8;++i)if(!keys[i]){keys[i]=e->usage;break;}
        }
        event.modifiers=keys[0];
        hid[slot].report.sequence=sequence;
        if(!hid[slot].dirty){hid[slot].dirty=1;++keyboard_pending.dirty;}
        keyboard_publish();
    }else{
        event.kind=SS_INPUT_POINTER;
        if(e->type==SUNSTONE_HID_BUTTON&&e->usage>=1&&e->usage<=32){
            if(e->value)hid[slot].buttons|=1u<<(e->usage-1);else hid[slot].buttons&=~(1u<<(e->usage-1));
        }
        event.buttons=hid[slot].buttons;
    }
    if(os_usb_service_input(e->instance,&event)!=1)usb_fail();
}
static void serve(void)
{
    keyboard_publish();
    struct a733_usb2_native *n=&board.host;
    unsigned state=atomic_load_explicit(&storage.state,memory_order_acquire);
    if(state==STORAGE_POSTED){
        if(!n->msc_mounted)state=STORAGE_ABSENT;
        else if(!storage.count)state=a733_usb2_unit(n,storage.lba,&storage.unit)?STORAGE_DONE:STORAGE_ABSENT;
        else if(!a733_usb2_read_blocks(n,storage.id,storage.lba,storage.count,storage.bytes,A733_USB2_NO_DEADLINE))
            state=STORAGE_FAILED;
        else state=STORAGE_READING;
    }else if(state==STORAGE_READING){
        int r=a733_usb2_read_result(n,storage.data,sizeof(storage.data));
        if(!r)return;
        if(r>0)atomic_store_explicit(&board.result,1,memory_order_release);
        state=r>0?STORAGE_DONE:STORAGE_FAILED;
    }else return;
    atomic_store_explicit(&storage.state,state,memory_order_release);
    if(state!=STORAGE_READING)os_application_usb_changed();
}
static void host_wait(void)
{
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    atomic_fetch_add_explicit(&os_usb_owner_wakes.host,1,memory_order_relaxed);
#endif
#ifdef SUNSTONE_BOARD_HOST_DEADLINE
    /* The designated owner snapshots mutable host state before blocking.
     * Applications still use the mailbox; no EL0 caller enters the driver. */
    uint64_t deadline=a733_usb2_host_deadline(&board.host);
#ifndef SUNSTONE_OMIT_RADIO
    if(network_deadline<deadline)deadline=network_deadline;
#endif
    board_host_irq_schedule(deadline,a733_usb2_host_work_pending(&board.host));
#endif
    board_host_irq_wait();
}
/* Only the original host task advances controller, broker and platform state.
 * The Type-C tasks publish their own terminal results after local restoration. */
/* What the return's USB shutdown last waited for, the failure value if it outlasts the return deadline: bits 3:0
 * the step (1 the interrupt mask, 2 the controller stop, 3 the interrupt retirement, 4 the class service, 5 the
 * platform stop, 6 the Type-C stop, 7 the Type-C stop after a host step's fault, whose detail is the state), bits 31:4
 * that step's state. */
static uint32_t usb_return_state;
static int usb_return_waits(unsigned step,uint32_t state){usb_return_state=step|state<<4;return 0;}
/* The controller stop's phase, the command it waits on, and the first device's teardown and endpoint states. */
static uint32_t usb_stop_state(void)
{
    const struct a733_xhci *x=&board.host.core;
    uint32_t state=(x->stop_phase&15u)|(x->command_kind&31u)<<4;
    if(!a733_xhci_device_count(x))return state;
    const struct a733_xhci_device *d=&x->devices[0];
    state|=(d->detach&3u)<<9;
    for(unsigned i=0;i<3&&i<a733_xhci_endpoint_count(d);++i)
        state|=(d->endpoints[i].pending&15u)<<(12+4*i);
    return state;
}
/* A host step's fault (detail, value; 0 none), held until the Type-C stop is terminal. */
static unsigned usb_held_detail,usb_held_value;
/* A host step failed. The reset that follows the stop must never land on a transfer to the FUSB302: a warm reset does not
 * power-cycle it, and one left inside a byte can hold SDA low through the next boot's bus clear (entry
 * 1797262662786320820-62e0b2ac). So the fault is held, the Type-C stop is requested at once, and the return waits (step 7)
 * until its owners report it terminal: S_TWI1 idle after a STOP and its block off, or contained. Only then is the held
 * fault recorded, which ends the USB part of the stop. At the stop's bound it is recorded as it stands. */
static int usb_host_fault(unsigned detail,unsigned value,uint64_t deadline)
{
    if(!usb_held_detail){
        usb_held_detail=detail;usb_held_value=value;
        if(a733_typec_native_stop_request(&board.typec,deadline)!=1)return usb_stop_fault(detail,value);
        if(board.handles[BOARD_SLOT_TYPEC])xTaskNotifyGive(board.handles[BOARD_SLOT_TYPEC]);
        if(board.handles[BOARD_SLOT_POWER])xTaskNotifyGive(board.handles[BOARD_SLOT_POWER]);
    }
    if(a733_smp_counter()/24<deadline&&!a733_typec_native_stop_result(&board.typec))
        return usb_return_waits(7,usb_held_detail&0xfffu);
    return usb_stop_fault(usb_held_detail,usb_held_value);
}
static int usb_return_poll(uint64_t deadline)
{
    if(!deadline)return 0; /* Closing can precede supervisor publication. */
    if(usb_held_detail)return usb_host_fault(0,0,deadline);
    /* Past the bound the fault still asks the Type-C owners to stop first (usb_host_fault). */
    if(a733_smp_counter()/24>=deadline)return usb_host_fault(0x805,board.host.stop_phase,deadline);
    os_usb_service_retire();
    if(board.host.core_started&&a733_xhci_stop_draining(&board.host.core)){
        int irq=board_host_irq_before();
        if(irq<0)return usb_host_fault(0x802,1,deadline);
        if(!irq)return usb_return_waits(1,0);
    }
    int result=a733_usb2_native_halt(&board.host,deadline);
    /* A refused halt: the controller's first failed check (a733_xhci.c fault_line) in bits 10:0, its guard's refusal
     * (a733_xhci.c guard_fault: 1 memory not held, 2 no time, 3 late, 4 provider refused, 5 late after it) in bits 13:11, the
     * controller started in bit 31. */
    if(result<0)return usb_host_fault(0x801,(board.host.core.fault_line&0x7ffu)|(board.host.core.guard_fault&7u)<<11|
        (uint32_t)!!board.host.core_started<<31,deadline);
    if(board.host.core_started&&a733_xhci_stop_draining(&board.host.core)&&board_host_irq_after()<0)
        return usb_host_fault(0x802,2,deadline);
    if(!result)return usb_return_waits(2,usb_stop_state());
    result=board_host_irq_retire(deadline);
    if(result<0)return usb_host_fault(0x802,3,deadline);
    if(!result)return usb_return_waits(3,0);
    /* All slots and the controller have stopped. Aborted broker operations
     * can now release their borrowed pages without a device writer. */
    os_usb_serial_native_stopped();os_usb_service_stopped();os_usb_service_dispatch();
    if(!os_usb_service_idle())return usb_return_waits(4,os_usb_service_busy());
    result=a733_usb2_native_stop(&board.host,deadline);
    if(result<0)return usb_host_fault(0x803,board.host.platform.stop_phase,deadline);
    if(!result)return usb_return_waits(5,board.host.platform.stop_phase);
    if(a733_typec_native_stop_request(&board.typec,deadline)!=1)return usb_stop_fault(0x804,1);
    if(board.handles[BOARD_SLOT_TYPEC])xTaskNotifyGive(board.handles[BOARD_SLOT_TYPEC]);
    if(board.handles[BOARD_SLOT_POWER])xTaskNotifyGive(board.handles[BOARD_SLOT_POWER]);
    result=a733_typec_native_stop_result(&board.typec);
    if(result<0)return usb_stop_fault(0x804,2);
    /* The Type-C provider's and power task's stop flags (bits 1:0 and 3:2), the provider's state (8:4), the native
     * stop phase (12:9), the TWI bus state (16:13), whether the provider began its shutdown (17) and was revoked (18),
     * its MEASURE step (20:19), I2C transaction (21) and entered flag (22), and where the
     * provider task last was (25:23, apps/os/typec-wait.h TYPEC_WHERE) and how long ago (27:26: under 1 ms, under 10 ms,
     * under 63 ms, longer): which task has not finished its stop, where the provider stands in it, and whether its task
     * still runs. */
    uint32_t a733_typec_diagnostic(void);
    const uint32_t where=a733_typec_diagnostic(),since=(where>>18)&63u;
    if(!result)return usb_return_waits(6,(atomic_load_explicit(&board.typec.provider_stopped,memory_order_acquire)&3u)|
        (atomic_load_explicit(&board.typec.power_stopped,memory_order_acquire)&3u)<<2|((unsigned)board.typec.provider.state&31u)<<4|
        (board.typec.stop_phase&15u)<<9|((unsigned)board.typec.bus.state&15u)<<13|!!board.typec.provider.shutdown_attempted<<17|
        !!atomic_load_explicit(&board.typec.provider.revoked,memory_order_acquire)<<18|(board.typec.provider.measuring&3u)<<19|
        !!board.typec.provider.transaction<<21|!!atomic_load_explicit(&board.typec.provider.entered,memory_order_acquire)<<22|
        ((where>>24)&7u)<<23|(since<1?0u:since<10?1u:since<63?2u:3u)<<26);
    os_quiesce_complete(&usb_quiesce);return 1;
}
static void usb_return_wait(uint64_t deadline)
{
    /* Before the supervisor publishes the stop's bound there is no time to wait for: the publication wakes this task. */
    uint64_t until=OS_NO_DEADLINE_US;
    if(deadline){
        /* xHCI HCHalted and GIC RWP/active retirement have no completion
         * interrupt. Match the existing host IRQ adapter's 50 us retry. */
        const uint64_t now=sunstone_deadline_now_us();
        until=now>UINT64_MAX-50?UINT64_MAX:now+50;
        if(deadline<until)until=deadline;
    }
    /* Only the stop's bound (or, before it is published, the no-deadline limit) ends the return here, or a wait the kernel
     * refuses. A retry interval that is already over is no failure: this task runs below the Type-C owners, which
     * preempt it for an I2C pass between the two clock reads, and it polls again (entries 1797254996404240015-6a9baa4b
     * and 1797255870953064006-285b8c47 failed here with no overrun, the provider still measuring). */
    const uint64_t now=sunstone_deadline_now_us();
    if((deadline?now>=deadline:now>=until)||sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_ERROR){
        /* This task stops serving the return: the Type-C owners are asked to stop and woken first, so their transfer
         * still ends with a STOP before the reset. */
        if(a733_typec_native_stop_request(&board.typec,deadline?deadline:now+1)==1){
            if(board.handles[BOARD_SLOT_TYPEC])xTaskNotifyGive(board.handles[BOARD_SLOT_TYPEC]);
            if(board.handles[BOARD_SLOT_POWER])xTaskNotifyGive(board.handles[BOARD_SLOT_POWER]);
        }
        usb_fail_value(usb_return_state);for(;;)vTaskSuspend(NULL);
    }
}
/* The failure value of a host task that leaves its loop. Bits 3:0 the exit (1 board lost, 2 IRQ before, 3 poll
 * INVALID, 4 poll RETAINED, 5 IRQ after, 6 serve); 7:4 the platform phase; 8 platform failed; 9 native failed; 11:10
 * native stop phase; 16:12 Type-C state; 17 Type-C bus failed; 18 platform stopping; 21:19 the supply being read;
 * 31:24 the FUSB302 Device ID read (0x80 to 0x82), or before it is read the Type-C adapter's preparation: bits 3:0 its
 * stage, 4 setup fault, 5 bus fault, 6 power fault. */
static uint32_t host_stop_value(unsigned why)
{
    const struct a733_usb2_platform *p=&board.host.platform;const struct a733_typec *t=&board.typec.provider;
    return (why&15u)|(p->phase&15u)<<4|!!p->failed<<8|!!board.host.failed<<9|(board.host.stop_phase&3u)<<10|
        ((unsigned)t->state&31u)<<12|!!t->bus_failed<<17|!!p->stop_phase<<18|(p->supply_index&7u)<<19|(uint32_t)(t->device_id?t->device_id:
        (board.typec.stage&15u)|!!board.typec.setup_fault<<4|!!board.typec.bus_fault<<5|!!board.typec.power_fault<<6)<<24;
}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
uint32_t os_usb_host_state(void){return host_stop_value(0);}
#endif
/* Also the ordinary build's report when the Type-C attachment was revoked before the platform failed. */
/* The diagnostic build's host failure record. The host task claims it as soon as the platform fails, before the
 * teardown below: a failed platform retains its clock token, which fails the clock registry, and the thermal owner
 * would otherwise claim the first failure for that while the teardown runs. */
static void host_failure_report(uint32_t stop_value)
{
    /* Aux (site bits 30:16): the platform's first fault line in bits 8:0, whether the Type-C provider was revoked before
     * it in bit 9, and the Type-C adapter's setup, bus and power faults in bits 12:10. */
    const struct a733_usb2_platform *fp=&board.host.platform;
    const uint32_t aux=(fp->fault_line&0x1ffu)|!!fp->fault_revoked<<9|!!board.typec.setup_fault<<10|
        !!board.typec.bus_fault<<11|!!board.typec.power_fault<<12;
    /* When the provider was revoked first, the value is its fault record (a733_typec fault_record) if it faulted itself,
     * else 0xa5000000 with the power task's stop reason (a733_typec_native stop_reason) if it stopped the source, else
     * the revoking call's return address, instead of the state. */
    const struct a733_typec *tp=&board.typec.provider;
    /* A provider that faulted in PREPARE records no step of its own there (a733_typec.c fault: state 1, the rest 0): its
     * fault record then carries the native adapter's preparation stage (platform/a733/typec_native.c prepare, 0 to 9) in
     * bits 29:26 and its stage-8 checkpoint (fault_point) in bits 21:18, which only MEASURE fills otherwise. A failed
     * register check of the adapter is reported like the platform's: aux the address's bits 14:0, value what it read. */
    const uint32_t provider_record=tp->fault_record&&(tp->fault_record&31u)==A733_TYPEC_PREPARE?
        tp->fault_record|(board.typec.stage&15u)<<26|(board.typec.fault_point&15u)<<18:tp->fault_record;
    /* A register check that failed: aux is the register address's bits 14:0, the value what it read. */
    if(fp->check_address)
        usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|(fp->check_address&0x7fffu)<<16,fp->check_value,SUNSTONE_CRUMB_HERE());
    else if(fp->fault_revoked&&board.typec.check_address)
        usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|(board.typec.check_address&0x7fffu)<<16,board.typec.check_value,SUNSTONE_CRUMB_HERE());
    else usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|aux<<16,!fp->fault_revoked?stop_value:tp->fault_record?provider_record:
        board.typec.stop_reason?UINT32_C(0xa5000000)|board.typec.stop_reason:
        tp->revoked_by?(uint32_t)tp->revoked_by:stop_value,SUNSTONE_CRUMB_HERE());
}
static unsigned storage_attached;
void board_host_task(void *unused)
{
    unsigned why=0;
    (void)unused;
    /* The USB host is an optional service: nothing of the port, the PHY or the controller is touched before the first
     * class call opens it. */
    os_service_await(OS_SERVICE_USB_HOST);
    if(!sunstone_deadline_register()){
#ifndef SUNSTONE_OMIT_RADIO
        if(os_usb_net_owner())os_usb_net_stop();
#endif
        os_usb_service_lost(); /* A serial backlog request can precede owner startup. */
        usb_fail();
        os_application_usb_changed();
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
        os_usb_failure_checkpoint(16);
#endif
        for(;;)vTaskSuspend(NULL);
    }
    if(os_quiesce_requested(&usb_quiesce))goto stopped;
    /* The generic host enumerates hubs and any number of devices behind them (drivers/usb/a733_xhci_tinyusb.c), so no
     * device kind is expected here: the classes answer for what is attached. */
    static const struct os_usb_service_ops service_ops={.wake=usb_request_wake,
        .release=usb_release,.write=os_usb_serial_native_write,.configure=os_usb_serial_native_configure,
        .configured=os_usb_serial_native_configured,.changed=usb_changed,.control=os_usb_serial_native_control,.cancel=os_usb_serial_native_cancel,
        .serial_depth=usb_serial_depth};
    os_usb_service_init(&service_ops,NULL);
    a733_usb2_transport_init(&board.host);
    a733_usb2_set_input(&board.host,usb_input,NULL);
    struct sunstone_usb_transport *transport=a733_usb2_transport(&board.host);
    if(os_usb_serial_native_start(transport)!=1)usb_fail();
#ifdef SUNSTONE_BOARD_HOST_DEADLINE
    if(!board_host_irq_deadline_init())usb_fail();
#endif
    os_service_ready(OS_SERVICE_USB_HOST);
    for(;;){
        if(usb_return_unpublished()){usb_return_wait(0);continue;}
        if(os_quiesce_requested(&usb_quiesce))break;
        if(!board_live(NULL)){why=1;break;}
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
        usb_inventory_snapshot();
#endif
        int ready=board_host_irq_before();if(ready<0){why=2;break;}
        if(!ready){host_wait();continue;}
        enum a733_usb2_result r=a733_usb2_native_poll(&board.host);
        if(r==A733_USB2_RETAINED||r==A733_USB2_INVALID){
            why=r==A733_USB2_INVALID?3:4;
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
            host_failure_report(host_stop_value(why));
#endif
            break;
        }
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
        /* ATTACH (6) follows the five supply observations and precedes all
         * local controller programming in a733_usb2_platform_poll. */
        if(board.host.platform.phase==6u&&!board.host.core_started)os_usb_failure_checkpoint(1);
        if(board.host.core_started)os_usb_failure_checkpoint(4);
        if(board.host.mounted&&!(os_usb_failure_state()&8u)){port_snapshot();os_usb_failure_checkpoint(8);}
#endif
        if(board_host_irq_after()<0){why=5;break;}
        camera_poll();
        os_usb_service_dispatch();
        os_usb_serial_native_poll();
#ifndef SUNSTONE_OMIT_RADIO
        if(atomic_load_explicit(&network_requested,memory_order_acquire))
            network_deadline=os_usb_net_poll(transport);
#endif
        /* Wake inventory readers on sibling changes too. */
        if(board.host.msc_mounted!=storage_attached){
            storage_attached=board.host.msc_mounted;
            if(storage_attached)os_usb_service_connected(OS_USB_STORAGE);else os_usb_service_disconnected(OS_USB_STORAGE);
        }
        BOARD_PROGRESS(BOARD_SERVICE_USB2);
        serve(); /* Also finish requests when the last device has left. */
        host_wait();
    }
stopped:
#ifndef SUNSTONE_OMIT_RADIO
    if(os_usb_net_owner())os_usb_net_stop();
#endif
    if(os_quiesce_requested(&usb_quiesce)){
        atomic_store_explicit(&storage.state,STORAGE_FAILED,memory_order_release);
        for(;;){
            int result=usb_return_poll(os_stop_deadline_us());
            if(result)break;
            usb_return_wait(os_stop_deadline_us());
        }
        for(;;)vTaskSuspend(NULL);
    }
    /* Read before the stop below changes the owners' states. A failed host reports where it failed instead: bit 31 set,
     * the a733_xhci.c line of the core's first failure in bits 10:0, the a733_xhci_tinyusb.c line of the stack's first
     * loss in bits 21:11, the a733_usb2_platform.c fault line in bits 30:22 (each 0 when none); the state word's bits
     * 14:0 then go in the failure site's aux. */
    const uint32_t stop_value=host_stop_value(why);
#ifndef SUNSTONE_A733_USB_FAILURE_TEST
    const uint32_t lines=UINT32_C(0x80000000)|(board.host.core.fault_line&0x7ffu)|(board.host.lost_line&0x7ffu)<<11|
        (board.host.platform.fault_line&0x1ffu)<<22;
    const int located=board.host.failed||board.host.platform.failed;
#endif
    /* The host has failed for good: later opens fail. The failure is recorded below as the USB host's, a device fault:
     * a failed platform releases only its own claims, so the shared providers serve every other owner and the OS runs on. */
    os_usb_service_lost();
    os_service_absent(OS_SERVICE_USB_HOST);
    board_host_irq_stop();
    /* Fail outstanding requests. Leave the mailbox idle for new calls to report SS_USB_HOST_FAILED. */
    {unsigned s=atomic_load_explicit(&storage.state,memory_order_acquire);
     while((s==STORAGE_POSTED||s==STORAGE_READING)&&!atomic_compare_exchange_weak_explicit(&storage.state,&s,STORAGE_FAILED,memory_order_acq_rel,memory_order_acquire)){}}
    a733_usb2_native_lost(&board.host);a733_typec_revoke(&board.typec.provider);
    atomic_store_explicit(&board.result,2,memory_order_release);
    os_application_usb_changed(); /* No future class interrupt can wake a waiter. */
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    host_failure_report(stop_value);
    os_usb_failure_checkpoint(16);
#else
    /* A refused endpoint-0 completion is reported as itself (a733_usb2_native control_refused), the loss line in aux. */
    if(board.host.platform.fault_revoked&&!board.host.control_refused)host_failure_report(stop_value);
    /* A guard that refused is reported as the deadline's source (a733_xhci deadline_source) with the refusal in bits
     * 30:28; aux is the root port's last PORTSC bits 13:0 with PRC (bit 21) in bit 14. For the controller's reset (source
     * 6) the value adds the PHY and core setup in bits 27:11: RST_CTRL.PHY_RST found (11) and after (12), PHY_CTRL.SIDDQ
     * found (13) and after (14), GUSB2PHYCFG.SUSPHY (15) and PHYSOFTRST (16), GCTL.CORESOFTRESET (17) and PRTCAPDIR
     * (19:18), the RTC DCXO_SERDES0 and SERDES1 gates as found (21:20), PHY_CTRL as found bits 20:15 (27:22); aux is
     * PHY_CTRL as found, bits 14:0. */
    else if(board.host.core.guard_fault){
        const struct a733_usb2_platform *pp=&board.host.platform;const uint32_t source=board.host.core.deadline_source;
        const int reset=(source&7u)==6u;
        const uint32_t setup=reset?(pp->phy_rst_found&1u)<<11|(pp->phy_rst_after&1u)<<12|((pp->phy_ctl_found>>3)&1u)<<13|
            ((pp->phy_ctl_after>>3)&1u)<<14|((pp->gusb2phycfg_after>>6)&1u)<<15|((pp->gusb2phycfg_after>>31)&1u)<<16|
            ((pp->gctl_after>>11)&1u)<<17|((pp->gctl_after>>12)&3u)<<18|((pp->rtc_serdes_found>>4)&3u)<<20|
            ((pp->phy_ctl_found>>15)&63u)<<22:0;
        usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|(reset?pp->phy_ctl_found&0x7fffu:((board.host.core.last_portsc&0x3fffu)|
            ((board.host.core.last_portsc>>21)&1u)<<14))<<16,
            (source&0x7ffu)|setup|(uint32_t)(board.host.core.guard_fault&7u)<<28,SUNSTONE_CRUMB_HERE());}
    else if(board.host.control_refused)
        usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|(board.host.lost_line&0x7fffu)<<16,board.host.control_refused,SUNSTONE_CRUMB_HERE());
    /* aux: the xHCI guard's first refusal (a733_xhci guard_fault) in bits 2:0, then the state word's bits 11:0. */
    else if(located)usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD)|((board.host.core.guard_fault&7u)|(stop_value&0xfffu)<<3)<<16,lines,
        SUNSTONE_CRUMB_HERE());
    else usb_fail_at(SUNSTONE_CRUMB_FAIL_SITE(BOARD),stop_value,SUNSTONE_CRUMB_HERE());
#endif
    for(;;)vTaskSuspend(NULL);
}
unsigned os_usb_serial_native_state(void);
uint32_t os_usb_host_snapshot(void);
/* The USB host's state for an application failure that leaves its aux bits clear (15 bits): root port announced (0),
 * detaching (1), connected (2), the root device's port readiness (5:3), the host mounted (6), the class state (9:7: once
 * a camera has an address its stage, a733_usb2_camera_stage, else the serial class's port 0 state,
 * os_usb_serial_native_state), the last PORTSC's CCS (10) and PED (11), root ATTACH notices up to 7 (14:12). */
uint32_t os_usb_host_snapshot(void)
{
    const struct a733_xhci *x=&board.host.core;
    const unsigned ready=a733_xhci_device_count(x)?x->devices[0].port_ready:0;
    const unsigned camera=a733_usb2_camera_stage(&board.host);
    return (x->announced?1u:0u)|(x->detaching?2u:0u)|(x->connected?4u:0u)|(ready<7?ready:7u)<<3|
        (board.host.mounted?1u:0u)<<6|((camera?camera:os_usb_serial_native_state())&7u)<<7|(x->last_portsc&3u)<<10|
        (board.host.attach_notices<7?board.host.attach_notices:7u)<<12;
}
