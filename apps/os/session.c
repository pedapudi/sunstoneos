/* Typed wire session decoded into the device services' existing records. */
#include "os.h"
#include "application.h"
#include "../board/session.h"
#include "a733_storage_digest.h"
#include "a733_admission_refusal.h"
#include "boot.h"
#ifdef SUNSTONE_A733_OS_USB_CLASSES
#include "a733_usb_memory.h"
#endif
#include <string.h>
#ifdef SUNSTONE_A733_OS_USB_JPEG
#include "../jpeg/a733_jpeg_application.h"
#include "a733_video_platform.h"
#include "a733_rail_leases.h"
#endif
static const void *session_extent(const void *raw,size_t length,uint32_t type,size_t *bytes)
{
    if(bytes)*bytes=0;
    if(!raw||length<SS_SESSION_PREFIX_BYTES+sizeof(struct ss_session_header))return NULL;
    const uint8_t *p=raw;
    const struct ss_session_header *h=(const void *)(p+SS_SESSION_PREFIX_BYTES);
    if(h->magic!=SS_SESSION_MAGIC||h->version!=SS_SESSION_VERSION||
       h->bytes!=length)return NULL;
    size_t off=SS_SESSION_PREFIX_BYTES+sizeof(*h);
    const void *found=NULL;size_t found_bytes=0;
    uint32_t seen=0;
    if(h->extents>(h->bytes-off)/sizeof(struct ss_extent))return NULL;
    for(unsigned i=0;i<h->extents;++i){
        if(h->bytes-off<sizeof(struct ss_extent))return NULL;
        const struct ss_extent *e=(const void *)(p+off);off+=sizeof(*e);
        if(e->type>=32||(seen&(1u<<e->type))||e->bytes>h->bytes-off)return NULL;
        seen|=1u<<e->type;
        if(e->type==type){found=p+off;found_bytes=e->bytes;}
        size_t padded=((size_t)e->bytes+7)&~(size_t)7;
        if(padded>h->bytes-off)return NULL;
        for(size_t j=e->bytes;j<padded;++j)if(p[off+j])return NULL;
        off+=padded;
    }
    if(off!=h->bytes)return NULL;
    if(bytes)*bytes=found_bytes;return found;
}
/* The areas where the host places the run's inputs and outputs (tools/memory_layout.py): the application window, which
 * every space maps, and upper memory in 2 MiB blocks, which admission takes from the ledger for the application. [*low,
 * *high) is the memory the span occupies. */
static const uint64_t areas[3][2]={{UINT64_C(0x44000000),UINT64_C(0x47000000)},{UINT64_C(0x48000000),UINT64_C(0x79000000)},
    {UINT64_C(0x80000000),UINT64_C(0x340000000)}};
static int placed(uint64_t address,uint64_t bytes,uint64_t *low,uint64_t *high)
{
    for(unsigned i=0;i<3;++i){
        if(address<areas[i][0]||bytes>areas[i][1]-address||address>areas[i][1])continue;
        if(i&&(address&UINT64_C(0x1fffff)))return 0;
        *low=address;*high=i?(address+bytes+UINT64_C(0x1fffff))&~UINT64_C(0x1fffff):address+bytes;
        return 1;
    }
    return 0;
}
static int fact_span(const struct ss_input_fact *in,unsigned inputs,const struct ss_output_fact *out,
                     unsigned index,uint64_t *low,uint64_t *high)
{
    if(index<inputs)return placed(in[index].address,in[index].bytes,low,high);
    index-=inputs;
    return placed(out[index].address,out[index].bytes,low,high);
}
/* The session tool places inputs and then outputs in ascending addresses.
 * One pass checks those runs. Preserve arbitrary placement order in existing
 * sessions, including zero-length input facts. */
static int run_placed(const struct ss_input_fact *in,unsigned inputs,const struct ss_output_fact *out,unsigned outputs)
{
    const unsigned n=inputs+outputs;
    uint64_t previous_low=0,previous_high=0;
    unsigned i=0;
    for(;i<n;++i){
        uint64_t low,high;
        if(!fact_span(in,inputs,out,i,&low,&high))return 0;
        if(low<previous_low)break;
        if(low<previous_high&&previous_low<high)return 0;
        if(high>=previous_high){previous_low=low;previous_high=high;}
    }
    for(;i<n;++i){
        uint64_t low,high;
        if(!fact_span(in,inputs,out,i,&low,&high))return 0;
        for(unsigned j=0;j<i;++j){
            uint64_t a,b;
            (void)fact_span(in,inputs,out,j,&a,&b);
            if(low<b&&a<high)return 0;
        }
    }
    return 1;
}
static int extent_copy(const void *raw,size_t length,uint32_t type,void *target,size_t expected)
{size_t bytes=0;const void *p=session_extent(raw,length,type,&bytes);if(!p||bytes!=expected)return 0;memcpy(target,p,bytes);return 1;}
#ifdef SUNSTONE_A733_OS_USB_CLASSES
static int usb_memory_extent_valid(const void *raw,size_t length)
{
    size_t bytes=0;const struct ss_usb_memory_extent *m=session_extent(raw,length,SS_EXTENT_USB_MEMORY,&bytes);
#if defined(SUNSTONE_USB_LEDGER_MEMORY) && SUNSTONE_USB_LEDGER_MEMORY
    /* Ledger backing is allocated after admission; a linked-reservation
     * extent cannot describe it. */
    (void)bytes;
    return !m;
#else
    /* Optional geometry describes the immutable linked allocation. Physical
     * ownership is established by the runner, not an evidence digest here. */
    return !m || (bytes==sizeof(*m)&&m->version==1&&m->base==A733_USB_MEMORY_BASE&&
        m->bytes==A733_USB_MEMORY_BYTES&&m->alias==A733_USB_MEMORY_ALIAS_BASE);
#endif
}
#endif
/* The declared time server: a unicast address (not 0, broadcast, loopback or multicast), a port, zero padding, and a
 * session that grants the radio. */
static int time_server_valid(const void *raw,size_t length,uint32_t devices)
{
    size_t bytes=0;const struct ss_time_server_fact *t=session_extent(raw,length,SS_EXTENT_TIME,&bytes);
    if(!t)return 1;
    if(bytes!=sizeof(*t))return 0;
    const uint8_t first=t->address[0];
    const int zero=!(t->address[0]|t->address[1]|t->address[2]|t->address[3]);
    const int broadcast=(t->address[0]&t->address[1]&t->address[2]&t->address[3])==0xff;
    return (devices&SS_DEVICE_RADIO)&&t->port&&!t->reserved&&!zero&&!broadcast&&
        first!=127&&(first<224||first>239);
}
int os_time_server(uint8_t address[4],uint16_t *port)
{
    size_t bytes=0;const struct ss_time_server_fact *t=os_session_extent(SS_EXTENT_TIME,&bytes);
    if(!t||bytes!=sizeof(*t))return 0;
    memcpy(address,t->address,4);*port=t->port;return 1;
}
/* The named refusal: *why is the A733_DECODE_* sub-term of the rule that refused the session (include/a733_admission_refusal.h). */
#define REFUSE(sub) do{if(why)*why=(sub);return 0;}while(0)
/* The headset library's start entry: absent (null) in an image that does not link it. */
extern int os_headset_start(void) __attribute__((weak));
extern int os_video_decode_start(void) __attribute__((weak));
extern int os_video_encode_start(void) __attribute__((weak));
int os_session_decode_why(const void *raw,size_t bytes,struct os_session *out,unsigned *why)
{
    if(why)*why=0;
    if(!raw||((uintptr_t)raw&7)||!out||bytes<SS_SESSION_PREFIX_BYTES+sizeof(struct ss_session_header))
        REFUSE(A733_DECODE_FRAMING);
    const uint8_t *p=raw;const struct ss_session_header *h=(const void *)(p+SS_SESSION_PREFIX_BYTES);
    if(h->magic!=SS_SESSION_MAGIC||h->version!=SS_SESSION_VERSION||h->bytes!=bytes||
       h->flags&~SS_SESSION_BIND_SID||h->devices&~SS_DEVICE_ALL)REFUSE(A733_DECODE_FRAMING);
    /* The session is made for this build of the image. The run description decides the grant; the image routes the
     * interrupt of every service it links (apps/os/image-tables.c), so a grant is bounded by what the image links:
     * the checks below refuse a device whose service is absent. The USB0 device controller is routed only in resident
     * images, and the returning lifetime refuses its grant (apps/os/grants.c). */
    if(memcmp(h->image_sha256,a733_smp_build_id,32))REFUSE(A733_DECODE_IMAGE);
#ifdef SUNSTONE_A733_OS_USB_CLASSES
    if(!usb_memory_extent_valid(raw,bytes))REFUSE(A733_DECODE_EXTENT);
#else
    if(session_extent(raw,bytes,SS_EXTENT_USB_MEMORY,NULL))REFUSE(A733_DECODE_EXTENT);
#endif
    if(!time_server_valid(raw,bytes,h->devices))REFUSE(A733_DECODE_EXTENT);
    uint32_t capture=h->devices&(SS_DEVICE_AUDIO_I2S|SS_DEVICE_AUDIO_HEADSET);
    if(capture&&(capture&(capture-1)))REFUSE(A733_DECODE_DEVICES);
#ifndef SUNSTONE_A733_OS_USB_CLASSES
    if(h->devices&(SS_DEVICE_USB_MOUSE|SS_DEVICE_USB_SERIAL|SS_DEVICE_USB_CAMERA))REFUSE(A733_DECODE_DEVICES);
    if((h->devices&SS_DEVICE_USB_KEYBOARD)&&!(h->devices&SS_DEVICE_USB_STORAGE))REFUSE(A733_DECODE_DEVICES);
#endif
    if(!(h->devices&SS_DEVICE_USB_STORAGE)){
        int audio_return=0;
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
        audio_return=os_lifetime()==A733_LIFETIME_RETURN&&h->devices==SS_DEVICE_AUDIO_I2S;
#endif
        if((capture&&!audio_return)||!(h->flags&SS_SESSION_BIND_SID))REFUSE(A733_DECODE_DEVICES);
    }
    /* The headset and the video decoder are linked only into an image whose application lists them in LIBRARIES, the GPU
     * service only into a GPU image and the radio station only into its own build. */
    if((h->devices&SS_DEVICE_AUDIO_HEADSET)&&!os_headset_start)REFUSE(A733_DECODE_DEVICES);
    if((h->devices&SS_DEVICE_VIDEO_DECODE)&&!os_video_decode_start)REFUSE(A733_DECODE_DEVICES);
    if((h->devices&SS_DEVICE_VIDEO_ENCODE)&&!os_video_encode_start)REFUSE(A733_DECODE_DEVICES);
#ifndef SUNSTONE_A733_OS_RADIO_SCAN
    if(h->devices&(SS_DEVICE_RADIO|SS_DEVICE_BLUETOOTH))REFUSE(A733_DECODE_DEVICES);
#endif
    /* The Bluetooth controller service runs on the radio owner once the radio firmware has started, and it owns UART1,
     * which the headset service also drives: one session grants at most one of them. */
    if((h->devices&SS_DEVICE_BLUETOOTH)&&(h->devices&SS_DEVICE_AUDIO_HEADSET))REFUSE(A733_DECODE_DEVICES);
#ifndef SUNSTONE_A733_OS_GPU
    if(h->devices&SS_DEVICE_GPU)REFUSE(A733_DECODE_DEVICES);
#endif
    memset(out,0,sizeof(*out));memcpy(&out->board,raw,sizeof(out->board));
    /* The prefix retains the board startup's existing task-selection value.
     * It must agree with the device grant until that board hook is replaced. */
    uint32_t workload=(h->devices&SS_DEVICE_USB_STORAGE)?((h->devices&SS_DEVICE_USB_KEYBOARD)?4:0):2;
#ifdef SUNSTONE_A733_OS_USB_CLASSES
    if(h->devices&(SS_DEVICE_USB_KEYBOARD|SS_DEVICE_USB_MOUSE|SS_DEVICE_USB_SERIAL|SS_DEVICE_USB_CAMERA))workload=0;
#endif
    /* The radio owner owns the AIC8800 module for every client of it: the Wi-Fi station (the radio device) and the
     * Bluetooth controller (the bluetooth device). Either device needs this image's radio workload in the board prefix,
     * which makes main.c create the owner and EL3 read the radio profile: the full station (1) runs with USB storage,
     * the scanning station (3) without the USB host. Without the radio device the station stays off: the radio pins
     * entry admits only a firmware-stage profile then (apps/os/radio.c). Without either device a radio workload
     * differs from the computed one and is refused below. */
    const int radio=!!(h->devices&(SS_DEVICE_RADIO|SS_DEVICE_BLUETOOTH));
    if(radio){
        if(out->board.workload!=OS_RADIO_WORKLOAD||
           !(h->devices&SS_DEVICE_USB_STORAGE)!=(out->board.workload==3))REFUSE(A733_DECODE_DEVICES);
        workload=out->board.workload;
    }
    if(out->board.workload!=workload)REFUSE(A733_DECODE_WORKLOAD);
    if(!extent_copy(raw,bytes,SS_EXTENT_THERMAL,&out->magic,A733_OS_SESSION_BYTES-SS_SESSION_PREFIX_BYTES))REFUSE(A733_DECODE_EXTENT);
    /* Each service extent that the session carries is copied and grants its service. A service is granted only when
     * the image has it, and the I2S receive record only with the I2S device. An absent record grants nothing. */
    if(radio)out->granted|=OS_GRANT_RADIO; /* the radio owner, whichever of its clients the session grants */
    if(h->devices&SS_DEVICE_AUDIO_HEADSET)out->granted|=OS_GRANT_HEADSET;
    if(h->devices&SS_DEVICE_USB_DEVICE)out->granted|=OS_GRANT_USB0;
    {
        /* The declared records (apps/os/os-services.h). need is 0 for an optional record, OS_RECORD_LINKED for one the
         * image requires whenever it links the service, or the device bit that the session holds exactly when the record
         * is present. */
#define RECORD(GRANT,extent,field,bytes,magic,version,need) \
            {extent,OS_GRANT_##GRANT,sizeof(out->field),&out->field,OS_LINKED_##GRANT,(uint32_t)(need)},
        const struct {uint32_t type,grant;size_t bytes;void *target;int linked;uint32_t need;} services[]={OS_RECORD_ROWS(RECORD)};
#undef RECORD
        for(unsigned i=0;i<sizeof(services)/sizeof(services[0]);++i){
            const uint32_t need=services[i].need;
            const int present=session_extent(raw,bytes,services[i].type,NULL)!=NULL;
            const int required=need==OS_RECORD_LINKED?services[i].linked:need?!!(h->devices&need):0;
            if(present&&!services[i].linked)REFUSE(A733_DECODE_EXTENT);
            if(required&&!present)REFUSE(A733_DECODE_EXTENT);
            if(present){
                if(!extent_copy(raw,bytes,services[i].type,services[i].target,services[i].bytes))REFUSE(A733_DECODE_EXTENT);
                out->granted|=services[i].grant;
                /* A record that needs a device bit is refused without it. */
                if(need&&need!=OS_RECORD_LINKED&&!(h->devices&need))REFUSE(A733_DECODE_DEVICES);
            }
        }
    }
    /* The capture length is checked against the format's frame bounds at the open (ss_capture_open); here it must name
     * some frames. */
    if((out->granted&OS_GRANT_AUDIO)&&!out->audio.capture_samples)REFUSE(A733_DECODE_AUDIO_FRAMES);
    /* A grant names this boot's epoch. A grant on a card is written before the loader stamps the board epoch, so its
     * epoch is zero, which means "this boot": only that form takes the board epoch. Any other value must be the board's,
     * or the grant is refused (a733_cpu_clock_grant_load compares it). */
    if(out->granted&OS_GRANT_CPU_CLOCK&&out->cpu_clock.clusters&&!out->cpu_clock.epoch)out->cpu_clock.epoch=out->board.epoch;
    /* On the wire the thermal record's bytes names the board prefix and every service record the session carries, so
     * the existing service validator sees its layout. */
    if(out->bytes!=os_session_wire_bytes(out->granted))REFUSE(A733_DECODE_EXTENT);
#ifdef SUNSTONE_A733_OS_USB_JPEG
    size_t jpeg_bytes=0;const struct a733_jpeg_session *jpeg=session_extent(raw,bytes,SS_EXTENT_JPEG,&jpeg_bytes);
    if(!jpeg||jpeg_bytes!=sizeof(*jpeg)||memcmp(&jpeg->board,&out->board,sizeof(out->board))||
       jpeg->magic!=A733_JPEG_SESSION_MAGIC||jpeg->version!=4||jpeg->bytes!=sizeof(*jpeg)||
       !jpeg->owner||!jpeg->authority||jpeg->pck_client>UINT32_MAX||jpeg->pck_client==out->board.pck_client||
       jpeg->module!=A733_VIDEO_VENDOR_MODULE||jpeg->module_hz!=A733_VIDEO_VENDOR_HZ||
       jpeg->supply_uv!=800000||jpeg->supply_rail!=A733_RAIL_DCDC2||
       jpeg->iommu_gates[0]!=0x10007||jpeg->iommu_gates[1]!=0x10007)REFUSE(A733_DECODE_EXTENT);
    if((out->granted&OS_GRANT_NPU)&&jpeg->pck_client==out->npu.pck_client)REFUSE(A733_DECODE_EXTENT);
#ifdef SUNSTONE_A733_OS_GPU
    if(jpeg->pck_client==OS_GPU_CLIENT)REFUSE(A733_DECODE_EXTENT);
#endif
    const uint64_t owners[]={out->board.pmic_owner,out->board.usb0_owner,out->board.typec_owner,
        out->board.usb2_owner,out->thermal_owner,out->board.latch_owner,out->board.latch_m_owner};
    for(unsigned i=0;i<sizeof(owners)/sizeof(owners[0]);++i)if(jpeg->owner==owners[i])REFUSE(A733_DECODE_EXTENT);
    const uint8_t *facts[]={jpeg->initial,jpeg->memory,jpeg->electrical,jpeg->supervision};
    for(unsigned i=0;i<4;++i){uint8_t present=0;for(unsigned j=0;j<32;++j)present|=facts[i][j];if(!present)REFUSE(A733_DECODE_EXTENT);}
    for(unsigned j=0;j<32;++j)if(jpeg->fixture[j]||jpeg->reference[j])REFUSE(A733_DECODE_EXTENT);
#else
    if(session_extent(raw,bytes,SS_EXTENT_JPEG,NULL))REFUSE(A733_DECODE_EXTENT);
#endif
    /* The run description: the inputs and outputs the host placed, and the run fact. Scanning the extents also validates
     * the complete framing and the duplicate-type rule. */
    size_t input_bytes=0,output_bytes=0,run_bytes=0;
    const struct ss_input_fact *inputs=session_extent(raw,bytes,SS_EXTENT_INPUTS,&input_bytes);
    const struct ss_output_fact *outputs=session_extent(raw,bytes,SS_EXTENT_OUTPUTS,&output_bytes);
    const struct ss_run_fact *run=session_extent(raw,bytes,SS_EXTENT_RUN,&run_bytes);
    if(input_bytes%sizeof(*inputs)||output_bytes%sizeof(*outputs)||
       !run_placed(inputs,(unsigned)(input_bytes/sizeof(*inputs)),outputs,(unsigned)(output_bytes/sizeof(*outputs))))
        REFUSE(A733_DECODE_INPUT);
    /* The ledger admits each large-region record at EL1. The EL3 decoder checks its framing. */
    size_t large_bytes=0;
    const struct ss_large_region *large=session_extent(raw,bytes,SS_EXTENT_LARGE,&large_bytes);
    if(large&&large_bytes%sizeof(*large))REFUSE(A733_DECODE_EXTENT);
    if(!run||run_bytes!=sizeof(*run))REFUSE(A733_DECODE_RUN_DEADLINE);
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
    if(os_lifetime()==A733_LIFETIME_RETURN&&(out->granted&OS_GRANT_AUDIO)&&
       (h->devices!=SS_DEVICE_AUDIO_I2S||inputs||outputs||large))REFUSE(A733_DECODE_DEVICES);
#endif
    /* The immutable supervised board prefix has zero time fields and carries
     * the session's lifetime. Contract admission binds the run to armed_at
     * plus that lifetime; main.c derives the absolute runtime deadline only
     * after admission. A resident session has no end. */
    if(os_lifetime()!=A733_LIFETIME_RESIDENT){
        const uint64_t lifetime_us=(uint64_t)a733_board_session_seconds(raw)*1000000;
        if(run->return_reserve_us>=lifetime_us)REFUSE(A733_DECODE_RETURN_RESERVE);
        if(run->run_us>lifetime_us-run->return_reserve_us)REFUSE(A733_DECODE_RUN_DEADLINE);
    }
    if(!os_session_valid(out))REFUSE(A733_DECODE_SERVICE);
    return 1;
}
int os_session_decode(const void *raw,size_t bytes,struct os_session *out)
{return os_session_decode_why(raw,bytes,out,NULL);}
const struct os_session *os_session(void)
{
    static struct os_session decoded;static int ready;
    if(!ready){const void *raw=board_session_sealed();if(!raw)return NULL;
        if(!os_session_decode(raw,os_session_sealed_bytes(),&decoded))return NULL;ready=1;}
    return &decoded;
}
uint32_t os_session_devices(void)
{
    const uint8_t *raw=board_session_sealed();
    return raw&&os_session_sealed_bytes()>=SS_SESSION_PREFIX_BYTES+sizeof(struct ss_session_header)?
        ((const struct ss_session_header *)(raw+SS_SESSION_PREFIX_BYTES))->devices:0;
}
const void *os_session_extent(uint32_t type,size_t *bytes)
{return session_extent(board_session_sealed(),os_session_sealed_bytes(),type,bytes);}
const struct ss_input_fact *os_session_inputs(unsigned *count)
{size_t bytes=0;const void *p=os_session_extent(SS_EXTENT_INPUTS,&bytes);if(count)*count=bytes/sizeof(struct ss_input_fact);return p;}
const struct ss_output_fact *os_session_outputs(unsigned *count)
{size_t bytes=0;const void *p=os_session_extent(SS_EXTENT_OUTPUTS,&bytes);if(count)*count=bytes/sizeof(struct ss_output_fact);return p;}
const struct ss_run_fact *os_session_run(void)
{size_t bytes=0;const void *p=os_session_extent(SS_EXTENT_RUN,&bytes);return bytes==sizeof(struct ss_run_fact)?p:NULL;}
