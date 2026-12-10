#ifndef SUNSTONE_APP_H
#define SUNSTONE_APP_H
/* SunstoneOS application interface (docs/application-guide.md).
 *
 * An application is code linked into the OS image. Its registration names it
 * (add_sunstone_application in cmake/sunstone-application.cmake); its init
 * hook places its main task (ss_main_task); the session states its inputs,
 * outputs, devices and deadlines (tools/session.py). */
#include <stddef.h>
#include <stdint.h>
#include "gpu_queue.h"
#include "sunstone_npu_queue.h"
#include "sunstone_cpu_topology.h"
#include "sunstone_cpu_observation.h"
#include "sunstone_large.h"
#include "sunstone_storage.h"
#ifdef __cplusplus
#define SS_STATIC_ASSERT static_assert
#define SS_ALIGNAS alignas
#define SS_NORETURN [[noreturn]]
extern "C" {
#else
#define SS_STATIC_ASSERT _Static_assert
#define SS_ALIGNAS _Alignas
#define SS_NORETURN _Noreturn
#endif

/* Devices an application uses. USB0, the host channel, and the thermal
 * service are always present and have no bit. The NPU client is an OS service
 * that the image selects, not an application device. The radio station is in
 * every image; the session grants it with SS_DEVICE_RADIO and a radio
 * workload in the board prefix (1 with USB storage, 3 without). */
enum {
    SS_DEVICE_USB_STORAGE = 1u << 0,   /* USB2 host, mass-storage leaf */
    SS_DEVICE_USB_KEYBOARD = 1u << 1,  /* USB2 host, boot-protocol keyboard leaf */
    SS_DEVICE_AUDIO_I2S = 1u << 2,     /* I2S0 microphone capture */
    SS_DEVICE_AUDIO_HEADSET = 1u << 3, /* Bluetooth headset capture */
    SS_DEVICE_GPU = 1u << 4,
    SS_DEVICE_USB_MOUSE = 1u << 5,
    SS_DEVICE_USB_SERIAL = 1u << 6,
    SS_DEVICE_USB_CAMERA = 1u << 7,
    SS_DEVICE_RADIO = 1u << 8,         /* Wi-Fi station of the radio module */
    SS_DEVICE_USB_DEVICE = 1u << 9,    /* USB0 vendor device service */
    SS_DEVICE_G2D = 1u << 10,          /* G2D 2D engine, memory to memory */
    SS_DEVICE_VIDEO_DECODE = 1u << 11, /* Video decoder */
    SS_DEVICE_VIDEO_ENCODE = 1u << 12, /* Video encoder */
    SS_DEVICE_BLUETOOTH = 1u << 13,    /* Bluetooth controller of the radio module; needs SS_DEVICE_RADIO */
    SS_DEVICE_ALL = (1u << 14) - 1
};
enum {
    SS_ACCESS_READ = 1u << 0,      /* CPU read at the application's level */
    SS_ACCESS_WRITE = 1u << 1,     /* CPU write */
    SS_ACCESS_GPU_READ = 1u << 2,
    SS_ACCESS_GPU_WRITE = 1u << 3
};

/* Capture format, given to ss_capture_open. Samples are little-endian signed
 * integers, channels interleaved. min_frames..max_frames bounds the frames of
 * one capture: the session's capture length with I2S, the headset's segment
 * bound, or the replay window. */
struct ss_audio_format {
    uint32_t rate_hz;
    uint16_t channels, bits;
    uint32_t min_frames, max_frames;
};

/* What the admitted session granted the application. Immutable once the
 * main task starts. */
struct ss_span {
    void *base;
    size_t bytes;   /* INPUT: content length; WORK, OUTPUT: capacity */
};
/* struct ss_grant.npu_core when the session grants no NPU queue. */
#define SS_NPU_CORE_NONE 0xffffffffu
/* struct ss_grant.main_core when the main task may run on any of several cores (ss_main_task). */
#define SS_MAIN_CORE_ANY 0xffffffffu
struct ss_grant {
    uint32_t devices;               /* SS_DEVICE_* the session grants */
    uint32_t main_core;
    uint32_t worker_cores;          /* one bit per granted worker core */
    uint32_t region_count;
    const struct ss_span *regions;  /* the session's inputs, then its outputs, in run-description order */
    uint32_t capture_frames;        /* I2S: exact frames; headset: profile-derived maximum; 0 without capture */
    uint32_t npu_core;              /* the core whose task may use the NPU queue (SS_NPU_CORE_NONE without it): the main core on the
                                     * A55 cluster, else a worker core, on which the application creates its producer task */
    uint64_t finish_by_us;          /* counter microseconds; 0 when resident */
};

/* Optional fixed composition of two trusted GPU applications. The immutable
 * image defines ss_gpu_share to consent to one shared program and the owner's
 * GPU memory. The peer's task, named name, at priority (at most the main
 * task's) with a stack of stack_bytes (1024 to OS_GPU_PEER_STACK_BYTES, a
 * multiple of 16), receives a GPU-only grant on the first worker core of the
 * owner and runs in the owner's address space, so it reaches the memory the
 * owner's leases name (gpu_queue_context_join). Both applications can address
 * the shared map. They must use disjoint writes or synchronize access until
 * each accepted job's record has been collected. The owner controls
 * create/open/close/recover and final session completion. The peer entry
 * returns after its work; the OS drains its owed record before publishing
 * completion. No descriptor means one application as before. */
struct ss_gpu_share {
    const char *name;
    uint32_t priority, stack_bytes;
    void (*main)(const struct ss_grant *);
    const struct gpu_queue_program *program;
};
extern const struct ss_gpu_share ss_gpu_share;

/* Calls from application to OS. All are plain function calls into the image
 * and are safe at EL0 and EL1. They use mapped memory, atomics and OS
 * synchronization. Task notifications enter the RTOS through its existing
 * privilege-safe port. Device MMIO stays in the OS-owned EL1 tasks.
 * Applications are trusted code. Device calls enforce grants; they do not
 * isolate hostile application memory accesses. */
const struct ss_grant *ss_grant(void);
/* Large regions that the session lists (tools/session.py --large, sunstone_large.h), by their index in that list. */
/* Base of large region index once it is ready, else NULL; *bytes receives its capacity. */
void *ss_large_base(unsigned index, size_t *bytes);
int ss_large_status(unsigned index, struct ss_large_status *out);
/* Block until the region is ready or failed or timeout_us passes: 1 ready, -1 failed, 0 timeout. */
int ss_large_wait(unsigned index, uint64_t timeout_us);
/* Every task that the application creates, its main task and the tasks they create in turn, starts in the
 * application's address space with no call: a new task takes the space of the task that creates it. This call
 * puts a task in the space when other code created the task, for example a task of the OS; call it before the
 * task first runs. It changes nothing for a task already in the space. */
void ss_large_attach(void *task);
/* Memory while the application runs (docs/designs/application-memory-layout.md). ss_memory_acquire takes bytes, rounded up
 * to whole 2 MiB blocks, from the memory ledger, zeroes it and maps it in the application's tables with the CPU access
 * asked for: SS_MEMORY_READ, or SS_MEMORY_READ | SS_MEMORY_WRITE. *base receives its address, which is also its physical
 * address. The GPU bits make the memory a GPU queue lease (include/gpu_queue.h): SS_MEMORY_GPU_READ for a buffer the GPU
 * reads, SS_MEMORY_GPU_WRITE, without SS_MEMORY_WRITE, for one it writes and the CPU only reads. Memory with a GPU bit
 * lives until the session ends, because the GPU's map never changes after the queue is created. ss_memory_release gives
 * back other memory that ss_memory_acquire returned, at that address; the address faults at EL0 afterwards. An OS
 * service task does the work while the caller sleeps: setup and teardown calls, which take about as long as zeroing the
 * memory, not calls for a control loop. Both return SS_MEMORY_OK or a negative status. */
enum { SS_MEMORY_READ = 1, SS_MEMORY_WRITE = 2, SS_MEMORY_GPU_READ = 4, SS_MEMORY_GPU_WRITE = 8 };
enum ss_memory_status {
    SS_MEMORY_OK = 0,
    SS_MEMORY_INVALID = -1,      /* no bytes, more than the memory, or another access */
    SS_MEMORY_NO_SPACE = -2,     /* no free extent of the size */
    SS_MEMORY_NOT_OWNED = -3,    /* release of an address that ss_memory_acquire did not return */
    SS_MEMORY_FAILED = -4,       /* no application space, a session that is ending, or a refused table change */
    SS_MEMORY_BUSY = -5          /* release of memory with GPU access, which lives until the session ends */
};
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base);
int ss_memory_release(void *base);
/* 1 live with the granted devices ready, 0 not ready yet, -1 ended. */
int ss_live(void);
/* One atomic store: this application's supervision record. */
void ss_progress(void);
/* Read-only 24 MHz system counter; cached startup grants EL0 access. The
 * serialized read orders diagnostic timestamps around ordinary data loads. */
uint64_t ss_counter_ticks(void);
/* Load hint: 1 while the thermal policy is throttling or has failed. */
int ss_throttled(void);
/* Why ss_throttled reports a load hint, for failure records. cause bit 0:
 * the published level is not NORMAL; bit 1: the publication is stale (the
 * counter in microseconds is past deadline_us); bit 2: fewer than five
 * channels have been seen. passive and stale are the policy channel masks.
 * Temperatures are millidegrees Celsius in channel order CPUB, DDR, NPU, CPUL,
 * GPU. A diagnostic snapshot: fields are read without stopping the owner. */
struct ss_thermal_status {
    uint32_t cause, level, seen, passive, stale, sequence;
    uint64_t now_us, deadline_us, start_us;
    int32_t millicelsius[5], reserved;
};
void ss_thermal_status(struct ss_thermal_status *status);
/* The radio station of an image that selects it (SUNSTONE_A733_OS_RADIO_SCAN): the stage it
 * has reached and whether it is finished. Copies a snapshot; images without the station report
 * zero. stage is the enum a733_radio_stage of include/a733_radio_result.h; done is 1 once the
 * scan has completed, or the station has failed, so that the application can finish and the OS
 * can shut the module down and publish the full result. */
struct ss_radio_status {
    uint32_t stage, failed, done, reserved;
};
void ss_radio_status(struct ss_radio_status *status);
/* The Bluetooth controller of the radio module (docs/designs/bluetooth-bringup.md), in every radio station image, for a
 * session that grants SS_DEVICE_BLUETOOTH with SS_DEVICE_RADIO. The OS starts it once the radio firmware runs:
 * UART1 H4 at 1,500,000 baud, HCI Reset, the controller's identification, its event mask and its LE buffers. The
 * identification fields are fixed once state leaves STARTING; the scan fields follow the current scan and the link
 * fields the current LE link. Times are counter microseconds; the controller's own address is reported only as present
 * or absent, and no peer address is reported. fault is the first failed step (enum in apps/os/bluetooth.c), detail its
 * code; scan_fault is the first failed scan step and scan_status the controller's HCI status for it. */
enum { SS_BLUETOOTH_STARTING, SS_BLUETOOTH_READY, SS_BLUETOOTH_FAILED };
enum { SS_BLUETOOTH_SCAN_IDLE, SS_BLUETOOTH_SCAN_RUNNING, SS_BLUETOOTH_SCAN_DONE, SS_BLUETOOTH_SCAN_FAILED };
enum { SS_BLUETOOTH_LINK_IDLE, SS_BLUETOOTH_LINK_CONNECTING, SS_BLUETOOTH_LINK_CONNECTED, SS_BLUETOOTH_LINK_CLOSING,
    SS_BLUETOOTH_LINK_CLOSED, SS_BLUETOOTH_LINK_FAILED };
struct ss_bluetooth_status {
    uint32_t state, fault, fault_detail, unsolicited;  /* unsolicited: events no command or scan asked for, released */
    uint8_t hci_version, lmp_version, address_present, sco_mtu;
    uint16_t hci_revision, lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets;
    uint8_t features[8], commands[64];                 /* Read Local Supported Features and Commands, as returned */
    uint8_t pm2_function, pm2_pull, pm2_level, reserved; /* PM2 (bt_rst_n in the device tree) as boot left it */
    uint32_t scan_state, scan_kind, scan_fault, scan_status, scan_reports; /* reports queued so far by this scan */
    /* A unique scan's reports dropped as duplicates, and reports delivered unfiltered because its table was full. */
    uint32_t scan_repeats, scan_unfiltered;
    uint64_t firmware_us, open_us, ready_us;           /* firmware seen started, UART1 opened, ready */
    /* The LE link: link_status is the first refused command's or failed completion's HCI status, link_reason the
     * disconnection's; interval, latency and supervision timeout are the controller's, in 1.25 ms, events and 10 ms:
     * link_* as they stand, link_connected_* as LE Connection Complete set them. link_updates counts the successful
     * LE Connection Update Completes, each of which replaced link_*. */
    uint32_t link_state, link_status, link_reason, link_fault;
    uint16_t le_acl_length, le_acl_packets, link_interval, link_latency, link_supervision, link_updates;
    uint16_t link_connected_interval, link_connected_latency, link_connected_supervision, reserved2;
    /* L2CAP frames received and sent, frames dropped, signalling and Security Manager replies, ATT requests from the
     * peer that the OS answered, and the ATT notifications and indications it received. */
    uint32_t frames_in, frames_out, frames_dropped, signal_replies, smp_replies, att_served, att_unsolicited;
    uint64_t connect_us, connected_us, closed_us;      /* connect requested, connection complete, link closed */
};
/* 1 with a snapshot, 0 in an image without the service or a session without the radio. */
int ss_bluetooth_status(struct ss_bluetooth_status *status);
/* Discovery. SS_BLUETOOTH_INQUIRY runs a BR/EDR inquiry with the General Inquiry Access Code and RSSI results for
 * duration_ms rounded up to the inquiry unit of 1.28 s (1.28 s to 61.44 s). SS_BLUETOOTH_LE_PASSIVE runs a passive LE
 * scan with the controller's duplicate filter on, scanning continuously (interval and window 11.25 ms, the LE General
 * Discovery Procedure's values that Linux uses), for duration_ms. Returns 1 when the scan starts, 0 while the controller
 * is still starting or a scan runs, -1 for an invalid request or a failed controller. Each response arrives as one
 * report; the application takes them with ss_bluetooth_report while the scan runs. The OS keeps undelivered reports in
 * the controller (UART flow control), so a scan whose reports are not taken stops when its next command times out.
 * The controller's duplicate filter forgets advertisers, so ss_bluetooth_scan can report an advertiser more than once.
 * ss_bluetooth_scan_unique runs the same scan and delivers each advertiser once, keyed on its address and address type
 * as Core 5.4 Vol 6 Part B 4.4.3.5 defines a duplicate. The filter keeps the advertisers in table, bytes / 8 of them,
 * which the application keeps until its next scan starts; once table is full a new advertiser's reports are delivered
 * unfiltered and counted in scan_unfiltered. It returns -1 when table holds fewer than one 8-byte entry. */
enum { SS_BLUETOOTH_INQUIRY = 1, SS_BLUETOOTH_LE_PASSIVE = 2 };
struct ss_bluetooth_report {
    uint8_t kind;          /* SS_BLUETOOTH_INQUIRY or SS_BLUETOOTH_LE_PASSIVE */
    uint8_t address_type;  /* LE: 0 public, 1 random (and the resolved forms 2, 3); BR/EDR: 0 */
    uint8_t event_type;    /* LE advertising report event type; BR/EDR: 0 */
    int8_t rssi;           /* dBm; 127 when the controller reports none */
    uint8_t address[6];    /* little-endian, as the controller reports it */
    uint8_t data_length;   /* LE: advertising data bytes, at most 31 (legacy advertising); BR/EDR: 0 */
    uint8_t reserved;
    uint8_t data[31];      /* LE advertising data structures, as received */
    uint8_t reserved2;
};
int ss_bluetooth_scan(unsigned kind, uint32_t duration_ms);
int ss_bluetooth_scan_unique(unsigned kind, uint32_t duration_ms, void *table, size_t bytes);
/* 1 with the oldest undelivered report copied, 0 when none is queued. */
int ss_bluetooth_report(struct ss_bluetooth_report *report);
/* One LE connection in the central role to an advertiser from an LE report: address_type 0 or 1 and its address. The
 * controller initiates for at most timeout_ms and then cancels. Returns 1 when the attempt starts, 0 while the
 * controller is starting or a scan or another link runs, -1 for an invalid request or a failed controller. The link
 * carries ATT with an ATT_MTU of 23. The OS answers the peer's ATT requests (it has no attributes), its LE signalling
 * and its pairing requests (refused: no pairing), and confirms its indications. */
int ss_bluetooth_connect(uint8_t address_type, const uint8_t address[6], uint32_t timeout_ms);
/* Disconnect, or cancel an attempt. 1 accepted, -1 without a link. */
int ss_bluetooth_disconnect(void);
/* ATT client: send one request PDU (1 to 23 bytes) to the peer's server. One request is outstanding at a time
 * (Core 5.4 Vol 3 Part F 3.3.2). Returns 1 sent, 0 busy, -1 without a connected link or for an invalid PDU. */
int ss_bluetooth_att_request(const uint8_t *pdu, size_t n);
/* The response to the outstanding request: its length with the PDU copied (at most capacity bytes), 0 while it is
 * pending, -1 without a request or when the link closed or the transaction timed out (30 s, Vol 3 Part F 3.3.3), which
 * also disconnects the link. */
int ss_bluetooth_att_response(uint8_t *pdu, size_t capacity);
/* 1 once the CPU clock owner has finished the session grant's requests,
 * whatever their result, or when the image grants no CPU operating points. */
int ss_clock_ready(void);
/* Read-only CPU topology and boot observations. Queries copy bounded records;
 * compute loops can retain them. SS_TOPOLOGY_UNCALIBRATED never infers a
 * capacity ratio from clock rates. Work ranges are half-open and quantum-aligned
 * except for the final tail. No partial ranges are written on insufficient space. */
int ss_cpu_topology_info(struct ss_cpu_topology_info *out);
int ss_cpu_topology(struct ss_cpu_info *out, size_t capacity, size_t *count);
int ss_work_split(uint64_t units, uint64_t cpu_mask, uint32_t quantum,
                  struct ss_work_range *out, size_t capacity, size_t *count);
/* Explicitly use the calibration's maximum-capacity weights. This helper
 * does not observe current clocks; a caller comparing execution at that point
 * must verify the operating state across its workload. */
int ss_work_split_max(uint64_t units, uint64_t cpu_mask, uint32_t quantum,
                      struct ss_work_range *out, size_t capacity, size_t *count);
int ss_cpu_observations(unsigned core, struct ss_cpu_observation *out);
/* Mark the bounded application operation observed by thermal reports.
 * Both calls publish atomic counters; success is 0 or 1. */
void ss_activity_begin(void);
void ss_activity_end(int success);
/* Copy the admitted CPU operating-point description; 0 without a grant. */
int ss_clock_info(char *line,size_t bytes);
/* High-water byte count of the image C/C++ heap. */
size_t ss_heap_peak(void);
/* Open capture in a format, once per session. rate_hz 8000 to 192000, channels
 * 1 or 2, bits 16, 24 or 32, 1 <= min_frames <= max_frames <= 2^24. The OS
 * takes a buffer of SS_CAPTURE_HEADROOM bytes plus max_frames frames (at
 * least 8,192 bytes, in whole pages) from the memory ledger, readable and
 * writable by the application's tasks and held until the session ends;
 * ss_memory_release refuses it. With the I2S device, bits must be 16 (the
 * DMA descriptors fix the sample width before the scheduler starts, and only
 * 16-bit capture has board evidence), the rate must divide the 24.576 MHz
 * module clock, and the session's capture length must lie within
 * min_frames..max_frames. With the headset, the format must be 16 kHz mono
 * 16-bit and max_frames at least grant->capture_frames; it takes no buffer.
 * The call waits for the memory service. 1: opened, or the same format
 * opened before; -1: refused, a different format opened before, or no memory. */
int ss_capture_open(const struct ss_audio_format *format);
/* Capture grant->capture_frames frames (up to that bound for a headset
 * segment, which may end early) for sequence number `sequence` in the
 * open's format from the granted capture device; a later sequence releases
 * earlier buffers. 1: *pcm and *bytes describe the samples, and the
 * SS_CAPTURE_HEADROOM bytes before *pcm are the caller's to overwrite (for
 * a container header); 0: in progress; -1: refused, ended or not opened. */
#define SS_CAPTURE_HEADROOM 64u
int ss_capture(uint32_t sequence, void **pcm, size_t *bytes);
/* Select recorded raw PCM from an authenticated INPUT region, starting at its
 * byte offset (for example, after a WAV header). No capture device may be
 * granted. ss_capture_open must have succeeded first: it gives the format and
 * the output buffer. frames is the window size within min_frames..max_frames. A shorter final
 * window is delivered only if it still meets min_frames. paced is 0 or 1.
 * One application task opens replay once, then calls ss_capture with consecutive
 * sequences starting at 1. Results are copied into capture storage with writable
 * headroom. Repeating a completed sequence returns the same bytes. The next
 * sequence releases that output; earlier sequences are then refused.
 * Pacing starts at the first request and follows cumulative frame duration.
 * A late consumer catches up to that clock. No wait, device or sample conversion
 * occurs inside this call. 1 opened, 0 refused; ss_capture returns -1 at EOF. */
int ss_capture_replay_open(uint32_t region, uint64_t offset, uint32_t frames, uint32_t paced);
/* Host channel. A request carries an operation number below 0x80 other than
 * the OS reports 0x05 to 0x08: the application owns the rest. The OS passes the next request only after the USB transfer of the
 * previous reply has completed, so each request also confirms delivery of
 * the previous reply. The OS sends nothing for a request until the
 * application replies. */
struct ss_host_request {
    uint8_t op, flags;
    uint16_t count;
    uint32_t offset;
    uint64_t argument;
};
SS_STATIC_ASSERT(sizeof(struct ss_host_request) == 16 && offsetof(struct ss_host_request, offset) == 4 &&
    offsetof(struct ss_host_request, argument) == 8, "ss_host_request is the 16-byte wire request");
#define SS_HOST_PAYLOAD_BYTES 1024u
struct ss_host_reply {
    uint32_t version;   /* frame version word */
    uint32_t state;     /* 0 pending, 1 ready, 2 failed */
    uint32_t total;     /* application-defined total length */
    uint32_t bytes;     /* payload bytes, at most SS_HOST_PAYLOAD_BYTES */
    uint8_t tag[16];    /* frame bytes 48..63 */
    const void *data;   /* copied before ss_host_send returns */
};
/* Waits up to wait_us for a request; the USB0 owner wakes the waiting task
 * with a task notification. 1: *request is new; 0: none arrived; -1: ended. */
int ss_host_recv(struct ss_host_request *request, uint32_t wait_us);
/* 1: queued as the reply to the last request; -1: no request waiting, or
 * bytes too large. */
int ss_host_send(const struct ss_host_reply *reply);
/* USB storage leaf: read one 512-byte sector. Repeat the same call until it
 * returns 1 (done) or -1 (failed); 0 means in progress. */
int ss_storage_read(uint64_t sector, uint8_t data[512]);
/* USB keyboard leaf: the next boot-protocol report. 1 copied, 0 none, -1 ended. */
struct ss_key_report {
    uint64_t attachment, sequence;
    uint8_t address, speed, interface, protocol, endpoint, subclass, mode, bytes;
    uint8_t data[8];
};
int ss_key_report(struct ss_key_report *report);
/* Model metadata. Names contain at most 63 UTF-8 bytes plus a terminating zero; the model of a graph registered at run time
 * (ss_npu_register_graph) has an empty name, and ss_npu_model_find reaches only named models. Byte sizes describe concatenated
 * logical tensors, excluding device padding. The OS image links no model: every index is the one ss_npu_register_graph
 * returned, and the counts and sizes come from the graph's own header. */
#define SS_NPU_MODEL_NAME_BYTES 64u
struct ss_npu_model {
    char name[SS_NPU_MODEL_NAME_BYTES];
    unsigned inputs,outputs;
    size_t input_bytes,output_bytes;
};
/* Discovery returns zero while unavailable. Find returns 1 on success, zero for an unknown name or invalid output. Info
 * returns 1 with the description, -1 for an unknown index, an invalid output or while another request of the mailbox is
 * outstanding, and 0 while pending: a model the OS holds (every model of an OS image) is described by the OS's NPU task from
 * its own plan, so call again with identical arguments until it answers. No allocation occurs. */
unsigned ss_npu_model_count(void);
int ss_npu_model_info(unsigned index,struct ss_npu_model *);
int ss_npu_model_find(const char *name,unsigned *index);
/* One admitted application's NPU catalogue. Model is an image catalogue index.
 * Call repeatedly with identical arguments until completion: 0 pending,
 * 1 output tensors copied, -2 refused, -1 unavailable or retained failure.
 * Inputs/outputs concatenate logical tensors in model order. The caller must
 * keep both buffers alive and untouched while pending. Only one request may
 * be outstanding; a mismatched call does not cancel that request. The service
 * task bounds hardware SUBMIT to timeout_us (1..1000000). Queue, OPEN,
 * LOAD and CLOSE use the runtime request waits and session deadline; this
 * argument is not an end-to-end API deadline.
 * A failed service permanently retains the request and buffers until session
 * teardown. Request publication wakes the owner through an EL0-safe RTOS
 * notification; completion is acquired through the mailbox atomics. */
/* Upper bound of one request: the NPU address space of 32 bits less the 0x10000000 base where a slot's regions start
 * (drivers/npu/a733_npu_runtime.c, place). The session's declared tensor_bytes bounds each graph more tightly at admission. */
#define SS_NPU_MAX_TENSOR_BYTES 0xf0000000u
int ss_npu_run(unsigned model,const void *input,size_t input_bytes,
               void *output,size_t output_bytes,uint64_t timeout_us);
/* ss_npu_run returns -3 when this job failed with an NPU MMU exception and the NPU was reset: the output is not
 * valid and the session remains usable. ss_npu_last_fault then describes the fault: the MMU status (+0x384), the
 * faulting device address (+0x380), the CRC-32 of a test image's canary buffer (zero elsewhere), the service's
 * progress marks and the wait window in milliseconds. It returns 1 once per fault and 0 when there is none. */
struct ss_npu_fault_info { uint32_t mmu_status, mmu_address, canary_crc, marks, window_ms, reserved; };
int ss_npu_last_fault(struct ss_npu_fault_info *);
/* Hand the NPU a compiled graph at run time, for example a file read into a region: no list names it and the OS image is not
 * rebuilt. Call repeatedly with identical arguments until it completes: 0 pending, 1 registered (*index is the model index
 * for ss_npu_run), -2 refused (not admissible, beyond the declared graph bounds or the declared graph count), -1
 * unavailable or retained failure. The OS copies the graph into memory of its own before it admits it and reads only that
 * copy afterwards: once this returns 1 the application may reuse or free its buffer. The session must state graph_bytes
 * and tensor_bytes (its NPU bounds, tools/session.py --npu). */
int ss_npu_register_graph(const void *graph,size_t bytes,unsigned *index);
/* Why the last ss_npu_register_graph was refused (-2); zero when it was not. A session that names its graph region
 * (graph_input of its NPU bounds) has its pool sized exactly from those graphs at admission and has no room for another:
 * its registration is refused with SS_NPU_REGISTER_SEALED, never by shrinking or sharing what the others hold. */
enum ss_npu_register_refusal {
    SS_NPU_REGISTER_NONE, SS_NPU_REGISTER_NOT_ADMISSIBLE, SS_NPU_REGISTER_TOO_LARGE, SS_NPU_REGISTER_FULL,
    SS_NPU_REGISTER_SEALED, SS_NPU_REGISTER_MEMORY
};
int ss_npu_register_refusal(void);
/* After the final run, repeat until 1 (slot closed and the NPU stopped locally: clocks gated, resets asserted), or a
 * negative failure. In a session without a queue (sunstone_npu_queue.h) a later ss_npu_run starts the NPU again and runs;
 * the registered graphs stay registered and the slot keeps its loaded graph. The restart takes the first start's thermal
 * admission: a run it refuses returns -2 and leaves the NPU closed. A registration or a model description after CLOSE
 * needs no restart and leaves the NPU closed. The application closes before ss_finish. */
int ss_npu_close(void);
/* Optional diagnostic observer, registered once before scheduling. Callbacks
 * run on the serialized EL1 worker, never block and access ordinary memory
 * only. START follows a matching RUNNING job's hardware-busy sample; the
 * callback records counters A. CANDIDATE returns 1 after counters B advance;
 * CONFIRMED follows the same job's second hardware-busy sample. DONE precedes
 * reap and records actual ISR receipts. An observer cannot delay completion.
 * Kick only notifies that worker; it performs no device operation. */
enum { SS_NPU_OBSERVE_CANDIDATE=0,SS_NPU_OBSERVE_START=1,
       SS_NPU_OBSERVE_DONE=2,SS_NPU_OBSERVE_CONFIRMED=3 };
struct ss_npu_observation {
    uint64_t ticket,token,client,model,trigger_ticks,sample_ticks,idle,state,irq_ticks,irq_count;
};
int ss_npu_observe(int (*)(void *,unsigned,const struct ss_npu_observation *),void *);
void ss_npu_observer_kick(void);


/* USB class calls return 1 for a result, 0 while pending, -1 on refusal or
 * disconnect. Input events are copied. Serial and camera payloads stay in
 * OS-owned buffers until explicit release; applications must not modify them.
 * One application consumer may use each queue. */
enum { SS_INPUT_KEY = 1, SS_INPUT_POINTER = 2 };
struct ss_input_event {
    uint64_t attachment, sequence;
    uint32_t kind, usage;
    int32_t value, x, y, wheel;
    uint32_t buttons, modifiers;
};
/* Open the input queue with room for `events` events, a power of two of at most
 * 2^31: the report rate times the longest the application can be away from
 * ss_input_event. The queue's memory comes from the memory ledger and stays
 * until the session ends. 1: open, also when it already is with the same depth;
 * -1: refused (another depth, no keyboard or mouse grant, or no memory). The
 * queue holds events from the open on; earlier events are dropped. */
int ss_input_open(uint32_t events);
/* Take the oldest event: 1 with *event, 0 when none is queued, -1 before
 * ss_input_open, without the grant, or after the device disconnected. A full
 * queue fails the session. */
int ss_input_event(struct ss_input_event *event);
/* Main application task: sleep until a class completion or wait_us expires.
 * Call the class operation again after waking; notifications may coalesce. */
void ss_usb_wait(uint32_t wait_us);
/* Main application task: wait to an absolute microsecond deadline in the
 * ss_counter_ticks()/24 epoch, clipped to the granted work finish. A deadline
 * at or before the current time returns at once without arming an alarm; a
 * later deadline wakes at that microsecond, not at a scheduler tick. Wake hints
 * may return early; recheck the operation after each return. An exhausted
 * granted work limit fails the application instead of creating a retry loop. */
void ss_wait_until(uint64_t absolute_us);
struct ss_usb_serial_buffer {
    uint64_t token, sequence;
    const uint8_t *data;
    size_t bytes;
};
int ss_usb_serial_acquire(struct ss_usb_serial_buffer *buffer);
int ss_usb_serial_release(uint64_t token);
/* The caller keeps data immutable until write_result returns 1, 2 or -1: 1 written, 2 cancelled by
 * ss_usb_serial_write_cancel, with actual the bytes the device took, -1 failed. A pending write retains ownership even
 * after disconnect until OS drain. */
int ss_usb_serial_write(uint64_t sequence, const void *data, size_t bytes);
int ss_usb_serial_write_result(uint64_t sequence, size_t *actual);
/* End a pending write, or a pending configure or control request, when the caller's own timeout passes. A USB device
 * may NAK for as long as it likes and the host sets no deadline of its own, so only this call or the device's
 * disconnect ends a request the device does not answer. The host stops the transfer and takes its buffer back from the
 * controller; the result call then returns 2, or the request's own result if it finished first. Other requests, and the
 * device's other endpoints, are untouched. 1 accepted (repeat the result call after ss_usb_wait), -1 when no request
 * with this sequence is pending. */
#define SS_USB_SERIAL_CANCEL 1
int ss_usb_serial_write_cancel(uint64_t sequence);
int ss_usb_serial_config_cancel(uint64_t sequence);
struct ss_usb_serial_line {
    uint32_t baud;
    uint8_t bits, parity, stop, rtscts; /* CDC parity/stop encodings */
};
int ss_usb_serial_configure(uint64_t sequence, const struct ss_usb_serial_line *line);
int ss_usb_serial_config_result(uint64_t sequence);
/* Set the modem control lines of the attached device: CDC SET_CONTROL_LINE_STATE with wValue `lines` (bit 0 DTR, bit 1
 * RTS); vendor serial bridges take their own equivalent request. Returns as ss_usb_serial_configure: 1 queued, 0 repeat
 * after ss_usb_wait, -1 refused or disconnected. The result comes from ss_usb_serial_config_result(sequence): 1 done,
 * 2 cancelled by ss_usb_serial_config_cancel, -1 failed. Control and configure share one sequence space and one
 * outstanding request. Configure asserts both lines after it sets the
 * line coding, as a terminal does on open; a later control call sets them as the application needs. */
#define SS_USB_SERIAL_LINES 1
enum { SS_USB_SERIAL_DTR = 1u, SS_USB_SERIAL_RTS = 2u };
int ss_usb_serial_control(uint64_t sequence, unsigned lines);
/* The attached serial device's identity: its vendor and product IDs, its serial-number string (UTF-8, NUL-terminated,
 * empty when the device has none or refuses it in US English, language 0x0409, and cut at 63 bytes on a character
 * boundary) and an attachment number. The number increases on every attach, so a device that resets and enumerates
 * again reads a new one. 1 when a device is attached and identified, 0 while none is (or its identity is still being
 * read), -1 when the session does not grant usb-serial. The halt record counts the device's endpoint halts during this
 * attachment, a transaction error, babble or STALL that the host recovered (Reset Endpoint, Set TR Dequeue,
 * CLEAR_FEATURE(ENDPOINT_HALT), the transfer submitted again): the last halt's xHCI completion code (3 babble, 4
 * transaction error, 6 STALL), endpoint address and endpoint context state when it was reported (2 Halted), and the
 * clears the device accepted. */
struct ss_usb_serial_identity {
    uint64_t attachment;
    uint16_t vid, pid;
    char serial[64];
    uint32_t halts, halt_code, halt_endpoint, halt_state, clears;
};
int ss_usb_serial_identity(struct ss_usb_serial_identity *identity);
struct ss_usb_frame_slice { const uint8_t *data; size_t bytes; };
enum { SS_USB_FRAME_MJPEG = 1, SS_USB_FRAME_YUYV = 2 };
struct ss_usb_camera_frame {
    uint64_t token, sequence;
    const struct ss_usb_frame_slice *slices;
    size_t slice_count, bytes;
    uint32_t width, height, format, reserved;
};
int ss_usb_camera_acquire(struct ss_usb_camera_frame *frame);
int ss_usb_camera_release(uint64_t token);
struct ss_usb_decoded_frame {
    const uint8_t *data; /* packed active planar Y, Cb, Cr rows (YU12) */
    size_t bytes;
    uint32_t width, height;
};
/* One MJPEG decode per image, through the optional OS JPEG hardware owner.
 * Retain token until this call returns 1 or -1. Output stays read-only and
 * retained for the image lifetime. 0 pending; -1 refused or failed. */
int ss_usb_camera_decode(uint64_t token, struct ss_usb_decoded_frame *frame);
/* Create a task of the application: it runs in the application's address space, from its first instruction, whichever
 * task or hook creates it. Same arguments as FreeRTOS xTaskCreateStaticAffinitySet (the stack is a StackType_t array, the
 * control block a StaticTask_t, the priority and affinity UBaseType_t); returns the TaskHandle_t, or null when the creation
 * is refused. The init hook of the application, which runs before the scheduler, must use this call: a task made there by a
 * direct FreeRTOS call has no space to take, and the OS fails the session with detail 0x7a1 at the creation. A task that a
 * running application task creates with a direct FreeRTOS call still takes its creator's space. */
void *ss_task_create_static_affinity_set(void (*entry)(void *), const char *name, uint32_t stack_words, void *arg,
                                         unsigned long priority, void *stack, void *tcb, unsigned long affinity);
/* Cores for affinities: the six Cortex-A55 cores are 0 to 5, the two Cortex-A76 cores 6 and 7. */
#define SS_CORE(n) (1u << (n))
#define SS_CORES_A55 0x3fu
#define SS_CORES_A76 0xc0u
/* The main task's placement, from the init hook only. Without the call the main task has priority 2, below the OS's
 * interrupt-driven service tasks, a 4096-byte stack and the A55 cores but the service core 0 (SS_CORES_A55 less SS_CORE(0)),
 * as every task the application creates
 * without an affinity. affinity is a mask of cores 0 to 7. One core places the main task there, and ss_grant()->worker_cores
 * then names every other core the application may use (the other Cortex-A55 cores, and on an A76 core every other core);
 * the application's own task creations choose their affinity. Several cores let the main task run on any of them, with
 * main_core SS_MAIN_CORE_ANY and no worker cores. A main task on a Cortex-A76 core, or any task the application creates there,
 * needs the A76 boot point, which the OS checks before the scheduler starts; after that, a creation on an A76 core is refused
 * unless the check ran. stack_bytes is a multiple of 8 from 4096 to 2 MiB, the block the OS maps above an unmapped
 * guard block. In a session with an NPU queue a main task on Cortex-A55 cores runs on the queue's core (ss_grant()->npu_core).
 * Returns 0, or -1 outside the init hook or for a value it refuses; a refusal in the hook also refuses the application's
 * start. */
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity);
/* The longest gap between ss_progress calls that supervision allows, in microseconds; 1 s without the call. Init hook only.
 * Returns 0, or -1 outside the init hook or for 0, which also refuses the application's start. */
int ss_progress_window(uint64_t window_us);
/* Copy the result into the OS result record and end this application. In a
 * returning lifetime the OS then returns to the host; in the resident
 * lifetime the record stays readable over the host channel. Refused
 * results (too large, after finish_by_us) end the session as ss_fail does. */
SS_NORETURN void ss_finish(const void *result, size_t bytes);
/* End the session with an application-defined detail word. */
SS_NORETURN void ss_fail(uint32_t detail);
/* End the session with a measured operand. The low 12 detail bits identify
 * the check; bits 16..30 retain application context. Value is recorded
 * unchanged in the first-failure breadcrumb. */
SS_NORETURN void ss_fail_value(uint32_t detail,uint32_t value);

/* Provided by the application, named after its registered name with '-'
 * replaced by '_': void <name>_main(const struct ss_grant *) and the optional
 * void <name>_init(void). <name>_init runs once before the scheduler starts
 * and before the OS creates the main task; it may place the main task
 * (ss_main_task), set the supervision window (ss_progress_window) and create
 * tasks (ss_task_create_static_affinity_set). <name>_main runs in the main
 * task, at EL0, after the OS has authenticated every input. Returning from
 * <name>_main is a failure. */

#ifdef __cplusplus
}
#endif
#endif
