#ifndef SUNSTONE_CSI_CAMERA_H
#define SUNSTONE_CSI_CAMERA_H
/* The board's MIPI CSI-2 cameras through the OS camera service (apps/os/camera.c, docs/os-device-services.md). An
 * application opens a camera connector here and then drives it through the shared camera contract
 * (include/sunstone_camera.h), the same operations a USB camera offers: enumerate, start, next, release and stop.
 *
 * The path is the OV5640 sensor on the connector's I2C bus, two data lanes into the connector's CSI-2 receiver, the
 * receiver's parser, the VIPP0 scaler at unity and capture DMA0 into memory as NV16: a width x height luminance plane
 * and an interleaved Cb/Cr plane of the same size, each with a stride of width bytes. Frames are filled by the hardware
 * into OS memory the application can read; next() hands one over and release() gives it back.
 *
 * Calls block their task until the OS has done the work. The contract's operations return 1 done, 0 no frame by the
 * deadline (next only), -1 refused or failed; deadlines are absolute microseconds on the precise timer
 * (sunstone_deadline_now_us). One connector is open at a time. */
#include <stdint.h>
#include "sunstone_camera.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Connector 0 is the board's first camera connector (CSI port 0, I2C on TWI11); 1 the second (port 1, TWI9), as the
 * board description lists them (drivers/board/orangepi_zero3w.c). */
#define SS_CSI_CAMERA_CONNECTORS 2u
/* Bring the connector's receiver, clocks, pins and sensor bus up from whatever state they are in and fill *camera with
 * the contract's operations. The sensor stays powered down (PWDN asserted) until start. -1 when the connector does not
 * exist, another connector is open, or a step failed (ss_csi_camera_info names it). Opening the open connector again
 * returns 1 with the same operations. */
int ss_csi_camera_open(unsigned connector, struct sunstone_camera *camera);
/* What the service did: the first failure (0 none; the enum in apps/os/camera.c) and its detail, the running mode, the
 * receiver's settle count and the clocks it was derived from, frame counts, the DMA status bits seen, times, and how
 * the open found PLL_VIDEO0. */
struct ss_csi_camera_info {
    uint32_t fault, fault_detail;
    uint32_t connector, width, height, slots;
    uint32_t csi_hz, link_hz, pixel_hz, settle, deskew;
    uint32_t dma_status, iommu_fault;
    uint64_t starts, delivered, dropped;
    uint32_t open_us, sensor_us, first_frame_us, stop_us;
    /* PLL_VIDEO0 at the last open: 1 found running at 324 MHz, 2 brought up, with the time its lock took. */
    uint32_t pll, pll_lock_us;
};
int ss_csi_camera_info(struct ss_csi_camera_info *);
/* Stop a running stream, power the sensor down, hold the receiver, scaler and DMA in reset with their clocks gated and
 * return the pins and clock leases. 1 closed. */
int ss_csi_camera_close(void);

#ifdef __cplusplus
}
#endif
#endif
