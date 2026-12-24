/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_USB_NET_H
#define SUNSTONE_OS_USB_NET_H
#include "sunstone_usb_transport.h"
#include "FreeRTOS.h"
#include "task.h"

struct net;
TaskHandle_t os_usb_net_owner(void);
/* The USB owner runs both ECM and the shared socket queue. */
int os_usb_net_open(void);
uint64_t os_usb_net_attachment(void);
uint64_t os_usb_net_poll(struct sunstone_usb_transport *);
void os_usb_net_stop(void);
uint64_t os_usb_net_calls(struct net *,int live);
#endif
