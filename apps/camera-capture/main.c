/* Camera capture: open the board's first camera connector through the OS camera service (include/sunstone_csi_camera.h),
 * find the 640x480 mode in the camera contract's inventory (include/sunstone_camera.h), start it, report eight frames and
 * release each, stop and close. The report holds each frame's sequence, plane sizes, arrival time and a checksum of both
 * planes, with the service's record. A one-byte /input/exposure file also exercises live OV5647 controls. */
#include <stdlib.h>
#include <string.h>
#include "sunstone_app.h"
#include "sunstone_csi_camera.h"

void camera_capture_main(void);
void camera_capture_init(void);

#define CONNECTOR 0u
#define FRAMES 8u
#define WIDTH 640u
#define HEIGHT 480u
#define RAW10_BYTES (HEIGHT * WIDTH * 2u)
/* Bounds on the service, chosen far above what the work takes so that only a stall ends them: the sensor's power-up
 * waits are 26 ms and its configuration a few hundred SCCB writes of about 100 us each at 400 kHz, so 2 s for start;
 * one frame at the mode's 30 frames/s takes 33 ms, so 1 s for each frame. */
#define START_US 2000000u
#define FRAME_US 1000000u
struct frame_record {
    int32_t status, release_status;
    uint32_t width, height, bytes[2], stride[2], checksum;
    int32_t raw_mean_milli; /* -1 when unmetered */
    uint64_t sequence, ticks;
};
struct raw_range {
    uint16_t minimum, maximum;
    uint32_t saturated, darkest_sum, brightest_sum;
};
struct report {
    uint64_t magic;            /* "CAMERA_E" */
    int32_t open_status, start_status, stop_status, close_status;
    uint32_t modes;
    struct sunstone_camera_mode mode;
    struct frame_record frame[FRAMES];
    struct ss_csi_camera_info info;
    struct {
        int32_t read_status, set_status;
        struct ss_csi_exposure settings;
    } exposure[3];             /* after report entries 2, 5 and 8 */
    struct raw_range range[3]; /* same frames as exposure[] */
    /* Optional last frame, either SBGGR10 or half-size XRGB8888. */
    uint8_t pixels[];
};
const uint32_t ss_result_bytes = offsetof(struct report,pixels) + RAW10_BYTES;

static uint64_t capture_now_us(void){return ss_counter_ticks()/24u;}
/* FNV-1a over both planes, which the host can recompute from a dump of the same frame. */
static uint32_t checksum(const struct sunstone_camera_frame *f)
{
    uint32_t h=2166136261u;
    for(unsigned p=0;p<2;++p)
        for(size_t i=0;i<f->bytes[p];++i)h=(h^f->plane[p][i])*16777619u;
    return h;
}

/* Cover VGA with equal 80x80 tiles of complete Bayer cells. Compare sums
 * so a fraction of a raw code per sample is still visible near black. */
static struct raw_range meter_vga(const struct sunstone_camera_frame *f)
{
    enum { TILE=80 };
    struct raw_range r={.minimum=UINT16_MAX,.darkest_sum=UINT32_MAX};
    for(unsigned y=0;y<HEIGHT;y+=TILE){
        for(unsigned x=0;x<WIDTH;x+=TILE){
            uint32_t sum=0;
            for(unsigned row=y;row<y+TILE;++row){
                const uint8_t *p=f->plane[0]+((size_t)row)*f->stride[0]+2*x;
                for(unsigned i=0;i<TILE;++i,p+=2){
                    const uint16_t v=p[0]|(p[1]<<8);
                    if(v<r.minimum)r.minimum=v;
                    if(v>r.maximum)r.maximum=v;
                    r.saturated+=v==1023;
                    sum+=v;
                }
            }
            if(sum<r.darkest_sum)r.darkest_sum=sum;
            if(sum>r.brightest_sum)r.brightest_sum=sum;
        }
    }
    return r;
}

void camera_capture_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(3000000);
}
void camera_capture_main(void)
{
    uint64_t bytes;
    int directory;
    const int export_raw=ss_file_stat("/input/raw10",&bytes,&directory)==0&&!directory&&bytes==1;
    const int preview=!export_raw&&ss_file_stat("/input/xrgb",&bytes,&directory)==0&&!directory&&bytes==1;
    const int exposure=ss_file_stat("/input/exposure",&bytes,&directory)==0&&!directory&&bytes==1;
    /* ss_finish needs one contiguous result after close. Keep the borrowed frame only until release. */
    static struct report summary;
    struct report *report=(export_raw||preview)?malloc(ss_result_bytes):&summary;
    if(!report)ss_fail(1);
    memset(report,0,sizeof(*report));
    size_t used=offsetof(struct report,pixels);
    report->magic=UINT64_C(0x455f4152454d4143);
    struct sunstone_camera camera;
    report->open_status=ss_csi_camera_open(CONNECTOR,25000000u,&camera);
    if(report->open_status==1){
        const struct sunstone_camera_ops *ops=camera.ops;
        struct sunstone_camera_mode m;
        while(ops->enumerate(camera.context,report->modes,&m)==1){
            if(m.width==WIDTH&&m.height==HEIGHT)report->mode=m;
            ++report->modes;
        }
        const uint64_t t0=ss_counter_ticks();
        report->start_status=report->mode.width?
            ops->start(camera.context,&report->mode,capture_now_us()+START_US):-1;
        ss_progress();
        /* Match the eighth-frame automatic-start measurement in each state.
         * Return early buffers immediately, keeping only the last two or three. */
        static const unsigned sample[FRAMES]={7,8,14,15,16,22,23,24};
        unsigned received=0;
        for(unsigned i=0;i<FRAMES&&report->start_status==1;){
            struct frame_record *r=&report->frame[i];
            struct sunstone_camera_frame f;
            r->status=ops->next(camera.context,&f,capture_now_us()+FRAME_US);
            r->ticks=ss_counter_ticks()-t0;
            if(r->status!=1)break;
            if(exposure&&++received<sample[i]){
                r->release_status=ops->release(camera.context,f.token,capture_now_us()+FRAME_US);
                if(r->release_status!=1)break;
                r->release_status=0;
                ss_progress();
                continue;
            }
            r->width=report->mode.width;r->height=report->mode.height;r->sequence=f.sequence;
            r->bytes[0]=(uint32_t)f.bytes[0];r->bytes[1]=(uint32_t)f.bytes[1];r->stride[0]=f.stride[0];r->stride[1]=f.stride[1];
            r->checksum=checksum(&f);
            r->raw_mean_milli=exposure?ss_csi_raw_mean_milli(&report->mode,&f):-1;
            const int readback=exposure&&(i==1||i==4||i==7);
            if(readback&&r->raw_mean_milli>=0)report->range[i/3]=meter_vga(&f);
            if(export_raw&&i==FRAMES-1&&report->mode.format==SUNSTONE_CAMERA_SBGGR10&&
               f.stride[0]==2u*WIDTH&&f.bytes[0]==RAW10_BYTES){
                memcpy(report->pixels,f.plane[0],RAW10_BYTES);
                used+=RAW10_BYTES;
            }else if(preview&&i==FRAMES-1&&ss_csi_preview(&report->mode,&f,0,1023,report->pixels,RAW10_BYTES)==1){
                used+=WIDTH*HEIGHT;
            }
            r->release_status=ops->release(camera.context,f.token,capture_now_us()+FRAME_US);
            if(r->release_status!=1)break;
            if(readback){
                const unsigned k=i/3;
                const uint64_t until=capture_now_us()+FRAME_US;
                struct ss_csi_exposure *settings=&report->exposure[k].settings;
                int read=ss_csi_camera_get_exposure(settings,until);
                /* A VSYNC during the read gives the retry a fresh frame. */
                if(!read)read=ss_csi_camera_get_exposure(settings,until);
                report->exposure[k].read_status=read;
                if(read!=1)break;
                if(k<2){
                    report->exposure[k].set_status=ss_csi_camera_set_exposure(k?0:250,k?0:128,until);
                    if(report->exposure[k].set_status!=1)break;
                }
            }
            ++i;
            ss_progress();
        }
        if(report->start_status==1)
            report->stop_status=ops->stop(camera.context,capture_now_us()+START_US);
    }
    (void)ss_csi_camera_info(&report->info);
    report->close_status=ss_csi_camera_close();
    /* The report, also when a call failed: its statuses and the service's record say which step failed and why, where a
     * failure value holds 32 bits and the board loses it when the failure ends the boot. */
    ss_finish(report,used);
}
