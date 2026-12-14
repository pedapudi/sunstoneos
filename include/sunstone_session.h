#ifndef SUNSTONE_SESSION_H
#define SUNSTONE_SESSION_H
/* SunstoneOS session, host frame and result layouts for the OS, the stage-2
 * loader and host tools (docs/designs/app-abi.md). Applications do not read
 * these records; they use include/sunstone_app.h. */
#include <stddef.h>
#include <stdint.h>
#ifndef SS_STATIC_ASSERT
#ifdef __cplusplus
#define SS_STATIC_ASSERT static_assert
#else
#define SS_STATIC_ASSERT _Static_assert
#endif
#endif

/* The typed session starts with the 592-byte board prefix (struct a733_board_session),
 * this header, then `extents` typed extents, each padded to 8 bytes. The
 * stage-2 loader checks `bytes` and the prefix identity, stamps the prefix
 * epoch and binds the SHA-256 of the first `bytes` bytes into the contract;
 * it bounds every extent and requires zero persisted board and CPU-grant
 * epochs before watchdog arming. OS admission validates service policy. */
#define SS_SESSION_PREFIX_BYTES 592u
#define SS_SESSION_MAGIC UINT64_C(0x324e4f4953534553) /* "SESSION2" */
#define SS_SESSION_VERSION 1u
/* The loader compares the four SID words' digest with the prefix
 * sid_evidence. OS admission requires this flag when the grant has no USB
 * storage, the recorded mode that today's loader binds to the board. */
#define SS_SESSION_BIND_SID 1u
struct ss_session_header {
    uint64_t magic, version;
    uint32_t bytes;                 /* complete session, prefix included */
    uint32_t extents;
    uint32_t devices;               /* granted SS_DEVICE_* bitmap */
    uint32_t flags;                 /* SS_SESSION_* */
    uint8_t image_sha256[32];       /* the image's build identity (a733_smp_build_id) */
};
struct ss_extent {
    uint32_t type;
    uint32_t bytes;                 /* payload bytes that follow */
};
/* OS service extents carry today's records unchanged: thermal facts, the I2S
 * receive facts (whose capture_samples is the capture length), the NPU
 * client facts and the CPU clock grant. Admission loads a copy of the grant
 * with the prefix epoch stamped in when the grant names clusters. */
enum {
    SS_EXTENT_THERMAL = 1, SS_EXTENT_AUDIO = 2, SS_EXTENT_NPU = 3, SS_EXTENT_CPU_GRANT = 4, SS_EXTENT_JPEG = 5, SS_EXTENT_USB_MEMORY = 6,
    SS_EXTENT_DMA = 7,             /* adopted DMA0 RAM-copy service facts */
    SS_EXTENT_INPUTS = 16,          /* struct ss_input_fact per input, in run-description order */
    SS_EXTENT_OUTPUTS = 17,         /* struct ss_output_fact per output, in run-description order */
    SS_EXTENT_RUN = 18,             /* struct ss_run_fact: the run's deadlines and result size */
    SS_EXTENT_LARGE = 19,           /* struct ss_large_region per large region, in index order (sunstone_large.h) */
    SS_EXTENT_TIME = 20             /* struct ss_time_server_fact: the time client's declared server */
};
/* Optional USB class NC-pool geometry and read-only application alias.
 * The evidence field preserves the wire layout for host records; the image
 * checks geometry only. The runner establishes physical launch authority. */
struct ss_usb_memory_extent {
    uint64_t version, base, bytes, alias;
    uint8_t evidence[32];
};
SS_STATIC_ASSERT(sizeof(struct ss_usb_memory_extent)==64,"USB memory extent layout");
/* The time client's declared server (network/sntp.h, docs/designs/wall-clock.md), which it tries after the servers DHCP
 * option 42 lists: an IPv4 unicast address, most significant byte first, and its UDP port. Only a session that grants
 * the radio declares one; without it and without option 42 the wall clock stays unsynchronized. */
struct ss_time_server_fact {
    uint8_t address[4];
    uint16_t port;
    uint16_t reserved;
};
SS_STATIC_ASSERT(sizeof(struct ss_time_server_fact) == 8, "time server extent layout");
/* The run description (tools/session.py builds it from the run description of the harness).
 * The host places each input and output in the application window (0x44000000 to 0x47000000) or in upper memory
 * (from 0x48000000, on a 2 MiB boundary), and admission refuses one outside those areas or overlapping another. An input
 * is the host's upload: the main task authenticates its bytes against sha256 before <name>_main, and upper memory maps
 * it read-only. Admission takes an output's memory and zeroes it; the host reads it back after the run. The grant's
 * region spans list the inputs, then the outputs. */
struct ss_input_fact {
    uint64_t address, bytes;
    uint8_t sha256[32];
};
struct ss_output_fact {
    uint64_t address, bytes;
};
/* run_us bounds the run from the start of <name>_main (0: the session lifetime bounds it); the CPU return keeps
 * return_reserve_us before the session deadline; result_bytes is the most that ss_finish may publish, and admission
 * takes a record of that size below 4 GiB, where the runner's 32-bit FEL reads reach it. */
struct ss_run_fact {
    uint64_t run_us, return_reserve_us, result_bytes;
};
SS_STATIC_ASSERT(sizeof(struct ss_session_header) == 64 && offsetof(struct ss_session_header, devices) == 24 &&
    offsetof(struct ss_session_header, image_sha256) == 32, "ss_session_header layout");
SS_STATIC_ASSERT(sizeof(struct ss_extent) == 8 && sizeof(struct ss_input_fact) == 48 && sizeof(struct ss_output_fact) == 16 &&
    sizeof(struct ss_run_fact) == 24, "ss_extent layout");

/* Host channel frame header: today's 64-byte USB0 response header. */
#define SS_FRAME_MAGIC UINT32_C(0x424d494d)
/* OS operations: 0x05..0x08 (fault, NPU, thermal and performance reports,
 * with today's numbers) and 0x80..0xff for new ones. */
#define SS_HOST_OS_REPORT_FIRST 0x05u
#define SS_HOST_OS_REPORT_LAST 0x08u
#define SS_HOST_OS_FIRST 0x80u
/* Paged read of the complete ss_result record, including its header. */
#define SS_HOST_RESULT_OP 0x80u
/* One OS shell command line (apps/os/console.c; tools/usb0_console.py). A request with SS_HOST_CONSOLE_RUN in flags starts
 * a command: argument is the line's length, 1 to SS_HOST_CONSOLE_LINE_MAX bytes, and the line follows the request on the
 * OUT endpoint. A request with flags 0 asks for the running command's next output. count bounds a reply's payload. The
 * reply comes once output exists or the command has finished: state SS_HOST_CONSOLE_OUTPUT carries output of a command
 * still running, SS_HOST_CONSOLE_DONE carries the last output and the exit status in total. offset counts the command's
 * output bytes before this frame. A RUN while a command runs ends that command and drops its output. */
#define SS_HOST_CONSOLE_OP 0x81u
#define SS_HOST_CONSOLE_RUN 1u
#define SS_HOST_CONSOLE_LINE_MAX 256u
/* The host's bulk wait for a console frame, and the bound of each of its OUT transfers: a host that gets no frame in this
 * time sends the same request again, so a waiting host asks at least once a wait plus a transfer. The OS ends a running
 * command whose host has not asked for that long (status 124): the host has gone (D9, the USB0 bound is the host's). */
#define SS_HOST_CONSOLE_WAIT_MS 1000u
enum { SS_HOST_CONSOLE_OUTPUT = 0, SS_HOST_CONSOLE_DONE = 1 };
/* A read of memory by physical address, in a halt's quiet state only (apps/os/cpu-return.c os_stop_halted): every owner
 * but USB0, the PMIC and thermal has stopped and published its report, and the radio has wiped the Wi-Fi credential.
 * argument is the address, count the bytes (at most a reply page; the reply's payload may be shorter, its total says
 * how many), flags and offset 0. The OS reads only memory its own table maps identically as Normal memory (write-back
 * or non-cacheable) and refuses any other range. The host reads the result's output regions and the OS's records with
 * it before it stops the board (tools/board_images.py). */
#define SS_HOST_MEMORY_OP 0x82u
/* The OS answers a request it refuses with a header frame of state SS_HOST_REFUSED, the request's op, and the reason as
 * text in the payload, and keeps serving. */
#define SS_HOST_REFUSED 2u
/* The vendor control request (OUT, device recipient, wValue, wIndex and wLength 0) that resets the channel: the OS drops
 * any request, reply or command in progress and both FIFOs. A host sends it after opening the device. */
#define SS_HOST_RESET_REQUEST 0x01u
struct ss_host_frame {
    uint32_t magic, version, state, bytes, total, offset, storage, op;
    uint64_t epoch, generation;
    uint8_t tag[16];
};
SS_STATIC_ASSERT(sizeof(struct ss_host_frame) == 64 && offsetof(struct ss_host_frame, epoch) == 32 &&
    offsetof(struct ss_host_frame, tag) == 48, "ss_host_frame layout");

/* OS-owned result record that ss_finish writes; the payload follows. */
#define SS_RESULT_MAGIC UINT64_C(0x31544c5553455241) /* "ARESULT1" */
#define SS_RESULT_VERSION 1u
/* SS_RESULT_PUBLISHED: the record is the image's fixed one, and its 16-byte payload is the address and size of the
 * published record, which the OS took below 4 GiB at admission and ss_finish fills. */
enum { SS_RESULT_FINISHED = 1, SS_RESULT_FAILED = 2, SS_RESULT_PUBLISHED = 3 };
struct ss_result {
    uint64_t magic, version, bytes;  /* bytes: header plus payload capacity */
    uint64_t epoch, generation, status, payload_bytes;
};
SS_STATIC_ASSERT(sizeof(struct ss_result) == 56 && offsetof(struct ss_result, status) == 40 &&
    offsetof(struct ss_result, payload_bytes) == 48, "ss_result layout");

/* The payload of a result whose status is SS_RESULT_FAILED. The OS writes it
 * once, for the first failure, before a failure return to the boot ROM. Site,
 * value and caller are the words of the first-failure breadcrumb
 * (sunstone_crumb.h), so the RTC record and this record describe one event.
 * Context is 1 for a failure after the scheduler started, 2 for a failure
 * before it and 3 for a software-detected fault. Generation is zero when the
 * failure precedes the sealed session. */
#define SS_FAILURE_MAGIC UINT64_C(0x3130454c49414653) /* "SFAILE01" */
#define SS_FAILURE_VERSION 2u
enum { SS_FAILURE_RUNNING = 1, SS_FAILURE_STARTUP = 2, SS_FAILURE_FAULT = 3 };
struct ss_failure {
    uint64_t magic;
    uint32_t version, context;
    uint64_t value;
    uint64_t caller;
    uint32_t core, site;
    uint64_t counter;                /* generic counter ticks at the failure */
};
SS_STATIC_ASSERT(sizeof(struct ss_failure) == 48 && offsetof(struct ss_failure, caller) == 24 &&
    offsetof(struct ss_failure, counter) == 40, "ss_failure layout");
#endif
