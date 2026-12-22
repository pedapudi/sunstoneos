/* Class-neutral ownership queues. The native USB task publishes completions
 * and dispatches requests after its interrupt or request notification wakes. */
#include "sunstone_usb_service.h"
#include <stdatomic.h>
#include <string.h>
#include "sunstone_usb_serial.h"
#include "sunstone_usb_uvc.h"
#include "owner-memory.h"
#include "os.h"
#include "application.h"
#include "cpu-return.h"
/* The serial class publishes one view at a time, including a view borrowed
 * by TX. The camera publishes up to its client's declared frame count. */
#define serial_SLOTS 1u
/* State values are free, ready, held and release. The camera also pins at 4. */
static struct { atomic_uint state; struct ss_usb_serial_buffer value; } serial[serial_SLOTS];
static struct { struct ss_usb_camera_frame value; } *camera;
static atomic_uint *camera_states;
/* The host owns the published token and the JPEG gather pin. The application
 * can change the shared state, which only requests a transition. */
static uint64_t camera_pinned;
static atomic_uint camera_slots,camera_opening;
enum { SERIAL_OPEN_IDLE,SERIAL_OPEN_CLAIMED,SERIAL_OPEN_PENDING,SERIAL_OPEN_DONE,SERIAL_OPEN_FAILED };
static atomic_uint serial_open;
static unsigned serial_retained;
/* The queue's events and their epochs, which ss_input_open takes from the ledger. value is published last: the USB task
 * reads mask and epoch only after it sees value. mask is the depth less one. */
static struct {
    atomic_uint write,read,opening;
    atomic_uint_fast64_t dropped;
    unsigned mask;
    _Atomic(struct ss_input_event *) value;
} input;
static struct {
    atomic_uint state;
    atomic_uint_fast64_t sequence,cancel;
    uint64_t attachment;
    const void *data;
    size_t bytes,actual;
    int status;
} tx;
/* One outstanding configuration: a line coding (control 0) or a control-line state (control 1, lines). */
static struct {
    atomic_uint state;
    atomic_uint_fast64_t sequence,cancel;
    uint64_t attachment;
    struct ss_usb_serial_line line;
    unsigned control,lines;
    int result;
} config;
/* The USB owner publishes identities before setting the connected bit. */
static struct {atomic_uint count,used;struct ss_usb_serial_identity *ports;} identity;
static uint64_t last_config;
static atomic_uint connected,disconnected,retiring;
static atomic_uint retirement_published;
static atomic_uint input_epoch[2];
static unsigned *event_epoch;
static uint64_t serial_token,camera_token,last_tx;
static struct os_usb_service_ops ops;
static void *context;
/* A class call uses the USB host, an optional service: the first call opens it, which starts the Type-C, port power and
 * USB2 owners (apps/os/main.c). The call is refused only once the application is retiring its leases, a stop has begun
 * or the board has failed; a class whose device is not attached answers through its own connected state. */
static int allowed(void)
{
    if(atomic_load_explicit(&retiring,memory_order_acquire)||os_application_live()<0||os_stop_requested())return 0;
    (void)os_service_open(OS_SERVICE_USB_HOST);
    return 1;
}
/* The application's tasks read the queue at EL0 (ss_input_event) and the USB task writes it, so it is EL0-readable held
 * memory. The free-running 32-bit counters bound the depth to 2^31. The memory stays until the OS stops. */
int ss_input_open(uint32_t events)
{
    if(!events||(events&(events-1))||events>UINT32_C(1)<<31||!allowed())
        return -1;
    unsigned idle=0;
    if(!atomic_compare_exchange_strong_explicit(&input.opening,&idle,1,memory_order_acq_rel,memory_order_acquire))
        return atomic_load_explicit(&input.value,memory_order_acquire)&&input.mask==events-1?1:-1;
    const uint64_t values=(uint64_t)events*sizeof(struct ss_input_event);
    void *m;
    if(os_memory_held_acquire(values+(uint64_t)events*sizeof(*event_epoch),SS_MEMORY_READ,&m)!=SS_MEMORY_OK){
        atomic_store_explicit(&input.opening,0,memory_order_release);return -1;
    }
    input.mask=events-1;event_epoch=(unsigned *)(void *)((uint8_t *)m+values);
    atomic_store_explicit(&input.value,(struct ss_input_event *)m,memory_order_release);return 1;
}
/* A class call whose device is not attached answers at once: -1 after the device it used has gone, SS_USB_NO_DEVICE
 * when none has attached (the host may still be starting or enumerating: the application decides how long to wait),
 * SS_USB_HOST_FAILED once the host has failed, since then none will. */
int os_usb_service_no_device(void)
{return os_service_failed(OS_SERVICE_USB_HOST)?SS_USB_HOST_FAILED:SS_USB_NO_DEVICE;}
static int absent(unsigned device)
{return atomic_load_explicit(&disconnected,memory_order_acquire)&device?-1:os_usb_service_no_device();}
unsigned os_usb_service_attached(void){return atomic_load_explicit(&connected,memory_order_acquire);}
static void wake(void){if(ops.wake)ops.wake(context);}
int ss_usb_serial_open(unsigned retained)
{
    if(!retained||retained>=A733_XHCI_ISOCH_BUFFERS||!allowed())return -1;
    unsigned state=SERIAL_OPEN_IDLE;
    if(atomic_compare_exchange_strong_explicit(&serial_open,&state,SERIAL_OPEN_CLAIMED,
        memory_order_acq_rel,memory_order_acquire)){
        serial_retained=retained;
        atomic_store_explicit(&serial_open,SERIAL_OPEN_PENDING,memory_order_release);
        wake();return 0;
    }
    if(state==SERIAL_OPEN_CLAIMED)return 0;
    if(serial_retained!=retained||state==SERIAL_OPEN_FAILED)return -1;
    return state==SERIAL_OPEN_DONE?1:0;
}
unsigned os_usb_service_camera_depth(void)
{return atomic_load_explicit(&camera_slots,memory_order_acquire);}
int ss_usb_camera_open(unsigned frames)
{
    /* Even a one-packet frame needs one retained controller data page. */
    if(!frames||frames>=A733_XHCI_ISOCH_BUFFERS||!allowed())return -1;
    unsigned idle=0;
    if(!atomic_compare_exchange_strong_explicit(&camera_opening,&idle,1,memory_order_acq_rel,memory_order_acquire))
        return os_usb_service_camera_depth()==frames?1:-1;
    /* Clients write only lease states. Frame bounds and slice pointers remain
     * owner-written, including while the JPEG service gathers a held frame. */
    void *views,*states;
    if(os_memory_held_acquire((uint64_t)frames*sizeof(*camera),SS_MEMORY_READ,&views)!=SS_MEMORY_OK){
        atomic_store_explicit(&camera_opening,0,memory_order_release);return -1;
    }
    if(os_memory_held_acquire((uint64_t)frames*sizeof(*camera_states),SS_MEMORY_READ|SS_MEMORY_WRITE,&states)!=SS_MEMORY_OK){
        (void)os_memory_held_release(views);
        atomic_store_explicit(&camera_opening,0,memory_order_release);return -1;
    }
    camera=views;camera_states=states;
    atomic_store_explicit(&camera_slots,frames,memory_order_release);
    wake();return 1;
}
/* The application's selection: bit 63 set, then format (bits 55:48), width (47:32), height (31:16) and fps (15:0). */
static atomic_ullong camera_want;
/* The attached camera's modes under a sequence count (odd while the host owner writes them), in the order
 * ss_usb_camera_modes lists them and ss_usb_camera_select prefers them: largest picture first, then the higher fps_max,
 * then the camera's order (sunstone_uvc_select's rule). Each keeps the rates it offers up to 64 fps (sunstone_uvc_rates);
 * a rate above 64 fps is offered only as a mode's fps_max. A summary, not the camera's catalog, so the service holds no
 * owner memory of its own (checks/owner-static-memory.py). */
static struct {atomic_uint count;unsigned modes;struct {struct ss_usb_camera_mode mode;uint64_t rates;} mode[SUNSTONE_UVC_MODES];} catalog;
static unsigned uvc_format(uint32_t f){return f==SS_USB_FRAME_MJPEG?SUNSTONE_UVC_MJPEG:f==SS_USB_FRAME_YUYV?SUNSTONE_UVC_YUYV:0;}
static uint32_t app_format(unsigned f){return f==SUNSTONE_UVC_MJPEG?SS_USB_FRAME_MJPEG:SS_USB_FRAME_YUYV;}
void os_usb_service_camera_catalog(const struct sunstone_uvc_catalog *c)
{
    atomic_fetch_add_explicit(&catalog.count,1,memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
    const unsigned count=c&&c->modes<=SUNSTONE_UVC_MODES?c->modes:0;
    uint64_t placed=0;
    for(unsigned k=0;k<count;++k){
        unsigned best=count;uint64_t best_area=0;unsigned best_fps=0;
        for(unsigned i=0;i<count;++i){
            if(placed>>i&1u)continue;
            const uint64_t area=(uint64_t)c->mode[i].width*c->mode[i].height;const unsigned fps=sunstone_uvc_fps_max(c,i);
            if(best==count||area>best_area||(area==best_area&&fps>best_fps)){best=i;best_area=area;best_fps=fps;}
        }
        placed|=UINT64_C(1)<<best;
        catalog.mode[k].mode=(struct ss_usb_camera_mode){app_format(c->mode[best].format),c->mode[best].width,
            c->mode[best].height,best_fps};
        catalog.mode[k].rates=sunstone_uvc_rates(c,best);
    }
    catalog.modes=count;
    atomic_fetch_add_explicit(&catalog.count,1,memory_order_release);
}
/* The modes' sequence count when they are readable, or 0 while the owner writes them or none is published. */
static unsigned catalog_begin(void)
{
    const unsigned before=atomic_load_explicit(&catalog.count,memory_order_acquire);
    return before&1u||!catalog.modes?0:before|0x80000000u;
}
static int catalog_end(unsigned before)
{atomic_thread_fence(memory_order_acquire);return (atomic_load_explicit(&catalog.count,memory_order_relaxed)|0x80000000u)==before;}
int ss_usb_camera_modes(struct ss_usb_camera_mode *modes,unsigned max)
{
    if(max&&!modes)return -1;
    (void)allowed();
    /* No spin, as ss_usb_serial_identity: a read that overlaps the owner's write returns 0 and the caller asks again. */
    const unsigned before=catalog_begin();
    if(!before)return atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_CAMERA?0:
        atomic_load_explicit(&catalog.count,memory_order_acquire)&1u?0:absent(OS_USB_CAMERA);
    const unsigned count=catalog.modes;
    for(unsigned k=0;k<count&&k<max;++k)modes[k]=catalog.mode[k].mode;
    return catalog_end(before)?(int)count:0;
}
int ss_usb_camera_select(const struct ss_usb_camera_mode *want,struct ss_usb_camera_mode *chosen)
{
    if(!want||!chosen||(want->format&&!uvc_format(want->format))||want->width>65535||want->height>65535||
       want->fps_max>65535||!allowed())return -1;
    const struct ss_usb_camera_mode w=*want;
    const unsigned before=catalog_begin();
    struct ss_usb_camera_mode found=w;
    if(before){
        /* The first listed mode that matches: the list is in the order of preference. */
        unsigned k=0;
        for(;k<catalog.modes;++k){
            const struct ss_usb_camera_mode *m=&catalog.mode[k].mode;
            if((w.format&&m->format!=w.format)||(w.width&&m->width!=w.width)||(w.height&&m->height!=w.height))continue;
            if(!w.fps_max||(w.fps_max<=64?catalog.mode[k].rates>>(w.fps_max-1)&1u:w.fps_max==m->fps_max))break;
        }
        const int listed=k<catalog.modes;
        if(listed){found=catalog.mode[k].mode;if(w.fps_max)found.fps_max=w.fps_max;}
        /* An overlapping update is read as no catalog: the selection is kept and applied at the start. */
        if(!catalog_end(before))found=w;
        else if(!listed)return -1;
    }
    atomic_store_explicit(&camera_want,1ull<<63|(unsigned long long)w.format<<48|(unsigned long long)w.width<<32|
        (unsigned long long)w.height<<16|w.fps_max,memory_order_release);
    *chosen=found;return 1;
}
void os_usb_service_camera_want(struct ss_usb_camera_mode *want)
{
    const unsigned long long v=atomic_load_explicit(&camera_want,memory_order_acquire);
    *want=(struct ss_usb_camera_mode){(uint32_t)(v>>48&255),(uint32_t)(v>>32&0xffff),(uint32_t)(v>>16&0xffff),(uint32_t)(v&0xffff)};
}
static int camera_consumer_ready(void)
{return os_usb_service_camera_depth()||ss_usb_camera_open(1)==1;}
static int serial_consumer_ready(void){return 1;}
#define camera_SLOTS os_usb_service_camera_depth()
static void changed(void){if(ops.changed)ops.changed(context);}
void os_usb_service_init(const struct os_usb_service_ops *o,void *c)
{if(o)ops=*o;else memset(&ops,0,sizeof(ops));if(!ops.leave)ops.enter=NULL;context=c;}
void os_usb_service_connected(unsigned devices)
{atomic_fetch_and_explicit(&disconnected,~devices,memory_order_release);atomic_fetch_or_explicit(&connected,devices,memory_order_release);changed();}
void os_usb_service_disconnected(unsigned devices)
{
    atomic_fetch_or_explicit(&disconnected,devices,memory_order_release);
    atomic_fetch_and_explicit(&connected,~devices,memory_order_release);
    if(devices&OS_USB_KEYBOARD)atomic_fetch_add_explicit(&input_epoch[0],1,memory_order_release);
    if(devices&OS_USB_MOUSE)atomic_fetch_add_explicit(&input_epoch[1],1,memory_order_release);
    for(unsigned i=0;devices&OS_USB_SERIAL&&i<serial_SLOTS;++i){unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&serial[i].state,&ready,3,memory_order_acq_rel,memory_order_acquire);}
    for(unsigned i=0;devices&OS_USB_CAMERA&&i<camera_SLOTS;++i){unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&camera_states[i],&ready,3,memory_order_acq_rel,memory_order_acquire);}
    changed();
}
int os_usb_service_input(const struct ss_input_event *e)
{
    if(!e||(e->kind!=SS_INPUT_KEY&&e->kind!=SS_INPUT_POINTER))return -1;
    if(atomic_load_explicit(&retiring,memory_order_acquire))return 1;
    struct ss_input_event *value=atomic_load_explicit(&input.value,memory_order_acquire);
    if(!value)return 1;   /* no reader before ss_input_open: the event is dropped */
    unsigned w=atomic_load_explicit(&input.write,memory_order_relaxed);
    unsigned r=atomic_load_explicit(&input.read,memory_order_acquire);
    if(w-r>input.mask){
        atomic_fetch_add_explicit(&input.dropped,1,memory_order_relaxed);
        return 1;
    }
    event_epoch[w&input.mask]=atomic_load_explicit(&input_epoch[e->kind==SS_INPUT_POINTER],memory_order_acquire);
    value[w&input.mask]=*e;atomic_store_explicit(&input.write,w+1,memory_order_release);changed();return 1;
}
int ss_input_event(struct ss_input_event *e)
{
    struct ss_input_event *value=atomic_load_explicit(&input.value,memory_order_acquire);
    if(!e||!value||!allowed())return -1;
    unsigned r=atomic_load_explicit(&input.read,memory_order_relaxed);
    unsigned w=atomic_load_explicit(&input.write,memory_order_acquire);
    while(r!=w){
        struct ss_input_event v=value[r&input.mask];
        unsigned epoch=event_epoch[r&input.mask];
        atomic_store_explicit(&input.read,++r,memory_order_release);
        if(epoch==atomic_load_explicit(&input_epoch[v.kind==SS_INPUT_POINTER],memory_order_acquire)&&allowed()){*e=v;return 1;}
    }
    if(atomic_load_explicit(&connected,memory_order_acquire)&(OS_USB_KEYBOARD|OS_USB_MOUSE))return 0;
    return absent(OS_USB_KEYBOARD|OS_USB_MOUSE);
}
int ss_input_dropped(uint64_t *events)
{
    if(!events||!atomic_load_explicit(&input.value,memory_order_acquire)||
       !allowed())return -1;
    *events=atomic_load_explicit(&input.dropped,memory_order_relaxed);
    return 1;
}
static int serial_prepare(unsigned i)
{
    struct ss_usb_serial_buffer *v=&serial[i].value;
    return v->data&&v->bytes;
}
static int camera_prepare(unsigned i)
{
    struct ss_usb_camera_frame *v=&camera[i].value;size_t total=0;
    if(!v->slices||!v->slice_count||v->slice_count>SUNSTONE_UVC_SLICES||!v->bytes)return 0;
    for(size_t n=0;n<v->slice_count;++n){const struct ss_usb_frame_slice *slice=&v->slices[n];
        if(!slice->data||!slice->bytes||slice->bytes>v->bytes-total)return 0;
        total+=slice->bytes;
    }
    return total==v->bytes;
}
#define serial_state(i) serial[i].state
#define camera_state(i) camera_states[i]
#define LEASE_FUNCTIONS(name,type,device,available) \
int os_usb_service_##name(const struct type *v) \
{ \
    if(atomic_load_explicit(&retiring,memory_order_acquire))return 0; \
    if(!v||!v->token||v->token<=name##_token||!(atomic_load_explicit(&connected,memory_order_acquire)&device))return -1; \
    for(unsigned i=0;i<name##_SLOTS;++i)if(available){ \
        name[i].value=*v;if(!name##_prepare(i)){name[i].value.token=0;return -1;}name##_token=v->token;atomic_store_explicit(&name##_state(i),1,memory_order_release);changed();return 1;} \
    return 0; \
} \
int ss_usb_##name##_acquire(struct type *v) \
{ \
    if(!v||!allowed()||!name##_consumer_ready())return -1; \
    if(!(atomic_load_explicit(&connected,memory_order_acquire)&device))return absent(device); \
    for(;;){ \
        /* The oldest one waiting: the tokens count up, and a slot that was released early fills before the next. */ \
        unsigned oldest=name##_SLOTS;uint64_t lowest=UINT64_MAX; \
        for(unsigned i=0;i<name##_SLOTS;++i)if(atomic_load_explicit(&name##_state(i),memory_order_acquire)==1){ \
            const uint64_t token=__atomic_load_n(&name[i].value.token,__ATOMIC_RELAXED); \
            if(token<lowest){lowest=token;oldest=i;}} \
        if(oldest==name##_SLOTS)return 0; \
        unsigned ready=1; \
        if(atomic_compare_exchange_strong_explicit(&name##_state(oldest),&ready,2,memory_order_acq_rel,memory_order_acquire)){ \
            *v=name[oldest].value;return 1;} \
    } \
} \
int ss_usb_##name##_release(uint64_t token) \
{ \
    if(!token)return -1; \
    for(unsigned i=0;i<name##_SLOTS;++i)if(atomic_load_explicit(&name##_state(i),memory_order_acquire)==2&&name[i].value.token==token){ \
        unsigned held=2;if(atomic_compare_exchange_strong_explicit(&name##_state(i),&held,3,memory_order_acq_rel,memory_order_acquire)){ \
            wake();return 1;}} \
    return -1; \
}
LEASE_FUNCTIONS(serial,ss_usb_serial_buffer,OS_USB_SERIAL,
                !atomic_load_explicit(&serial_state(i),memory_order_acquire))
LEASE_FUNCTIONS(camera,ss_usb_camera_frame,OS_USB_CAMERA,!camera[i].value.token)
int os_usb_service_frame(const struct ss_usb_camera_frame *v){return os_usb_service_camera(v);}
int os_usb_service_camera_pin(uint64_t token,struct ss_usb_camera_frame *frame)
{
    if(!frame||!token||camera_pinned)return 0;
    for(unsigned i=0;i<camera_SLOTS;++i){unsigned held=2;
        if(atomic_load_explicit(&camera_states[i],memory_order_acquire)==held&&
           camera[i].value.token==token&&
           atomic_compare_exchange_strong_explicit(&camera_states[i],&held,4,memory_order_acq_rel,memory_order_acquire)){
            camera_pinned=token;*frame=camera[i].value;return 1;}}
    return 0;
}
void os_usb_service_camera_unpin(uint64_t token)
{
    if(!token||camera_pinned!=token)return;
    for(unsigned i=0;i<camera_SLOTS;++i)if(camera[i].value.token==token){
        unsigned pinned=4;
        atomic_compare_exchange_strong_explicit(&camera_states[i],&pinned,2,memory_order_acq_rel,memory_order_acquire);
        break;
    }
    camera_pinned=0;
}
const struct ss_usb_serial_identity *os_usb_service_serial_ports(void)
{
    if(!identity.ports){
        void *memory;
        const size_t bytes=SS_USB_SERIAL_PORTS*sizeof(*identity.ports);
        if(os_memory_held_acquire(bytes,SS_MEMORY_READ,&memory)!=SS_MEMORY_OK)return NULL;
        identity.ports=memory;
    }
    return identity.ports;
}
void os_usb_service_serial_identity(unsigned port,const struct ss_usb_serial_identity *v)
{
    struct ss_usb_serial_identity *id=&identity.ports[port];
    if(!v&&serial[0].value.attachment==id->attachment){
        unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&serial[0].state,&ready,3,memory_order_acq_rel,memory_order_acquire);
    }
    atomic_fetch_add_explicit(&identity.count,1,memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
    /* Readers can overlap an update even though the sequence check will
     * discard it. Publish the attachment as one word for command lookups. */
    __atomic_store_n(&id->attachment,v?v->attachment:0,__ATOMIC_RELAXED);
    if(v)for(size_t i=sizeof(id->attachment);i<sizeof(*id);i++)
        __atomic_store_n((uint8_t *)id+i,((const uint8_t *)v)[i],__ATOMIC_RELAXED);
    if(atomic_load_explicit(&identity.used,memory_order_relaxed)<=port)
        atomic_store_explicit(&identity.used,port+1,memory_order_relaxed);
    atomic_fetch_add_explicit(&identity.count,1,memory_order_release);
    if(!v)changed();
}
/* Look up one function by attachment, require a unique default, or enumerate
 * the next attachment. A concurrent update asks the caller to retry. */
static int serial_lookup(uint64_t *attachment,int next,struct ss_usb_serial_identity *out)
{
    if(!(atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_SERIAL))
        return out?os_usb_service_no_device():*attachment?-1:absent(OS_USB_SERIAL);
    const unsigned before=atomic_load_explicit(&identity.count,memory_order_acquire);
    if(before&1u)return 0;
    const unsigned used=atomic_load_explicit(&identity.used,memory_order_relaxed);
    unsigned found=used;
    uint64_t number=0;
    int result=next?SS_USB_NO_DEVICE:*attachment?-1:0;
    for(unsigned i=0;i<used;++i){
        const uint64_t id=__atomic_load_n(&identity.ports[i].attachment,__ATOMIC_RELAXED);
        if(!id)continue;
        if(next){
            if(id<=*attachment||(number&&number<id))continue;
        }else if(*attachment){
            if(id!=*attachment)continue;
        }else if(number){result=-1;break;}
        found=i;number=id;result=1;
        if(!next&&*attachment)break;
    }
    struct ss_usb_serial_identity copy;
    if(out&&result==1){
        copy.attachment=number;
        for(size_t i=sizeof(number);i<sizeof(copy);i++)
            ((uint8_t *)&copy)[i]=__atomic_load_n((const uint8_t *)&identity.ports[found]+i,__ATOMIC_RELAXED);
    }
    atomic_thread_fence(memory_order_acquire);
    if(atomic_load_explicit(&identity.count,memory_order_relaxed)!=before)return 0;
    if(result==1){
        *attachment=number;
        if(out)*out=copy;
    }
    return result;
}
int ss_usb_serial_next(uint64_t after,struct ss_usb_serial_identity *out)
{
    if(!out)return -1;
    (void)allowed();
    return serial_lookup(&after,1,out);
}
int ss_usb_serial_identity(struct ss_usb_serial_identity *out)
{
    if(!out)return -1;
    (void)allowed();
    uint64_t only=0;
    return serial_lookup(&only,0,out);
}
unsigned os_usb_service_serial_port(unsigned control)
{
    const uint64_t target=control?config.attachment:tx.attachment;
    const unsigned used=atomic_load_explicit(&identity.used,memory_order_relaxed);
    for(unsigned i=0;i<used;++i)
        if(target&&identity.ports[i].attachment==target)return i;
    return SS_USB_SERIAL_PORTS;
}
static int serial_write(uint64_t attachment,uint64_t sequence,const void *data,size_t bytes)
{
    if(!allowed()||!sequence||sequence<=last_tx||!data||!bytes)return -1;
    const int selected=serial_lookup(&attachment,0,NULL);
    if(selected!=1)return selected;
    if(atomic_load_explicit(&tx.state,memory_order_acquire))return 0;
    tx.attachment=attachment;
    if(ops.enter){
        int entered=ops.enter(context);if(entered!=1)return entered<0?-1:0;
        if(!allowed()||atomic_load_explicit(&tx.state,memory_order_acquire)||
           !(atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_SERIAL)){
            ops.leave(context);return 0;
        }
        atomic_store_explicit(&tx.sequence,sequence,memory_order_relaxed);tx.data=data;tx.bytes=bytes;
        atomic_store_explicit(&tx.state,2,memory_order_release);
        int result=ops.write?ops.write(context,sequence,data,bytes):-1;
        if(result==1)last_tx=sequence;
        else atomic_store_explicit(&tx.state,0,memory_order_release);
        ops.leave(context);return result;
    }
    last_tx=sequence;atomic_store_explicit(&tx.sequence,sequence,memory_order_relaxed);tx.data=data;tx.bytes=bytes;
    atomic_store_explicit(&tx.state,1,memory_order_release);wake();return 1;
}
int ss_usb_serial_write(uint64_t sequence,const void *data,size_t bytes)
{return serial_write(0,sequence,data,bytes);}
int ss_usb_serial_write_to(uint64_t attachment,uint64_t sequence,const void *data,size_t bytes)
{return attachment?serial_write(attachment,sequence,data,bytes):-1;}
int ss_usb_serial_write_result(uint64_t sequence,size_t *actual)
{
    if(!actual||!atomic_load_explicit(&tx.state,memory_order_acquire)||atomic_load_explicit(&tx.sequence,memory_order_relaxed)!=sequence)return -1;
    if(atomic_load_explicit(&tx.state,memory_order_acquire)!=3)return 0;
    *actual=tx.actual;int result=tx.status;
    atomic_store_explicit(&tx.state,0,memory_order_release);return result;
}
/* Completion and a new submission may occur before this post reaches the
 * mailbox. Preserve newer requests and let the host match only its sequence. */
static int request_cancel(uint64_t sequence,const atomic_uint *state,
                          const atomic_uint_fast64_t *current,atomic_uint_fast64_t *request)
{
    if(!sequence)return -1;
    const unsigned active=atomic_load_explicit(state,memory_order_acquire);
    if(!active||atomic_load_explicit(current,memory_order_relaxed)!=sequence)return -1;
    if(active==3)return 1;
    uint_fast64_t pending=atomic_load_explicit(request,memory_order_relaxed);
    while(pending<sequence&&!atomic_compare_exchange_weak_explicit(
        request,&pending,sequence,memory_order_release,memory_order_relaxed)){}
    wake();return 1;
}
int ss_usb_serial_write_cancel(uint64_t sequence)
{
    return request_cancel(sequence,&tx.state,&tx.sequence,&tx.cancel);
}
int ss_usb_serial_config_cancel(uint64_t sequence)
{
    return request_cancel(sequence,&config.state,&config.sequence,&config.cancel);
}
static int serial_config(uint64_t attachment,uint64_t sequence,const struct ss_usb_serial_line *line,unsigned lines)
{
    if(!allowed()||!sequence||sequence<=last_config||lines>(SS_USB_SERIAL_DTR|SS_USB_SERIAL_RTS))return -1;
    if(line&&(!line->baud||line->bits<5||line->bits>8||line->parity>4||line->stop>2||line->rtscts>1))return -1;
    const int selected=serial_lookup(&attachment,0,NULL);
    if(selected!=1)return selected;
    if(atomic_load_explicit(&config.state,memory_order_acquire))return 0;
    config.attachment=attachment;config.control=!line;config.lines=lines;
    if(line)config.line=*line;
    atomic_store_explicit(&config.sequence,sequence,memory_order_relaxed);last_config=sequence;
    atomic_store_explicit(&config.state,1,memory_order_release);wake();return 1;
}
int ss_usb_serial_configure(uint64_t sequence,const struct ss_usb_serial_line *line)
{return line?serial_config(0,sequence,line,0):-1;}
int ss_usb_serial_configure_on(uint64_t attachment,uint64_t sequence,const struct ss_usb_serial_line *line)
{return attachment&&line?serial_config(attachment,sequence,line,0):-1;}
int ss_usb_serial_control(uint64_t sequence,unsigned lines)
{return serial_config(0,sequence,NULL,lines);}
int ss_usb_serial_control_on(uint64_t attachment,uint64_t sequence,unsigned lines)
{return attachment?serial_config(attachment,sequence,NULL,lines):-1;}
int ss_usb_serial_config_result(uint64_t sequence)
{
    if(!atomic_load_explicit(&config.state,memory_order_acquire)||atomic_load_explicit(&config.sequence,memory_order_relaxed)!=sequence)return -1;
    if(atomic_load_explicit(&config.state,memory_order_acquire)!=3)return 0;
    int result=config.result;atomic_store_explicit(&config.state,0,memory_order_release);return result;
}
void os_usb_service_write_complete(uint64_t sequence,int status,size_t actual)
{
    if(atomic_load_explicit(&tx.state,memory_order_acquire)!=2||atomic_load_explicit(&tx.sequence,memory_order_relaxed)!=sequence||actual>tx.bytes)return;
    tx.status=status==1||status==2?status:-1;tx.actual=actual;atomic_store_explicit(&tx.state,3,memory_order_release);changed();
}
/* The application's requests end with it: a device may NAK a pending one for ever, and nobody is left to cancel it. */
void os_usb_service_retire(void)
{
    atomic_store_explicit(&retiring,1,memory_order_release);
    (void)request_cancel(atomic_load_explicit(&tx.sequence,memory_order_relaxed),&tx.state,&tx.sequence,&tx.cancel);
    (void)request_cancel(atomic_load_explicit(&config.sequence,memory_order_relaxed),&config.state,&config.sequence,&config.cancel);
    wake();
}
/* The host calls this only after Disable Slot completions and HCHalted prove
 * that an aborted transfer has no DMA writer. The following dispatch releases
 * borrowed pages through the ordinary class callbacks. */
void os_usb_service_stopped(void)
{
    if(!atomic_load_explicit(&retiring,memory_order_acquire))return;
    unsigned state=atomic_load_explicit(&tx.state,memory_order_acquire),notify=0;
    if(state==1||state==2){tx.status=-1;tx.actual=0;atomic_store_explicit(&tx.state,3,memory_order_release);notify=1;}
    state=atomic_load_explicit(&config.state,memory_order_acquire);
    if(state==1||state==2){config.result=-1;atomic_store_explicit(&config.state,3,memory_order_release);notify=1;}
    if(notify)changed();
}
static int retirement_drained(void)
{
    if(!atomic_load_explicit(&retiring,memory_order_acquire))return 0;
    unsigned state=atomic_load_explicit(&tx.state,memory_order_acquire);
    if(state==1||state==2)return 0;
    state=atomic_load_explicit(&config.state,memory_order_acquire);if(state==1||state==2)return 0;
    for(unsigned i=0;i<serial_SLOTS;++i)if(atomic_load_explicit(&serial[i].state,memory_order_acquire))return 0;
    for(unsigned i=0;i<camera_SLOTS;++i)if(camera[i].value.token)return 0;
    return 1;
}
int os_usb_service_idle(void)
{
    /* Until a class call opens the USB host nothing is outstanding, and its owner, which publishes the drain, still
     * waits for that open. */
    if(!os_service_started(OS_SERVICE_USB_HOST))return 1;
    /* A failed host is contained: it released its own claims and serves nothing more (apps/os/client.c), so it has
     * nothing to drain and its owner never publishes a drain. The finish counts it idle, as it counts a storage service
     * that is not mounted retired (os_storage_retired), instead of waiting on it forever. */
    if(os_service_failed(OS_SERVICE_USB_HOST))return 1;
    /* Application tasks observe the host's drain proof, not its lease records. */
    return atomic_load_explicit(&retirement_published,memory_order_acquire);
}
unsigned os_usb_service_busy(void)
{
    unsigned v=(atomic_load_explicit(&tx.state,memory_order_acquire)&3u)|(atomic_load_explicit(&config.state,memory_order_acquire)&3u)<<2;
    for(unsigned i=0;i<serial_SLOTS;++i)if(atomic_load_explicit(&serial[i].state,memory_order_acquire))v|=16u;
    for(unsigned i=0;i<camera_SLOTS;++i)if(camera[i].value.token)v|=32u;
    return v;
}
void os_usb_service_dispatch(void)
{
    if(atomic_load_explicit(&serial_open,memory_order_acquire)==SERIAL_OPEN_PENDING){
        int r=!atomic_load_explicit(&retiring,memory_order_acquire)&&ops.serial_depth?
            ops.serial_depth(context,serial_retained):-1;
        atomic_store_explicit(&serial_open,r==1?SERIAL_OPEN_DONE:SERIAL_OPEN_FAILED,memory_order_release);
        changed();
    }
    if(atomic_load_explicit(&retiring,memory_order_acquire)){
        unsigned cfg=atomic_load_explicit(&config.state,memory_order_acquire);
        if(cfg==1){config.result=-1;atomic_store_explicit(&config.state,3,memory_order_release);changed();}
        unsigned state=atomic_load_explicit(&tx.state,memory_order_acquire);
        if(state==1){tx.status=-1;tx.actual=0;atomic_store_explicit(&tx.state,3,memory_order_release);state=3;}
        /* A borrowed receive buffer may also be the pending transmit buffer. */
        if(state!=2){
            for(unsigned i=0;i<serial_SLOTS;++i){
                unsigned held=atomic_load_explicit(&serial[i].state,memory_order_acquire);
                if(held==1||held==2)atomic_store_explicit(&serial[i].state,3,memory_order_release);
            }
        }
    }
    for(unsigned i=0;i<serial_SLOTS;++i){
        if(atomic_load_explicit(&serial[i].state,memory_order_acquire)==3){
            const uint64_t token=serial[i].value.token;
            /* Releasing the native view may immediately publish the next one. */
            atomic_store_explicit(&serial[i].state,0,memory_order_release);
            if(ops.release)ops.release(context,OS_USB_SERIAL,token);}
    }
    const int drain_camera=atomic_load_explicit(&retiring,memory_order_acquire)&&
        atomic_load_explicit(&tx.state,memory_order_acquire)!=2;
    for(unsigned i=0;i<camera_SLOTS;++i){
        const uint64_t token=camera[i].value.token;
        if(token&&token!=camera_pinned&&
           (drain_camera||atomic_load_explicit(&camera_states[i],memory_order_acquire)==3)){
            if(ops.release)ops.release(context,OS_USB_CAMERA,token);
            camera[i].value.token=0;
            atomic_store_explicit(&camera_states[i],0,memory_order_release);
        }
    }
    /* The host claims a queued request before submission. Cancel it without
     * transport work if the cancellation is already pending. */
    const uint64_t tx_cancel=atomic_exchange_explicit(&tx.cancel,0,memory_order_acquire);
    const uint64_t config_cancel=atomic_exchange_explicit(&config.cancel,0,memory_order_acquire);
    unsigned cfg=1;
    if(atomic_compare_exchange_strong_explicit(&config.state,&cfg,2,memory_order_acq_rel,memory_order_acquire)){
        if(config_cancel==atomic_load_explicit(&config.sequence,memory_order_relaxed)){
            config.result=2;atomic_store_explicit(&config.state,3,memory_order_release);changed();
            cfg=3;
        }else{
            int r=config.control?(ops.control?ops.control(context,config.lines):-1):
                ops.configure?ops.configure(context,&config.line):-1;
            if(r==1)cfg=2;
            else{config.result=-1;atomic_store_explicit(&config.state,3,memory_order_release);changed();cfg=3;}
        }
    }
    if(cfg==2){
        if(config_cancel==atomic_load_explicit(&config.sequence,memory_order_relaxed)&&ops.cancel)ops.cancel(context,1);
        int r=ops.configured?ops.configured(context):-1;
        if(r){config.result=r==1||r==2?r:-1;atomic_store_explicit(&config.state,3,memory_order_release);changed();}
    }
    unsigned w=1;
    if(atomic_compare_exchange_strong_explicit(&tx.state,&w,2,memory_order_acq_rel,memory_order_acquire)){
        const uint64_t sequence=atomic_load_explicit(&tx.sequence,memory_order_relaxed);
        if(tx_cancel==sequence)os_usb_service_write_complete(sequence,2,0);
        else if(!(atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_SERIAL)||!ops.write||
                ops.write(context,sequence,tx.data,tx.bytes)!=1)
            os_usb_service_write_complete(sequence,-1,0);
    }else if(w==2&&tx_cancel==atomic_load_explicit(&tx.sequence,memory_order_relaxed)&&ops.cancel)ops.cancel(context,0);
    /* Lease release completes before the application observes retirement. */
    if(retirement_drained()&&!atomic_exchange_explicit(&retirement_published,1,memory_order_acq_rel))changed();
}
