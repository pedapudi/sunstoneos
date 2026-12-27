/* SPDX-License-Identifier: GPL-2.0-only */
#include "sunstone_uvc_camera.h"
#include "usb-uvc-c270.h"
#include <assert.h>
#include <stdio.h>

static unsigned released;
static int assembly_clock(uint64_t *value){*value=987;return 1;}
static void release_payload(void *context,void *lease)
{
    void **expected=context;
    assert(released<2&&lease==expected[released]);
    ++released;
}
int main(void)
{
    struct sunstone_uvc_catalog catalog;
    assert(sunstone_uvc_descriptors(&catalog,c270_descriptors,sizeof(c270_descriptors))==0);
    struct sunstone_camera_mode mode;
    const struct sunstone_uvc_mode *m=&catalog.mode[19];
    assert(sunstone_uvc_camera_mode(m,&mode)==1&&mode.format==SUNSTONE_CAMERA_MJPEG);
    assert(mode.interval_num==m->interval&&mode.interval_den==10000000);

    uint8_t first[]={2,0,0xff,0xd8},last[]={2,2,0xff,0xd9};
    void *leases[]={first,last};
    struct sunstone_uvc stream;
    struct sunstone_uvc_frame storage;
    const struct sunstone_uvc_ops ops={.release=release_payload,.context=leases,.now_us=assembly_clock};
    assert(sunstone_uvc_init(&stream,&ops,7,4096,&storage,1)==0);
    stream.sequence=UINT64_C(0x100000000);
    stream.no_slot_drops=3;
    assert(sunstone_uvc_payload(&stream,7,first,sizeof(first),first,0)==0);
    assert(sunstone_uvc_payload(&stream,7,last,sizeof(last),last,0)==0);
    const struct sunstone_uvc_frame *native=sunstone_uvc_acquire(&stream);
    struct sunstone_camera_frame frame;
    assert(sunstone_uvc_camera_view(native,m,42,&frame)==1&&frame.token==42);
    assert(frame.span_count==2&&frame.spans[0].data==first+2&&frame.spans[1].data==last+2);
    assert(frame.spans==native->slice&&frame.bytes[0]==4&&!frame.plane[0]);
    assert(frame.sequence==UINT64_C(0x100000001)&&frame.completed_us==987&&frame.dropped==3);
    sunstone_uvc_disconnect(&stream);
    assert(sunstone_uvc_release_ticket(&stream,native,6,frame.sequence)<0);
    assert(!released&&frame.spans[0].data[0]==0xff);
    assert(!sunstone_uvc_release_ticket(&stream,native,7,frame.sequence)&&released==2);
    puts("PASS shared camera mode, original spans and transfer leases through detach");
}
