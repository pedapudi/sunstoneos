/* Camera capture: open the board's first camera connector through the OS camera service (include/sunstone_csi_camera.h),
 * find the 640x480 mode in the camera contract's inventory (include/sunstone_camera.h), start it, take eight frames and
 * release each, stop and close. The report holds each frame's sequence, plane sizes, arrival time and a checksum of both
 * planes, with the service's record; the host decodes it by its layout. Every call goes through the contract's
 * operations, as a USB camera's would. */
#include "sunstone_app.h"
#include "sunstone_csi_camera.h"
#include "sunstone_stack_callbacks.h"

void camera_capture_main(void);
void camera_capture_init(void);

#define CONNECTOR 0u
#define FRAMES 8u
/* Bounds on the service, chosen far above what the work takes so that only a stall ends them: the sensor's power-up
 * waits are 26 ms and its configuration a few hundred SCCB writes of about 100 us each at 400 kHz, so 2 s for start;
 * one frame at the mode's 30 frames/s takes 33 ms, so 1 s for each frame. */
#define START_US 2000000u
#define FRAME_US 1000000u
struct frame_record {
    int32_t status, release_status;
    uint32_t width, height, bytes[2], stride[2], checksum;
    uint64_t sequence, ticks;
};
struct report {
    uint64_t magic;            /* "CAMERA_C" */
    int32_t open_status, start_status, stop_status, close_status;
    uint32_t modes;
    struct sunstone_camera_mode mode;
    struct frame_record frame[FRAMES];
    struct ss_csi_camera_info info;
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

static uint64_t now_us(void){return ss_counter_ticks()/24u;}
/* FNV-1a over both planes, which the host can recompute from a dump of the same frame. */
static uint32_t checksum(const struct sunstone_camera_frame *f)
{
    uint32_t h=2166136261u;
    for(unsigned p=0;p<2;++p)
        for(size_t i=0;i<f->bytes[p];++i)h=(h^f->plane[p][i])*16777619u;
    return h;
}

void camera_capture_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(3000000);
}
void camera_capture_main(void)
{
    report.magic=UINT64_C(0x435f4152454d4143);
    struct sunstone_camera camera;
    report.open_status=ss_csi_camera_open(CONNECTOR,&camera);
    if(report.open_status==1){
        const struct sunstone_camera_ops *ops=camera.ops;
        struct sunstone_camera_mode m;
        while(SS_STACK_CALL(sunstone_camera.enumerate,ops->enumerate)(camera.context,report.modes,&m)==1){
            if(m.width==640&&m.height==480)report.mode=m;
            ++report.modes;
        }
        const uint64_t t0=ss_counter_ticks();
        report.start_status=report.mode.width?
            SS_STACK_CALL(sunstone_camera.start,ops->start)(camera.context,&report.mode,now_us()+START_US):-1;
        ss_progress();
        for(unsigned i=0;i<FRAMES&&report.start_status==1;++i){
            struct frame_record *r=&report.frame[i];
            struct sunstone_camera_frame f;
            r->status=SS_STACK_CALL(sunstone_camera.next,ops->next)(camera.context,&f,now_us()+FRAME_US);
            r->ticks=ss_counter_ticks()-t0;
            if(r->status!=1)break;
            r->width=report.mode.width;r->height=report.mode.height;r->sequence=f.sequence;
            r->bytes[0]=(uint32_t)f.bytes[0];r->bytes[1]=(uint32_t)f.bytes[1];r->stride[0]=f.stride[0];r->stride[1]=f.stride[1];
            r->checksum=checksum(&f);
            r->release_status=SS_STACK_CALL(sunstone_camera.release,ops->release)(camera.context,f.token,now_us()+FRAME_US);
            ss_progress();
        }
        if(report.start_status==1)
            report.stop_status=SS_STACK_CALL(sunstone_camera.stop,ops->stop)(camera.context,now_us()+START_US);
    }
    (void)ss_csi_camera_info(&report.info);
    report.close_status=ss_csi_camera_close();
    int ok=report.open_status==1&&report.start_status==1&&report.stop_status==1&&report.close_status==1;
    for(unsigned i=0;i<FRAMES;++i)ok=ok&&report.frame[i].status==1&&report.frame[i].release_status==1;
    if(!ok)ss_fail_value(0xca01,report.info.fault|report.info.fault_detail<<8);
    ss_finish(&report,sizeof(report));
}
