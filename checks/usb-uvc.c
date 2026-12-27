/* SPDX-License-Identifier: GPL-2.0-only */
#include "sunstone_usb_uvc.h"
#include "usb-uvc-c270.h"
#include "usb-uvc-capture.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static unsigned releases;
static void release(void *c, void *p) {
  (void)c;
  (void)p;
  releases++;
}
static uint64_t clock_us;
static int now_us(uint64_t *out) {
  *out = ++clock_us;
  return 1;
}
int main(void) {
  struct sunstone_uvc_ops ops = {.release = release, .now_us = now_us};
  struct sunstone_uvc s;
  struct sunstone_uvc_frame storage[8];
  assert(sunstone_uvc_probe_size(0x100) == 26 &&
         sunstone_uvc_probe_size(0x110) == 34 &&
         sunstone_uvc_probe_size(0x150) == 48);
  struct sunstone_uvc_catalog c = {
      .version = 0x150,
      .alts = 2,
      .alt = {{1, 1, 0x81, 1, 1, 512}, {1, 2, 0x81, 1, 1, 1024}}};
  struct sunstone_uvc_mode m = {
      SUNSTONE_UVC_MJPEG, 1, 1, 1, 640, 480, 333333, 4096};
  uint8_t first[] = {2, 0, 0xff, 0xd8}, last[] = {2, 2, 0xff, 0xd9};
  assert(sunstone_uvc_init(&s, &ops, 7, 4096, storage, 8) == 0);
  assert(!sunstone_uvc_payload(&s, 7, first, sizeof(first), first, 0));
  assert(!sunstone_uvc_payload(&s, 7, last, sizeof(last), last, 0));
  const struct sunstone_uvc_frame *f = sunstone_uvc_acquire(&s);
  assert(f && f->bytes == 4 && f->slices == 2 &&
         f->slice[0].data == first + 2 && !releases);
  assert(f->completed_us == 1 && !f->no_slot_drops);
  sunstone_uvc_disconnect(&s);
  assert(!releases);
  assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence) && releases == 2);
  assert(sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence) < 0);
  assert(sunstone_uvc_payload(&s, 7, first, sizeof(first), first, 0) < 0 &&
         releases == 3);
  assert(sunstone_uvc_init(&s, &ops, 8, 3, storage, 8) == 0);
  assert(!sunstone_uvc_payload(&s, 8, first, sizeof(first), first, 0));
  assert(sunstone_uvc_payload(&s, 8, last, sizeof(last), last, 0) < 0 &&
         releases == 5);
  uint8_t malformed[] = {1, 0};
  assert(sunstone_uvc_payload(&s, 8, malformed, 2, malformed, 0) < 0);
  uint8_t fresh[] = {2, 3, 42};
  assert(sunstone_uvc_payload(&s, 8, fresh, 3, fresh, 0) < 0);
  fresh[1] = 2;
  assert(!sunstone_uvc_payload(&s, 8, fresh, 3, fresh, 0));
  f = sunstone_uvc_acquire(&s);
  assert(f && f->bytes == 1 && f->slice[0].data[0] == 42);
  assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence));
  assert(sunstone_uvc_init(&s, &ops, 9, 16, storage, 8) == 0);
  uint8_t complete[8][3];
  const struct sunstone_uvc_frame *held[8];
  for (unsigned i = 0; i < 8; i++) {
    complete[i][0] = 2;
    complete[i][1] = (uint8_t)(2 | (i & 1));
    complete[i][2] = (uint8_t)i;
    assert(!sunstone_uvc_payload(&s, 9, complete[i], sizeof(complete[i]), complete[i], 0));
    held[i] = sunstone_uvc_acquire(&s);
    assert(held[i] && held[i]->slice[0].data[0] == i);
  }
  fresh[1] = 2;
  assert(sunstone_uvc_payload(&s, 9, fresh, 3, fresh, 0) < 0);
  /* More payloads for the same rejected frame do not count as more drops. */
  assert(sunstone_uvc_payload(&s, 9, fresh, 3, fresh, 0) < 0);
  assert(s.no_slot_drops == 1 && !held[7]->no_slot_drops);
  assert(!sunstone_uvc_release_ticket(&s, held[0], held[0]->generation, held[0]->sequence));
  assert(!sunstone_uvc_payload(&s, 9, complete[1], 3, complete[1], 0));
  f = sunstone_uvc_acquire(&s);
  assert(f && f->no_slot_drops == 1 && f->completed_us == held[7]->completed_us + 1);
  assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence));
  sunstone_uvc_disconnect(&s);
  for (unsigned i = 1; i < 8; i++) {
    assert(held[i]->slice[0].data[0] == i);
    assert(!sunstone_uvc_release_ticket(&s, held[i], held[i]->generation, held[i]->sequence));
  }
  struct sunstone_uvc_negotiation negotiation;
  c.version = 0x110;
  c.alts = 1;
  c.alt[0] = (struct sunstone_uvc_alt){1, 2, 0x81, 1, 1, 1024};
  assert(sunstone_uvc_negotiate_begin(&negotiation, &c, &m) == 1 &&
         negotiation.length == 34);
  assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 34) == 1 &&
         negotiation.setup[1] == 0x81);
  negotiation.data[22] = 0;
  negotiation.data[23] = 4;
  assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 34) == 1 &&
         negotiation.setup[3] == 2);
  assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 34) == 1 &&
         negotiation.setup[1] == 11);
  assert(!sunstone_uvc_negotiate_complete(&negotiation, 0, 0));
  /* The default bulk alternate is already active after SET_CONFIGURATION. */
  c.alt[0] = (struct sunstone_uvc_alt){1, 0, 0x81, 2, 0, 512};
  assert(sunstone_uvc_negotiate_begin(&negotiation, &c, &m) == 1);
  assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 34) == 1);
  negotiation.data[23] = 4;
  assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 34) == 1 &&
         negotiation.setup[3] == 2);
  assert(!sunstone_uvc_negotiate_complete(&negotiation, 0, 34));
  /* Truncated descriptors and zero lengths must terminate with failure. */
  uint8_t bad[] = {0, 4};
  assert(sunstone_uvc_descriptors(&c, bad, sizeof(bad)) < 0);
  assert(!sunstone_uvc_descriptors(&c, c270_descriptors,
                                   sizeof(c270_descriptors)));
  assert(c.version == 0x100 && c.modes == 38 && c.alts == 11);
  assert(c.mode[0].format == SUNSTONE_UVC_YUYV && c.mode[0].width == 640 &&
         c.mode[0].height == 480 && c.mode[0].max_frame == 614400);
  assert(c.mode[19].format == SUNSTONE_UVC_MJPEG && c.mode[19].width == 640 &&
         c.mode[19].height == 480);
  assert(c.alt[10].capacity == 3060 && c.alt[10].alt == 11);
  for (unsigned i = 0; i < sizeof(captured_probes) / sizeof(captured_probes[0]);
       i++) {
    const unsigned format = captured_probes[i].format,
                   frame = captured_probes[i].frame;
    struct sunstone_uvc_mode mode = c.mode[(format - 1) * 19 + frame - 1];
    mode.interval = captured_probes[i].interval;
    assert(sunstone_uvc_negotiate_begin(&negotiation, &c, &mode) == 1);
    assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 26) == 1);
    negotiation.data[12] = (uint8_t)captured_probes[i].quality;
    for (unsigned b = 0; b < 4; b++) {
      negotiation.data[18 + b] =
          (uint8_t)(captured_probes[i].maximum >> (8 * b));
      negotiation.data[22 + b] =
          (uint8_t)(captured_probes[i].payload >> (8 * b));
    }
    assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 26) == 1);
    assert(negotiation.alt.alt == 11 && negotiation.alt.capacity == 3060);
    assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 26) == 1);
    assert(!sunstone_uvc_negotiate_complete(&negotiation, 0, 0));
  }
  assert(sunstone_uvc_init(&s, &ops, 12, 10000, storage, 8) == 0);
  uint8_t bulk_start[] = {2, 2, 10, 20}, bulk_end[] = {30, 40};
  assert(!sunstone_uvc_payload_fragment(&s, 12, bulk_start, 4, bulk_start, 0, 1,
                                        0));
  assert(!sunstone_uvc_acquire(&s));
  assert(
      !sunstone_uvc_payload_fragment(&s, 12, bulk_end, 2, bulk_end, 0, 0, 1));
  f = sunstone_uvc_acquire(&s);
  assert(f && f->bytes == 4 && f->slices == 2 && f->slice[1].data[1] == 40);
  assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence));
  assert(sunstone_uvc_init(&s, &ops, 13, 100, storage, 8) == 0);
  uint8_t error_start[] = {2, 1, 42}, error_end[] = {2, 3, 43},
          recovered[] = {2, 2, 44};
  assert(sunstone_uvc_payload(&s, 13, error_start, 3, error_start, -1) < 0);
  assert(sunstone_uvc_payload(&s, 13, error_end, 3, error_end, 0) < 0);
  assert(!sunstone_uvc_acquire(&s));
  assert(!sunstone_uvc_payload(&s, 13, recovered, 3, recovered, 0));
  f = sunstone_uvc_acquire(&s);
  assert(f && f->bytes == 1 && f->slice[0].data[0] == 44);
  assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence));
  /* Empty intervals (zero-length packets) before and inside a frame are released and leave it whole. */
  {
    uint8_t start[] = {2, 1, 45}, end[] = {2, 3, 46}, empty[1];
    const unsigned before = releases;
    assert(!sunstone_uvc_payload(&s, 13, empty, 0, empty, 0));
    assert(!sunstone_uvc_payload(&s, 13, start, 3, start, 0));
    assert(!sunstone_uvc_payload(&s, 13, empty, 0, empty, 0));
    assert(!sunstone_uvc_payload(&s, 13, end, 3, end, 0));
    f = sunstone_uvc_acquire(&s);
    assert(f && f->bytes == 2 && f->slices == 2 && f->slice[0].data[0] == 45 &&
           f->slice[1].data[0] == 46 && releases == before + 2);
    assert(!sunstone_uvc_release_ticket(&s, f, f->generation, f->sequence));
  }
  /* The selection rule (sunstone_uvc_select) on a fake catalog: YUYV 640x480 at 30 and 15 fps, YUYV 1920x1080 at 5,
   * MJPEG 1920x1080 at 30 and 15, MJPEG 1280x720 continuous 5 to 30 in steps of 333333 (100 ns), MJPEG 640x480 at 30. */
  static struct sunstone_uvc_catalog k;
  memset(&k, 0, sizeof(k));
  const struct sunstone_uvc_mode fake[] = {
      {SUNSTONE_UVC_YUYV, 1, 1, 1, 640, 480, 333333, 614400},
      {SUNSTONE_UVC_YUYV, 1, 2, 1, 1920, 1080, 2000000, 4147200},
      {SUNSTONE_UVC_MJPEG, 2, 1, 1, 1920, 1080, 333333, 4147200},
      {SUNSTONE_UVC_MJPEG, 2, 2, 1, 1280, 720, 333333, 1843200},
      {SUNSTONE_UVC_MJPEG, 2, 3, 1, 640, 480, 333333, 614400}};
  k.modes = 5;
  memcpy(k.mode, fake, sizeof(fake));
  k.intervals[0].count = 2; k.discrete[0] = 333333; k.discrete[1] = 666666;
  k.intervals[1].offset = 2; k.intervals[1].count = 1; k.discrete[2] = 2000000;
  k.intervals[2].offset = 3; k.intervals[2].count = 2; k.discrete[3] = 666666; k.discrete[4] = 333333;
  k.intervals[3].minimum = 333333; k.intervals[3].maximum = 2000000; k.intervals[3].step = 333333;
  k.intervals[4].count = 1;
  uint32_t iv = 0;
  assert(sunstone_uvc_fps_max(&k, 1) == 5 && sunstone_uvc_fps_max(&k, 2) == 30 && sunstone_uvc_fps_max(&k, 3) == 30);
  /* Exact match, the continuous range giving 15 fps. */
  assert(sunstone_uvc_select(&k, SUNSTONE_UVC_MJPEG, 1280, 720, 15, &iv) == 3 && iv == 666666);
  /* Any format, the largest: both 1920x1080 modes, MJPEG for its higher rate, at that rate. */
  assert(sunstone_uvc_select(&k, 0, 0, 0, 0, &iv) == 2 && iv == 333333);
  /* A size and fps 0: the highest rate that size allows, per format. */
  assert(sunstone_uvc_select(&k, 0, 1920, 1080, 0, &iv) == 2 && iv == 333333);
  assert(sunstone_uvc_select(&k, SUNSTONE_UVC_YUYV, 1920, 1080, 0, &iv) == 1 && iv == 2000000);
  /* A rate only: the largest mode that lists it. */
  assert(sunstone_uvc_select(&k, 0, 0, 0, 5, &iv) == 1 && iv == 2000000);
  /* No match: the size in that format, a rate the size lacks, a rate off the continuous steps. */
  iv = 7;
  assert(sunstone_uvc_select(&k, SUNSTONE_UVC_YUYV, 1280, 720, 0, &iv) == -1 && iv == 7);
  assert(sunstone_uvc_select(&k, SUNSTONE_UVC_MJPEG, 1920, 1080, 60, &iv) == -1);
  assert(sunstone_uvc_select(&k, SUNSTONE_UVC_MJPEG, 1280, 720, 7, &iv) == -1);
  /* Only the last frame has the preferred width and only alternate 17
   * can carry its negotiated payload. All descriptors fit one enumeration. */
  {
    uint8_t config[SUNSTONE_UVC_CONFIG_BYTES] = {
        9,4,0,0,0,14,1,0,0, 5,0x24,1,0,1, 9,4,1,0,0,14,2,0,0,
        11,0x24,6,1,65,0,1,0,0,0,0};
    unsigned at = 34;
    for (unsigned i = 1; i <= 65; i++) {
      uint8_t frame[30] = {30,0x24,7,i,0,i,1,240,0,[17]=1,[19]=4,
                           [21]=0x15,0x16,5,0,1,0x15,0x16,5,0};
      memcpy(config+at, frame, sizeof(frame));
      at += sizeof(frame);
    }
    for (unsigned i = 1; i <= 17; i++) {
      uint8_t alt[] = {9,4,1,i,1,14,2,0,0, 7,5,0x81,1,0,i==17?4:2,1};
      memcpy(config+at, alt, sizeof(alt));
      at += sizeof(alt);
    }
    assert(!sunstone_uvc_descriptors(&c, config, at));
    assert(c.modes == 65 && c.alts == 17);
    assert(sunstone_uvc_choose(&c, 0, 0, 0, 30, &m) == &c && m.frame == 65);
    assert(sunstone_uvc_negotiate_begin(&negotiation, &c, &m) == 1);
    assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 26) == 1);
    negotiation.data[23] = 4;
    assert(sunstone_uvc_negotiate_complete(&negotiation, 0, 26) == 1 && negotiation.alt.alt == 17);
  }
  /* An uncompressed frame that ends short is dropped at its end: its buffers return at once. */
  {
    uint8_t part[] = {2, 2, 1, 2, 3};
    const unsigned before = releases;
    assert(sunstone_uvc_init(&s, &ops, 12, 4096, storage, 8) == 0);
    s.expected_frame = 8;
    assert(!sunstone_uvc_payload(&s, 12, part, sizeof(part), part, 0));
    assert(!sunstone_uvc_acquire(&s) && releases == before + 1);
  }
  puts("UVC: probe layouts, negotiated bandwidth, zero-copy bytes, detach "
       "leases, overflow, malformed payload, backpressure and mode selection passed");
  return 0;
}
