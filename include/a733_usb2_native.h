/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef SUNSTONE_A733_USB2_NATIVE_H
#define SUNSTONE_A733_USB2_NATIVE_H
#include "a733_usb2_platform.h"
#include "a733_xhci.h"
#include "sunstone_usb_transport.h"
#include "sunstone_obs.h"
#include <stdatomic.h>
struct sunstone_uvc_catalog;
struct sunstone_uvc_negotiation;
struct sunstone_hid_event;
struct sunstone_uvc_frame;
struct sunstone_uvc_mode;
typedef void (*a733_usb2_input_emit)(void *,const struct sunstone_hid_event *);
struct a733_platform_locks;
#define A733_USB2_HID_REPORT_BYTES 64u
#if !SUNSTONE_USB_HOST_GENERIC
#define A733_USB2_HUBS 2u /* Hub states: the root-port hub and one hub below it. */
#endif
#define A733_USB2_AUDIO_ALTERNATES 4u
#define A733_USB2_AUDIO_BLOCK_BYTES 1024u
enum a733_usb2_device_kind { A733_USB2_DEVICE_NONE,A733_USB2_DEVICE_MSC,A733_USB2_DEVICE_HID,A733_USB2_DEVICE_HUB,
    A733_USB2_DEVICE_DUAL,A733_USB2_DEVICE_AUDIO };
/* Raw completed interrupt input, not a desktop keyboard/mouse event. Zero or
 * short reports retain their actual lengths; no boot-report semantics inferred. */
struct a733_usb2_hid_report {
    uint64_t generation,sequence;
    uint32_t bytes;
    uint8_t address,interface,protocol,endpoint,speed,reserved[7];
    uint8_t data[A733_USB2_HID_REPORT_BYTES];
};
struct a733_usb2_hid {
    unsigned endpoint,packet,interval,subclass,protocol,descriptor_bytes;
    unsigned pending,complete,event_seen,event_bytes,requested;
    uint64_t deadline,sequence;
    uint8_t *pending_buffer;
    uint8_t descriptor[256],copied[A733_USB2_HID_REPORT_BYTES];
};
struct a733_usb2_ss {
    uint8_t ss_bos_prefix[5],ss_sel[6];unsigned ss_bos_bytes,ss_bos_seen,ss_ready,ss_control,ss_request;
    unsigned ss_u1,ss_u2,ss_burst[2];
    uint8_t ss_bos[256];
};
struct a733_usb2_generic_endpoint {
    uint8_t address,type,interval,interface,alternate;
    uint16_t packet;
};
struct a733_usb2_generic {
    unsigned ready,mounted,endpoints;
    uint32_t interfaces,alternates[32];
    uint8_t classes[32];
    uint16_t reports[32];
    struct a733_usb2_generic_endpoint *endpoint;
    unsigned halt_clears; /* CLEAR_FEATURE(ENDPOINT_HALT) requests the device accepted. */
};
struct a733_usb2_descriptor {
    struct ss_obs_writer observation;
    struct a733_usb2_ss ss;
    struct a733_usb2_generic generic;
    unsigned kind,device_probe,configuration_probe,string_bytes,string_id,string_language;
    uint8_t device_prefix[8],configuration_prefix[9];
};
/* record is the hub's xHCI device record index plus one. A bus-powered hub
 * draws its configuration current plus one unit load (100 mA) per port. */
struct a733_usb2_hub {
    unsigned present,record,bus_powered,max_power_ma;
    unsigned address,protocol,endpoint,packet,interval,ports,ttt,power_good_2ms;
    unsigned mark_pending,mark_address,configure_pending;
    unsigned device_power,local_power,alt_selected,powered_ports,selected_port,connected_ports;
    uint8_t descriptor_prefix[9],descriptor_bytes;
    uint8_t *port_bits; /* Status, powered and connected bitmaps, in that order. */
    unsigned status_deferred,status_requested,status_bytes;
    unsigned depth_set,hdr_latency,delay_ns,u1_disabled,u2_disabled;
    uint64_t power_good_deadline;
    uint8_t *status_buffer;
};
/* Copied PCM capture, not a decoded or resampled stream. Frames are whole
 * interleaved S16_LE samples in the order received. dropped counts service
 * intervals that delivered no data, overruns counts empty-ring reports and
 * overwritten counts frames replaced in the class FIFO before a read; all
 * three are totals since the stream started. */
struct a733_usb2_audio_block {
    uint64_t generation,sequence;
    uint32_t rate,frames,dropped,overruns,overwritten;
    uint8_t address,interface,endpoint,speed,channels,sample_bytes,reserved[2];
    uint8_t data[A733_USB2_AUDIO_BLOCK_BYTES];
};
/* One admitted USB Audio Class 1 capture alternate setting. */
struct a733_usb2_audio_alternate { unsigned interface,alternate,packet,interval; };
struct a733_usb2_audio {
    unsigned address,control_interface,streaming,endpoint,alternates;
    uint32_t features[8]; /* Feature Unit IDs of the Audio Control interface, one bit each. */
    struct a733_usb2_audio_alternate alternate[A733_USB2_AUDIO_ALTERNATES];
    unsigned stream,interface,packet,channels,starting,started;
    uint32_t rate;
    uint64_t start_deadline,sequence,written,read;
    uint8_t *pending_buffer;
    unsigned pending_bytes;
};
struct a733_usb2_native {
    struct a733_usb2_native *self;
    unsigned lost_line; /* The a733_xhci_tinyusb.c line of the first host-stack loss, for the owner's failure report. */
    /* An endpoint-0 completion the stack could not take, for the same report: bit 31 set, result (1:0), endpoint (5:2),
     * the device's generic class ready (6), its control stage (8:7), EP0 pending (11:9), the request's bRequest (19:12)
     * and wValue low byte (27:20). */
    uint32_t control_refused;
    unsigned attach_notices; /* Root ATTACH notices since start, for an application failure's host snapshot. */
    struct a733_platform_locks *locks;
    void *owner_task;
    /* Optional serialized caller submission. The owner enables this before
     * sharing the transport and holds it across each complete owner pass. */
    unsigned shared_execution;
    void *client_task;
    _Atomic(void *) execution_task;
    struct a733_usb2_platform platform;
    struct a733_usb2_platform_ops platform_ops;
    struct a733_xhci core;
    struct a733_xhci_ops core_ops;
    struct device_memory_pool *parent_pool,private_pool;
    struct device_memory_allocation private_record;
    struct device_memory_lease parent,memory;
    struct device_memory_extent backing;
    uint64_t last_now,read_deadline;
    enum a733_usb2_device_kind kind;
    struct a733_usb2_hid hid;
    struct a733_usb2_audio audio;
#if SUNSTONE_USB_HOST_GENERIC
    struct a733_usb2_hub *hubs;
    struct a733_usb2_descriptor *descriptors;
#else
    struct a733_usb2_hub hubs[A733_USB2_HUBS];
    struct a733_usb2_descriptor descriptors[A733_XHCI_DEVICES];
#endif
    /* Admission options set before the first poll. hub_tiers N (at most
     * A733_XHCI_HUB_TIERS) admits USB2 high-speed hubs nested down to tier N-1
     * below the root-port hub; bus_powered_hubs admits USB2 hubs
     * without local power within the upstream current budget; audio_capture
     * admits one USB Audio Class 1 capture device in images built with the
     * TinyUSB audio class. */
    unsigned hub_tiers,bus_powered_hubs,audio_capture,generic_host;
    struct sunstone_usb_transport transport;
    unsigned dual_leaf,msc_seen,hid_seen,audio_seen,msc_mounted,hid_mounted,audio_mounted,hid_address,msc_in,msc_out;
    unsigned initialized,core_started,stack_started,failed,address,mounted,
        read_pending,read_complete,read_failed;
    unsigned stop_phase;
    uint64_t stop_deadline;
    uint32_t blocks,block_bytes,bot_tag,bot_total,bot_received;
    unsigned msc_luns,read_lun;
    unsigned bot_phase,bot_opcode,bot_stage,bot_endpoint,bot_requested,bot_status;
    unsigned bot_recovery,bot_retried; /* One reset/retry per mounted READ10. */
    uint8_t *bot_buffer,*control_buffer;
    unsigned control_bytes,control_address,control_device;
    uint8_t control_setup[8];
    _Alignas(64) uint8_t sector[512];
};
/* Privileged boot constructor, EL1 before the scheduler. Reserve a permanent
 * NC parent through the actual shared allocator; initialize a private child
 * ledger within it. All mappings are identity and immutable; no stage2, alias,
 * remote master or other software owner may access the reservation. Parent
 * allocation/transition occurs before concurrency. Failure retains it.
 * Native admits only Normal NC DMA and Device MMIO, including complete xHCI,
 * DWC3, PHY and exact shared-register pages.
 */
int a733_usb2_native_init(struct a733_usb2_native *,const struct a733_usb2_platform_config *,
    struct a733_platform_locks *,void *owner_task,struct device_memory_pool *,
    struct a733_clock_leases *,struct a733_rail_leases *,struct a733_pmic *,
    struct a733_gpu_resource_manager *,struct a733_typec *);
/* Designated task, finite lifetime. One core event/state and a bounded TinyUSB
 * queue drain per poll. Type-C power shutdown runs on independent tasks.
 * READY means MSC enumeration/capacity or HID configuration completed; no data result is implied.
 */
enum a733_usb2_result a733_usb2_native_poll(struct a733_usb2_native *);
/* Enable from the designated owner before publishing the transport. Entry is
 * nonblocking: 1 acquired, 0 contended, -1 invalid context. All owner and client
 * controller calls then require entry; callbacks stay in the owner pass. */
int a733_usb2_native_share(struct a733_usb2_native *);
/* Owner gate held, before transport publication: admit one immutable EL1
 * client task identity. This API does not raise application privilege. */
int a733_usb2_native_client(struct a733_usb2_native *,void *task);
int a733_usb2_native_enter(struct a733_usb2_native *);
void a733_usb2_native_leave(struct a733_usb2_native *);
/* Metadata deadline, in the provider's microseconds. Call under execution
 * ownership; includes class timers and startup's noninterruptible status retry.
 * Zero means invalid. A deadline does not establish hardware completion. */
uint64_t a733_usb2_host_deadline(struct a733_usb2_native *);
int a733_usb2_host_work_pending(struct a733_usb2_native *);
/* Number of reported logical units. Capacity is zero for an unavailable unit
 * or a unit with a block size other than 512 bytes. Owner task only. */
unsigned a733_usb2_luns(struct a733_usb2_native *);
uint32_t a733_usb2_lun_sectors(struct a733_usb2_native *,unsigned lun);
/* Read one logical 512-byte sector. Driver-owned backing persists;
 * no caller address reaches DMA. Result copies only after successful READ10
 * data plus command status and a fresh live attachment observation. */
int a733_usb2_read_lun_sector(struct a733_usb2_native *,unsigned lun,uint32_t lba,uint64_t deadline);
/* Compatibility entry for LUN 0. */
int a733_usb2_read_sector(struct a733_usb2_native *,uint32_t lba,uint64_t deadline);
int a733_usb2_read_result(struct a733_usb2_native *,uint8_t out[512]);
/* Same actual owner task. One interrupt IN request at a time; caller storage
 * never reaches DMA. Result copies the exact completed raw bytes only after
 * a fresh live attachment/deadline check. No automatic rearm or report parser.
 * Removing a device ends its outstanding request without output: results
 * return-1 and the kind is NONE until a later attachment mounts. */
enum a733_usb2_device_kind a733_usb2_device_kind(struct a733_usb2_native *);
int a733_usb2_hid_receive(struct a733_usb2_native *,uint64_t deadline);
int a733_usb2_hid_result(struct a733_usb2_native *,struct a733_usb2_hid_report *);
/* Select the capture configuration with S16_LE samples at rate and channels,
 * open its isochronous endpoint and start the stream; completion must follow
 * by deadline. Returns1 when started, 0 when no such configuration exists. */
int a733_usb2_audio_start(struct a733_usb2_native *,uint32_t rate,unsigned channels,uint64_t deadline);
/* Copy the captured frames available now, at most one block, after a fresh
 * live attachment observation. Returns1 with frames, 0 with none, -1 failed. */
int a733_usb2_audio_read(struct a733_usb2_native *,struct a733_usb2_audio_block *);
const struct sunstone_uvc_mode *a733_usb2_camera_mode(struct a733_usb2_native *);
/* How far the camera got, for failure reports: 0 no video configuration accepted, 1 its UVC descriptors parsed, 2 the
 * device configured, 3 probe and commit under way, 4 streaming with no frame completed, 5 a frame completed, 6 failed
 * before streaming (negotiation, endpoint or stream start), 7 failed while streaming, 8 the requested mode is not in
 * the catalog or its negotiated frames do not fit the retained isochronous pages (nothing streams). */
unsigned a733_usb2_camera_stage(struct a733_usb2_native *);
int a733_usb2_camera_start(struct a733_usb2_native *);
int a733_usb2_camera_start_depth(struct a733_usb2_native *,unsigned retained);
/* Select a UVC format before starting. A requested format has no fallback
 * to another encoding; zero restores the default YUYV preference. */
int a733_usb2_camera_select_format(struct a733_usb2_native *,unsigned format);
/* An application's mode request, before starting: format 0 any, width and height 0 the largest picture, else that
 * exact size (sunstone_uvc_choose picks from the camera's catalog). It replaces the default VGA YUYV preference. 1
 * accepted, 0 refused (bad arguments, or a different request once the stream is starting). */
int a733_usb2_camera_request(struct a733_usb2_native *,unsigned format,unsigned width,unsigned height);
/* The attached camera's mode catalog once its descriptors are parsed, else NULL. */
const struct sunstone_uvc_catalog *a733_usb2_camera_catalog(struct a733_usb2_native *);
/* The probe/commit outcome (dwMaxVideoFrameSize in maximum, dwMaxPayloadTransferSize in payload) while streaming, or
 * after a negotiated mode was refused because its frames do not fit the retained pages; else NULL. */
const struct sunstone_uvc_negotiation *a733_usb2_camera_negotiation(struct a733_usb2_native *);
const struct sunstone_uvc_frame *a733_usb2_camera_acquire(struct a733_usb2_native *);
int a733_usb2_camera_release(struct a733_usb2_native *,const struct sunstone_uvc_frame *,uint64_t generation,uint64_t sequence);
void a733_usb2_set_input(struct a733_usb2_native *,a733_usb2_input_emit,void *);
int a733_usb2_generic_enable(struct a733_usb2_native *);
/* What enumeration found on one mounted device: its address and speed (1 full, 2 low, 3 high, 4 SuperSpeed), the device
 * descriptor TinyUSB kept, the class of interfaces 0-7 and the first six endpoints. */
struct a733_usb2_device_report {
    uint8_t address,speed,endpoints,interfaces;
    uint32_t interface_mask;
    uint8_t device[18],classes[8];
    struct { uint8_t address,type,interface,alternate; uint16_t packet; } endpoint[6];
};
/* 1 with the report of the device in slot `index` when the generic host mounted it, else 0. Call from the host owner. */
int a733_usb2_device_report(const struct a733_usb2_native *,unsigned index,struct a733_usb2_device_report *);
struct sunstone_usb_transport *a733_usb2_transport(struct a733_usb2_native *);
void a733_usb2_native_lost(struct a733_usb2_native *);
/* Original owner only. Halt closes native admission and proves controller DMA
 * stopped. Borrowed pages remain valid. After GIC quiescence and broker lease
 * retirement, stop restores local platform state. Both return 1/0/-1. */
int a733_usb2_native_halt(struct a733_usb2_native *,uint64_t deadline);
int a733_usb2_native_stop(struct a733_usb2_native *,uint64_t deadline);
/* Internal TinyUSB composition; singleton static stack, one task and one host.
 * These entry points also permit the actual HCD/MSC stack in the host fixture. */
int a733_usb2_host_bind(struct a733_usb2_native *);
int a733_usb2_host_poll(struct a733_usb2_native *);
void a733_usb2_host_notice(void *,const struct a733_xhci_notice *);
#endif
