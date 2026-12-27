/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_UVC_CAMERA_H
#define SUNSTONE_UVC_CAMERA_H
#include "sunstone_usb_uvc.h"
int sunstone_uvc_camera_mode(const struct sunstone_uvc_mode *,struct sunstone_camera_mode *);
int sunstone_uvc_camera_view(const struct sunstone_uvc_frame *,
    const struct sunstone_uvc_mode *,uint64_t,struct sunstone_camera_frame *);
#endif
