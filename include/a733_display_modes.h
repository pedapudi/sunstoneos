#ifndef SUNSTONE_A733_DISPLAY_MODES_H
#define SUNSTONE_A733_DISPLAY_MODES_H
#include "sunstone_display.h"
#include "a733_dsi_video.h"
/* No clock selection occurs here. These exact transport rates must already
 * be authorized by the existing clock/rail/profile owners. */
static inline struct sunstone_display_mode a733_dsi_pixel_mode(const struct a733_dsi_video_timing *t)
{
    return (struct sunstone_display_mode){t->pixel_hz,t->width,t->height,t->hfront,t->hsync,
        t->hback,t->vfront,t->vsync,t->vback,0};
}
static inline int a733_dsi_timing_from_mode(const struct sunstone_display_mode *m,
    uint32_t hs,uint32_t ls,unsigned lanes,enum a733_dsi_video_format format,
    enum a733_dsi_video_mode video,struct a733_dsi_video_timing *out)
{
    if(!out||!sunstone_display_mode_valid(m)||(m->flags&~SUNSTONE_MODE_PREFERRED))return 0;
    *out=(struct a733_dsi_video_timing){m->pixel_hz,hs,ls,m->width,m->height,m->hsync,
        m->hback,m->hfront,m->vsync,m->vback,m->vfront,lanes,format,video};return 1;
}
/* Both TV paths use progressive, positive-sync CTA timings at 74.25
 * or 148.5 MHz. The connector must separately confirm sink support. */
static inline int a733_tv_mode_valid(const struct sunstone_display_mode *m)
{
    switch(sunstone_display_cta_vic(m)){
    case 4: case 19:                         /* 720p60/50 */
    case 16: case 31: case 32: case 33: case 34: /* 1080p60/50/24/25/30 */
        return 1;
    default:return 0;
    }
}
enum sunstone_display_mode_status a733_dp_mode_valid(const struct sunstone_display_mode *);
enum sunstone_display_mode_status a733_dsi_panel_timing(const struct sunstone_display_port *,
    const struct sunstone_display_mode *,uint32_t hs,uint32_t ls,struct a733_dsi_video_timing *);
#endif
