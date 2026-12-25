#ifndef SUNSTONE_CAN_H
#define SUNSTONE_CAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* id contains the identifier only. length counts bytes, including the
 * requested length of a remote frame. Data is absent on a remote frame. */
enum {
    SS_CAN_EXTENDED = 1, SS_CAN_RTR = 2, SS_CAN_FD = 4, SS_CAN_BRS = 8,
    SS_CAN_ESI = 16, SS_CAN_ERROR = 32, SS_CAN_OVERFLOW = 64
};
/* Where the host sampled the 24 MHz system counter. Transport and queue
 * delays separate these observations from the frame's time on the bus. */
enum ss_can_source {
    SS_CAN_USB_RX = 1,    /* USB owner queued a decoded frame or adapter event */
    SS_CAN_USB_GAP,       /* reader observed loss after the queue drained */
    SS_CAN_SPI_RX,        /* MCP2515 status or receive buffer read over SPI */
    SS_CAN_SLCAN_RX       /* completed line decoded by the serial consumer */
};
struct ss_can_frame {
    uint32_t id;
    uint8_t length, flags;
    uint8_t data[64];
    /* Receive only. Writes ignore these fields. SS_CAN_OVERFLOW covers
     * both host drops and controller overruns, which can occur together. */
    uint8_t source;              /* enum ss_can_source */
    uint8_t controller_overflow; /* controller reported loss of unknown size */
    uint32_t sequence;           /* delivered records from zero per open, modulo 2^32 */
    uint32_t dropped;            /* USB queue drops since preceding record, capped at INT32_MAX */
    uint64_t ticks;              /* ss_counter_ticks() at the observation above */
};
struct ss_can_config {
    uint32_t bitrate, data_bitrate;  /* bits/s. Zero data_bitrate selects classic CAN. */
    unsigned listen_only;
};

/* ESI, controller errors and receive overflow are reported by the device.
 * FD carries only lengths with an exact wire representation. */
static inline int ss_can_valid_tx(const struct ss_can_frame *f, int fd)
{
    if (!f || f->id > ((f->flags & SS_CAN_EXTENDED) ? 0x1fffffffu : 0x7ffu) ||
        (f->flags & ~(SS_CAN_EXTENDED | SS_CAN_RTR | SS_CAN_FD | SS_CAN_BRS))) return 0;
    if (!(f->flags & SS_CAN_FD)) return !(f->flags & SS_CAN_BRS) && f->length <= 8;
    if (!fd || (f->flags & SS_CAN_RTR)) return 0;
    unsigned n = f->length;
    return n <= 8 || n == 12 || n == 16 || n == 20 || n == 24 || n == 32 || n == 48 || n == 64;
}

/* One task owns the gs_usb streams. Identify a stream by attachment and channel.
 * Start with after=0, then pass the previous attachment to find the next
 * adapter. Returns 1 found, 0 none,
 * -1 on error. An attachment expires on unplug, even on address reuse. */
struct ss_usb_can_adapter {
    uint64_t attachment;
    uint8_t address, interface_number;
};
int ss_usb_can_next(uint64_t after, struct ss_usb_can_adapter *adapter);

struct ss_usb_can_config {
    uint64_t attachment;
    struct ss_can_config bus;
    unsigned channel;             /* zero-based */
    unsigned rx_frames, tx_frames; /* powers of two, including pending echoes */
};
/* Open and close return 1 when complete, 0 while pending, -1 on failure.
 * Repeat open with the same settings until ready. Use ss_usb_generation
 * and ss_usb_wait_since with an application deadline. Close after a failed
 * open or disconnect. channels returns the reported count once available,
 * even if the channel was out of range, or zero if unknown. */
int ss_usb_can_open(const struct ss_usb_can_config *config);
unsigned ss_usb_can_channels(uint64_t attachment);
int ss_usb_can_close(uint64_t attachment, unsigned channel);
/* Read and write copy one frame. Return 1 on success, 0 when empty/full,
 * -1 on error. A stale write returns SS_CAN_EXPIRED without queuing a result.
 * deadline_us is absolute (ss_counter_ticks()/24), UINT64_MAX for no expiry.
 * The USB owner checks again before submission. After handoff neither USB
 * completion nor transmission on the bus has a guaranteed deadline. */
enum { SS_CAN_EXPIRED = -2 };
int ss_usb_can_read(uint64_t attachment, unsigned channel, struct ss_can_frame *frame);
int ss_usb_can_write(uint64_t attachment, unsigned channel, const struct ss_can_frame *frame, uint64_t deadline_us);
/* Collect one result per accepted write in order. 1 requires USB completion
 * and a matching echo, SS_CAN_EXPIRED means discarded before USB submission,
 * 0 pending, -1 no write or session failure. Close abandons outstanding
 * writes which might have reached the bus. */
int ss_usb_can_write_result(uint64_t attachment, unsigned channel);

#ifdef __cplusplus
}
#endif
#endif
