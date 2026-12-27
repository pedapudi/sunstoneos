/* SPDX-License-Identifier: GPL-2.0-only */
#include "sunstone_uvc_camera.h"

int sunstone_uvc_camera_mode(const struct sunstone_uvc_mode *m,struct sunstone_camera_mode *out)
{
    if(!m || !out || !m->width || !m->height || !m->interval ||
       (m->format!=SUNSTONE_UVC_YUYV && m->format!=SUNSTONE_UVC_MJPEG))return -1;
    *out=(struct sunstone_camera_mode){m->width,m->height,
        m->format==SUNSTONE_UVC_YUYV?SUNSTONE_CAMERA_YUYV:SUNSTONE_CAMERA_MJPEG,
        m->interval,10000000};
    return 1;
}
int sunstone_uvc_camera_view(const struct sunstone_uvc_frame *f,
    const struct sunstone_uvc_mode *m,uint64_t token,struct sunstone_camera_frame *out)
{
    struct sunstone_camera_mode mode;
    if(!f || !out || !token || f->state!=2 || !f->slices ||
       f->slices>SUNSTONE_UVC_SLICES || sunstone_uvc_camera_mode(m,&mode)!=1)return -1;
    *out=(struct sunstone_camera_frame){.bytes={f->bytes,0},
        .stride={mode.format==SUNSTONE_CAMERA_YUYV?mode.width*2u:0,0},
        .spans=f->slice,.span_count=f->slices,.sequence=f->sequence,.token=token,
        .completed_us=f->completed_us,.dropped=f->no_slot_drops};
    return 1;
}
