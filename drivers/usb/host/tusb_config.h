/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_USB2_HOST_TUSB_CONFIG_H
#define SUNSTONE_USB2_HOST_TUSB_CONFIG_H
#define CFG_TUSB_MCU OPT_MCU_NONE
/* The actual FreeRTOS host task is the sole stack caller/producer. No USB ISR
 * or second task accesses this stack; its queue therefore needs no OS lock. */
#define CFG_TUSB_OS OPT_OS_NONE
#define CFG_TUSB_DEBUG 0
#define CFG_TUSB_RHPORT0_MODE (OPT_MODE_HOST | OPT_MODE_HIGH_SPEED)
#define CFG_TUH_ENABLED 1
#define CFG_TUD_ENABLED 0
#if SUNSTONE_USB_HOST_GENERIC
#include "a733_xhci.h"
/* One TinyUSB device and hub state per xHCI device record. */
#define CFG_TUH_DEVICE_MAX A733_XHCI_DEVICES
#define CFG_TUH_HUB A733_XHCI_DEVICES
#else
#define CFG_TUH_DEVICE_MAX 6
/* Two hub tiers: the root-port hub and one USB2 hub below it. */
#define CFG_TUH_HUB 2
#endif
#define CFG_TUH_MSC 1
#ifndef SUNSTONE_USB_HOST_GENERIC
#define SUNSTONE_USB_HOST_GENERIC 0
#endif
#define CFG_TUH_HID (SUNSTONE_USB_HOST_GENERIC ? 8 : 1)
#define CFG_TUH_CDC (SUNSTONE_USB_HOST_GENERIC ? A733_XHCI_DEVICES : 0) /* SS_USB_SERIAL_PORTS */
#define CFG_TUH_CDC_FTDI SUNSTONE_USB_HOST_GENERIC
#define CFG_TUH_CDC_CP210X SUNSTONE_USB_HOST_GENERIC
#define CFG_TUH_CDC_CH34X SUNSTONE_USB_HOST_GENERIC
#define CFG_TUH_CDC_PL2303 SUNSTONE_USB_HOST_GENERIC
#define CFG_TUH_API_EDPT_XFER SUNSTONE_USB_HOST_GENERIC
#define CFG_TUH_HID_EPIN_BUFSIZE 64
#define CFG_TUH_HID_EPOUT_BUFSIZE 64
#define CFG_TUH_HID_SET_PROTOCOL_ON_ENUM (!SUNSTONE_USB_HOST_GENERIC)
/* The USB Audio Class host is linked only into images that also build the
 * pinned class/audio/audio_host.c and define SUNSTONE_USB_HOST_AUDIO=1. */
#ifndef SUNSTONE_USB_HOST_AUDIO
#define SUNSTONE_USB_HOST_AUDIO 0
#endif
/* The fixed host and the OS's generic host own every control producer.
 * Their requests carry completions so the owner never pumps another event
 * while dispatching one. Standalone generic and audio hosts keep sync calls. */
#if !SUNSTONE_USB_HOST_AUDIO && (!SUNSTONE_USB_HOST_GENERIC || defined(SUNSTONE_USB_APP_ALIAS))
#define SUNSTONE_USB_HOST_ASYNC_ONLY 1
#else
#define SUNSTONE_USB_HOST_ASYNC_ONLY 0
#endif
#if !SUNSTONE_USB_HOST_AUDIO
#include "sunstone_stack_callbacks.h"
#define USBH_STACK_BIND(slot, callback) SS_STACK_BIND(tinyusb_host.slot, callback)
#define USBH_STACK_CALL(slot, callback) SS_STACK_CALL(tinyusb_host.slot, callback)
#else
#define USBH_STACK_BIND(slot, callback) (callback)
#define USBH_STACK_CALL(slot, callback) (callback)
#endif
#define CFG_TUH_AUDIO SUNSTONE_USB_HOST_AUDIO
#define CFG_TUH_AUDIO_PROTOCOLS TUH_AUDIO_PROTOCOL_UAC1
#define CFG_TUH_AUDIO_EPIN_BUFSIZE 512
#define CFG_TUH_AUDIO_STREAM_BUFSIZE 4096
#define CFG_TUH_ENUMERATION_BUFSIZE (SUNSTONE_USB_HOST_GENERIC ? 4096 : 256)
/* USB 2.0 section 11.23.2.1: seven fixed bytes and two bitmaps for
 * bNbrPorts (eight bits) plus the hub bit. */
#define CFG_TUH_HUB_BUFSIZE (7u+2u*(UINT8_MAX/8u+1u))
#define CFG_TUH_TASK_QUEUE_SZ 8
#define CFG_TUH_TASK_EVENTS_PER_RUN 2
/* TinyUSB's own bound on a control request that has no caller timeout (enumeration, class setup): USB_CTRL_GET_TIMEOUT
 * and USB_CTRL_SET_TIMEOUT in Linux include/linux/usb.h. On expiry it cancels that request only (hcd_edpt_abort_xfer);
 * an application bounds its own requests with ss_usb_serial_config_cancel. */
#define CFG_TUH_CONTROL_TIMEOUT_MS 5000
#define CFG_TUH_MEM_ALIGN __attribute__((aligned(64)))
#define CFG_TUH_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN __attribute__((aligned(64)))
#endif
