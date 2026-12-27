/* The fixture compiles the OS client (apps/os/client.c) whole: its actual mailbox, HID
 * callbacks and USB owner task, on the real FreeRTOS kernel under the host shim.
 * The board, the controller, the application and the OS's service table are the fixture's; the service ids are the
 * OS's (apps/os/os-services.h). */
#define SUNSTONE_BOARD_APPLICATION_PRIVATE_H
#define SUNSTONE_OS_H
#define SUNSTONE_OS_APPLICATION_H
#include "../apps/os/board-slots.h"
#include "host_rtos.h"
#include "sunstone_app.h"
#include "sunstone_host.h"
#include "sunstone_usb_service.h"
#include "sunstone_usb_hid.h"
#include "a733_usb2_native.h"
#include "a733_typec_native.h"
#include "a733_board_application.h"
#include "os-services.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
static struct {void *handles[BOARD_SLOT_COUNT];struct a733_usb2_native host;struct a733_typec_native typec;atomic_uint result;} board;
static atomic_uint owner_notifications,application_notifications;
static unsigned storage_submissions,storage_complete;
/* The owner task: every wake the client sends it is a notification given to it. */
static TaskHandle_t owner_task;
static void owner_body(void *unused)
{
    (void)unused;
    for(;;)atomic_fetch_add_explicit(&owner_notifications,ulTaskNotifyTake(pdTRUE,portMAX_DELAY),memory_order_relaxed);
}
void os_application_usb_changed(void)
{atomic_fetch_add_explicit(&application_notifications,1,memory_order_relaxed);}
int a733_usb2_unit(struct a733_usb2_native *n,unsigned index,struct a733_usb2_unit *u)
{
    assert(n==&board.host);
    if(index>1||!n->msc_mounted)return 0;
    *u=(struct a733_usb2_unit){16+index,128,512,2,index};return 1;
}
int a733_usb2_read_blocks(struct a733_usb2_native *n,uint64_t id,uint32_t lba,unsigned count,size_t bytes,uint64_t deadline)
{
    assert(n==&board.host&&lba==7&&deadline==A733_USB2_NO_DEADLINE);
    if(id!=16&&id!=17)return 0;
    assert(count==(id==16?1u:8u)&&bytes==count*512);
    n->read_bytes=bytes;++storage_submissions;return 1;
}
int a733_usb2_read_result(struct a733_usb2_native *n,uint8_t *data,size_t bytes)
{
    assert(n==&board.host&&bytes>=n->read_bytes);
    if(!n->msc_mounted)return -1;
    if(!storage_complete)return 0;
    memset(data,0x5a,n->read_bytes);return 1;
}
/* Present only so the whole client links; the camera, serial and storage-driver paths
 * are not part of this check and must not run. */
int os_usb_serial_native_start(struct sunstone_usb_transport *t){(void)t;assert(0);return 0;}
void os_usb_serial_native_release(uint64_t t){(void)t;assert(0);}
int os_usb_serial_native_write(unsigned n,uint64_t s,const void *d,size_t b){(void)n;(void)s;(void)d;(void)b;assert(0);return 0;}
int os_usb_serial_native_configure(unsigned n,const struct ss_usb_serial_line *l){(void)n;(void)l;assert(0);return 0;}
int os_usb_serial_native_configured(unsigned n){(void)n;assert(0);return 0;}
int a733_usb2_camera_start_depth(struct a733_usb2_native *n,unsigned frames)
{(void)n;(void)frames;assert(0);return -1;}
int os_usb_serial_native_depth(unsigned n){(void)n;assert(0);return -1;}
unsigned os_usb_service_camera_depth(void){return 0;}
/* No camera attaches in this check: no catalog to publish, no selection to apply. */
const struct sunstone_uvc_catalog *a733_usb2_camera_catalog(struct a733_usb2_native *n){(void)n;return NULL;}
int os_usb_service_camera_catalog(const struct sunstone_uvc_catalog *c){(void)c;assert(0);return 0;}
void os_usb_service_camera_want(struct ss_usb_camera_mode *w){(void)w;assert(0);}
void os_usb_service_camera_refused(const struct ss_usb_camera_mode *m){(void)m;assert(0);}
int a733_usb2_camera_select(struct a733_usb2_native *n,unsigned f,unsigned w,unsigned h,unsigned r)
{(void)n;(void)f;(void)w;(void)h;(void)r;assert(0);return 0;}
const struct sunstone_uvc_negotiation *a733_usb2_camera_negotiation(struct a733_usb2_native *n){(void)n;assert(0);return NULL;}
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned attributes)
{(void)bytes;(void)align;(void)attributes;assert(0);return NULL;}
const struct sunstone_uvc_mode *a733_usb2_camera_mode(struct a733_usb2_native *n){(void)n;assert(0);return NULL;}
const struct sunstone_uvc_frame *a733_usb2_camera_acquire(struct a733_usb2_native *n){(void)n;assert(0);return NULL;}
int a733_usb2_camera_release(struct a733_usb2_native *n,const struct sunstone_uvc_frame *f,uint64_t g,uint64_t s)
{(void)n;(void)f;(void)g;(void)s;assert(0);return -1;}
/* The application runs and no stop has begun; every class call opens the USB host, an optional service. */
int os_application_live(void){return 1;}
int os_application_stopped(void){return 0;}
static atomic_uint host_opens;
static int host_failed;
int os_service_open(enum os_service s){assert(s==OS_SERVICE_USB_HOST);atomic_fetch_add(&host_opens,1);return host_failed?-1:1;}
int os_service_started(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return atomic_load(&host_opens)>0;}
int os_service_failed(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return host_failed;}
void board_fail(void *p){(void)p;assert(0);}
void board_fail_at(uint32_t site,uint32_t value,const void *caller)
{(void)site;(void)value;(void)caller;assert(0);}
/* This mailbox check runs before any stop. */
int os_stop_requested(void){return 0;}
/* The quiesce overrun revokes the Type-C provider; no stop overruns in this check. */
void a733_typec_revoke(struct a733_typec *t){(void)t;assert(0);}
/* A host fault asks whether its Type-C side has stopped (apps/os/client.c usb_contained); here it never stopped. */
int a733_typec_native_stop_result(struct a733_typec_native *t){(void)t;return 0;}
uint64_t os_stop_deadline_us(void){return 0;}
/* The owner task body (board_host_task) is compiled but not run here. */
void os_service_await(enum os_service s){(void)s;assert(0);}
void os_service_ready(enum os_service s){(void)s;assert(0);}
void os_service_absent(enum os_service s){(void)s;assert(0);}
void os_usb_service_init(const struct os_usb_service_ops *o,void *c){(void)o;(void)c;assert(0);}
int a733_usb2_transport_init(struct a733_usb2_native *n){(void)n;assert(0);return 0;}
void a733_usb2_set_input(struct a733_usb2_native *n,a733_usb2_input_emit f,void *c){(void)n;(void)f;(void)c;assert(0);}
struct sunstone_usb_transport *a733_usb2_transport(struct a733_usb2_native *n){(void)n;assert(0);return NULL;}
int board_live(void *p){(void)p;return 1;}
/* The owner renews its watchdog deadline in the same body. */
#define BOARD_SERVICE_USB2 0
#define BOARD_PROGRESS(service) ((void)(service))
void a733_usb2_native_lost(struct a733_usb2_native *n){(void)n;}
static struct ss_input_event latest;
int os_usb_service_input(uint8_t instance,const struct ss_input_event *e)
{assert(instance<A733_XHCI_HID_INTERFACES);if(e)latest=*e;return 1;}
/* The broker's attached classes (apps/os/usb-service.c), which the class calls answer from. */
static atomic_uint attached;
void os_usb_service_connected(unsigned devices){atomic_fetch_or(&attached,devices);}
void os_usb_service_disconnected(unsigned devices){atomic_fetch_and(&attached,~devices);}
unsigned os_usb_service_attached(void){return atomic_load(&attached);}
/* As apps/os/usb-service.c answers: the host's failure once it has failed, otherwise no device. */
int os_usb_service_no_device(void){return host_failed?SS_USB_HOST_FAILED:SS_USB_NO_DEVICE;}
#include "../apps/os/client.c"
static struct sunstone_hid_event event={.type=SUNSTONE_HID_ATTACH,
    .address=1,.instance=0,.generation=10,.usage=SUNSTONE_HID_KEYBOARD};
static void attach(void)
{event.type=SUNSTONE_HID_ATTACH;event.usage=SUNSTONE_HID_KEYBOARD;usb_input(NULL,&event);}
static void key(int pressed)
{event.type=SUNSTONE_HID_KEY;event.usage=4;event.value=pressed;usb_input(NULL,&event);}
static void detach(void)
{event.type=SUNSTONE_HID_DETACH;event.usage=SUNSTONE_HID_KEYBOARD;usb_input(NULL,&event);}
static atomic_uint done;
static unsigned observed;
static uint64_t stress_sequence_base;
static void *reader(void *unused)
{
    (void)unused;uint64_t sequence=0;
    for(;;){
        struct ss_key_report report;int r=ss_key_report(&report);
        if(r==1){
            assert(report.attachment==20&&report.address==1&&report.interface==0&&
                report.protocol==1&&report.bytes==8&&report.sequence>sequence);
            assert(report.data[2]==(((report.sequence-stress_sequence_base)&1)?4:0));
            for(unsigned i=0;i<8;++i)if(i!=2)assert(!report.data[i]);
            sequence=report.sequence;++observed;
        }
        if(atomic_load_explicit(&done,memory_order_acquire))return NULL;
        sched_yield();
    }
}
static void test(void *unused)
{
    (void)unused;
    struct ss_usb_storage_unit u;
    uint8_t sector[512];
    /* With no mass-storage device attached the query answers at once and posts nothing; the call opened the host. */
    assert(ss_usb_storage_info(0,&u)==SS_USB_NO_DEVICE&&!atomic_load(&owner_notifications)&&atomic_load(&host_opens)==1);
    /* A failed host answers its failure from the query and from the keyboard. */
    host_failed=1;struct ss_key_report failed_report;
    assert(ss_usb_storage_info(0,&u)==SS_USB_HOST_FAILED&&ss_key_report(&failed_report)==SS_USB_HOST_FAILED);
    host_failed=0;atomic_store(&host_opens,1);
    board.host.msc_mounted=1;os_usb_service_connected(OS_USB_STORAGE);
    assert(ss_usb_storage_info(0,&u)==0);serve();
    assert(ss_usb_storage_info(0,&u)==1&&u.id==16&&u.block_bytes==sizeof(sector));
    assert(atomic_exchange(&owner_notifications,0)==1&&atomic_exchange(&application_notifications,0)==1);
    assert(ss_usb_storage_read(0,7,1,sector,sizeof(sector))==-1);
    assert(ss_usb_storage_read(u.id,7,1,sector,sizeof(sector))==0);
    assert(atomic_exchange(&owner_notifications,0)==1);
    serve();assert(storage_submissions==1&&atomic_load(&storage.state)==STORAGE_READING);
    storage_complete=1;serve();assert(atomic_load(&storage.state)==STORAGE_DONE);
    assert(atomic_exchange(&application_notifications,0)==1);
    assert(ss_usb_storage_read(u.id,7,1,sector,sizeof(sector))==1);
    for(unsigned i=0;i<512;++i)assert(sector[i]==0x5a);
    assert(ss_usb_storage_info(1,&u)==0);serve();
    assert(ss_usb_storage_info(1,&u)==1&&u.lun==1&&u.id==17&&u.block_bytes==512&&u.max_blocks==8);
    static uint8_t batch[4096];
    assert(ss_usb_storage_read(u.id,7,8,batch,sizeof(batch))==0);serve();serve();
    assert(ss_usb_storage_read(u.id,7,8,batch,sizeof(batch))==1);
    for(unsigned i=0;i<sizeof(batch);++i)assert(batch[i]==0x5a);
    assert(ss_usb_storage_read(u.id,7,8,batch,sizeof(batch))==0);serve();
    board.host.msc_mounted=0;serve();
    assert(ss_usb_storage_read(u.id,7,8,batch,sizeof(batch))==-1);
    struct ss_key_report report;
    /* A second keyboard changes a full six-key chord while the first
     * keyboard still owns the unread snapshot. */
    static const uint8_t descriptor[]={
        5,1,9,6,0xa1,1,5,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,0x75,1,0x95,8,0x81,2,
        0x95,1,0x75,8,0x81,1,0x95,6,0x25,0x65,0x19,0,0x29,0x65,0x81,0,0xc0};
    struct sunstone_usb_hid second={0};
    event.generation=8;attach();key(1);
    assert(sunstone_usb_hid_mount(&second,2,1,9,descriptor,sizeof descriptor,8,usb_input,NULL));
    const uint8_t full[]={0,0,5,6,7,8,9,10},shifted[]={2,0,5,6,7,8,9,4};
    assert(sunstone_usb_hid_report(&second,9,full,sizeof full)==1);
    assert(sunstone_usb_hid_report(&second,9,shifted,sizeof shifted)==1);
    assert(latest.attachment==9&&latest.usage==4&&latest.value==1&&latest.modifiers==2);
    assert(ss_key_report(&report)==1&&report.attachment==8&&report.data[2]==4);
    keyboard_publish();
    assert(ss_key_report(&report)==1&&report.attachment==9&&!memcmp(report.data,shifted,8));
    assert(sunstone_usb_hid_unmount(&second,9));
    key(0);assert(ss_key_report(&report)==1);detach();

    event.generation=10;
    atomic_store(&application_notifications,0);atomic_store(&owner_notifications,0);
    attach();key(1);key(0);
    assert(atomic_load(&application_notifications)==1);
    assert(ss_key_report(&report)==1&&report.data[2]==4);
    assert(atomic_exchange(&owner_notifications,0)==1);
    keyboard_publish();assert(ss_key_report(&report)==1&&!report.data[2]);
    assert(atomic_exchange(&application_notifications,0)==2);
    assert(!atomic_load(&owner_notifications));
    assert(ss_key_report(&report)==0);
    /* A host fault can leave the keyboard attached without another wake. */
    host_failed=1;
    assert(ss_key_report(&report)==SS_USB_HOST_FAILED);
    host_failed=0;
    key(1);key(0);detach();
    assert(ss_key_report(&report)==SS_USB_NO_DEVICE);

    event.generation=11;attach();key(1);
    /* Hold the reader claim while the owner receives key-up. */
    unsigned ready=KEY_PUBLISHED;
    assert(atomic_compare_exchange_strong(&keyboard.ready,&ready,KEY_READING));
    key(0);assert(atomic_load(&keyboard.ready)==(KEY_READING|KEY_DEFERRED)&&keyboard.report.data[2]==4);
    assert(atomic_exchange(&keyboard.ready,KEY_EMPTY)==(KEY_READING|KEY_DEFERRED));
    keyboard_publish();
    assert(ss_key_report(&report)==1&&!report.data[2]);
    key(1);ready=KEY_PUBLISHED;
    assert(atomic_compare_exchange_strong(&keyboard.ready,&ready,KEY_READING));
    detach();assert(keyboard_pending.invalidate&&!keyboard_pending.dirty);
    assert(atomic_exchange(&keyboard.ready,KEY_EMPTY)==(KEY_READING|KEY_DEFERRED));
    keyboard_publish();assert(ss_key_report(&report)==SS_USB_NO_DEVICE);

    /* Detaching another interface leaves the current snapshot intact. */
    event.generation=12;attach();key(1);
    struct sunstone_hid_event other=event;other.type=SUNSTONE_HID_ATTACH;
    other.address=2;other.instance=HID_INTERFACES-1;other.generation=13;other.usage=SUNSTONE_HID_KEYBOARD;
    usb_input(NULL,&other);other.type=SUNSTONE_HID_DETACH;usb_input(NULL,&other);
    assert(ss_key_report(&report)==1&&report.attachment==12&&report.data[2]==4);
    key(0);assert(ss_key_report(&report)==1);
    stress_sequence_base=report.sequence;detach();

    /* Retire the report being read while preserving another attachment's
     * pending report. Publication resumes after the reader drops its claim. */
    event.generation=14;attach();key(1);ready=KEY_PUBLISHED;
    assert(atomic_compare_exchange_strong(&keyboard.ready,&ready,KEY_READING));
    other.type=SUNSTONE_HID_ATTACH;other.generation=15;other.usage=SUNSTONE_HID_KEYBOARD;
    usb_input(NULL,&other);other.type=SUNSTONE_HID_KEY;other.usage=5;other.value=1;
    usb_input(NULL,&other);detach();
    assert(keyboard_pending.invalidate&&keyboard_pending.dirty);
    assert(atomic_exchange(&keyboard.ready,KEY_EMPTY)==(KEY_READING|KEY_DEFERRED));keyboard_publish();
    assert(ss_key_report(&report)==1&&report.attachment==15&&report.data[2]==5);
    stress_sequence_base=report.sequence;
    other.type=SUNSTONE_HID_DETACH;other.usage=SUNSTONE_HID_KEYBOARD;
    usb_input(NULL,&other);assert(ss_key_report(&report)==SS_USB_NO_DEVICE);

    /* While the first press is unread, a second keyboard sends a press
     * and disconnects. The first keyboard's release must survive. */
    event.generation=16;attach();key(1);key(0);
    other.type=SUNSTONE_HID_ATTACH;other.generation=17;
    usb_input(NULL,&other);other.type=SUNSTONE_HID_KEY;other.usage=5;other.value=1;
    usb_input(NULL,&other);other.value=0;usb_input(NULL,&other);
    other.type=SUNSTONE_HID_DETACH;other.usage=SUNSTONE_HID_KEYBOARD;
    usb_input(NULL,&other);
    assert(ss_key_report(&report)==1&&report.attachment==16&&report.data[2]==4);
    serve();
    assert(ss_key_report(&report)==1&&report.attachment==16&&!report.data[2]);
    serve();assert(ss_key_report(&report)==0);

    /* Reuse the second keyboard's address. Keep both presses while
     * the reader is away, then deliver the two releases in event order. */
    struct sunstone_hid_event stale=other;
    other.type=SUNSTONE_HID_ATTACH;other.generation=18;
    usb_input(NULL,&other);
    key(1);
    other.type=SUNSTONE_HID_KEY;other.usage=5;other.value=1;usb_input(NULL,&other);
    key(0);
    usb_input(NULL,&stale);
    assert(ss_key_report(&report)==1&&report.attachment==16&&report.data[2]==4);
    uint64_t first=report.sequence;
    serve();assert(ss_key_report(&report)==1&&report.attachment==18&&report.data[2]==5);
    assert(report.sequence==first+1);
    other.value=0;usb_input(NULL,&other);
    assert(ss_key_report(&report)==1&&report.attachment==16&&!report.data[2]);
    assert(report.sequence==first+2);
    serve();assert(ss_key_report(&report)==1&&report.attachment==18&&!report.data[2]);
    assert(report.sequence==first+3);
    serve();assert(ss_key_report(&report)==0);
    stress_sequence_base=report.sequence;detach();
    other.type=SUNSTONE_HID_DETACH;other.usage=SUNSTONE_HID_KEYBOARD;
    usb_input(NULL,&other);assert(ss_key_report(&report)==SS_USB_NO_DEVICE);

    /* One owner publishes while the application consumes on another CPU. */
    event.generation=20;attach();
    pthread_t thread;assert(!pthread_create(&thread,NULL,reader,NULL));
    for(unsigned i=0;i<200000;++i){key(!(i&1));keyboard_publish();if(!(i&255))sched_yield();}
    atomic_store_explicit(&done,1,memory_order_release);
    assert(!pthread_join(thread,NULL));keyboard_publish();
    assert(observed);puts("PASS: simultaneous keyboard chords, retained keyboard reports, detach and concurrent publication");
}
int main(void)
{
    host_rtos_prepare(test,NULL,2,1000000);
    owner_task=host_task_create("usb-owner",owner_body,NULL,3);
    board.handles[BOARD_SLOT_USB2]=owner_task;
    host_rtos_start();
    return 0;
}
