/* gs_usb wire format, as used by Linux v6.12 drivers/net/can/usb/gs_usb.c */
#include "gs-wire.h"
#include <string.h>

static uint32_t le32(const uint8_t *p) {
  return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t x) {
  for (unsigned i = 0; i < 4; i++)
    p[i] = (uint8_t)(x >> (8 * i));
}

int gs_timing(const uint8_t *limits, uint32_t bitrate, uint8_t out[20]) {
  uint32_t clock = le32(limits);
  uint32_t min1 = le32(limits + 4), max1 = le32(limits + 8);
  uint32_t min2 = le32(limits + 12), max2 = le32(limits + 16);
  uint32_t sjw_max = le32(limits + 20), first = le32(limits + 24);
  uint32_t last = le32(limits + 28), step = le32(limits + 32);
  if (!clock || !bitrate || clock % bitrate || !min1 || min1 > max1 ||
      !min2 || min2 > max2 || !sjw_max || !first || first > last || !step)
    return 0;

  /* One bit spans brp * (1 + tseg1 + tseg2) clocks. Only factor pairs
   * can match. This bounds work even if the adapter reports huge limits. */
  uint32_t clocks = clock / bitrate;
  unsigned target = bitrate > 800000 ? 750 : bitrate > 500000 ? 800 : 875;
  uint64_t best = UINT64_MAX;
  uint32_t brp = 0, tseg1 = 0, tseg2 = 0;
  for (uint32_t d = 1; (uint64_t)d * d <= clocks; d++) {
    if (clocks % d)
      continue;
    uint32_t other = clocks / d;
    for (unsigned i = 0; i < 2; i++) {
      uint32_t p = i ? other : d, n = i ? d : other;
      if (p < first || p > last || (p - first) % step ||
          n <= (uint64_t)min1 + min2 || n > 1ULL + max1 + max2)
        continue;

      /* Sample after sync and tseg1. Clamp to both segment ranges.
       * Compare errors in thousandths of a clock, favoring more quanta. */
      uint32_t lo = 1 + min1, hi = n - min2;
      if (n - lo > max2)
        lo = n - max2;
      if (hi - 1 > max1)
        hi = 1 + max1;
      uint64_t ideal = (uint64_t)n * target;
      uint32_t sample = (ideal + 499) / 1000;
      sample = sample < lo ? lo : sample > hi ? hi : sample;
      uint64_t actual = (uint64_t)sample * 1000;
      uint64_t error = (actual > ideal ? actual - ideal : ideal - actual) * p;
      if (error < best || (error == best && p < brp)) {
        best = error;
        brp = p;
        tseg1 = sample - 1;
        tseg2 = n - sample;
      }
    }
  }
  if (!brp)
    return 0;
  put32(out, tseg1 / 2);
  put32(out + 4, tseg1 - tseg1 / 2);
  put32(out + 8, tseg2);
  put32(out + 12, 1); /* One quantum of resynchronization fits both phases. */
  put32(out + 16, brp);
  return 1;
}

#define CAN_EFF 0x80000000u
#define CAN_RTR 0x40000000u
#define CAN_ERR 0x20000000u
enum { GS_OVERFLOW = 1, GS_FD = 2, GS_BRS = 4, GS_ESI = 8 };
enum { GS_HEADER = 12, GS_CLASSIC_SIZE = 20, GS_FD_SIZE = 76 };
static const uint8_t dlc_bytes[] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64};

int gs_encode(uint8_t *out, const struct ss_can_frame *frame, uint32_t echo, int fd, uint8_t channel) {
  if (echo == UINT32_MAX || !ss_can_valid_tx(frame, fd))
    return 0;
  uint32_t id = frame->id;
  uint8_t flags = frame->flags;
  if (flags & SS_CAN_EXTENDED)
    id |= CAN_EFF;
  if (flags & SS_CAN_RTR)
    id |= CAN_RTR;
  uint8_t dlc = frame->length;
  if (dlc > 8)
    dlc = dlc <= 24 ? 6 + dlc / 4 : 11 + dlc / 16;
  /* Even a classic frame occupies the negotiated TX slot in FD mode. */
  int bytes = fd ? GS_FD_SIZE : GS_CLASSIC_SIZE;
  put32(out, echo);
  put32(out + 4, id);
  out[8] = dlc;
  out[9] = channel;
  out[10] = ((flags & SS_CAN_FD) ? GS_FD : 0) |
            ((flags & SS_CAN_BRS) ? GS_BRS : 0);
  out[11] = 0;
  unsigned payload = flags & SS_CAN_RTR ? 0 : frame->length;
  memcpy(out + GS_HEADER, frame->data, payload);
  memset(out + GS_HEADER + payload, 0, bytes - GS_HEADER - payload);
  return bytes;
}

int gs_decode(struct ss_can_frame *frame, uint32_t *echo, const uint8_t *in,
              size_t bytes, int fd, uint8_t channel) {
  if (bytes != GS_CLASSIC_SIZE && !(fd && bytes == GS_FD_SIZE))
    return 0;
  uint32_t id = le32(in + 4);
  uint8_t dlc = in[8], flags = in[10];
  if (in[9] != channel || dlc > 15 || (flags & ~(GS_OVERFLOW | GS_FD | GS_BRS | GS_ESI)))
    return 0;
  if (flags & GS_FD) {
    if (bytes != GS_FD_SIZE || (id & (CAN_RTR | CAN_ERR)))
      return 0;
  } else if (flags & (GS_BRS | GS_ESI)) {
    return 0;
  }
  if ((id & CAN_ERR) && (id & (CAN_RTR | CAN_EFF)))
    return 0;
  uint32_t value = id & 0x1fffffffu;
  if (!(id & (CAN_EFF | CAN_ERR)) && value > 0x7ff)
    return 0;

  *echo = le32(in);
  frame->id = value;
  frame->flags = ((id & CAN_EFF) ? SS_CAN_EXTENDED : 0) |
                 ((id & CAN_RTR) ? SS_CAN_RTR : 0) |
                 ((id & CAN_ERR) ? SS_CAN_ERROR : 0) |
                 ((flags & GS_FD) ? SS_CAN_FD : 0) |
                 ((flags & GS_BRS) ? SS_CAN_BRS : 0) |
                 ((flags & GS_ESI) ? SS_CAN_ESI : 0) |
                 ((flags & GS_OVERFLOW) ? SS_CAN_OVERFLOW : 0);
  /* Classical CAN permits DLC 9..15 with eight data bytes. */
  frame->length = flags & GS_FD ? dlc_bytes[dlc] : dlc > 8 ? 8 : dlc;
  unsigned payload = id & CAN_RTR ? 0 : frame->length;
  memcpy(frame->data, in + GS_HEADER, payload);
  memset(frame->data + payload, 0, sizeof(frame->data) - payload);
  return 1;
}
