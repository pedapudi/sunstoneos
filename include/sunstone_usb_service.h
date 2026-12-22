#ifndef SUNSTONE_USB_SERVICE_H
#define SUNSTONE_USB_SERVICE_H
#include "sunstone_app.h"
/* Single OS owner and single application consumer. Optional enter/leave admit
 * direct caller writes under the controller execution gate. Other callbacks
 * execute from os_usb_service_dispatch(). */
struct os_usb_service_ops {
    void (*wake)(void *context);
    void (*release)(void *context, unsigned device, uint64_t token);
    int (*write)(void *context, uint64_t sequence, const void *data, size_t bytes);
    int (*configure)(void *context, const struct ss_usb_serial_line *line);
    int (*configured)(void *context);
    void (*changed)(void *context);
    int (*enter)(void *context);
    void (*leave)(void *context);
    int (*control)(void *context, unsigned lines); /* As configure, for ss_usb_serial_control; configured reports both. */
    int (*serial_depth)(void *context, unsigned retained);
    void (*cancel)(void *context, unsigned config); /* Cancel the pending write (0) or configure/control request (1). */
};
/* Owner only. Register the zeroed array once before the first connection.
 * The native owner retains it through shutdown. Applications receive copies. */
void os_usb_service_serial_ports(struct ss_usb_serial_identity *ports);
void os_usb_service_serial_identity(unsigned port,const struct ss_usb_serial_identity *identity);
/* Resolve at submission so a reused slot cannot inherit a queued request. */
unsigned os_usb_service_serial_port(unsigned config);
void os_usb_service_init(const struct os_usb_service_ops *ops, void *context);
/* The USB host's device classes, as bits: the masks of os_usb_service_connected and os_usb_service_disconnected, and
 * the device of the release callback. */
enum { OS_USB_STORAGE = 1u << 0, OS_USB_KEYBOARD = 1u << 1, OS_USB_MOUSE = 1u << 2, OS_USB_SERIAL = 1u << 3,
       OS_USB_CAMERA = 1u << 4 };
void os_usb_service_connected(unsigned devices);
/* The classes with a device attached now (OS_USB_* bits); any task. */
unsigned os_usb_service_attached(void);
/* A class call's answer when its device is not attached: SS_USB_HOST_FAILED once the host has failed, otherwise
 * SS_USB_NO_DEVICE. */
int os_usb_service_no_device(void);
void os_usb_service_disconnected(unsigned devices);
void os_usb_service_dispatch(void);
/* Application exit refuses new acquisitions and releases held leases after
 * pending transmit completion. The owner still owns controller drain. */
void os_usb_service_retire(void);
/* Owner only, after controller DMA has stopped; completes aborted metadata
 * so dispatch can release receive leases borrowed by a pending transmit. */
void os_usb_service_stopped(void);
int os_usb_service_idle(void);
/* What keeps the service from idle, for the return's failure record: bits 1:0 the write state, 3:2 the control
 * request state, 4 a serial lease held, 5 a camera lease held. */
unsigned os_usb_service_busy(void);
int os_usb_service_input(const struct ss_input_event *event);
int os_usb_service_serial(const struct ss_usb_serial_buffer *buffer);
int os_usb_service_camera_pin(uint64_t token,struct ss_usb_camera_frame *frame);
void os_usb_service_camera_unpin(uint64_t token);
unsigned os_usb_service_camera_depth(void);
/* The application's selection (ss_usb_camera_select) as a mode whose zero fields mean any; all zero without one. */
void os_usb_service_camera_want(struct ss_usb_camera_mode *want);
/* The host owner publishes the attached camera's catalog (NULL clears it) for ss_usb_camera_modes and select. */
struct sunstone_uvc_catalog;
void os_usb_service_camera_catalog(const struct sunstone_uvc_catalog *catalog);
int os_usb_service_frame(const struct ss_usb_camera_frame *frame);
void os_usb_service_write_complete(uint64_t sequence, int status, size_t actual);
#endif
