#ifndef SUNSTONE_HOST_H
#define SUNSTONE_HOST_H
/* SunstoneOS host frame and result layouts for the OS and host tools
 * (docs/designs/app-abi.md). Applications do not read these records; they
 * use include/sunstone_app.h. */
#include <stddef.h>
#include <stdint.h>
#ifndef SS_STATIC_ASSERT
#ifdef __cplusplus
#define SS_STATIC_ASSERT static_assert
#else
#define SS_STATIC_ASSERT _Static_assert
#endif
#endif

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
 * but USB0, the PMIC and thermal has stopped and published its report. argument is the address, count the bytes (at
 * most a reply page; the reply's payload may be shorter, its total says how many), flags and offset 0. The OS reads only
 * memory its own table maps identically as Normal memory (write-back or non-cacheable) and refuses any other range. The
 * host reads the result's output regions and the OS's records with it before it stops the board (tools/board_images.py). */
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
 * published record, which the OS took below 4 GiB for an application that declares a larger result (ss_result_bytes)
 * and ss_finish fills. */
enum { SS_RESULT_FINISHED = 1, SS_RESULT_FAILED = 2, SS_RESULT_PUBLISHED = 3 };
/* The host matches a result to its run by the epoch alone. reserved is zero; until 2026-12-14 it held the boot's
 * generation, which the host no longer reads. */
struct ss_result {
    uint64_t magic, version, bytes;  /* bytes: header plus payload capacity */
    uint64_t epoch, reserved, status, payload_bytes;
};
SS_STATIC_ASSERT(sizeof(struct ss_result) == 56 && offsetof(struct ss_result, status) == 40 &&
    offsetof(struct ss_result, payload_bytes) == 48, "ss_result layout");

/* The payload of a result whose status is SS_RESULT_FAILED, which images
 * wrote before a failure return to the boot ROM, until 2026-12-13. Now a failure is in the RTC words only. Site,
 * value and caller are the words of the first-failure breadcrumb
 * (sunstone_crumb.h), so the RTC record and this record describe one event.
 * Context is 1 for a failure after the scheduler started, 2 for a failure
 * before it and 3 for a software-detected fault. */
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
