#ifndef SUNSTONE_APP_H
#define SUNSTONE_APP_H
/* SunstoneOS application interface (docs/application-guide.md).
 *
 * An application is code linked into the OS image. Its registration names it
 * (add_sunstone_application in cmake/sunstone-application.cmake); its init
 * hook <name>_init places its main task (ss_main_task); its entry is
 * void <name>_main(void). Every service the image links is available: an
 * application uses a device by calling it, and the first call starts the
 * device. Its inputs are files under /input/ on the volume and its outputs
 * files under /output/ (sunstone_storage.h). */
#include <stddef.h>
#include <stdint.h>
#include "gpu_queue.h"
#include "sunstone_npu_queue.h"
#include "sunstone_cpu_topology.h"
#include "sunstone_cpu_observation.h"
#include "sunstone_storage.h"
#include "sunstone_rt.h"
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

enum {
    SS_ACCESS_READ = 1u << 0,      /* CPU read at the application's level */
    SS_ACCESS_WRITE = 1u << 1,     /* CPU write */
    SS_ACCESS_GPU_READ = 1u << 2,
    SS_ACCESS_GPU_WRITE = 1u << 3,
    SS_ACCESS_UNCACHED = 1u << 4   /* CPU mapping non-cacheable (Normal, MAIR index 2) instead of write-back */
};

/* Interleaved little-endian signed PCM. bits is the container width.
 * valid_bits counts meaningful high bits (zero means all). I2S transfers
 * 16- or 32-bit containers unchanged, including any low padding bits.
 * For a 24-bit MSB-aligned microphone use bits=32 and valid_bits=24.
 * min_frames and max_frames apply to capture and replay only. */
struct ss_audio_format {
    uint32_t rate_hz;
    uint16_t channels, bits;
    uint32_t min_frames, max_frames;
    uint16_t valid_bits;
};

/* A span of memory. */
struct ss_span {
    void *base;
    size_t bytes;
};
/* ss_npu_core when the task has no assigned NPU interrupt core. */
#define SS_NPU_CORE_NONE 0xffffffffu
/* ss_main_core when the main task may run on any of several cores (ss_main_task). */
#define SS_MAIN_CORE_ANY 0xffffffffu

/* Optional composition of trusted GPU submitters in the application
 * image. Each peer runs on a distinct core outside the main affinity and
 * real-time reservation, including A76 cores omitted from the worker hint.
 * ss_main_core in the peer names its core. Peers use the owner's address space,
 * program and GPU leases.
 * Peers must use disjoint writes or synchronize access until each accepted
 * job's record has been collected. The owner's main task controls context
 * creation, device lifetime and final completion. The OS drains each peer's
 * owed records after its entry returns. The task's priority is at most the
 * owner's priority. stack_bytes is a minimum of at least 1,024 bytes and a
 * multiple of 16. Admission also covers the measured linked path and leaves
 * an unmapped page below each stack. */
struct ss_gpu_share {
    const char *name;
    uint32_t priority, stack_bytes;
    void (*main)(void);
    const struct gpu_queue_program *program;
};
struct ss_gpu_share_set {
    const struct ss_gpu_share *peers;
    unsigned count;
};
extern const struct ss_gpu_share_set ss_gpu_shares;
/* A single peer can still be declared with the original symbol. */
extern const struct ss_gpu_share ss_gpu_share;

/* Calls from application to OS. All are plain function calls into the image
 * and are safe at EL0 and EL1. They use mapped memory, atomics and OS
 * synchronization. Task notifications enter the RTOS through its existing
 * privilege-safe port. Device MMIO stays in the OS-owned EL1 tasks.
 * Applications are trusted code. */
/* ss_main_core reports the main task's placement, or SS_MAIN_CORE_ANY for a multi-core mask.
 * ss_worker_cores suggests A55 cores outside the main affinity. If the main task can run on
 * an A76, the hint also includes A76 cores outside that affinity. It excludes declared real-time
 * cores and any GPU peers already assigned. Workers still choose their own masks.
 * ss_npu_core reports the configured interrupt core even during init. The route alone does not
 * establish queue availability. GPU peers see their own core, 0 and SS_NPU_CORE_NONE respectively. */
uint32_t ss_main_core(void);
uint32_t ss_worker_cores(void);
uint32_t ss_npu_core(void);
/* The most ss_finish may publish, when that is more than 48 bytes: an application that publishes a larger result
 * defines this constant, and the OS takes a record of that size before the application starts. */
extern const uint32_t ss_result_bytes;
/* Every task that the application creates, its main task and the tasks they create in turn, starts in the
 * application's address space with no call: a new task takes the space of the task that creates it. This call
 * puts a task in the space when other code created the task, for example a task of the OS; call it before the
 * task first runs. It changes nothing for a task already in the space. */
void ss_large_attach(void *task);
/* Memory while the application runs (docs/designs/application-memory-layout.md). The C library's heap starts as the
 * image's linked heap and grows from the memory ledger on demand, in 4 KiB pages (by at least a quarter of its size, so a
 * growing heap makes few calls), so malloc needs no declaration; an
 * input too large to copy is read from its file into memory taken here. ss_memory_acquire takes bytes, rounded up
 * to whole 4 KiB pages (2 MiB blocks for GPU queues), from the memory ledger and zeroes it. Request SS_MEMORY_READ
 * or SS_MEMORY_READ | SS_MEMORY_WRITE. Ordinary buffers share the kernel's writable EL1 mapping, so omitting WRITE
 * declares intent without enforcing immutability. *base receives the address, which is also the physical
 * address. SS_MEMORY_UNCACHED maps it non-cacheable instead of write-back, so CPU stores reach memory without cache
 * maintenance. The GPU bits say that a GPU address space may map the memory: SS_MEMORY_GPU_READ for a buffer the GPU
 * reads, SS_MEMORY_GPU_WRITE for one it writes. With write-back memory, GPU_WRITE excludes SS_MEMORY_WRITE, because an
 * evicted CPU line would overwrite GPU output; uncached memory has no lines, so it may take both, as Vulkan's
 * host-coherent memory does. A GPU queue lease (include/gpu_queue.h) maps the memory for as long as its context lives.
 * SS_MEMORY_CPU_ONLY declares that only CPUs use the extent. It cannot be combined with GPU access and can leave
 * the zeros in the coherent CPU caches. Other acquisitions keep the write-back clean during preparation.
 * Give ss_memory_release the exact base returned by ss_memory_acquire. Newlib owns its heap pages for the lifetime
 * of the application. Use free for malloc allocations. A device mapping can keep a buffer busy until it retires.
 * Both calls work on the caller's task. Allow for zeroing and mapping costs outside control loops. Both return
 * SS_MEMORY_OK or a negative status. */
enum {
    SS_MEMORY_READ = 1, SS_MEMORY_WRITE = 2, SS_MEMORY_GPU_READ = 4, SS_MEMORY_GPU_WRITE = 8,
    SS_MEMORY_UNCACHED = 16, SS_MEMORY_CPU_ONLY = 32
};
enum ss_memory_status {
    SS_MEMORY_OK = 0,
    SS_MEMORY_INVALID = -1,      /* no bytes, more than the memory, or another access */
    SS_MEMORY_NO_SPACE = -2,     /* no free extent of the size */
    SS_MEMORY_NOT_OWNED = -3,    /* release of an address that ss_memory_acquire did not return */
    SS_MEMORY_FAILED = -4,       /* no application space, a stop in progress, or a refused table change */
    SS_MEMORY_BUSY = -5          /* a device still holds or maps the memory */
};
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base);
int ss_memory_release(void *base);
/* How much of each OS-wide pool is in use now (apps/os/pools.c). Every service draws from these, so a leak anywhere
 * shows here as a count that climbs while the load stays the same; apps/all-services records them over its run.
 *   ledger_bytes: bytes the memory ledger's owners hold: applications, device buffers, the network, both heaps.
 *   ledger_meta_bytes: the ledger's own entry storage, which grows with the most extents ever held at once.
 *   heap_bytes: bytes in the kernel heap's allocated blocks (pvPortMalloc), which the ledger sees only as whole spans.
 *   c_heap_bytes: bytes in the C library heap's allocated blocks (malloc), which the ledger sees only as the heap's growth.
 *   tasks: tasks that exist. deadline_owners: deadline wait slots that hold an owner (never given back while the task
 *   lives). files: open file and directory handles of the storage service. */
struct ss_pool_usage {
    uint64_t ledger_bytes, ledger_meta_bytes, heap_bytes, c_heap_bytes;
    uint32_t tasks, deadline_owners, files, reserved;
};
void ss_pool_usage(struct ss_pool_usage *usage);
/* Report progress of the main task. */
void ss_progress(void);

/* Optional supervision of a critical application worker. Give each worker a
 * zero-initialized static record. Its fields belong to the OS. Arming starts
 * the first window and returns a nonzero token, or zero on refusal. Only the
 * same task with that token may report progress or disarm (0 success, -1
 * refused). Disarm before retiring the task or reusing its storage.
 * The supervisor samples elapsed time, including time blocked, through
 * application completion until disarm or OS stop. */
struct ss_worker_watch {
    struct ss_worker_watch *next;
    void *owner;
    uint64_t seen_us, window_us;
    uint32_t token;
};
uint32_t ss_worker_watch_arm(struct ss_worker_watch *, uint64_t window_us);
int ss_worker_progress(struct ss_worker_watch *, uint32_t token);
int ss_worker_watch_disarm(struct ss_worker_watch *, uint32_t token);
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
/* The radio station: the stage it has reached and whether it is finished. The first call opens the radio service and
 * so starts the station, as the first network call does; later calls copy a snapshot. stage is the enum
 * a733_radio_stage of include/a733_radio_result.h; done is 1 once the scan has completed, or the station has failed,
 * so that the application can finish and the OS can shut the module down and publish the full result. no_device is 1
 * (with failed and done) when the service's open failed: the radio module, or its profile or firmware files under
 * /sunstone/firmware/, are absent, or the module did not start its firmware. */
struct ss_radio_status {
    uint32_t stage, failed, done, no_device;
};
void ss_radio_status(struct ss_radio_status *status);
/* The Bluetooth controller of the radio module (docs/designs/bluetooth-bringup.md), in every image. It starts for an
 * application that declares Bluetooth (include/sunstone_ble.h, sunstone_classic.h) and otherwise on the first
 * ss_bluetooth_status call, with or without the Wi-Fi station, once the radio firmware runs:
 * UART1 H4 at 1,500,000 baud, HCI Reset, the controller's identification and its event mask, then, for an application
 * that declares Bluetooth LE use (include/sunstone_ble.h), the LE buffers and event mask. The identification fields
 * and restart count describe the same controller start. Traffic counters are sampled independently.
 * The counters run from the start. state is SS_BLUETOOTH_FAILED when the module or
 * its firmware files are absent or its first start failed. A controller that fails later is started again: every link ends
 * with its ordinary last event, state returns to STARTING and then to READY, restarts counts it, and fault and detail
 * keep the latest reason.
 * Times are counter microseconds; the controller's own address is reported only as present or absent. fault is the
 * first failed step (enum in apps/os/bluetooth.c), detail its code. */
enum { SS_BLUETOOTH_STARTING, SS_BLUETOOTH_READY, SS_BLUETOOTH_FAILED };
struct ss_bluetooth_status {
    uint32_t state, fault, fault_detail, unsolicited;  /* unsolicited: events no command or scan asked for, released */
    uint8_t hci_version, lmp_version, address_present, sco_mtu;
    uint16_t hci_revision, lmp_subversion, manufacturer, acl_mtu, acl_packets, sco_packets;
    uint8_t features[8], commands[64];                 /* Read Local Supported Features and Commands, as returned */
    uint8_t pm2_function, pm2_pull, pm2_level, restarts; /* PM2 (bt_rst_n in the device tree) as boot left it */
    uint64_t firmware_us, open_us, ready_us;           /* firmware seen started, UART1 opened, ready */
    /* The controller's LE ACL buffers, shared by every link. */
    uint16_t le_acl_length, le_acl_packets;
    /* Advertising reports: received; left out by a scan filter, as a repeat of a unique scan, or for want of a free
     * event entry; queued without the unique filter because its table was full; and queued. */
    uint32_t reports_received, reports_filtered, reports_repeated, reports_dropped, reports_unfiltered, reports_queued;
    /* Links: connections made; L2CAP frames received and sent; packets dropped as malformed and as overflow beyond a
     * link's share; signalling and Security Manager replies; ATT requests from the peer that the OS answered; ATT
     * responses that answered no request; notifications and indications received. */
    uint32_t connections, frames_in, frames_out, frames_dropped, frames_overflow, signal_replies, smp_replies;
    uint32_t att_served, att_unexpected, notifications, indications;
    uint32_t events_max;                              /* most events queued at once */
    /* Classic links: encryptions started, and encryptions the controller paused and resumed with a new key. */
    uint16_t encryption_changes, encryption_refreshes;
};
/* From the UART1 interrupt to the radio owner beginning to serve it (it serves Wi-Fi first): the longest wait in
 * microseconds and a count per octave, over every interrupt and over those while an HFP link's audio is configured.
 * Bin 0 is under 2 us, bin i is [2^i, 2^(i+1)) us, the last bin is 2^(bins - 1) us or more. Counts are since boot. */
enum { SS_BLUETOOTH_IRQ_WAIT_BINS = 14 };
struct ss_bluetooth_irq_wait {
    uint32_t max_us, hfp_max_us;
    uint32_t bins[SS_BLUETOOTH_IRQ_WAIT_BINS], hfp_bins[SS_BLUETOOTH_IRQ_WAIT_BINS];
};
/* 1 with a copy. Does not start the controller. */
int ss_bluetooth_irq_wait(struct ss_bluetooth_irq_wait *wait);
/* 1 with a snapshot (the first call starts the controller), 0 in an image without the service. */
int ss_bluetooth_status(struct ss_bluetooth_status *status);
/* 1 once the CPU clock owner has finished the boot's raise of the clusters to the speed bin's top operating points,
 * whatever its result. */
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
/* Copy the CPU clock record as one text line: the clusters' applied rates and voltages, the speed bin and the
 * transition count. Returns its length, 0 when the line does not fit. */
int ss_clock_info(char *line,size_t bytes);
/* High-water byte count of the image C/C++ heap. */
size_t ss_heap_peak(void);
/* Experimental I2S0 output on header pins 12 (BCLK), 35 (LRCK) and 40 (DOUT).
 * One task uses I2S0. Close capture before playback. After play_done or
 * play_stop returns 1, start a new format or open capture. Supply complete
 * mono or stereo frames. Clips fit in 8192 bytes including padding.
 * SS_I2S_PERIOD starts a stream or adds a period. Use a multiple of eight
 * sample words, at most 4096 bytes less eight words. Keep the same size
 * and format until SS_I2S_LAST, which can be shorter by whole frames.
 * The caller can reuse pcm on return. The OS pads with silence to eight
 * sample words and adds eight more silent words before draining the FIFO.
 * Use ss_i2s_wait_until from the submitting task to await completion.
 * submit returns 1 queued, 0 previous run busy, -1 refused or failed.
 * play_done returns 0 pending, 1 DMA retired and FIFO drained, -1 failed or
 * no run. Completion does not certify the signal at the external pins. */
enum ss_i2s_part { SS_I2S_CLIP, SS_I2S_PERIOD, SS_I2S_LAST };
int ss_i2s_submit(const struct ss_audio_format *format, const void *pcm, size_t bytes, enum ss_i2s_part part);
/* 16-bit convenience calls. A clip holds up to 8176 bytes. */
int ss_i2s_play(uint32_t rate_hz, unsigned channels, const int16_t *pcm, size_t bytes);
int ss_i2s_play_done(void);
/* Continuous playback with two slots. Pass one period of 1024 signed
 * sample words per call. The first starts playback. Queue the second
 * immediately, then refill before each playing period finishes its DMA
 * transfer. Returns 1 copied, 0 full or stopping, -1 invalid or failed.
 * If the producer falls behind, play_done returns -1. Use play_stop to
 * retire the stream before restarting. Stop discards queued samples. */
#define SS_I2S_PERIOD_WORDS 1024u
int ss_i2s_write(uint32_t rate_hz, unsigned channels, const int16_t pcm[SS_I2S_PERIOD_WORDS]);
/* Submit the last period in place of write, with one or more whole frames
 * up to SS_I2S_PERIOD_WORDS. Same return values as write. The OS pads and
 * drains as for a clip. After acceptance, wait_until waits for completion.
 * Check play_done before starting the next run. */
int ss_i2s_write_last(uint32_t rate_hz, unsigned channels, const int16_t *pcm, size_t bytes);
/* Cancel from the submitting task. Repeat after a wake until 1 (stopped,
 * safe to submit another clip) or -1 (failure or no clip). A return of 0
 * means teardown is pending. A cancelled clip never reports play_done == 1.
 * Samples already sent cannot be recalled. */
int ss_i2s_play_stop(void);
/* Wait for the submitting task's latest playback, stop or capture request.
 * Use an absolute microsecond deadline as for ss_wait_until. Returns 1
 * on room for another stream period or completion of a stop, clip or
 * capture, 0 on timeout, -1 on error or no request.
 * Recheck play_done, play_stop or ss_capture for the result. Timing out
 * leaves the request active. */
int ss_i2s_wait_until(uint64_t until_us);
/* The capture format stays fixed until close. Use 16- or 32-bit containers,
 * one or two channels, a supported rate between 8000 and 192000 Hz and
 * 1 <= min_frames <= max_frames. Each capture fills max_frames frames.
 * Open allocates the buffer. The first request starts input. Returns 1 on
 * success or a matching repeat open, -1 on failure.
 * For independent replay of recorded PCM, include sunstone_replay.h. */
int ss_capture_open(const struct ss_audio_format *format);
/* A later sequence releases the previous samples. On success (1), the
 * caller can write the PCM and the SS_CAPTURE_HEADROOM bytes before it.
 * Returns 0 while pending and -1 on failure or before open. */
#define SS_CAPTURE_HEADROOM 64u
int ss_capture(uint32_t sequence, void **pcm, size_t *bytes);
/* Returns 1 when closed (including already closed), 0 while capture is
 * pending, -1 on failure. Close does not cancel a request. Success invalidates
 * PCM and headroom pointers. A new open can restart at sequence 1. */
int ss_capture_close(void);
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
/* An optional image declaration indexed by operation. Each value is the
 * largest payload the operation can return, including zero for a header-only
 * reply. Leave OS report entries 0x05..0x08 zero. An image with no declaration
 * uses the original SDK's SS_HOST_PAYLOAD_BYTES for every application operation. */
#define SS_HOST_OPERATION_COUNT 0x80u
#define SS_HOST_PAYLOAD_BYTES 1024u
extern const uint32_t ss_host_reply_limits[SS_HOST_OPERATION_COUNT];
struct ss_host_reply {
    uint32_t version;   /* frame version word */
    uint32_t state;     /* 0 pending, 1 ready, 2 failed */
    uint32_t total;     /* application-defined total length */
    uint32_t bytes;     /* payload bytes, bounded by the operation's declaration */
    uint8_t tag[16];    /* frame bytes 48..63 */
    const void *data;   /* copied before ss_host_send returns */
};
/* Waits up to wait_us for a request; the USB0 owner wakes the waiting task
 * with a task notification. 1: *request is new; 0: none arrived; -1: ended. */
int ss_host_recv(struct ss_host_request *request, uint32_t wait_us);
/* 1: queued as the reply to the last request; -1: no request waiting, or
 * bytes too large. */
int ss_host_send(const struct ss_host_reply *reply);
/* The USB host's classes (storage, keyboard and mouse input, serial, camera). The host is an optional service: the first
 * class call starts it (the Type-C port, its power and the controller), and devices attach some time after that. A class
 * call whose device is not attached returns SS_USB_NO_DEVICE at once; it neither waits nor fails the board, and the
 * application decides how long to keep asking (ss_usb_wait between calls). A host that has failed answers
 * SS_USB_HOST_FAILED instead: no device will attach, and the host's own failure record names the cause. -1 is a refused
 * call, or a device that was in use and has gone. */
#define SS_USB_NO_DEVICE (-2)
#define SS_USB_HOST_FAILED (-3)
/* USB storage. Serialize requests across tasks. Repeat the same call while it returns
 * 0. On 1 it copies the result. Enumerate readable logical units from
 * index 0 until SS_USB_NO_DEVICE. An ID expires on detach. Read count
 * adjacent blocks, 1..max_blocks, with bytes equal to count * block_bytes. */
struct ss_usb_storage_unit {
    uint64_t id;
    uint32_t blocks, block_bytes, max_blocks, address, lun;
};
int ss_usb_storage_info(unsigned index, struct ss_usb_storage_unit *unit);
int ss_usb_storage_read(uint64_t id, uint32_t lba, unsigned count, void *data, size_t bytes);
/* USB keyboard: the next boot-protocol report. 1 copied, 0 none, -1 ended, SS_USB_NO_DEVICE without a keyboard. */
struct ss_key_report {
    uint64_t attachment, sequence;
    uint8_t address, speed, interface, protocol, endpoint, subclass, mode, bytes;
    uint8_t data[8];
};
int ss_key_report(struct ss_key_report *report);
/* The NPU. An application opens it once with what it will run; nothing of the NPU is powered or mapped before. The open
 * takes the NPU's memory from the ledger for the declaration, so every field is a size the application chooses, bounded
 * by free memory and by the NPU's 32-bit device address space:
 *   slots         graphs loaded at once: 1 for ss_npu_run, which reloads its one slot; on the queue one per resident graph.
 *   in_flight     jobs in flight: 1 selects ss_npu_run; more selects the queue (sunstone_npu_queue.h), whose deepest
 *                 ss_npu_queue_open this is.
 *   graphs        the most graphs registered.
 *   links         tensor links ss_npu_queue_open_linked may ask for (queue only; 0 without).
 *   sequences     joined sequences ss_npu_queue_open may ask for (queue only; 0 without).
 *   graph_bytes   the longest graph ss_npu_register_graph will be given; tensor_bytes its largest input or output total,
 *                 with each tensor counted in whole 4 KiB pages. The graph's working memory counts with the outputs.
 *                 Both are needed unless a pack is given.
 *   pack, pack_bytes  optional, queue only: a graph pack (tools/npu-external-pack.py: an index, then the graphs), for
 *                 example a file read into memory. The open copies its graphs, registers graph i as model i and sizes
 *                 slot i from graph i alone (slots == graphs); no further graph can be registered. The buffer must stay
 *                 unchanged until the open returns nonzero. Without a pack every slot is sized by graph_bytes and
 *                 tensor_bytes and the application registers its graphs afterwards.
 * Call repeatedly with the same declaration until it completes: 0 while the NPU comes up (memory, layout, power and
 * clocks, about as long as laying out the graphs), 1 open, -1 failed: a declaration that does not fit, a second
 * declaration that differs (the NPU is one device), no NPU that answers, or a thermal policy that is not NORMAL. A
 * failed open leaves the rest of the OS running. Every other ss_npu call returns its "unavailable" value before the
 * open completes. An observer (ss_npu_observe) is registered before the first open. */
struct ss_npu_config {
    uint32_t slots, in_flight, graphs, links, sequences;
    uint32_t graph_bytes, tensor_bytes;
    uint32_t reserved;
    const void *pack;
    size_t pack_bytes;
};
static inline int ss_npu_config_queued(const struct ss_npu_config *config) { return config->in_flight > 1; }
int ss_npu_open(const struct ss_npu_config *config);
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
/* The application's NPU catalogue. Model is the index a registration returned.
 * Call repeatedly with identical arguments until completion: 0 pending,
 * 1 output tensors copied, -2 refused, -1 unavailable or retained failure.
 * Inputs/outputs concatenate logical tensors in model order. The caller must
 * keep both buffers alive and untouched while pending. Only one request may
 * be outstanding; a mismatched call does not cancel that request. The service
 * task bounds hardware SUBMIT to the caller's positive timeout_us, and to a
 * stop's bound once the OS stops. Queue, OPEN, LOAD and CLOSE have
 * separate waits. If no time remains for a new job, the service refuses it.
 * After hardware completes, the service makes the output coherent and
 * verifies the graph's read-only bytes.
 * A failed service permanently retains the request and buffers. Request publication wakes the owner through an EL0-safe RTOS
 * notification; completion is acquired through the mailbox atomics. */
/* Upper bound of one request: the NPU address space of 32 bits less the 0x10000000 base where a slot's regions start
 * (drivers/npu/a733_npu_runtime.c, place). The open's tensor_bytes bounds each graph more tightly. */
#define SS_NPU_MAX_TENSOR_BYTES 0xf0000000u
int ss_npu_run(unsigned model,const void *input,size_t input_bytes,
               void *output,size_t output_bytes,uint64_t timeout_us);
/* ss_npu_run returns -3 when this job failed with an NPU MMU exception and the NPU was reset: the output is not
 * valid and the NPU remains usable. ss_npu_last_fault then describes the fault: the MMU status (+0x384), the
 * faulting device address (+0x380), the CRC-32 of a test image's canary buffer (zero elsewhere), the service's
 * progress marks and the wait window in milliseconds. It returns 1 once per fault and 0 when there is none. */
struct ss_npu_fault_info { uint32_t mmu_status, mmu_address, canary_crc, marks, window_ms, reserved; };
int ss_npu_last_fault(struct ss_npu_fault_info *);
/* Hand the NPU a compiled graph at run time, for example a file read into a region: no list names it and the OS image is not
 * rebuilt. Call repeatedly with identical arguments until it completes: 0 pending, 1 registered (*index is the model index
 * for ss_npu_run), -2 refused (not admissible, beyond the declared graph bounds or the declared graph count), -1
 * unavailable or retained failure. The OS copies the graph into memory of its own before it admits it and reads only that
 * copy afterwards: once this returns 1 the application may reuse or free its buffer. The open states graph_bytes
 * and tensor_bytes (struct ss_npu_config). */
int ss_npu_register_graph(const void *graph,size_t bytes,unsigned *index);
/* An application registering graphs at run time may define this constant to declare the largest assembled command stream,
 * including LINK commands. An absent or zero declaration keeps the legacy reservation of one fetch rounded to a page.
 * The open rounds the declared size plus END padding to a page and reserves it. */
extern const uint32_t ss_npu_graph_command_bytes;
/* Why the last ss_npu_register_graph was refused (-2); zero when it was not. An open with a graph pack has its
 * reservation sized exactly from those graphs and has no room for another:
 * its registration is refused with SS_NPU_REGISTER_SEALED, never by shrinking or sharing what the others hold. */
enum ss_npu_register_refusal {
    SS_NPU_REGISTER_NONE, SS_NPU_REGISTER_NOT_ADMISSIBLE, SS_NPU_REGISTER_TOO_LARGE, SS_NPU_REGISTER_FULL,
    SS_NPU_REGISTER_SEALED, SS_NPU_REGISTER_MEMORY
};
int ss_npu_register_refusal(void);
/* After the final run, repeat until 1 (slot closed and the NPU stopped locally: clocks gated, resets asserted), or a
 * negative failure. Without a queue (sunstone_npu_queue.h) a later ss_npu_run starts the NPU again and runs;
 * the registered graphs stay registered and the slot keeps its loaded graph. The restart takes the first start's thermal
 * admission: a run it refuses returns -2 and leaves the NPU closed. A registration or a model description after CLOSE
 * needs no restart and leaves the NPU closed. The application closes before ss_finish. */
int ss_npu_close(void);
/* Optional diagnostic observer, registered once, before ss_npu_open. Callbacks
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
 * until the OS stops. 1: open, also when it already is with the same depth;
 * -1: refused (another depth, or no memory). The
 * queue holds events from the open on; earlier events are dropped. */
int ss_input_open(uint32_t events);
/* Return 1 with the oldest event. Track keys and buttons by attachment.
 * Unplug discards that attachment's pending presses and motion. Its queued
 * releases still arrive with the original attachment and cleared button
 * and modifier masks. A full queue drops incoming events, including releases.
 * With no event, return 0 while any input device remains, SS_USB_NO_DEVICE
 * if none has attached, or -1 after the last disconnect or before open. */
int ss_input_event(struct ss_input_event *event);
/* Copy the cumulative overflow count since ss_input_open. Returns 1, or -1
 * before the queue opens. */
int ss_input_dropped(uint64_t *events);
/* Main application task: sleep until a class completion or wait_us expires.
 * Call the class operation again after waking; notifications may coalesce. */
void ss_usb_wait(uint32_t wait_us);
/* Main and worker tasks can wait for USB changes to an absolute deadline
 * as in ss_wait_until. Take a snapshot before each attempt so a completion
 * between the attempt and the wait ends the wait immediately. Any USB class
 * can wake the task. Recheck the operation and keep the original deadline.
 *
 *     for (;;) {
 *         uint64_t seen = ss_usb_generation();
 *         result = ss_usb_serial_config_result(sequence);
 *         if (result || ss_counter_ticks()/24 >= until_us) break;
 *         ss_usb_wait_since(seen, until_us);
 *     }
 * A timeout leaves pending requests active. */
uint64_t ss_usb_generation(void);
void ss_usb_wait_since(uint64_t generation, uint64_t until_us);
/* Application tasks: wait to an absolute microsecond deadline in the
 * ss_counter_ticks()/24 epoch. A deadline at or before the current time
 * returns at once; UINT64_MAX waits without one. The main task and workers on
 * CPUs with local deadline timers use a precise timer. An unregistered worker
 * on a CPU without one rounds its timeout up past the deadline to a kernel tick. Wake hints
 * may return early; recheck the operation after each return. */
void ss_wait_until(uint64_t absolute_us);
/* Sleep to a finite deadline in the same epoch. Device hints do not end
 * the sleep. Returns 1 when the deadline has passed, including at entry,
 * or 0 on failure or a deadline at or above UINT64_MAX / 24. The main
 * task retains supervision while blocked and keeps pending device hints
 * for its next event wait. Workers need no event subscription. */
int ss_sleep_until(uint64_t absolute_us);
struct ss_usb_serial_buffer {
    uint64_t token, sequence;
    const uint8_t *data;
    size_t bytes;
    uint64_t attachment; /* Source of this view, valid as an identifier even after detach. */
};
/* Declare the retained receive pages, including the application's held view
 * and completed pages queued behind it. The active USB transfer has a separate
 * page. Returns 1 on admission, 0 pending (repeat after ss_usb_wait), or -1 on
 * refusal. Without a declaration the service can retain one completed page. */
int ss_usb_serial_open(unsigned retained);
/* One consumer takes the oldest ready view. It may hold one per port and
 * release the tokens in any order, including after a disconnect. */
int ss_usb_serial_acquire(struct ss_usb_serial_buffer *buffer);
int ss_usb_serial_release(uint64_t token);
/* Commands require a live nonzero attachment.
 * Each port accepts one write and one configure or control request at a time.
 * Use increasing nonzero sequences across ports for writes and a separate
 * increasing sequence across ports for configure and control. Collect each
 * result by sequence before reusing that port for the same kind of request. */
/* The caller keeps data immutable until write_result returns 1, 2 or -1: 1 written, 2 cancelled by
 * ss_usb_serial_write_cancel, with actual the bytes the device took, -1 failed. A pending write retains ownership even
 * after disconnect until OS drain. ss_finish cancels a write that is still pending: wait for its result first. */
int ss_usb_serial_write_to(uint64_t attachment,uint64_t sequence,const void *data,size_t bytes);
int ss_usb_serial_write_result(uint64_t sequence, size_t *actual);
/* End a pending write, or a pending configure or control request, when the caller's own timeout passes. A USB device
 * may NAK for as long as it likes and the host sets no deadline of its own, so only this call or the device's
 * disconnect ends a request the device does not answer. The host stops the transfer and takes its buffer back from the
 * controller; the result call then returns 2, or the request's own result if it finished first. Other requests, and the
 * device's other endpoints, are untouched. 1 accepted (repeat the result call after ss_usb_wait), -1 when no request
 * with this sequence is pending. */
int ss_usb_serial_write_cancel(uint64_t sequence);
int ss_usb_serial_config_cancel(uint64_t sequence);
struct ss_usb_serial_line {
    uint32_t baud;
    uint8_t bits, parity, stop, rtscts; /* CDC parity/stop encodings */
};
int ss_usb_serial_configure_on(uint64_t attachment,uint64_t sequence,const struct ss_usb_serial_line *line);
int ss_usb_serial_config_result(uint64_t sequence);
/* Set the modem control lines of the attached device: CDC SET_CONTROL_LINE_STATE with wValue `lines` (bit 0 DTR, bit 1
 * RTS); vendor serial bridges take their own equivalent request. Returns as ss_usb_serial_configure_on: 1 queued, 0 repeat
 * after ss_usb_wait, -1 refused or disconnected. The result comes from ss_usb_serial_config_result(sequence): 1 done,
 * 2 cancelled by ss_usb_serial_config_cancel, -1 failed. Control and configure share one sequence space and one
 * outstanding request per port. Configure asserts both lines after it sets the
 * line coding, as a terminal does on open; a later control call sets them as the application needs. */
enum { SS_USB_SERIAL_DTR = 1u, SS_USB_SERIAL_RTS = 2u };
int ss_usb_serial_control_on(uint64_t attachment,uint64_t sequence,unsigned lines);
/* The attached serial device's identity: its vendor and product IDs, its serial-number string (UTF-8, NUL-terminated,
 * empty when the device has none or refuses it in US English, language 0x0409, and cut at 63 bytes on a character
 * boundary) and an attachment number. The number increases on every attach, so a device that resets and enumerates
 * again reads a new one. 1 when a device is attached and identified, 0 while its identity is still being read,
 * SS_USB_NO_DEVICE while none is attached. The halt record counts the device's endpoint halts during this
 * attachment, a transaction error, babble or STALL that the host recovered (Reset Endpoint, Set TR Dequeue,
 * CLEAR_FEATURE(ENDPOINT_HALT), the transfer submitted again): the last halt's xHCI completion code (3 babble, 4
 * transaction error, 6 STALL), endpoint address and endpoint context state when it was reported (2 Halted), and the
 * clears the device accepted. */
struct ss_usb_serial_identity {
    uint64_t attachment;
    uint16_t vid, pid;
    char serial[64];
    uint32_t halts, halt_code, halt_endpoint, halt_state, clears;
    /* USB hub ports from the root outwards, zero padded. A direct device has no hub ports. */
    uint8_t hub_ports[5], interface_number;
};
/* Enumerate by increasing attachment number. Start with after=0, then pass the last
 * number returned. 1 copied, 0 retry, SS_USB_NO_DEVICE at the end. */
int ss_usb_serial_next(uint64_t after,struct ss_usb_serial_identity *identity);
/* Single-device discovery returns -1 if several functions are identified. */
int ss_usb_serial_identity(struct ss_usb_serial_identity *identity);
/* Find the selected function again. A new attachment must have a serial
 * number and match the original descriptors and path. The caller decides
 * when to adopt it. Returns the same status codes as ss_usb_serial_next. */
static inline int ss_usb_serial_follow(const struct ss_usb_serial_identity *selected,
                                       struct ss_usb_serial_identity *out)
{
    if (!selected || !selected->attachment || !out) return -1;
    uint64_t after = selected->attachment - 1;
    struct ss_usb_serial_identity id;
    int r;
    while ((r = ss_usb_serial_next(after, &id)) == 1) {
        if (id.attachment == selected->attachment ||
            (id.vid == selected->vid && id.pid == selected->pid && id.interface_number == selected->interface_number &&
             !__builtin_memcmp(id.hub_ports, selected->hub_ports, sizeof(id.hub_ports)) &&
             id.serial[0] && !__builtin_strncmp(id.serial, selected->serial, sizeof(id.serial)))) {
            *out = id;
            return 1;
        }
        after = id.attachment;
    }
    return r;
}
struct ss_usb_frame_slice { const uint8_t *data; size_t bytes; };
enum { SS_USB_FRAME_MJPEG = 1, SS_USB_FRAME_YUYV = 2 };
struct ss_usb_camera_frame {
    uint64_t token, sequence;
    const struct ss_usb_frame_slice *slices;
    size_t slice_count, bytes;
    /* max_bytes: the stream's negotiated dwMaxVideoFrameSize, the most one frame of this mode can hold. */
    uint32_t width, height, format, max_bytes;
    /* System-counter microseconds at USB frame assembly completion (zero if unavailable).
     * no_slot_drops counts frame starts with no free assembly slot since stream start,
     * sampled at completion. Neither field measures sensor exposure or losses at the camera. */
    uint64_t completed_us, no_slot_drops;
};
/* Declare how many completed camera frames the OS can publish while the
 * client holds earlier frames. Reserve one additional assembly slot in the
 * driver. Returns 1 on admission or -1 on refusal. The first acquire opens
 * one frame for callers that do not declare a depth. */
int ss_usb_camera_open(unsigned frames);
/* One mode the attached camera lists (its MJPEG and uncompressed YUY2 frame descriptors); format SS_USB_FRAME_*, fps_max
 * from its shortest frame interval, rounded to whole frames per second. */
struct ss_usb_camera_mode { uint32_t format, width, height, fps_max; };
/* All attached cameras' modes, largest first (then higher rate and attachment order). Returns the total count
 * (may exceed max), 0 during publication, SS_USB_NO_DEVICE when none is attached, -1 refused. */
int ss_usb_camera_modes(struct ss_usb_camera_mode *modes, unsigned max);
/* Choose the stream mode. A zero field means "any": format 0 any format, width and height 0 the largest, fps 0 the
 * highest that size allows. The largest match across cameras is returned in *chosen. Returns 1,
 * or -1 when no attached camera lists a match. Before an attachment it is kept and applied at attach (*chosen is then *want);
 * while streaming it takes effect at the next start. Without a selection the stream takes the camera's largest mode.
 * One line for the largest: ss_usb_camera_select(&(struct ss_usb_camera_mode){0}, &mode). */
int ss_usb_camera_select(const struct ss_usb_camera_mode *want, struct ss_usb_camera_mode *chosen);
int ss_usb_camera_acquire(struct ss_usb_camera_frame *frame);
int ss_usb_camera_release(uint64_t token);
/* Create an application task in the init hook or from an application task. The stack is an array
 * of stack_words StackType_t elements and the control block is a StaticTask_t. Returns a TaskHandle_t
 * or null on refusal. One bit pins the task. Several bits let it migrate within the mask.
 * FreeRTOS creation calls also inherit the application tag in both contexts. */
void *ss_task_create_static_affinity_set(void (*entry)(void *), const char *name, uint32_t stack_words, void *arg,
                                         unsigned long priority, void *stack, void *tcb, unsigned long affinity);
/* Cores for affinities: the six Cortex-A55 cores are 0 to 5, the two Cortex-A76 cores 6 and 7. */
#define SS_CORE(n) (1u << (n))
#define SS_CORES_A55 0x3fu
#define SS_CORES_A76 0xc0u
/* Set main task placement in the init hook. Defaults are priority 1, a 64 KiB guarded stack and
 * the effective application A55 mask (normally cores 1–5), also used for workers without an affinity.
 * priority is 1 through configMAX_PRIORITIES - 1. stack_bytes is a multiple of 8 and at least 4096.
 * Both placement calls accept nonempty masks of cores 0–7, wholly inside or outside the declared
 * real-time set. Explicit masks can include A76 cores. Pin the NPU queue producer to ss_npu_core().
 * Returns 0 on success or -1 on refusal. A refusal in the init hook prevents application startup.
 * See docs/application-guide.md for priority trade-offs and examples. */
int ss_main_task(unsigned priority, uint32_t stack_bytes, uint32_t affinity);
/* The longest gap between ss_progress calls that supervision allows, in microseconds; 1 s without the call. Init hook only.
 * Returns 0, or -1 outside the init hook or for 0, which also refuses the application's start. */
int ss_progress_window(uint64_t window_us);
/* Copy the result into the OS result record and end this application. The
 * OS keeps running and the record stays readable over the host channel.
 * Refused results (too large) end the application as ss_fail does.
 * A stop of the OS (a `reboot`, `reboot usb` or `halt` command) suspends every task of the application wherever it
 * stands, also inside an OS call, so the application need not finish: its result is whatever ss_finish published
 * before. */
SS_NORETURN void ss_finish(const void *result, size_t bytes);
/* Fail the application with an application-defined detail word: the OS
 * records it as the boot's first failure and stops renewing the watchdog. */
SS_NORETURN void ss_fail(uint32_t detail);
/* Fail the application with a measured operand. The low 12 detail bits identify
 * the check; bits 16..30 retain application context. Value is recorded
 * unchanged in the first-failure breadcrumb. */
SS_NORETURN void ss_fail_value(uint32_t detail,uint32_t value);

/* Provided by the application, named after its registered name with '-'
 * replaced by '_': void <name>_main(void) and the optional
 * void <name>_init(void). <name>_init runs once before the scheduler starts
 * and before the OS creates the main task; it may place the main task
 * (ss_main_task), set the supervision window (ss_progress_window) and create
 * tasks (ss_task_create_static_affinity_set). <name>_main runs in the main
 * task after the OS has authenticated every input. Returning from
 * <name>_main is a failure. */

#ifdef __cplusplus
}
#endif
#endif
