/* Class-neutral ownership queues. The native USB task publishes completions
 * and dispatches requests after its interrupt or request notification wakes. */
#include "sunstone_usb_service.h"
#if SUNSTONE_USB_AUDIO
#include "sunstone_usb_mic.h"
#include "../../drivers/usb/host/uac.h"
#endif
#include <stdatomic.h>
#include <string.h>
#include "sunstone_usb_serial.h"
#include "sunstone_usb_uvc.h"
#include "usb-host-memory.h"
#include "owner-memory.h"
#include "os.h"
#include "application.h"
#include "cpu-return.h"
/* Stable through detach and shutdown. serial_used includes detached
 * slots with outstanding views or results. */
static struct os_usb_serial_port *serial;
static atomic_uint identity_count,serial_used;
#define serial_SLOTS atomic_load_explicit(&serial_used,memory_order_acquire)
static struct { struct ss_usb_camera_frame value; } *camera;
static atomic_uint *camera_states;
static atomic_uint camera_slots,camera_opening;
/* Bit 63 distinguishes the default selection from no refusal. Format
 * occupies bits 55:48, width 47:32, height 31:16 and fps 15:0. */
static atomic_ullong camera_want=1ull<<63,camera_refused;
static unsigned long long camera_selection(const struct ss_usb_camera_mode *w)
{
    return 1ull<<63|(unsigned long long)w->format<<48|(unsigned long long)w->width<<32|
        (unsigned long long)w->height<<16|w->fps_max;
}
enum { SERIAL_OPEN_IDLE,SERIAL_OPEN_CLAIMED,SERIAL_OPEN_PENDING,SERIAL_OPEN_DONE,SERIAL_OPEN_FAILED };
static atomic_uint serial_open;
static unsigned serial_retained;
/* Publish value after mask and the interface indices. TinyUSB assigns a
 * bus-wide byte index per HID interface and reserves UINT8_MAX for failure.
 * The attachment number changes whenever an index is reused. */
static struct {
    atomic_uint write,read,opening;
    atomic_uint_fast64_t dropped;
    unsigned mask;
    uint8_t *instance;
    atomic_uint_fast64_t attachment[UINT8_MAX];
    _Atomic(struct ss_input_event *) value;
} input;
static uint64_t last_config;
enum { USB_SERVING,USB_RETIRING,USB_LOST };
static atomic_uint connected,disconnected,retiring;
static atomic_uint retirement_published;
static uint64_t serial_token,camera_token,last_tx;
static struct os_usb_service_ops ops;
static void *context;
/* A class call uses the USB host, an optional service: the first call opens it, which starts the Type-C, port power and
 * USB2 owners (apps/os/main.c). The call is refused only once the application is retiring its leases, a stop has begun
 * or the board has failed; a class whose device is not attached answers through its own connected state. */
int os_usb_allowed(void)
{
    if(atomic_load_explicit(&retiring,memory_order_acquire)||os_application_live()<0||os_stop_requested())return 0;
    (void)os_service_open(OS_SERVICE_USB_HOST);
    return 1;
}
/* The application's tasks read the queue at EL0 (ss_input_event) and the USB task writes it, so it is EL0-readable held
 * memory. The free-running 32-bit counters bound the depth to 2^31. The memory stays until the OS stops. */
int ss_input_open(uint32_t events)
{
    if(!events||(events&(events-1))||events>UINT32_C(1)<<31||!os_usb_allowed())
        return -1;
    unsigned idle=0;
    if(!atomic_compare_exchange_strong_explicit(&input.opening,&idle,1,memory_order_acq_rel,memory_order_acquire))
        return atomic_load_explicit(&input.value,memory_order_acquire)&&input.mask==events-1?1:-1;
    const uint64_t values=(uint64_t)events*sizeof(struct ss_input_event);
    void *m;
    if(os_memory_held_acquire(values+(uint64_t)events*sizeof(*input.instance),SS_MEMORY_READ,&m)!=SS_MEMORY_OK){
        atomic_store_explicit(&input.opening,0,memory_order_release);return -1;
    }
    input.mask=events-1;input.instance=(uint8_t *)m+values;
    atomic_store_explicit(&input.value,(struct ss_input_event *)m,memory_order_release);return 1;
}
/* A class call whose device is not attached answers at once: -1 after the device it used has gone, SS_USB_NO_DEVICE
 * when none has attached (the host may still be starting or enumerating: the application decides how long to wait),
 * SS_USB_HOST_FAILED once the host has failed, since then none will. */
int os_usb_service_no_device(void)
{return os_service_failed(OS_SERVICE_USB_HOST)?SS_USB_HOST_FAILED:SS_USB_NO_DEVICE;}
static int absent(unsigned device)
{
    if(device==OS_USB_CAMERA){
        unsigned long long refused=atomic_load_explicit(&camera_refused,memory_order_acquire);
        if(refused)return refused==atomic_load_explicit(&camera_want,memory_order_acquire)?-1:0;
    }
    return atomic_load_explicit(&disconnected,memory_order_acquire)&device?-1:os_usb_service_no_device();
}
unsigned os_usb_service_attached(void){return atomic_load_explicit(&connected,memory_order_acquire);}
void os_usb_wake(void){if(ops.wake)ops.wake(context);}
#if SUNSTONE_USB_AUDIO
/* One FIFO-sized batch. A positive state is the frame count. Only the
 * reader owns borrowed and first_frame. Only the USB owner calls TinyUSB. */
enum { MIC_IDLE=0, MIC_START=-5, MIC_EMPTY=-6, MIC_STOP=-7, MIC_STUCK=-8 };
static struct {
    atomic_int state;
    atomic_uint_fast64_t identity[USB_AUDIO_FUNCTIONS];
    uint32_t last,attachment;
    uint8_t index;
    uint32_t rate;
    unsigned borrowed;
    uint64_t first_frame,ticks;
    int16_t samples[USB_AUDIO_FRAMES];
} mic;

/* Publish each attachment and its descriptor IDs in one atomic store.
 * Never reuse a number, even when TinyUSB immediately reuses the slot. */
void os_usb_mic_mount(uint8_t index,uint16_t vid,uint16_t pid)
{
    if(mic.last==UINT32_MAX)return;
    uint64_t id=((uint64_t)pid<<48)|((uint64_t)vid<<32)|++mic.last;
    atomic_store_explicit(&mic.identity[index],id,memory_order_release);
    os_usb_changed();
}

void os_usb_mic_unmount(uint8_t index)
{
    if(atomic_exchange_explicit(&mic.identity[index],0,memory_order_release))os_usb_changed();
}

int ss_usb_mic_next(uint32_t after,struct ss_usb_mic_identity *out)
{
    if(os_service_failed(OS_SERVICE_USB_HOST))return SS_USB_HOST_FAILED;
    if(!out||!os_usb_allowed())return -1;
    uint64_t next=0;
    for(unsigned i=0;i<USB_AUDIO_FUNCTIONS;++i){
        uint64_t id=atomic_load_explicit(&mic.identity[i],memory_order_acquire);
        if((uint32_t)id>after&&(!next||(uint32_t)id<(uint32_t)next))next=id;
    }
    if(!next)return os_usb_service_no_device();
    *out=(struct ss_usb_mic_identity){(uint32_t)next,(uint16_t)(next>>32),(uint16_t)(next>>48)};
    return 1;
}

static int mic_attached(void)
{
    return (uint32_t)atomic_load_explicit(&mic.identity[mic.index],memory_order_acquire)==mic.attachment;
}

int ss_usb_mic_start(uint32_t attachment,uint32_t rate)
{
    if(os_service_failed(OS_SERVICE_USB_HOST))return SS_USB_HOST_FAILED;
    if(!attachment||!rate||!os_usb_allowed())return -1;
    if(mic.borrowed||atomic_load_explicit(&mic.state,memory_order_acquire)!=MIC_IDLE)return -1;
    mic.attachment=attachment;
    for(mic.index=0;mic.index<USB_AUDIO_FUNCTIONS;++mic.index)if(mic_attached())break;
    if(mic.index==USB_AUDIO_FUNCTIONS)return -1;
    mic.rate=rate;
    mic.first_frame=0;
    atomic_store_explicit(&mic.state,MIC_START,memory_order_release);
    os_usb_wake();
    return 1;
}

int ss_usb_mic_read(struct ss_usb_mic_period *out)
{
    if(os_service_failed(OS_SERVICE_USB_HOST))return SS_USB_HOST_FAILED;
    if(!out||mic.borrowed||!os_usb_allowed())return -1;
    int state=atomic_load_explicit(&mic.state,memory_order_acquire);
    if(state==MIC_START||state==MIC_EMPTY)return mic_attached()?0:-1;
    if(state<=0)return state==SS_USB_MIC_LOST?state:-1;
    if(!mic_attached())return -1;
    mic.borrowed=(unsigned)state;
    *out=(struct ss_usb_mic_period){mic.samples,mic.borrowed,mic.first_frame,mic.ticks};
    mic.first_frame+=mic.borrowed;
    return 1;
}

int ss_usb_mic_release(void)
{
    if(!mic.borrowed)return -1;
    int state=(int)mic.borrowed;
    mic.borrowed=0;
    /* Stop or detach can retire the stream while the reader holds the
     * samples. Only rearm a still-active stream. */
    if(atomic_compare_exchange_strong_explicit(&mic.state,&state,MIC_EMPTY,
                                               memory_order_release,memory_order_relaxed))os_usb_wake();
    return 1;
}

int ss_usb_mic_stop(void)
{
    if(os_service_failed(OS_SERVICE_USB_HOST))return SS_USB_HOST_FAILED;
    if(!os_usb_allowed())return -1;
    const int state=atomic_load_explicit(&mic.state,memory_order_acquire);
    if(state==MIC_IDLE)return !mic.borrowed;
    if(state==MIC_STUCK)return -1;
    if(state!=MIC_STOP){
        atomic_store_explicit(&mic.state,MIC_STOP,memory_order_release);
        os_usb_wake();
    }
    return 0;
}

static void dispatch_mic(void)
{
    int state=atomic_load_explicit(&mic.state,memory_order_acquire),next;
    if(state==MIC_IDLE)return;
    if(state==MIC_STOP||state==MIC_STUCK){
        int r=usb_audio_stop();
        if(!r)return;
        next=r<0?MIC_STUCK:MIC_IDLE;
    }else if(!mic_attached())next=-1;
    else if(state==MIC_START)next=usb_audio_start(mic.index,mic.rate)==1?MIC_EMPTY:-1;
    else if(state==MIC_EMPTY){
        next=usb_audio_read(mic.samples,&mic.ticks);
        if(!next)return;
        if(next==USB_AUDIO_LOST)next=SS_USB_MIC_LOST;
    }else return;
    /* A stop posted during a class call takes precedence over its result. */
    if(next!=state&&atomic_compare_exchange_strong_explicit(&mic.state,&state,next,
        memory_order_release,memory_order_relaxed))os_usb_changed();
}
#endif

int ss_usb_serial_open(unsigned retained)
{
    if(!retained||retained>=A733_XHCI_ISOCH_BUFFERS||!os_usb_allowed())return -1;
    unsigned state=SERIAL_OPEN_IDLE;
    if(atomic_compare_exchange_strong_explicit(&serial_open,&state,SERIAL_OPEN_CLAIMED,
        memory_order_acq_rel,memory_order_acquire)){
        serial_retained=retained;
        atomic_store_explicit(&serial_open,SERIAL_OPEN_PENDING,memory_order_release);
        os_usb_wake();return 0;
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
    if(!frames||frames>=A733_XHCI_ISOCH_BUFFERS||!os_usb_allowed())return -1;
    unsigned idle=0;
    if(!atomic_compare_exchange_strong_explicit(&camera_opening,&idle,1,memory_order_acq_rel,memory_order_acquire))
        return os_usb_service_camera_depth()==frames?1:-1;
    /* Clients write only lease states. The host owns the tokens, frame bounds and slice pointers. */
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
    os_usb_wake();return 1;
}
/* The owner copies the catalogs before enumeration storage can be reused.
 * Block new readers during replacement. If a reader is still using the old
 * copy, the last reader wakes the owner to finish without spinning. */
#define CATALOG_WRITING (1u<<31)
static atomic_uint catalog_users;
static struct sunstone_uvc_catalog *catalog;
static int catalog_failed;
static void catalog_end(void)
{
    if(atomic_fetch_sub_explicit(&catalog_users,1,memory_order_release)==CATALOG_WRITING+1)os_usb_wake();
}
static int catalog_begin(void)
{
    if(!(atomic_fetch_add_explicit(&catalog_users,1,memory_order_acquire)&CATALOG_WRITING))return 1;
    catalog_end();return 0;
}
static unsigned uvc_format(uint32_t f){return f==SS_USB_FRAME_MJPEG?SUNSTONE_UVC_MJPEG:f==SS_USB_FRAME_YUYV?SUNSTONE_UVC_YUYV:0;}
static uint32_t app_format(unsigned f){return f==SUNSTONE_UVC_MJPEG?SS_USB_FRAME_MJPEG:SS_USB_FRAME_YUYV;}
int os_usb_service_camera_catalog(const struct sunstone_uvc_catalog *c)
{
    if(atomic_fetch_or_explicit(&catalog_users,CATALOG_WRITING,memory_order_acq_rel)&~CATALOG_WRITING)return 0;
    const int detached=!c;
    struct sunstone_uvc_catalog **link=&catalog;
    catalog_failed=0;
    for(;c;c=c->next){
        if(!*link)*link=usb_host_zalloc(sizeof(**link));
        if(!*link||c->modes>SUNSTONE_UVC_MODES){catalog_failed=1;break;}
        struct sunstone_uvc_catalog *next=(*link)->next;
        **link=*c;
        (*link)->next=next;
        link=&(*link)->next;
    }
    while(*link){
        struct sunstone_uvc_catalog *old=*link;
        *link=old->next;usb_host_free(old);
    }
    atomic_fetch_and_explicit(&catalog_users,~CATALOG_WRITING,memory_order_release);
    if(detached&&os_usb_service_camera_depth())os_usb_service_disconnected(OS_USB_CAMERA);
    else os_usb_changed();
    return 1;
}
int ss_usb_camera_modes(struct ss_usb_camera_mode *modes,unsigned max)
{
    if(max&&!modes)return -1;
    if(os_service_failed(OS_SERVICE_USB_HOST))return SS_USB_HOST_FAILED;
    if(!os_usb_allowed())return -1;
    if(!catalog_begin())return 0;
    unsigned count=0;
    for(const struct sunstone_uvc_catalog *c=catalog;c;c=c->next){
        if(!max){count+=c->modes;continue;}
        for(unsigned i=0;i<c->modes;++i){
            const struct sunstone_uvc_mode *m=&c->mode[i];
            const unsigned area=(unsigned)m->width*m->height,fps=sunstone_uvc_fps_max(c,i);
            unsigned k=count<max?count:max;
            while(k){
                const struct ss_usb_camera_mode prev=modes[k-1];
                const unsigned a=prev.width*prev.height;
                if(a>area||(a==area&&prev.fps_max>=fps))break;
                if(k<max)modes[k]=prev;
                --k;
            }
            if(k<max)modes[k]=(struct ss_usb_camera_mode){app_format(m->format),m->width,m->height,fps};
            ++count;
        }
    }
    const int failed=catalog_failed;
    catalog_end();
    if(failed)return -1;
    if(count)return (int)count;
    return atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_CAMERA?0:absent(OS_USB_CAMERA);
}
int ss_usb_camera_select(const struct ss_usb_camera_mode *want,struct ss_usb_camera_mode *chosen)
{
    if(!want||!chosen||(want->format&&!uvc_format(want->format))||want->width>65535||want->height>65535||
       want->fps_max>65535||!os_usb_allowed())return -1;
    const struct ss_usb_camera_mode w=*want;
    struct ss_usb_camera_mode found=w;
    if(catalog_begin()){
        if(catalog_failed){catalog_end();return -1;}
        if(catalog){
            struct sunstone_uvc_mode m;
            if(!sunstone_uvc_choose(catalog,uvc_format(w.format),w.width,w.height,w.fps_max,&m)){
                catalog_end();return -1;
            }
            found=(struct ss_usb_camera_mode){app_format(m.format),m.width,m.height,
                w.fps_max?w.fps_max:(10000000u+m.interval/2)/m.interval};
        }
        catalog_end();
    }
    atomic_store_explicit(&camera_want,camera_selection(&w),memory_order_release);
    if(os_usb_service_camera_depth())os_usb_wake();
    *chosen=found;return 1;
}
void os_usb_service_camera_refused(const struct ss_usb_camera_mode *mode)
{
    atomic_store_explicit(&camera_refused,camera_selection(mode),memory_order_release);
    os_usb_changed();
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
void os_usb_changed(void){if(ops.changed)ops.changed(context);}
void os_usb_service_init(const struct os_usb_service_ops *o,void *c)
{if(o)ops=*o;else memset(&ops,0,sizeof(ops));context=c;}
void os_usb_service_connected(unsigned devices)
{atomic_fetch_and_explicit(&disconnected,~devices,memory_order_release);atomic_fetch_or_explicit(&connected,devices,memory_order_release);os_usb_changed();}
void os_usb_service_disconnected(unsigned devices)
{
    atomic_fetch_or_explicit(&disconnected,devices,memory_order_release);
    if(devices&OS_USB_CAMERA)atomic_store_explicit(&camera_refused,0,memory_order_release);
    atomic_fetch_and_explicit(&connected,~devices,memory_order_release);
    for(unsigned i=0;devices&OS_USB_SERIAL&&i<serial_SLOTS;++i){unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&serial[i].state,&ready,3,memory_order_acq_rel,memory_order_acquire);}
    for(unsigned i=0;devices&OS_USB_CAMERA&&i<camera_SLOTS;++i){unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&camera_states[i],&ready,3,memory_order_acq_rel,memory_order_acquire);}
    os_usb_changed();
}
int os_usb_service_input(uint8_t instance,const struct ss_input_event *e)
{
    if(instance==UINT8_MAX)return -1;
    if(!e){
        atomic_store_explicit(&input.attachment[instance],0,memory_order_release);
        return 1;
    }
    if(!e->attachment||(e->kind!=SS_INPUT_KEY&&e->kind!=SS_INPUT_POINTER))return -1;
    if(atomic_load_explicit(&retiring,memory_order_acquire))return 1;
    struct ss_input_event *value=atomic_load_explicit(&input.value,memory_order_acquire);
    if(!value)return 1;   /* no reader before ss_input_open: the event is dropped */
    unsigned w=atomic_load_explicit(&input.write,memory_order_relaxed);
    unsigned r=atomic_load_explicit(&input.read,memory_order_acquire);
    if(w-r>input.mask){
        atomic_fetch_add_explicit(&input.dropped,1,memory_order_relaxed);
        return 1;
    }
    atomic_store_explicit(&input.attachment[instance],e->attachment,memory_order_relaxed);
    input.instance[w&input.mask]=instance;
    value[w&input.mask]=*e;atomic_store_explicit(&input.write,w+1,memory_order_release);os_usb_changed();return 1;
}
int ss_input_event(struct ss_input_event *e)
{
    struct ss_input_event *value=atomic_load_explicit(&input.value,memory_order_acquire);
    if(!e||!value||!os_usb_allowed())return -1;
    /* A disconnect publishes the final releases before clearing connected. */
    const unsigned devices=OS_USB_KEYBOARD|OS_USB_MOUSE;
    int empty=os_usb_service_attached()&devices?0:absent(devices);
    unsigned r=atomic_load_explicit(&input.read,memory_order_relaxed);
    unsigned w=atomic_load_explicit(&input.write,memory_order_acquire);
    while(r!=w){
        struct ss_input_event v=value[r&input.mask];
        uint8_t instance=input.instance[r&input.mask];
        atomic_store_explicit(&input.read,++r,memory_order_release);
        if(v.attachment!=atomic_load_explicit(&input.attachment[instance],memory_order_acquire)){
            /* A reader may already have seen a press. Keep only releases
             * and clear the detached interface's held-state snapshots. */
            if(v.value||!v.usage)continue;
            v.buttons=v.modifiers=0;
        }
        if(!os_usb_allowed())return -1;
        *e=v;return 1;
    }
    return empty;
}
int ss_input_dropped(uint64_t *events)
{
    if(!events||!atomic_load_explicit(&input.value,memory_order_acquire)||
       !os_usb_allowed())return -1;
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
    if(!v->generation||!v->slices||!v->slice_count||v->slice_count>SUNSTONE_UVC_SLICES||!v->bytes)return 0;
    for(size_t n=0;n<v->slice_count;++n){const struct sunstone_camera_span *slice=&v->slices[n];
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
    const unsigned slots=name##_SLOTS; \
    for(unsigned i=0;i<slots;++i)if(available){ \
        name[i].value=*v;if(!name##_prepare(i)){name[i].value.token=0;return -1;}name##_token=v->token;atomic_store_explicit(&name##_state(i),1,memory_order_release);os_usb_changed();return 1;} \
    return 0; \
} \
int ss_usb_##name##_acquire(struct type *v) \
{ \
    if(!v||!os_usb_allowed()||!name##_consumer_ready())return -1; \
    if(!(atomic_load_explicit(&connected,memory_order_acquire)&device))return absent(device); \
    for(;;){ \
        /* The oldest one waiting: the tokens count up, and a slot that was released early fills before the next. */ \
        const unsigned slots=name##_SLOTS;unsigned oldest=slots;uint64_t lowest=UINT64_MAX; \
        for(unsigned i=0;i<slots;++i)if(atomic_load_explicit(&name##_state(i),memory_order_acquire)==1){ \
            const uint64_t token=__atomic_load_n(&name[i].value.token,__ATOMIC_RELAXED); \
            if(token<lowest){lowest=token;oldest=i;}} \
        if(oldest==slots)return 0; \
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
            os_usb_wake();return 1;}} \
    return -1; \
}
LEASE_FUNCTIONS(serial,ss_usb_serial_buffer,OS_USB_SERIAL,
                serial[i].id.attachment==v->attachment&&!atomic_load_explicit(&serial_state(i),memory_order_acquire))
LEASE_FUNCTIONS(camera,ss_usb_camera_frame,OS_USB_CAMERA,!camera[i].value.token)
int os_usb_service_frame(const struct ss_usb_camera_frame *v){return os_usb_service_camera(v);}
void os_usb_service_serial_ports(struct os_usb_serial_port *ports)
{serial=ports;}
void os_usb_service_serial_identity(unsigned port,const struct ss_usb_serial_identity *v)
{
    struct ss_usb_serial_identity *id=&serial[port].id;
    if(!v){
        unsigned ready=1;
        atomic_compare_exchange_strong_explicit(&serial[port].state,&ready,3,memory_order_acq_rel,memory_order_acquire);
    }
    atomic_fetch_add_explicit(&identity_count,1,memory_order_acq_rel);
    atomic_thread_fence(memory_order_release);
    /* Readers can overlap an update even though the sequence check will
     * discard it. Publish the attachment as one word for command lookups. */
    const uint64_t previous=__atomic_exchange_n(&id->attachment,v?v->attachment:0,__ATOMIC_RELAXED);
    if(v)for(size_t i=sizeof(id->attachment);i<sizeof(*id);i++)
        __atomic_store_n((uint8_t *)id+i,((const uint8_t *)v)[i],__ATOMIC_RELAXED);
    if(atomic_load_explicit(&serial_used,memory_order_relaxed)<=port)
        atomic_store_explicit(&serial_used,port+1,memory_order_release);
    atomic_fetch_add_explicit(&identity_count,1,memory_order_release);
    /* A halt update can force a lookup on any port to retry. Only new
     * attachments get a separate wake from os_usb_service_connected. */
    if(!v||previous)os_usb_changed();
}
/* Look up one function by attachment, require a unique default, or enumerate
 * the next attachment. A concurrent update asks the caller to retry. */
static int serial_lookup(uint64_t attachment,int next,struct ss_usb_serial_identity *out,unsigned *port)
{
    if(atomic_load_explicit(&retiring,memory_order_acquire)==USB_LOST)return out?SS_USB_HOST_FAILED:-1;
    if(!(atomic_load_explicit(&connected,memory_order_acquire)&OS_USB_SERIAL))
        return out?os_usb_service_no_device():-1;
    const unsigned before=atomic_load_explicit(&identity_count,memory_order_acquire);
    if(before&1u)return 0;
    const unsigned used=atomic_load_explicit(&serial_used,memory_order_relaxed);
    unsigned found=used;
    uint64_t number=0;
    int result=next?SS_USB_NO_DEVICE:attachment?-1:0;
    for(unsigned i=0;i<used;++i){
        const uint64_t id=__atomic_load_n(&serial[i].id.attachment,__ATOMIC_RELAXED);
        if(!id)continue;
        if(next){
            if(id<=attachment||(number&&number<id))continue;
        }else if(attachment){
            if(id!=attachment)continue;
        }else if(number){result=-1;break;}
        found=i;number=id;result=1;
        if(!next&&attachment)break;
    }
    struct ss_usb_serial_identity copy;
    if(out&&result==1){
        copy.attachment=number;
        for(size_t i=sizeof(number);i<sizeof(copy);i++)
            ((uint8_t *)&copy)[i]=__atomic_load_n((const uint8_t *)&serial[found].id+i,__ATOMIC_RELAXED);
    }
    atomic_thread_fence(memory_order_acquire);
    if(atomic_load_explicit(&identity_count,memory_order_relaxed)!=before)return 0;
    if(result==1){
        if(out)*out=copy;
        if(port)*port=found;
    }
    return result;
}
int ss_usb_serial_next(uint64_t after,struct ss_usb_serial_identity *out)
{
    if(!out)return -1;
    (void)os_usb_allowed();
    return serial_lookup(after,1,out,NULL);
}
int ss_usb_serial_identity(struct ss_usb_serial_identity *out)
{
    if(!out)return -1;
    (void)os_usb_allowed();
    return serial_lookup(0,0,out,NULL);
}
int ss_usb_serial_write_to(uint64_t attachment,uint64_t sequence,const void *data,size_t bytes)
{
    if(!attachment||!os_usb_allowed()||!sequence||sequence<=last_tx||!data||!bytes)return -1;
    unsigned n;
    const int selected=serial_lookup(attachment,0,NULL,&n);
    if(selected!=1)return selected;
    struct os_usb_serial_port *p=&serial[n];
    if(atomic_load_explicit(&p->tx.state,memory_order_acquire))return 0;
    p->tx.attachment=attachment;p->data=data;p->bytes=bytes;p->actual=0;
    atomic_store_explicit(&p->tx.sequence,sequence,memory_order_relaxed);
    atomic_store_explicit(&p->tx.state,1,memory_order_release);
    last_tx=sequence;os_usb_wake();return 1;
}

/* Sequence numbers are unique across ports within each request kind. A
 * result can outlive the attachment, so look it up independently of the ID. */
static struct os_usb_serial_port *request_port(uint64_t sequence,int config)
{
    const unsigned used=serial_SLOTS;
    for(unsigned i=0;i<used;i++){
        struct os_usb_serial_request *r=config?&serial[i].config:&serial[i].tx;
        if(atomic_load_explicit(&r->state,memory_order_acquire)&&
           atomic_load_explicit(&r->sequence,memory_order_relaxed)==sequence)return &serial[i];
    }
    return NULL;
}
static int request_result(uint64_t sequence,size_t *actual)
{
    struct os_usb_serial_port *p=request_port(sequence,!actual);
    if(!p)return -1;
    struct os_usb_serial_request *r=actual?&p->tx:&p->config;
    /* Loss follows the owner's final completion. Check it first so a ready
     * reply wins, even if a submission raced the owner's last dispatch. */
    const int lost=atomic_load_explicit(&retiring,memory_order_acquire)==USB_LOST;
    const int ready=atomic_load_explicit(&r->state,memory_order_acquire)==3;
    if(!ready&&!lost)return 0;
    if(actual)*actual=ready?p->actual:0;
    int result=ready?r->result:-1;
    atomic_store_explicit(&r->state,0,memory_order_release);
    return result;
}
int ss_usb_serial_write_result(uint64_t sequence,size_t *actual)
{return actual?request_result(sequence,actual):-1;}
int ss_usb_serial_config_result(uint64_t sequence)
{return request_result(sequence,NULL);}
/* Completion and a new submission may occur before this post reaches the
 * mailbox. Preserve newer requests and let the host match only its sequence. */
static int request_cancel(uint64_t sequence,int config)
{
    struct os_usb_serial_port *p=request_port(sequence,config);
    if(!p)return -1;
    struct os_usb_serial_request *r=config?&p->config:&p->tx;
    if(atomic_load_explicit(&r->state,memory_order_acquire)==3||
       atomic_load_explicit(&retiring,memory_order_acquire)==USB_LOST)return 1;
    uint_fast64_t pending=atomic_load_explicit(&r->cancel,memory_order_relaxed);
    while(pending<sequence&&!atomic_compare_exchange_weak_explicit(
        &r->cancel,&pending,sequence,memory_order_release,memory_order_relaxed)){}
    os_usb_wake();return 1;
}
int ss_usb_serial_write_cancel(uint64_t sequence){return request_cancel(sequence,0);}
int ss_usb_serial_config_cancel(uint64_t sequence){return request_cancel(sequence,1);}
static int serial_config(uint64_t attachment,uint64_t sequence,const struct ss_usb_serial_line *line,unsigned lines)
{
    if(!os_usb_allowed()||!sequence||sequence<=last_config||lines>(SS_USB_SERIAL_DTR|SS_USB_SERIAL_RTS))return -1;
    if(line&&(!line->baud||line->bits<5||line->bits>8||line->parity>4||line->stop>2||line->rtscts>1))return -1;
    unsigned n;
    const int selected=serial_lookup(attachment,0,NULL,&n);
    if(selected!=1)return selected;
    struct os_usb_serial_port *p=&serial[n];
    if(atomic_load_explicit(&p->config.state,memory_order_acquire))return 0;
    p->config.attachment=attachment;p->control=!line;p->lines=lines;
    if(line)p->line=*line;
    atomic_store_explicit(&p->config.sequence,sequence,memory_order_relaxed);last_config=sequence;
    atomic_store_explicit(&p->config.state,1,memory_order_release);os_usb_wake();return 1;
}
int ss_usb_serial_configure_on(uint64_t attachment,uint64_t sequence,const struct ss_usb_serial_line *line)
{return attachment&&line?serial_config(attachment,sequence,line,0):-1;}
int ss_usb_serial_control_on(uint64_t attachment,uint64_t sequence,unsigned lines)
{return attachment?serial_config(attachment,sequence,NULL,lines):-1;}
static void complete(struct os_usb_serial_request *r,int result)
{
    r->result=result==1||result==2?result:-1;
    atomic_store_explicit(&r->state,3,memory_order_release);os_usb_changed();
}
void os_usb_service_write_complete(unsigned n,uint64_t sequence,int status,size_t actual)
{
    if(n>=serial_SLOTS)return;
    struct os_usb_serial_port *p=&serial[n];
    if(atomic_load_explicit(&p->tx.state,memory_order_acquire)!=2||
       atomic_load_explicit(&p->tx.sequence,memory_order_relaxed)!=sequence||actual>p->bytes)return;
    p->actual=actual;complete(&p->tx,status);
}
/* A device may NAK indefinitely. Ask the owner to cancel every active request. */
void os_usb_service_retire(void)
{
    unsigned serving=USB_SERVING;
    if(!atomic_compare_exchange_strong_explicit(&retiring,&serving,USB_RETIRING,
        memory_order_acq_rel,memory_order_acquire))return;
#ifdef SUNSTONE_USB_CAN
    (void)os_can_retire(0);
#endif
    const unsigned used=serial_SLOTS;
    for(unsigned i=0;i<used;i++){
        struct os_usb_serial_port *p=&serial[i];
        atomic_store_explicit(&p->tx.cancel,atomic_load_explicit(&p->tx.sequence,memory_order_relaxed),memory_order_release);
        atomic_store_explicit(&p->config.cancel,atomic_load_explicit(&p->config.sequence,memory_order_relaxed),memory_order_release);
    }
    os_usb_wake();
}
void os_usb_service_lost(void)
{
    /* No more dispatch or completion callbacks. A write uses either an
     * owner copy or a retained RX page. Neither page can be recycled. */
    atomic_store_explicit(&retiring,USB_LOST,memory_order_release);
#ifdef SUNSTONE_USB_CAN
    (void)os_can_retire(0);
#endif
}
static int pending(struct os_usb_serial_request *r)
{
    unsigned state=atomic_load_explicit(&r->state,memory_order_acquire);
    return state==1||state==2;
}
/* Only Disable Slot completions and HCHalted prove aborted DMA has stopped. */
void os_usb_service_stopped(void)
{
    if(!atomic_load_explicit(&retiring,memory_order_acquire))return;
#ifdef SUNSTONE_USB_CAN
    (void)os_can_retire(1);
#endif
    for(unsigned i=0;i<serial_SLOTS;i++){
        if(pending(&serial[i].tx))complete(&serial[i].tx,-1);
        if(pending(&serial[i].config))complete(&serial[i].config,-1);
    }
}
static int retirement_drained(void)
{
    if(!atomic_load_explicit(&retiring,memory_order_acquire))return 0;
#ifdef SUNSTONE_USB_CAN
    if(!os_can_retire(0))return 0;
#endif
    for(unsigned i=0;i<serial_SLOTS;i++)
        if(pending(&serial[i].tx)||pending(&serial[i].config)||
           atomic_load_explicit(&serial[i].state,memory_order_acquire))return 0;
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
    unsigned v=0;
    for(unsigned i=0;i<serial_SLOTS;i++){
        v|=atomic_load_explicit(&serial[i].tx.state,memory_order_acquire);
        v|=atomic_load_explicit(&serial[i].config.state,memory_order_acquire)<<2;
        if(atomic_load_explicit(&serial[i].state,memory_order_acquire))v|=16u;
    }
    for(unsigned i=0;i<camera_SLOTS;++i)if(camera[i].value.token)v|=32u;
    return v;
}
static void dispatch_request(unsigned n,int config,int drain)
{
    struct os_usb_serial_port *p=&serial[n];
    struct os_usb_serial_request *r=config?&p->config:&p->tx;
    const unsigned state=atomic_load_explicit(&r->state,memory_order_acquire);
    if(state!=1&&state!=2)return;
    const uint64_t sequence=atomic_load_explicit(&r->sequence,memory_order_relaxed);
    const int cancel=atomic_exchange_explicit(&r->cancel,0,memory_order_acquire)==sequence;
    if(state==1){
        if(drain||p->id.attachment!=r->attachment||!(os_usb_service_attached()&OS_USB_SERIAL)){
            complete(r,-1);return;
        }
        if(cancel){complete(r,2);return;}
        if(!config){
            atomic_store_explicit(&r->state,2,memory_order_release);
            if(!ops.write||ops.write(n,sequence,p->data,p->bytes)!=1)complete(r,-1);
            return;
        }
        int sent=p->control?(ops.control?ops.control(n,p->lines):-1):
            ops.configure?ops.configure(n,&p->line):-1;
        if(!sent)return; /* The shared control pipe is busy. Its completion wakes the owner. */
        if(sent!=1){complete(r,-1);return;}
        atomic_store_explicit(&r->state,2,memory_order_release);
    }else if(cancel&&ops.cancel)ops.cancel(n,config);
    if(config){
        int result=ops.configured?ops.configured(n):-1;
        if(result)complete(r,result);
    }
}
void os_usb_service_dispatch(void)
{
    if(atomic_load_explicit(&serial_open,memory_order_acquire)==SERIAL_OPEN_PENDING){
        int r=!atomic_load_explicit(&retiring,memory_order_acquire)&&ops.serial_depth?
            ops.serial_depth(context,serial_retained):-1;
        atomic_store_explicit(&serial_open,r==1?SERIAL_OPEN_DONE:SERIAL_OPEN_FAILED,memory_order_release);
        os_usb_changed();
    }
    const unsigned used=serial_SLOTS;
    const int drain=atomic_load_explicit(&retiring,memory_order_acquire);
#if SUNSTONE_USB_AUDIO
    /* No application pointer to retire. The host owns all DMA through halt. */
    if(!drain)dispatch_mic();
#endif
    /* Snapshot releases before looking for queued writes. A caller can
     * forward one port's view to another and immediately return the loan.
     * Every such write must borrow or copy before any source is rearmed. */
    for(unsigned i=0;i<used;i++)
        serial[i].releasing=atomic_load_explicit(&serial[i].state,memory_order_acquire)==3;
    int drain_camera=drain;
    for(unsigned i=0;i<used;i++){
        dispatch_request(i,1,drain);
        dispatch_request(i,0,drain);
        if(drain&&pending(&serial[i].tx))drain_camera=0;
    }
    for(unsigned i=0;i<used;i++){
        struct os_usb_serial_port *p=&serial[i];
        if(!p->releasing&&!(drain&&!pending(&p->tx)&&atomic_load_explicit(&p->state,memory_order_acquire)))continue;
        const uint64_t token=p->value.token;
        /* Releasing the native view may immediately publish the next one. */
        atomic_store_explicit(&p->state,0,memory_order_release);
        if(ops.release)ops.release(context,OS_USB_SERIAL,token);
    }
    for(unsigned i=0;i<camera_SLOTS;++i){
        const uint64_t token=camera[i].value.token;
        if(token&&(drain_camera||atomic_load_explicit(&camera_states[i],memory_order_acquire)==3)){
            if(ops.release)ops.release(context,OS_USB_CAMERA,token);
            camera[i].value.token=0;
            atomic_store_explicit(&camera_states[i],0,memory_order_release);
        }
    }
    /* Lease release completes before the application observes retirement. */
    if(retirement_drained()&&!atomic_exchange_explicit(&retirement_published,1,memory_order_acq_rel))os_usb_changed();
}
