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
struct ss_can_frame {
    uint32_t id;
    uint8_t length, flags;
    uint8_t data[64];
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

/* USB gs_usb interface zero, CAN channel zero. One application task owns
 * the stream. Open and close return 1 when complete, 0 while pending,
 * -1 on failure. Repeat open with the same settings until ready.
 * Use ss_usb_generation and ss_usb_wait_since with an application deadline.
 * A disconnect ends the session. Close before reopening on a replacement. */
int ss_usb_can_open(const struct ss_can_config *config);
int ss_usb_can_close(void);
/* Read copies one frame. Write copies one request. Each returns 1 on
 * success, 0 when empty/busy or -1 on error. Read the result before the
 * next write. A result of 1 requires a matching device echo. Close to
 * abandon a pending echo. An abandoned frame might have reached the bus. */
int ss_usb_can_read(struct ss_can_frame *frame);
int ss_usb_can_write(const struct ss_can_frame *frame);
int ss_usb_can_write_result(void);

#ifdef __cplusplus
}
#endif
#endif
