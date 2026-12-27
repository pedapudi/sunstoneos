/* The USB class broker (apps/os/usb-service.c) on the host: the application's class calls, the owner's leases and
 * their retirement. The OS around it is the fixture's: whether the application runs, whether a stop has begun, and the
 * USB host service, which the broker opens on the first class call. */
#include "sunstone_usb_service.h"
#include "sunstone_usb_mic.h"
#include "../drivers/usb/host/uac.h"
#include "sunstone_usb_serial.h"
#include "sunstone_usb_uvc.h"
#include "os.h"
#include "application.h"
#include "cpu-return.h"
#include "owner-memory.h"
#include <assert.h>
#include <stdlib.h>
#include <stdatomic.h>
/* The depth the application opens the input queue with, and the held memory the open takes: readable at EL0. */
enum { EVENTS=4 };
static _Alignas(16) unsigned char queue[EVENTS*(sizeof(struct ss_input_event)+sizeof(uint8_t))];
static unsigned taken,refuse_memory;
static void *camera_views,*camera_states;
static unsigned refuse_camera_state,camera_rollbacks;
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    assert(base);
    if(bytes!=sizeof(queue)){
        const unsigned write=SS_MEMORY_READ|SS_MEMORY_WRITE;
        assert(access==SS_MEMORY_READ||access==write);
        if(access==write&&refuse_camera_state)return SS_MEMORY_NO_SPACE;
        void **memory=access==write?&camera_states:&camera_views;
        assert(!*memory&&bytes>0);
        *memory=calloc(1,(size_t)bytes);assert(*memory);
        *base=*memory;return SS_MEMORY_OK;
    }
    assert(bytes==sizeof(queue)&&access==SS_MEMORY_READ);++taken;
    if(refuse_memory)return SS_MEMORY_NO_SPACE;
    *base=queue;return SS_MEMORY_OK;
}
int os_memory_held_release(void *base)
{
    assert(base==camera_views&&!camera_states);
    free(base);camera_views=NULL;++camera_rollbacks;
    return SS_MEMORY_OK;
}
static int live=1,stop,writes,wakes,configured,configurations,changes;
static unsigned opens;
static unsigned serial_releases,camera_releases,write_cancels,config_cancels;
static const void *replace_write;
static uint64_t cancel_config;
int os_application_live(void){return live;}
int os_stop_requested(void){return stop;}
/* The USB host is an optional service: the broker opens it; the fixture's host never finishes coming up (0). */
int os_service_open(enum os_service s){assert(s==OS_SERVICE_USB_HOST);++opens;return 0;}
int os_service_started(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return opens>0;}
static int host_failed;
int os_service_failed(enum os_service s){assert(s==OS_SERVICE_USB_HOST);return host_failed;}
static void wake(void *c){(void)c;++wakes;}
static int read_on_disconnect,read_on_refresh;
static void changed(void *c)
{
    (void)c;++changes;
    if(read_on_refresh){
        struct ss_usb_serial_identity id;
        assert(ss_usb_serial_next(3,&id)==1&&id.attachment==4&&id.halts==1);
        assert(ss_usb_serial_next(4,&id)==1&&id.attachment==5);
        read_on_refresh=0;
    }
    if(read_on_disconnect){
        struct ss_usb_mic_period sample;
        read_on_disconnect=0;
        assert(ss_usb_mic_read(&sample)==-1);
    }
}
static void release(void *c,unsigned d,uint64_t token)
{
    (void)c;assert(token);
    if(d==OS_USB_SERIAL)++serial_releases;
    else{assert(d==OS_USB_CAMERA);++camera_releases;}
}
static unsigned expected_tx,expected_config;
static int write(unsigned port,uint64_t sequence,const void *p,size_t bytes)
{
    assert(sequence&&p&&bytes==3);
    assert(port==expected_tx);
    if(port>=SS_USB_SERIAL_PORTS)return -1;
    ++writes;return 1;
}
static int configure(unsigned port,const struct ss_usb_serial_line *line)
{assert(line->baud==1000000&&line->bits==8&&port==expected_config);++configurations;return 1;}
static int config_result(unsigned port)
{
    if(port==2)return config_cancels?-1:0;
    if(replace_write){
        /* The owner read the cancel mailbox before calling configured().
         * The app cancels the active write, completion wins, then the app
         * collects it and posts another write before dispatch handles TX. */
        const void *next=replace_write;
        size_t actual=0;
        replace_write=NULL;
        assert(ss_usb_serial_write_cancel(13)==1);
        os_usb_service_write_complete(0,13,1,3);
        assert(ss_usb_serial_write_result(13,&actual)==1&&actual==3);
        assert(ss_usb_serial_write_to(4,14,next,3)==1);
    }
    if(cancel_config){
        assert(ss_usb_serial_config_cancel(cancel_config)==1);
        cancel_config=0;
    }
    return configured;
}
static void cancel(unsigned port,unsigned config)
{
    assert(port==0||port==2);
    if(config)++config_cancels;
    else ++write_cancels;
}
static unsigned controls,control_lines,declares;
static int serial_depth(void *c,unsigned retained)
{(void)c;assert(retained==7);++declares;return 1;}
static int control(unsigned port,unsigned lines){assert(port==expected_config);if(expected_config>=SS_USB_SERIAL_PORTS)return -1;++controls;control_lines=lines;return 1;}
static int batch,draining;
int usb_audio_start(uint8_t index,uint32_t rate){assert(index==1&&rate==16000);return 1;}
int usb_audio_stop(void){return !draining;}
int usb_audio_read(int16_t samples[USB_AUDIO_FRAMES],uint64_t *ticks)
{
    *ticks=UINT64_C(1)<<40;
    samples[0]=-100;
    samples[1]=200;
    return batch;
}
static void microphone(void)
{
    struct ss_usb_mic_period pcm;
    struct ss_usb_mic_identity id;
    host_failed=1;assert(ss_usb_mic_next(0,&id)==SS_USB_HOST_FAILED);host_failed=0;
    assert(ss_usb_mic_next(0,&id)==SS_USB_NO_DEVICE);
    os_usb_mic_mount(0,1,2);
    os_usb_mic_mount(1,3,4);
    assert(ss_usb_mic_next(0,&id)==1&&id.vid==1);
    assert(ss_usb_mic_next(id.attachment,&id)==1&&id.pid==4);
    assert(ss_usb_mic_start(id.attachment,16000)==1);
    os_usb_mic_unmount(0);
    os_usb_service_dispatch();
    assert(ss_usb_mic_read(&pcm)==0);
    const int before=changes;
    batch=2;os_usb_service_dispatch();
    assert(changes>before&&ss_usb_mic_read(&pcm)==1&&pcm.frames==2);
    assert(!pcm.first_frame&&pcm.ticks==(UINT64_C(1)<<40)&&pcm.samples[0]==-100);
    assert(ss_usb_mic_release()==1&&ss_usb_mic_release()==-1);
    os_usb_service_dispatch();
    assert(ss_usb_mic_read(&pcm)==1&&pcm.first_frame==2);
    batch=USB_AUDIO_LOST;os_usb_service_dispatch();
    assert(pcm.samples[1]==200&&ss_usb_mic_release()==1);
    os_usb_service_dispatch();
    assert(ss_usb_mic_read(&pcm)==SS_USB_MIC_LOST);
    assert(ss_usb_mic_stop()==0);
    draining=1;os_usb_service_dispatch();
    assert(ss_usb_mic_stop()==0&&ss_usb_mic_start(id.attachment,16000)==-1);
    draining=0;os_usb_service_dispatch();
    assert(ss_usb_mic_stop()==1&&ss_usb_mic_start(id.attachment,16000)==1);
    os_usb_service_dispatch();
    batch=2;os_usb_service_dispatch();
    /* A worker runs on the very first detach hint with two frames left. */
    read_on_disconnect=1;
    os_usb_mic_unmount(1);
    os_usb_mic_mount(1,3,4);
    os_usb_service_dispatch();
    assert(!read_on_disconnect);
    assert(ss_usb_mic_read(&pcm)==-1&&ss_usb_mic_stop()==0);
    os_usb_service_dispatch();
    assert(ss_usb_mic_stop()==1);
    assert(ss_usb_mic_start(id.attachment,16000)==-1);
    assert(ss_usb_mic_next(id.attachment,&id)==1);
    assert(ss_usb_mic_start(id.attachment,16000)==1);
    os_usb_service_dispatch();
    os_usb_service_dispatch();
    assert(ss_usb_mic_read(&pcm)==1&&!pcm.first_frame);
    assert(ss_usb_mic_read(&pcm)==-1);
    os_usb_mic_unmount(1);
    os_usb_mic_mount(1,3,4);
    os_usb_service_dispatch();
    assert(ss_usb_mic_stop()==0);
    os_usb_service_dispatch();
    assert(ss_usb_mic_next(id.attachment,&id)==1);
    assert(ss_usb_mic_stop()==0&&ss_usb_mic_start(id.attachment,16000)==-1);
    assert(pcm.samples[0]==-100&&ss_usb_mic_release()==1);
    assert(ss_usb_mic_stop()==1&&ss_usb_mic_start(id.attachment,16000)==1);
    /* Replacing a queued start must not start its successor. */
    os_usb_mic_unmount(1);
    os_usb_mic_mount(1,3,4);
    os_usb_service_dispatch();
    assert(ss_usb_mic_read(&pcm)==-1&&ss_usb_mic_stop()==0);
    os_usb_service_dispatch();
    os_usb_mic_unmount(1);
}
int main(void)
{
    const struct os_usb_service_ops ops={.wake=wake,.release=release,.write=write,
        .configure=configure,.configured=config_result,.changed=changed,.control=control,.serial_depth=serial_depth,.cancel=cancel};
    os_usb_service_init(&ops,0);
    /* Before a class call opens the USB host nothing is outstanding. */
    assert(os_usb_service_idle());
    /* Before the open the queue has no reader: an event is dropped, and the application's read is refused. */
    struct ss_input_event early={.attachment=1,.kind=SS_INPUT_KEY,.usage=4},read;
    assert(os_usb_service_input(0,&early)==1);
    /* A stop refuses the open and opens nothing; the open needs a power of two, and gives the depth back only to an
     * open with the same depth. A refused depth does not open the USB host; the first admitted call does. */
    stop=1;assert(ss_input_open(EVENTS)==-1&&!taken&&!opens);stop=0;
    assert(ss_input_event(&read)==-1);
    assert(ss_input_open(0)==-1&&ss_input_open(3)==-1&&ss_input_open(UINT32_C(1)<<31|1)==-1&&!taken&&!opens);
    refuse_memory=1;assert(ss_input_open(EVENTS)==-1&&taken==1&&opens==1);refuse_memory=0;
    assert(ss_input_open(EVENTS)==1&&taken==2&&ss_input_open(EVENTS)==1&&ss_input_open(2*EVENTS)==-1&&taken==2);
    uint64_t dropped=UINT64_MAX;
    assert(ss_input_dropped(&dropped)==1&&dropped==0);
    /* No keyboard or mouse has attached: the read answers at once. */
    assert(ss_input_event(&read)==SS_USB_NO_DEVICE);
    char bytes[]="abc";struct ss_usb_serial_buffer value={7,1,(void *)bytes,3,4},out;
    stop=1;assert(ss_usb_serial_acquire(&out)==-1&&ss_usb_serial_open(7)==-1);stop=0;
    assert(ss_usb_serial_acquire(&out)==SS_USB_NO_DEVICE);
    /* A failed host answers its failure, not "no device": no device will attach. */
    host_failed=1;assert(ss_usb_serial_acquire(&out)==SS_USB_HOST_FAILED&&ss_input_event(&read)==SS_USB_HOST_FAILED);
    host_failed=0;
    assert(ss_usb_serial_open(0)==-1&&ss_usb_serial_open(UINT32_MAX)==-1);
    assert(ss_usb_serial_open(7)==0&&ss_usb_serial_open(6)==-1&&!declares);
    os_usb_service_dispatch();assert(ss_usb_serial_open(7)==1&&declares==1);
    static struct os_usb_serial_port ids[SS_USB_SERIAL_PORTS];
    os_usb_service_serial_ports(ids);
    struct ss_usb_serial_identity esp={.attachment=4,.vid=0x303a,.pid=0x1001};memcpy(esp.serial,"F4:12",6);
    os_usb_service_serial_identity(0,&esp);
    os_usb_service_connected(OS_USB_SERIAL);
    assert(os_usb_service_serial(&value)==1);assert(os_usb_service_serial(&value)==-1);
    assert(ss_usb_serial_acquire(&out)==1&&out.data==(void *)bytes);
    assert(ss_usb_serial_acquire(&out)==0);assert(ss_usb_serial_release(8)==-1);
    assert(ss_usb_serial_write_to(4,9,bytes,3)==1&&wakes==2);size_t actual=99;
    assert(ss_usb_serial_write_result(9,&actual)==0);os_usb_service_dispatch();assert(writes==1);
    os_usb_service_disconnected(OS_USB_SERIAL);assert(ss_usb_serial_acquire(&out)==-1);
    live=-1;assert(ss_usb_serial_write_result(9,&actual)==0);
    assert(ss_usb_serial_release(7)==1);os_usb_service_dispatch();assert(serial_releases==1);
    os_usb_service_write_complete(0,9,-1,0);
    assert(ss_usb_serial_write_result(9,&actual)==-1&&actual==0);
    assert(ss_usb_serial_release(7)==-1);live=1;

    /* Queued unread data retires on detach and cannot cross reconnect. */
    os_usb_service_connected(OS_USB_SERIAL);value.token=8;
    assert(os_usb_service_serial(&value)==1);os_usb_service_disconnected(OS_USB_SERIAL);
    os_usb_service_connected(OS_USB_SERIAL);assert(ss_usb_serial_acquire(&out)==0);
    os_usb_service_dispatch();assert(serial_releases==2);
    assert(os_usb_service_serial(&value)==-1);
    const struct ss_usb_serial_line line={1000000,8,0,0,0};
    assert(ss_usb_serial_configure_on(4,1,&line)==1);os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(1)==0);configured=1;os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(1)==1);
    /* Control lines share configure's sequence space and its one outstanding request. */
    assert(ss_usb_serial_control_on(4,1,SS_USB_SERIAL_DTR)==-1&&ss_usb_serial_control_on(4,2,4)==-1);
    configured=0;assert(ss_usb_serial_control_on(4,2,SS_USB_SERIAL_RTS)==1&&ss_usb_serial_control_on(4,3,0)==0);
    assert(ss_usb_serial_configure_on(4,3,&line)==0);os_usb_service_dispatch();
    assert(controls==1&&control_lines==SS_USB_SERIAL_RTS&&configurations==1&&ss_usb_serial_config_result(2)==0);
    configured=1;os_usb_service_dispatch();assert(ss_usb_serial_config_result(2)==1);
    /* Identity: 0 until the host owner publishes one, a copy after, 0 again once it is withdrawn. */
    os_usb_service_serial_identity(0,NULL);
    struct ss_usb_serial_identity id;assert(ss_usb_serial_identity(NULL)==-1&&ss_usb_serial_identity(&id)==0);
    os_usb_service_serial_identity(0,&esp);
    assert(ss_usb_serial_identity(&id)==1&&id.attachment==4&&id.vid==0x303a&&id.pid==0x1001&&!strcmp(id.serial,"F4:12"));
    os_usb_service_serial_identity(0,NULL);assert(ss_usb_serial_identity(&id)==0);
    os_usb_service_serial_identity(0,&esp);os_usb_service_disconnected(OS_USB_SERIAL);
    assert(ss_usb_serial_identity(&id)==SS_USB_NO_DEVICE&&ss_usb_serial_control_on(4,4,0)==-1);
    os_usb_service_connected(OS_USB_SERIAL);

    /* Identical descriptors on different hub ports. Neither the catalog slot
     * nor the last identity update determines the destination. */
    for(unsigned i=1;i<4;i++){
        id=esp;id.attachment=8-i;id.hub_ports[0]=i;
        os_usb_service_serial_identity(i,&id);
    }
    for(unsigned i=4;i<=7;i++){
        assert(ss_usb_serial_next(i-1,&id)==1&&id.attachment==i);
        assert(id.hub_ports[0]==(i==4?0:8-i));
    }
    assert(ss_usb_serial_next(7,&id)==SS_USB_NO_DEVICE&&ss_usb_serial_identity(&id)==-1);
    assert(ss_usb_serial_write_to(0,10,bytes,3)==-1&&ss_usb_serial_control_on(0,3,0)==-1&&ss_usb_serial_configure_on(0,3,&line)==-1);
    read_on_refresh=1;
    esp.halts=1;
    os_usb_service_serial_identity(0,&esp);
    assert(!read_on_refresh);
    struct ss_usb_serial_identity original=esp;
    original.attachment=3;
    original.hub_ports[0]=2;
    assert(ss_usb_serial_follow(&original,&id)==1&&id.attachment==6);
    original.interface_number=1;
    assert(ss_usb_serial_follow(&original,&id)==SS_USB_NO_DEVICE);
    expected_tx=2;expected_config=1;
    assert(ss_usb_serial_write_to(6,10,bytes,3)==1&&ss_usb_serial_configure_on(7,3,&line)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(3)==1);
    /* Keep A's loan, write and control pending while B handles all three.
     * A's unplug must leave B's new write and both held views intact. */
    struct ss_usb_serial_buffer a={9,2,(void *)bytes,3,6},b={10,3,(void *)bytes,3,7};
    assert(os_usb_service_serial(&a)==1&&os_usb_service_serial(&b)==1);
    assert(ss_usb_serial_acquire(&out)==1&&out.attachment==6);
    expected_config=2;
    assert(ss_usb_serial_control_on(6,4,1)==1);os_usb_service_dispatch();
    assert(ss_usb_serial_acquire(&out)==1&&out.attachment==7);
    expected_tx=expected_config=1;
    assert(ss_usb_serial_write_to(7,11,out.data,3)==1&&ss_usb_serial_configure_on(7,5,&line)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(5)==1&&ss_usb_serial_config_result(4)==0);
    assert(ss_usb_serial_write_cancel(10)==1&&ss_usb_serial_config_cancel(4)==1);
    os_usb_service_dispatch();assert(write_cancels==1&&config_cancels==1);
    os_usb_service_serial_identity(2,NULL);
    assert(ss_usb_serial_release(a.token)==1&&ss_usb_serial_release(b.token)==1);
    os_usb_service_dispatch();assert(serial_releases==4&&ss_usb_serial_config_result(4)==-1);
    os_usb_service_write_complete(1,11,1,3);
    assert(ss_usb_serial_write_result(11,&actual)==1&&ss_usb_serial_write_result(10,&actual)==0);
    os_usb_service_write_complete(2,10,-1,0);
    assert(ss_usb_serial_write_result(10,&actual)==-1&&actual==0);
    write_cancels=config_cancels=0;
    expected_tx=expected_config=SS_USB_SERIAL_PORTS;
    assert(ss_usb_serial_control_on(5,6,1)==1&&ss_usb_serial_write_to(5,12,bytes,3)==1);
    os_usb_service_serial_identity(3,NULL);
    id.attachment=8;os_usb_service_serial_identity(3,&id);
    os_usb_service_dispatch();
    assert(ss_usb_serial_write_result(12,&actual)==-1&&ss_usb_serial_config_result(6)==-1);
    assert(ss_usb_serial_write_to(5,13,bytes,3)==-1&&ss_usb_serial_configure_on(5,7,&line)==-1);
    for(unsigned i=1;i<4;i++)os_usb_service_serial_identity(i,NULL);
    expected_tx=expected_config=0;

    /* A late cancel of request N must not reach request N+1. */
    assert(ss_usb_serial_write_to(4,13,bytes,3)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_control_on(4,7,0)==1);
    replace_write=bytes;
    os_usb_service_dispatch();
    os_usb_service_dispatch();
    assert(write_cancels==0);
    os_usb_service_write_complete(0,14,1,3);
    assert(ss_usb_serial_write_result(14,&actual)==1&&actual==3);
    assert(ss_usb_serial_config_result(7)==1);

    assert(ss_usb_serial_control_on(4,8,0)==1);
    cancel_config=8;
    os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(8)==1);
    assert(ss_usb_serial_control_on(4,9,0)==1);
    os_usb_service_dispatch();
    assert(config_cancels==0&&ss_usb_serial_config_result(9)==1);

    /* Cancel queued writes without passing their data to the transport. */
    int writes_before=writes;
    assert(ss_usb_serial_write_to(4,15,bytes,3)==1&&ss_usb_serial_write_cancel(15)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_write_result(15,&actual)==2&&actual==0&&writes==writes_before);
    assert(ss_usb_serial_control_on(4,10,0)==1&&ss_usb_serial_config_cancel(10)==1);
    os_usb_service_dispatch();
    assert(ss_usb_serial_config_result(10)==2);

    /* Unplug a keyboard while its modifier press is queued. Reuse its
     * interface index while another keyboard still holds a key. */
    os_usb_service_connected(OS_USB_KEYBOARD|OS_USB_MOUSE);
    struct ss_input_event input={.kind=SS_INPUT_KEY,.usage=4,.value=1,.attachment=2},event;
    assert(os_usb_service_input(0,&input)==1);
    assert(ss_input_event(&event)==1&&event.attachment==2&&event.value);
    struct ss_input_event second={.kind=SS_INPUT_KEY,.usage=5,.value=1,.attachment=3};
    assert(os_usb_service_input(1,&second)==1);
    input.usage=0xe0;input.modifiers=1;assert(os_usb_service_input(0,&input)==1);
    input.usage=4;input.value=0;assert(os_usb_service_input(0,&input)==1);
    input.usage=0xe0;input.modifiers=0;assert(os_usb_service_input(0,&input)==1);
    assert(os_usb_service_input(0,NULL)==1);
    assert(ss_input_event(&event)==1&&event.attachment==3&&event.value);
    input.attachment=4;input.usage=4;input.value=1;assert(os_usb_service_input(0,&input)==1);
    assert(ss_input_event(&event)==1&&event.attachment==2&&event.usage==4&&!event.value&&!event.modifiers);
    assert(ss_input_event(&event)==1&&event.attachment==2&&event.usage==0xe0&&!event.value);
    assert(ss_input_event(&event)==1&&event.attachment==4&&event.value);
    /* Removing the last keyboard leaves the mouse usable. Removing the
     * mouse with a button held delivers its release before disconnect. */
    input.value=0;assert(os_usb_service_input(0,&input)==1);
    assert(os_usb_service_input(0,NULL)==1);
    second.value=0;assert(os_usb_service_input(1,&second)==1&&os_usb_service_input(1,NULL)==1);
    os_usb_service_disconnected(OS_USB_KEYBOARD);
    assert(ss_input_event(&event)==1&&event.attachment==4&&!event.value);
    assert(ss_input_event(&event)==1&&event.attachment==3&&!event.value);
    assert(ss_input_event(&event)==0);
    struct ss_input_event mouse={.kind=SS_INPUT_POINTER,.attachment=5,.x=2};
    assert(os_usb_service_input(2,&mouse)==1);
    assert(ss_input_event(&event)==1&&event.kind==SS_INPUT_POINTER&&event.x==2);
    mouse.x=0;mouse.usage=mouse.value=mouse.buttons=1;
    assert(os_usb_service_input(2,&mouse)==1&&ss_input_event(&event)==1&&event.buttons==1);
    mouse.usage=mouse.value=0;mouse.x=2;assert(os_usb_service_input(2,&mouse)==1);
    mouse.usage=1;mouse.x=mouse.buttons=0;assert(os_usb_service_input(2,&mouse)==1);
    assert(os_usb_service_input(2,NULL)==1);
    os_usb_service_disconnected(OS_USB_MOUSE);
    assert(ss_input_event(&event)==1&&event.attachment==5&&event.usage==1&&!event.buttons&&!event.value);
    assert(ss_input_event(&event)==-1);
    os_usb_service_connected(OS_USB_KEYBOARD);
    input.attachment=6;input.value=1;
    /* Overflow preserves queued input and accepts later input after space opens. */
    for(unsigned i=0;i<EVENTS;++i){
        input.sequence=i+1;
        assert(os_usb_service_input(0,&input)==1);
    }
    input.sequence=EVENTS+1;
    assert(os_usb_service_input(0,&input)==1);
    assert(ss_input_dropped(&dropped)==1&&dropped==1);
    assert(ss_input_event(&event)==1&&event.sequence==1);
    input.sequence=EVENTS+2;
    assert(os_usb_service_input(0,&input)==1);
    for(unsigned i=1;i<EVENTS;++i)assert(ss_input_event(&event)==1&&event.sequence==i+1);
    assert(ss_input_event(&event)==1&&event.sequence==EVENTS+2);
    assert(ss_input_event(&event)==0);

    /* The camera's modes and the selection: none attached; a selection kept before the catalog; then a published
     * catalog (YUYV 640x480 at 30, MJPEG 1920x1080 at 30 and 15, YUYV 1920x1080 at 5) listed largest first, the
     * largest chosen at its highest rate, an exact mode, a size with fps 0, and no match, which keeps the last. */
    {
        struct ss_usb_camera_mode list[4],chosen,want={0};
        assert(ss_usb_camera_modes(list,4)==SS_USB_NO_DEVICE);
        want=(struct ss_usb_camera_mode){SS_USB_FRAME_YUYV,320,240,0};
        assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.width==320);
        struct ss_usb_camera_mode applied;os_usb_service_camera_want(&applied);
        assert(applied.format==SS_USB_FRAME_YUYV&&applied.width==320&&applied.height==240&&!applied.fps_max);
        static struct sunstone_uvc_catalog c;
        c.modes=3;
        c.mode[0]=(struct sunstone_uvc_mode){SUNSTONE_UVC_YUYV,1,1,1,640,480,333333,614400};
        c.mode[1]=(struct sunstone_uvc_mode){SUNSTONE_UVC_MJPEG,2,1,1,1920,1080,333333,4147200};
        c.mode[2]=(struct sunstone_uvc_mode){SUNSTONE_UVC_YUYV,1,2,1,1920,1080,2000000,4147200};
        c.intervals[0].count=1;c.discrete[0]=333333;
        c.intervals[1].offset=1;c.intervals[1].count=2;c.discrete[1]=333333;c.discrete[2]=666666;
        c.intervals[2].offset=3;c.intervals[2].count=1;c.discrete[3]=2000000;
        os_usb_service_camera_catalog(&c);
        /* The catalog can survive the host that published it. */
        host_failed=1;
        assert(ss_usb_camera_modes(list,2)==SS_USB_HOST_FAILED);
        host_failed=0;
        assert(ss_usb_camera_modes(list,2)==3);
        assert(list[0].format==SS_USB_FRAME_MJPEG&&list[0].width==1920&&list[0].fps_max==30);
        assert(list[1].format==SS_USB_FRAME_YUYV&&list[1].width==1920&&list[1].fps_max==5);
        assert(ss_usb_camera_modes(list,4)==3&&list[2].width==640&&list[2].fps_max==30);
        want=(struct ss_usb_camera_mode){0};
        assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.format==SS_USB_FRAME_MJPEG&&chosen.width==1920&&
               chosen.height==1080&&chosen.fps_max==30);
        want=(struct ss_usb_camera_mode){SS_USB_FRAME_MJPEG,1920,1080,15};
        assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.fps_max==15);
        want=(struct ss_usb_camera_mode){SS_USB_FRAME_YUYV,1920,1080,0};
        assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.fps_max==5);
        want=(struct ss_usb_camera_mode){SS_USB_FRAME_YUYV,1280,720,0};
        assert(ss_usb_camera_select(&want,&chosen)==-1);
        os_usb_service_camera_want(&applied);
        assert(applied.format==SS_USB_FRAME_YUYV&&applied.width==1920&&applied.height==1080);
        /* The second camera keeps both high rates through descriptor reuse and reconnect. */
        static struct sunstone_uvc_catalog fast={.modes=1,
            .mode={{SUNSTONE_UVC_MJPEG,1,1,1,1280,720,83333,1843200}},
            .intervals={{.count=2}},.discrete={83333,111111}};
        c.next=&fast;
        assert(os_usb_service_camera_catalog(&c));
        fast.discrete[1]=333333;
        assert(ss_usb_camera_modes(list,3)==4&&list[2].fps_max==120);
        want=(struct ss_usb_camera_mode){.fps_max=90};
        assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.width==1280&&chosen.fps_max==90);
        want.fps_max=100;assert(ss_usb_camera_select(&want,&chosen)==-1);
        want.fps_max=120;assert(ss_usb_camera_select(&want,&chosen)==1&&chosen.fps_max==120);
        os_usb_service_camera_catalog(NULL);assert(ss_usb_camera_modes(list,4)==SS_USB_NO_DEVICE);
        want.fps_max=90;assert(ss_usb_camera_select(&want,&chosen)==1);
        fast.discrete[1]=111111;assert(os_usb_service_camera_catalog(&c));
        os_usb_service_camera_want(&applied);
        struct sunstone_uvc_mode selected;
        assert(sunstone_uvc_choose(&c,0,0,0,applied.fps_max,&selected)==&fast&&selected.interval==111111);
        assert(os_usb_service_camera_catalog(NULL));
    }
    stop=1;assert(ss_usb_camera_open(6)==-1&&!camera_views);stop=0;
    assert(ss_usb_camera_open(0)==-1&&ss_usb_camera_open(UINT32_MAX)==-1);
    refuse_camera_state=1;assert(ss_usb_camera_open(6)==-1&&camera_rollbacks==1);
    assert(!camera_views&&!camera_states);refuse_camera_state=0;
    assert(ss_usb_camera_open(6)==1&&ss_usb_camera_open(6)==1&&ss_usb_camera_open(5)==-1);
    os_usb_service_connected(OS_USB_CAMERA);
    atomic_uint *client_states=camera_states;
    atomic_store(&client_states[0],3);
    os_usb_service_dispatch();
    assert(camera_releases==0);
    const struct sunstone_camera_span slice={(void *)bytes,3};
    const struct ss_usb_camera_frame frame={.token=1,.generation=1,.sequence=2,.slices=&slice,.slice_count=1,.bytes=3};
    struct ss_usb_camera_frame camera;
    assert(os_usb_service_frame(&frame)==1);assert(ss_usb_camera_acquire(&camera)==1);
    assert(camera.slices==&slice&&camera.slices[0].data==(void *)bytes);
    os_usb_service_dispatch();
    assert(camera_releases==0);
    assert(ss_usb_camera_release(camera.token)==1);
    os_usb_service_dispatch();
    assert(camera_releases==1);
    atomic_store(&client_states[0],3);
    os_usb_service_dispatch();
    assert(camera_releases==1);
    struct ss_usb_camera_frame queued=frame;
    for(unsigned i=0;i<6;++i){
        queued.token=i+2;queued.sequence=i+3;
        assert(os_usb_service_frame(&queued)==1);
        assert(ss_usb_camera_acquire(&camera)==1&&camera.token==queued.token);
    }
    queued.token=8;assert(os_usb_service_frame(&queued)==0);
    assert(ss_usb_camera_release(1)==-1);
    os_usb_service_disconnected(OS_USB_CAMERA);
    os_usb_service_dispatch();assert(camera_releases==1);
    for(unsigned i=0;i<6;++i)assert(ss_usb_camera_release(i+2)==1);
    os_usb_service_dispatch();assert(camera_releases==7);

    /* A slot released early takes a newer frame than one still waiting: the older frame comes first. */
    os_usb_service_connected(OS_USB_CAMERA);
    queued.token=8;assert(os_usb_service_frame(&queued)==1);
    queued.token=9;assert(os_usb_service_frame(&queued)==1);
    assert(ss_usb_camera_acquire(&camera)==1&&camera.token==8&&ss_usb_camera_release(8)==1);
    os_usb_service_dispatch();
    queued.token=10;assert(os_usb_service_frame(&queued)==1);
    for(unsigned token=9;token<=10;++token)
        assert(ss_usb_camera_acquire(&camera)==1&&camera.token==token&&ss_usb_camera_release(token)==1);
    assert(ss_usb_camera_acquire(&camera)==0);
    os_usb_service_dispatch();assert(camera_releases==10);camera_releases=7;
    queued.token=11;

    microphone();

    /* Retirement drains an owner lease even if the app changed its shared state. */
    os_usb_service_connected(OS_USB_CAMERA);
    assert(os_usb_service_frame(&queued)==1);
    atomic_store(&client_states[0],0);

    /* Application exit retains receive memory while zero-copy TX borrows it. */
    value.token=11;assert(os_usb_service_serial(&value)==1);assert(ss_usb_serial_acquire(&out)==1);
    assert(ss_usb_serial_write_to(4,16,out.data,out.bytes)==1);os_usb_service_dispatch();
    assert(ss_usb_serial_configure_on(4,11,&line)==1);
    /* The device may take this write never, and its caller asks for nothing more: the finish itself cancels it. */
    const unsigned cancels_before=write_cancels;
    os_usb_service_retire();os_usb_service_dispatch();assert(!os_usb_service_idle()&&serial_releases==4);
    assert(write_cancels==cancels_before+1);
    /* A failed host never publishes its drain; it is contained, so the finish counts it idle even with this transmit. */
    host_failed=1;assert(os_usb_service_idle());host_failed=0;assert(!os_usb_service_idle());
    assert(configurations==3&&ss_usb_serial_config_result(11)==-1);
    /* Controller stop proof lets the host retire an aborted transmit. */
    os_usb_service_stopped();int before_dispatch=changes;os_usb_service_dispatch();
    assert(os_usb_service_idle()&&serial_releases==5&&camera_releases==8);
    assert(changes==before_dispatch+1);
    os_usb_service_dispatch();assert(changes==before_dispatch+1);
    /* A camera disconnect retires only the camera leases; the serial array is larger, so its bound must not index them. */
    os_usb_service_disconnected(OS_USB_CAMERA|OS_USB_SERIAL);
    assert(ss_usb_serial_write_result(16,&actual)==-1&&actual==0);
    free(camera_views);free(camera_states);return 0;
}
