#ifndef SUNSTONE_CSI_CAMERA_H
#define SUNSTONE_CSI_CAMERA_H
/* The board's MIPI CSI-2 cameras through the OS camera service (apps/os/camera.c, docs/os-device-services.md). An
 * application opens a camera connector here and then drives it through the shared camera contract
 * (include/sunstone_camera.h), the same operations a USB camera offers: enumerate, start, next, release and stop.
 *
 * The service identifies the sensor on the connector's I2C bus by chip ID at open:
 * - OV5640 (0x5640 at 7-bit address 0x3c, YUV 4:2:2): two data lanes -> combo PHY and packet port -> parser ->
 *   ISP1 pass-through -> VIPP0 at unity -> capture DMA0 into memory as SUNSTONE_CAMERA_NV16 (width x height Y plane
 *   and interleaved Cb/Cr plane of the same size, stride width).
 * - OV5647 (0x5647 at 7-bit address 0x36, RAW10 Bayer): two data lanes -> combo PHY and packet port (DT 0x2b) ->
 *   parser (RAW stream) -> ISP1 pass-through (VIPP0 off) -> capture DMA0 into memory as SUNSTONE_CAMERA_SBGGR10
 *   (fourcc 'BG10', single plane of width x height little-endian 16-bit words carrying 10-bit BGGR Bayer samples,
 *   stride 2 * width, plane[1] NULL). Raw pass-through avoids running ISP0 (which has no live input, drain or 3A
 *   path in the OS service yet) while giving applications complete 10-bit frames through the same DMA ring.
 *
 * Frames are filled by the hardware into OS memory the application can read; next() hands one over and release()
 * gives it back. The ring holds four frames, or two if memory is scarce. Check info.slots after start.
 * With two slots, holding a frame prevents further delivery until release.
 *
 * Calls block their task until the OS has done the work. The contract's operations return 1 done, 0 no frame by the
 * deadline (next only), -1 refused or failed; deadlines are absolute microseconds on the precise timer
 * (sunstone_deadline_now_us). One connector is open at a time. */
#include <stdint.h>
#include "sunstone_camera.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Use doubled sample values so averaging the two green sites loses no
 * precision before rounding to eight bits. */
static inline uint8_t ss_csi_level8(unsigned twice, unsigned black, unsigned white)
{
    if (twice <= 2 * black) return 0;
    if (twice >= 2 * white) return 255;
    return (uint8_t)(((twice - 2 * black) * 255 + white - black) / (2 * (white - black)));
}

static inline int ss_csi_bggr_valid(const struct sunstone_camera_mode *mode,
                                    const struct sunstone_camera_frame *frame)
{
    if (!mode || mode->format != SUNSTONE_CAMERA_SBGGR10 || !frame || !frame->plane[0]) return 0;
    const size_t w = mode->width, h = mode->height, stride = frame->stride[0];
    /* A crop can end at the last pixel. Only preceding rows need a full stride. */
    return w && h && !((w | h) & 1) && w <= stride / 2 &&
           frame->bytes[0] >= 2 * w && h - 1 <= (frame->bytes[0] - 2 * w) / stride;
}

static inline unsigned ss_csi_sample(const uint8_t *p)
{
    return p[0] | (p[1] << 8);
}

/* Mean of all Bayer samples in thousandths of a raw code, rounded to
 * nearest. Read the borrowed frame in place. Return -1 for invalid layout. */
static inline int ss_csi_raw_mean_milli(const struct sunstone_camera_mode *mode,
                                        const struct sunstone_camera_frame *frame)
{
    if (!ss_csi_bggr_valid(mode, frame)) return -1;
    const size_t count = (size_t)mode->width * mode->height;
    if (count > UINT64_MAX / (1023 * 1000 + 1)) return -1;
    uint64_t sum = 0;
    for (size_t y = 0; y < mode->height; ++y) {
        const uint8_t *p = frame->plane[0] + y * frame->stride[0];
        for (size_t x = 0; x < mode->width; ++x, p += 2)
            sum += ss_csi_sample(p);
    }
    return (int)((sum * 1000 + count / 2) / count);
}

/* Convert a borrowed SBGGR10 frame before release. Each BGGR cell becomes
 * one linear XRGB8888 pixel (B, G, R, 255 in memory) in a tightly packed
 * image of half the width and height. Supply a separate output buffer and
 * black and white levels in raw codes. No white balance or gamma is applied.
 * Return 1 on success or -1 before writing if the layout or levels are invalid. */
static inline int ss_csi_preview(const struct sunstone_camera_mode *mode,
                                 const struct sunstone_camera_frame *frame,
                                 unsigned black, unsigned white, uint8_t *dst, size_t bytes)
{
    if (!ss_csi_bggr_valid(mode, frame) || !dst || black >= white || white > 1023) return -1;
    const size_t w = mode->width, h = mode->height, stride = frame->stride[0];
    if (h > bytes / w) return -1;

    for (size_t y = 0; y < h; y += 2) {
        const uint8_t *top = frame->plane[0] + y * stride;
        const uint8_t *bottom = top + stride;
        for (size_t x = 0; x < w; x += 2, top += 4, bottom += 4, dst += 4) {
            unsigned b = ss_csi_sample(top);
            unsigned g0 = ss_csi_sample(top + 2);
            unsigned g1 = ss_csi_sample(bottom);
            unsigned r = ss_csi_sample(bottom + 2);
            dst[0] = ss_csi_level8(2 * b, black, white);
            dst[1] = ss_csi_level8(g0 + g1, black, white);
            dst[2] = ss_csi_level8(2 * r, black, white);
            dst[3] = 255;
        }
    }
    return 1;
}

/* Reduce a borrowed SBGGR10 frame directly into contiguous R, G, B planes
 * of (width / block) by (height / block) bytes each. Each 2x2 or 4x4 block
 * contributes the mean of its sites of each color, truncated to eight bits.
 * Use a separate destination. Return 1 or -1 before writing on invalid input. */
static inline int ss_csi_rgb8_planar(const struct sunstone_camera_mode *mode,
                                     const struct sunstone_camera_frame *frame,
                                     unsigned block, uint8_t *dst, size_t bytes)
{
    if (!ss_csi_bggr_valid(mode, frame) || !dst || (block != 2 && block != 4)) return -1;
    const size_t w = mode->width, h = mode->height, stride = frame->stride[0];
    const size_t plane = (w / block) * (h / block);
    if (w % block || h % block || plane > bytes / 3) return -1;

    /* The division by four for 10 to 8 bits combines with the site count.
     * Green has twice as many sites as red or blue. */
    const unsigned shift = block == 2 ? 2 : 4;
    for (size_t y = 0; y < h; y += block) {
        for (size_t x = 0; x < w; x += block, ++dst) {
            unsigned r = 0, g = 0, b = 0;
            for (unsigned j = 0; j < block; j += 2) {
                const uint8_t *p = frame->plane[0] + (y + j) * stride + 2 * x;
                for (unsigned i = 0; i < block; i += 2, p += 4) {
                    b += ss_csi_sample(p);
                    g += ss_csi_sample(p + 2) + ss_csi_sample(p + stride);
                    r += ss_csi_sample(p + stride + 2);
                }
            }
            dst[0] = (uint8_t)(r >> shift);
            dst[plane] = (uint8_t)(g >> (shift + 1));
            dst[2 * plane] = (uint8_t)(b >> shift);
        }
    }
    return 1;
}

/* Connector 0 is the board's first camera connector (CSI port 0, I2C on TWI11); 1 the second (port 1, TWI9), as the
 * board description lists them (drivers/board/orangepi_zero3w.c). */
#define SS_CSI_CAMERA_CONNECTORS 2u
/* Bring the connector's receiver, clocks, pins and sensor bus up from whatever state they are in, identify the sensor
 * on I2C by chip ID (returning it to power-down afterward so it stays powered down until start), and fill *camera with
 * the contract's operations. If no sensor answers, open still succeeds (sensor_id 0) and start reports F_SENSOR_BUS.
 * -1 when the connector does not exist, another connector is open, or a step failed (ss_csi_camera_info names it).
 * State the OV5647 module's XCLK in Hz. Use 25000000 for a 25 MHz crystal.
 * 24000000 selects the 24 MHz profile, including 30 Hz timing at 1080p.
 * This does not change the connector clock. OV5640 always uses the 24 MHz connector clock.
 * Enumeration reports nominal intervals in seconds. Start with both interval fields zero for the default.
 * OV5647 accepts only the default. OV5640 also accepts intervals from height + 24 to 3375 lines,
 * rounded to the nearest line (ties round up).
 * Reopening requires the same connector and XCLK selection. */
int ss_csi_camera_open(unsigned connector, uint32_t ov5647_xclk_hz, struct sunstone_camera *camera);
/* Return 1 and the running mode including the programmed frame interval in seconds,
 * or -1 for a null output or no running stream. */
int ss_csi_camera_current_mode(struct sunstone_camera_mode *out);
/* Start one OV5647 stream with manual exposure and analogue gain instead of
 * camera.ops->start. Use 4 to VTS - 4 lines (500, 1431, 1100 or 1964 max
 * in mode order, except 1116 for 1080p at 24 MHz) and gain 16 to 1023 in sixteenths of 1x.
 * The next ordinary start uses defaults.
 * Same deadline, frame ownership and return values as camera.ops->start. */
int ss_csi_camera_start_manual(const struct sunstone_camera_mode *mode, uint32_t lines,
                               uint32_t gain_x16, uint64_t deadline);
/* Start one OV5647 stream with sensor-controlled exposure and analogue
 * gain. The sensor starts from the ordinary settings and adjusts them
 * across frames with night mode off. The interval remains nominal.
 * Same deadline, ownership and return values as camera.ops->start. */
int ss_csi_camera_start_auto(const struct sunstone_camera_mode *mode, uint64_t deadline);
/* Change both OV5647 controls during capture. Use the manual ranges above
 * or pass (0, 0) to enable automatic exposure and gain. Returns 1 when
 * the sensor accepts the group launch, 0 if no new frame has started
 * since the last launch, -1 on refusal or fault. Queued frames can still
 * reflect the previous settings. Borrowed frames remain valid. A sensor
 * transfer failure stops delivery. Release frames and stop the stream. */
int ss_csi_camera_set_exposure(uint32_t lines, uint32_t gain_x16, uint64_t deadline);
/* Read the sensor on demand. Values describe the registers, not a
 * specific captured frame. Returns 1 on success, 0 if a frame started
 * during the read, -1 on refusal or fault. Output changes on success only. */
struct ss_csi_exposure { uint32_t lines, gain_x16; int automatic; };
int ss_csi_camera_get_exposure(struct ss_csi_exposure *out, uint64_t deadline);
/* What the service did: the first failure (0 none; the enum in apps/os/camera.c) and its detail, the running mode, the
 * receiver's settle count and the clocks it was derived from, frame counts, the DMA status bits seen, times, how the
 * open found PLL_VIDEO0, the identified chip ID and the running frame format fourcc. */
struct ss_csi_camera_info {
    uint32_t fault, fault_detail;
    uint32_t connector, width, height, slots;
    uint32_t csi_hz, link_hz, pixel_hz, settle, deskew;
    uint32_t dma_status, iommu_fault;
    uint64_t starts, delivered, dropped;
    uint32_t open_us, sensor_us, first_frame_us, stop_us;
    /* PLL_VIDEO0 at the last open: 1 found running at 324 MHz, 2 brought up, with the time its lock took. */
    uint32_t pll, pll_lock_us;
    /* Identified chip ID (0x5640, 0x5647, or 0 if none answered) and running frame format fourcc. */
    uint32_t sensor_id, format;
};
int ss_csi_camera_info(struct ss_csi_camera_info *);
/* Stop a running stream, power the sensor down, hold the receiver, scaler and DMA in reset with their clocks gated and
 * return the pins and clock leases. 1 closed. */
int ss_csi_camera_close(void);

#ifdef __cplusplus
}
#endif
#endif
