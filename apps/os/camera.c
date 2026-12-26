/* SPDX-License-Identifier: GPL-2.0-only */
/* CSI camera service (include/sunstone_csi_camera.h): the OS owner of the camera path, an optional service that starts
 * on the first open. The register sequences of the analog PHY, receiver, VIPP and capture DMA adapt the A733 Linux camera
 * driver:
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (c) 2007-2021 Allwinnertech Co., Ltd.
 * The service drives either OmniVision sensor on the connector's I2C bus, chosen by chip ID at open:
 * - OV5640 (0x5640 at 0x3c, drivers/camera/ov5640.c): two CSI-2 lanes -> combo PHY and packet port N -> parser N ->
 *   ISP1 pass-through -> VIPP0 at unity -> capture DMA0 -> NV16 in memory.
 * - OV5647 (0x5647 at 0x36, drivers/camera/ov5647.c): two CSI-2 lanes -> combo PHY and packet port N (DT 0x2b) ->
 *   parser N (RAW stream) -> ISP1 pass-through (VIPP0 off) -> capture DMA0 -> SBGGR10 in memory.
 * ISP0 processing is not on either path: OV5640 delivers YUV 4:2:2 and OV5647 delivers 10-bit raw Bayer straight to
 * DMA0 without VIPP or ISP0.
 *
 * Open takes the VI block from whatever state it is in: module clocks gated, the CSI and VIDEO_IN resets asserted,
 * PLL_VIDEO0 brought to the board's 324 MHz on its 4X output (or found there), the resets released, the module clocks
 * configured and opened, the path's clocks opened in the camera's own clock controller (CSIC CCU), the shared analog
 * PHY set up and calibrated, the sensor's I2C controller brought up and the 24 MHz sensor clock started. Close turns
 * PLL_VIDEO0 off again. Before all of it the VI power domain (PCK600 domain 0) is turned on through the power-domain
 * owner's row, as the deinterlacer does for domain 1; the owner never turns domain 0 off, so the row stays on across
 * closes. The service writes no rail or PPU itself.
 *
 * Start powers the sensor up (PWDN released; this board has no sensor reset line), identifies and configures it for the
 * mode, maps the frame slots for the camera's IOMMU master, programs VIPP0, DMA0 and the receiver, enables the DMA
 * interrupt and turns the sensor's stream on. From then on the DMA interrupt drives the frame ring: at each frame start
 * (VSYNC) the frame being written is the slot whose address was programmed before it, and the handler programs a free
 * slot for the following frame; at frame done the slot becomes ready for the application, unless no free slot existed
 * and the next frame is already overwriting it. Nothing polls while frames stream. */
#include "os.h"
#include "device-owner.h"
#include "device-boot.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "application.h"
#include "iommu.h"
#include "owner-memory.h"
#include "aarch64_device_memory.h"
#include "dma_address_width.h"
#include "a733_pins.h"
#include "a733_i2c_bus.h"
#include "a733_clock_reference.h"
#include "a733_pll_lock.h"
#include "a733_camera_common.h"
#include "a733_twi.h"
#include "camera_sensor.h"
#include "ov5640.h"
#include "ov5647.h"
#include "sunstone_board.h"
#include "sunstone_csi_camera.h"
#include <stdatomic.h>

#define BIT(n) (UINT32_C(1)<<(n))
#define CCU UINT32_C(0x02002000)
#define PLL_VIDEO0 (CCU+0x120)
#define AHB_GATES (CCU+0x5c0)        /* bit 2 VID_IN, reset value 1 */
#define MBUS_GATES (CCU+0x5e0)       /* bit 24 VID_IN, reset value 1 */
#define MBUS_ENABLES (CCU+0x5e4)     /* bit 8 CSI_MCLK_EN, bit 9 ISP_MCLK_EN, reset value 0 */
#define CSI_MASTER(n) (CCU+0x1800+4u*(n))
#define CSI_CLK (CCU+0x1840)
#define CSI_BGR (CCU+0x1844)
#define ISP_CLK (CCU+0x1860)
#define VIDEO_IN_BGR (CCU+0x1884)
#define VIDEOPLL_GATE (CCU+0x1910)
#define VIDEOPLL_STATUS (CCU+0x1990)
#define OSC UINT32_C(0x07090160)
#define CSIC_CCU UINT32_C(0x05800000)
#define TOP UINT32_C(0x05810000)
#define PHY(p) (UINT32_C(0x05810100)+0x100u*(p))
#define PORT(p) (UINT32_C(0x05811000)+0x400u*(p))
#define PARSER(p) (UINT32_C(0x05820000)+0x1000u*(p))
#define ROUTE UINT32_C(0x05800800)
#define VIPP UINT32_C(0x05910000)
#define DMA UINT32_C(0x05830000)
#define DMA_Y (DMA+0x220)
#define DMA_UV (DMA+0x228)
#define DMA_ACTIVE (DMA+0x24c)
#define DMA_INT_EN (DMA+0x250)
#define DMA_STATUS (DMA+0x254)
/* DMA0 status bits (vendor dma140_reg.h): 1 frame done, 7 VSYNC (frame start); the errors are buffer 0 overflow (2),
 * horizontal-blank overflow (6), LBC blank (16), address not ready (17), address overflow (18), pixel miss (19) and line
 * miss (21), the set the vendor driver enables for a non-auto-update stream (vin_video.c). */
#define DMA_CAPTURE_DONE BIT(0)
#define DMA_FRAME_DONE BIT(1)
#define DMA_VSYNC BIT(7)
#define DMA_ERRORS UINT32_C(0x002f0044)
#define DMA_EVENTS (DMA_FRAME_DONE|DMA_VSYNC|DMA_ERRORS)
#define DMA_INTID 149u               /* vinc00, GIC_SPI 117 */
#define OWNER_ID UINT64_C(0x43414d0000000001)  /* "CAM" */
#define CAMERA_MASTERS (UINT16_C(1)<<A733_IOMMU_CSI_MASTER)  /* VIPP and DMA: iommus = <&mmu_aw 1 0> */
/* Four slots: the one the DMA writes, the one programmed for the next frame, one ready for the application and one it
 * holds. With fewer, an application that holds a frame while another is ready makes the DMA repeat a slot. */
#define SLOTS 4u
#define NONE 0xffu
/* PLL_VIDEO0 4X at the board's CSI and ISP rate (board device tree: csi_top = csi_isp = 324 MHz), which both module
 * clocks take undivided; video0_up below gives the factors. */
#define CSI_HZ 324000000u

enum fault {
    F_NONE, F_ARGUMENT, F_POWER, F_REFERENCE, F_PLL, F_BUS_GATE, F_PARENT, F_CLOCK, F_CCU, F_PINS, F_TOP_RESET,
    F_ANALOG, F_CALIBRATION, F_I2C_RESET, F_I2C_IDLE, F_GIC, F_MEMORY, F_IOMMU, F_SENSOR, F_SENSOR_BUS, F_ROUTE,
    F_DMA, F_RECEIVER, F_STREAM, F_STOP, F_DRAIN, F_CLOSE, F_CSIC_CCU
};
enum phase { CLOSED, OPEN, STREAMING, RETAINED };
enum slot_state { FREE, DMA_OWNED, READY, HELD };
enum sensor_kind { SENSOR_NONE, SENSOR_OV5640, SENSOR_OV5647 };
/* The sensor's I2C controllers (manual 18.11; CCU gate bit 0, reset bit 16) and the rate the board device tree gives
 * each bus: TWI11 400 kHz, TWI9 100 kHz. */
struct twi { uintptr_t base, bgr; uint16_t intid; uint32_t rate; a733_clock_mask_t scope; uint8_t drive; };
static const struct twi twi11={UINT32_C(0x0251b000),CCU+0xeac,54,400000,A733_CLOCK_TWI11,0};
static const struct twi twi9={UINT32_C(0x02519000),CCU+0xea4,52,100000,A733_CLOCK_TWI9,3};

/* The longest fixed call is the open or the start (device-owner.h bound_us): the power domain, the leases of the clock and
 * the pins and their return, the register-lock updates of the CSIC's gates and resets, the settles of the PLL, the TWI
 * and the sensor's stop. Probing both polarities can take five PWDN writes in addition to the four clock and pin
 * lease operations. The 150 ms includes 52 ms of holds and six chip-ID reads of up to 10 ms each.
 * A cold open locks the register bank for 2 bus gates, 7 resets, 10 PLL updates, 9 releases, 2 TWI updates and
 * the sensor clock. A late failure also needs the 7 resets and 3 PLL updates in teardown. A start adds the time
 * its caller gave it. */
#define TWI_SETTLE_US 50000u
#define CAMERA_BOUND_US (OS_OWNER_POWER_US+(4u+5u)*OS_OWNER_LEASE_US+(31u+10u)*OS_OWNER_LOCK_US+2u*TWI_SETTLE_US+150000u)
static struct os_owner owner={.bound_us=CAMERA_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(camera, owner_tcb);
static struct {
    const struct camera_sensor_bus *bus;
    const struct twi *twi;
    struct gicv3_spi dma_line, i2c_line;
    struct a733_clock_token clock;
    struct a733_pin_lease_banked pins;
    struct a733_i2c_engine engine;
    enum sensor_kind sensor_kind, active_sensor;
    unsigned pwdn_active_high;
    uint32_t ov5647_xclk_hz;
    union { struct ov5640 ov5640; struct ov5647 ov5647; } sensor;
    struct camera_mode mode;
    enum phase phase;
    struct os_owner_domain domain;
    unsigned connector, clocks_open, sensor_on, pll_on;
    uint32_t i2c_rate, settle, deskew, plane, stride, uv_offset, slot_bytes, frame_us;
    /* Frame slots: the application-readable extent (frames), its device address and the parameter page. */
    uint8_t *frames, *parameters;  /* parameters: the page after the slots */
    uint64_t frame_iova, parameter_iova;
    struct os_iommu_iova frame_range, parameter_range;
    unsigned attached;
    uint8_t state[SLOTS], ready[SLOTS], ready_head, ready_count, active, next;
    uint64_t sequence[SLOTS], completed_us[SLOTS], dropped[SLOTS], token_base;
    _Atomic(TaskHandle_t) waiter;
    uint64_t started_us, exposure_after;
    struct ss_csi_camera_info info;
    atomic_uint live, i2c_live, i2c_done, pending, stream_fault;
} cam;

static void note(unsigned step,uint32_t detail){if(!cam.info.fault){cam.info.fault=step;cam.info.fault_detail=detail;}}
/* The camera could not be returned to the state in which it uses nothing: it keeps what it holds, and this device is
 * unavailable (os_owner_fault). */
static void retain(void){cam.phase=RETAINED;os_owner_fault(&owner,cam.info.fault,cam.info.fault_detail);}
static uint32_t rd(uintptr_t a){return os_owner_rd(a);}
static void wr(uintptr_t a,uint32_t v){os_owner_wr(a,v);}
/* Masked write of a camera-block register (not shared with another owner) with readback of the field. */
static int set(uintptr_t a,uint32_t mask,uint32_t value)
{
    wr(a,(rd(a)&~mask)|(value&mask));
    return (rd(a)&mask)==(value&mask);
}

/* --- pins ------------------------------------------------------------------------------------------------------- */
/* PWDN asserted (sensor powered down) or released; polarity is the board default or what open's probe found. */
static int pwdn(int asserted,uint64_t deadline)
{
    const struct camera_gpio *g=&cam.bus->pwdn;
    const uint32_t mask=BIT(g->pin);
    const int high=asserted?cam.pwdn_active_high:!cam.pwdn_active_high;
    return os_owner_pins_write(&cam.pins,g->bank,mask,high?mask:0,deadline);
}
/* The connector's pins, each in its function: ten CSI lanes, the sensor clock, PWDN as an output driven asserted, and
 * the I2C pair with the SoC pull-up. Drive levels follow the board device tree (MCLK 20 mA; TWI11 10 mA, TWI9 40 mA). */
static unsigned pin_requests(const struct camera_sensor_bus *b,const struct twi *t,struct a733_pin_request_banked *r)
{
    unsigned n=0;
    for(unsigned i=0;i<10;++i)
        r[n++]=(struct a733_pin_request_banked){.bank=b->csi[i].bank,.pin=b->csi[i].pin,
            .desired={.function=b->csi[i].function,.pull=0,.drive=1}};
    r[n++]=(struct a733_pin_request_banked){.bank=b->mclk_pin.bank,.pin=b->mclk_pin.pin,
        .desired={.function=b->mclk_pin.function,.pull=0,.drive=1}};
    r[n++]=(struct a733_pin_request_banked){.bank=b->pwdn.bank,.pin=b->pwdn.pin,
        .desired={.function=1,.pull=0,.drive=1},.output_value=(uint8_t)(b->pwdn.active_high?1:0)};
    r[n++]=(struct a733_pin_request_banked){.bank=b->i2c_scl.bank,.pin=b->i2c_scl.pin,
        .desired={.function=b->i2c_scl.function,.pull=1,.drive=t->drive}};
    r[n++]=(struct a733_pin_request_banked){.bank=b->i2c_sda.bank,.pin=b->i2c_sda.pin,
        .desired={.function=b->i2c_sda.function,.pull=1,.drive=t->drive}};
    return n;
}

/* --- sensor I2C ------------------------------------------------------------------------------------------------- */
static uint32_t twi_read(void *c,uint32_t o){(void)c;return rd(cam.twi->base+o);}
static void twi_write(void *c,uint32_t o,uint32_t v){(void)c;wr(cam.twi->base+o,v);}
void os_camera_i2c_irq(void)
{
    if(!atomic_load_explicit(&cam.i2c_live,memory_order_acquire)){
        /* Not ours to serve: never leave a level line unserved. */
        (void)gicv3_spi_mask(&cam.i2c_line);
        return;
    }
    if(!a733_i2c_engine_irq(&cam.engine))return;
    atomic_store_explicit(&cam.i2c_done,1,memory_order_release);
    os_owner_notify_from_isr(&owner);
}
static int i2c_finished(void *unused){(void)unused;return (int)atomic_load_explicit(&cam.i2c_done,memory_order_acquire);}
static int transfer_raw(const struct a733_i2c_message *m,unsigned count,uint64_t deadline,int probing)
{
    atomic_store_explicit(&cam.i2c_done,0,memory_order_relaxed);
    if(!a733_i2c_engine_begin(&cam.engine,m,count)){note(F_SENSOR_BUS,0xff);return -1;}
    if(!os_owner_wait(i2c_finished,NULL,deadline)){
        taskENTER_CRITICAL();
        const int aborted=!atomic_load_explicit(&cam.i2c_done,memory_order_relaxed)&&a733_i2c_engine_abort(&cam.engine);
        taskEXIT_CRITICAL();
        if(aborted){note(F_SENSOR_BUS,A733_I2C_TIMEOUT);return -1;}
    }
    if(cam.engine.result!=A733_I2C_OK){
        /* Only the first write address can report an absent sensor. A read address
         * NACK means the device already accepted the register number. */
        if(probing&&cam.engine.result==A733_I2C_NACK_ADDRESS&&cam.engine.last_status==0x20)return 0;
        note(F_SENSOR_BUS,(uint32_t)cam.engine.result|cam.engine.last_status<<8);
        return -1;
    }
    return 1;
}
static int transfer(const struct a733_i2c_message *m,unsigned count,uint64_t deadline)
{return transfer_raw(m,count,deadline,0);}

/* --- the sensor drivers' platform operations ---------------------------------------------------------------------- */
static int s_now(void *c,uint64_t *now){(void)c;*now=os_owner_now_us();return 1;}
/* The service holds every resource the driver asks for before it opens: the 24 MHz clock runs and PWDN is asserted. */
static int s_acquire(void *c,uint64_t deadline,uint64_t *token){(void)c;(void)deadline;*token=1;return 1;}
static int s_line(void *c,uint64_t token,enum ov5640_line line,int asserted,uint64_t deadline)
{
    (void)c;(void)token;
    /* This board wires no reset line (ov5640_pwdn_only), so the driver never asks for it. */
    if(line!=OV5640_PWDN_LINE)return -1;
    return pwdn(asserted,deadline)?1:-1;
}
static int s_pwdn(void *c,uint64_t token,int asserted,uint64_t deadline)
{(void)c;(void)token;return pwdn(asserted,deadline)?1:-1;}
static int s_read(void *c,uint64_t token,uint8_t address,uint16_t reg,uint8_t *value,uint64_t deadline)
{
    (void)c;(void)token;
    uint8_t a[2]={(uint8_t)(reg>>8),(uint8_t)reg};
    const struct a733_i2c_message m[2]={{address,0,a,2},{address,A733_I2C_READ,value,1}};
    return transfer(m,2,deadline);
}
static int s_write(void *c,uint64_t token,uint8_t address,uint16_t reg,uint8_t value,uint64_t deadline)
{
    (void)c;(void)token;
    uint8_t a[3]={(uint8_t)(reg>>8),(uint8_t)reg,value};
    const struct a733_i2c_message m={address,0,a,3};
    return transfer(&m,1,deadline);
}
static int s_block(void *c,uint64_t token,uint8_t address,uint16_t reg,const uint8_t *values,unsigned count,uint64_t deadline)
{
    (void)c;(void)token;
    if(count<2||count>OV5640_BLOCK_BYTES)return -1;
    uint8_t a[2+OV5640_BLOCK_BYTES]={(uint8_t)(reg>>8),(uint8_t)reg};
    for(unsigned i=0;i<count;++i)a[2+i]=values[i];
    const struct a733_i2c_message m={address,0,a,2+count};
    return transfer(&m,1,deadline);
}
/* The receiver, VIPP and DMA are armed before the driver's start reaches this step. */
static int s_receiver(void *c,uint64_t token,uint64_t receiver,const struct camera_mode *mode,uint64_t deadline)
{(void)c;(void)token;(void)receiver;(void)mode;(void)deadline;return 1;}
static int s_release(void *c,uint64_t token,uint64_t deadline){(void)c;(void)token;return pwdn(1,deadline)?1:-1;}
/* The bound on the sensor's stop: OV5640 writes 0x300e and 0x4202 and reads both back (4 transfers, 172 bit times);
 * OV5647 writes 0x4800, 0x4202 and 0x300d and reads all three back (6 transfers, 258 bit times). On the wire a write
 * is 38 bit times and a read 48. Each transfer ends in an interrupt that wakes this task, which a ready task of equal
 * priority can delay by one time slice (configTICK_RATE_HZ), so one slice per transfer is added. */
static uint64_t sensor_stop_us(void)
{
    if(!cam.i2c_rate)return 0;
    /* An interrupted live update must end its group before stream-off. */
    const unsigned extra=cam.active_sensor==SENSOR_OV5647&&cam.sensor.ov5647.group_open;
    const unsigned transfers=cam.active_sensor==SENSOR_OV5647?6u+extra:4u;
    const unsigned bits=cam.active_sensor==SENSOR_OV5647?258u+38u*extra:172u;
    return ((uint64_t)bits*1000000ull+cam.i2c_rate-1u)/cam.i2c_rate+(uint64_t)transfers*(1000000u/configTICK_RATE_HZ);
}
static unsigned sensor_state(void)
{return cam.active_sensor==SENSOR_OV5647?(unsigned)cam.sensor.ov5647.state:(unsigned)cam.sensor.ov5640.state;}
/* Run the active sensor driver to its next resting state, sleeping through the waits it asks for. */
static int sensor_run(void)
{
    for(;;){
        const int r=cam.active_sensor==SENSOR_OV5647?ov5647_poll(&cam.sensor.ov5647):ov5640_poll(&cam.sensor.ov5640);
        if(r)return r;
        const uint64_t until=cam.active_sensor==SENSOR_OV5647?cam.sensor.ov5647.wait_until:cam.sensor.ov5640.wait_until;
        if(until){
            const uint64_t now=os_owner_now_us();
            if(until>now)os_owner_sleep_us(until-now);
        }
    }
}
/* Chip ID, zero for an unanswered address, or -1 for a failed transfer. */
static int probe_read_id(uint8_t address)
{
    uint8_t b[2]={0,0};
    for(unsigned i=0;i<2;++i){
        uint8_t a[2]={0x30,(uint8_t)(0x0a+i)};
        const struct a733_i2c_message m[2]={{address,0,a,2},{address,A733_I2C_READ,&b[i],1}};
        const int r=transfer_raw(m,2,os_owner_now_us()+10000u,i==0);
        if(r!=1)return r;
    }
    return b[0]<<8|b[1];
}
/* Identify OV5640 (0x5640 at 0x3c) or OV5647 (0x5647 at 0x36) by chip ID. First try the board's active-high PWDN
 * polarity (OV5640 and bare-pinout OV5647), then active-low PWDN / active-high enable (Raspberry Pi Camera v1.3
 * OV5647, whose pin 17 enables the module's LDOs). Reassert the selected control on error. */
static int probe_sensor(void)
{
    cam.sensor_kind=SENSOR_NONE;cam.info.sensor_id=0;
    const unsigned polarities[2]={cam.bus->pwdn.active_high?1u:0u,cam.bus->pwdn.active_high?0u:1u};
    for(unsigned p=0;p<2;++p){
        cam.pwdn_active_high=polarities[p];
        if(!pwdn(1,OS_NO_DEADLINE_US))return -1;
        os_owner_sleep_us(5000);
        if(!pwdn(0,OS_NO_DEADLINE_US))return -1;
        os_owner_sleep_us(21000);
        int id=p==0?probe_read_id(0x3cu):0;
        if(id==0x5640)cam.sensor_kind=SENSOR_OV5640;
        else if(id>=0){
            id=probe_read_id(OV5647_I2C_ADDR);
            if(id==OV5647_CHIP_ID)cam.sensor_kind=SENSOR_OV5647;
        }
        if(id<0||cam.sensor_kind!=SENSOR_NONE){
            if(!pwdn(1,OS_NO_DEADLINE_US)||id<0)return -1;
            cam.info.sensor_id=(uint32_t)id;
            return 1;
        }
    }
    cam.pwdn_active_high=cam.bus->pwdn.active_high;
    return pwdn(1,OS_NO_DEADLINE_US)?0:-1;
}

/* --- clocks, resets and the analog PHY ---------------------------------------------------------------------------- */
/* PLL_VIDEO0 (CCU+0x120, manual 4.1.6.21): enable 31, LDO 30, lock enable 29, LOCK 28 (read only), output-0 gate 27,
 * output-1 gate 26, P0 22:20, P1 18:16, N 15:8, lock levels 7:5, input divider M1 bit 1; VIDEO0PLL4X = 24 MHz * N / M1
 * / P0. The rate: the board device tree gives the CSI top and ISP clocks 324 MHz (sun60i-a733-orangepi-zero3w.dts,
 * vind0 csi_top = csi_isp = <324000000>) and the SoC tree parents both on CLK_PLL_VIDEO0_4X (sun60iw2p1.dtsi vind0
 * clocks). 324 MHz * P0 must be 24 MHz * N with the VCO 24 MHz * N in the vendor clock driver's 1272-2520 MHz
 * (ccu-sun60iw2.c pll_video0_clk, N 53 to 105). Two integer points meet both: P0 4, N 54 (VCO 1296 MHz), and P0 6, N
 * 81 (VCO 1944 MHz). The first is chosen: the board ran on it (24 MHz x 54 / 4) before this service
 * existed. The 3X output (P1) is not used and stays gated; the lock
 * levels stay at their reset value 0. Bits outside the documented fields are kept as found, as the board kernel's
 * read-modify-writes keep them. */
#define PLL_FIELDS UINT32_C(0xfc70ffe2) /* the documented fields but P1 (18:16), which the 4X output does not use */
#define PLL_FACTORS (UINT32_C(3)<<20|UINT32_C(53)<<8)
#define PLL_FACTOR_FIELDS UINT32_C(0x0070ffe2) /* P0, N, lock levels, M1; P1 is kept */
#define PLL_RUNNING (BIT(31)|BIT(30)|BIT(29)|BIT(28)|BIT(27)|PLL_FACTORS)
_Static_assert(24000000ull*54u==4ull*CSI_HZ,"PLL_VIDEO0 factors give CSI_HZ on VIDEO0PLL4X");
/* An integer PLL: the sigma-delta pattern (PAT0 bit 31) and the fraction PI, SDM and smooth enables (PAT1 bits 31, 27,
 * 25) at their reset value 0 (manual 4.1.6.23-24). PAT1 bit 26 is SDM busy, read only. */
#define PAT1_FRACTION (BIT(31)|BIT(27)|BIT(25))
static int video0_integer(void){return !(rd(PLL_VIDEO0+8)&BIT(31))&&!(rd(PLL_VIDEO0+12)&PAT1_FRACTION);}
/* VIDEOPLL_GATE (manual 4.1.6.251): the VIDEO0PLL4X gate (bit 16) and its No-Auto bit (bit 0) at their reset value 1,
 * and the gate status (VIDEOPLL_STATUS bit 16) showing the gate open. */
static int video0_gated_out(void)
{return (rd(VIDEOPLL_GATE)&(BIT(0)|BIT(16)))==(BIT(0)|BIT(16))&&(rd(VIDEOPLL_STATUS)&BIT(16));}
/* One step of the PLL sequence, under the register lock like every CCU write; LOCK (28) is never in the mask. */
static int pll_set(uint32_t mask,uint32_t value){return os_owner_update(PLL_VIDEO0,mask,value);}
/* Bring PLL_VIDEO0 to 324 MHz on its 4X output, from whatever state it is in. The exclusive PLL_VIDEO0 lease makes the
 * camera its one user (no other OS service leases it: the display runs from PLL_DE and the display PLL, the video
 * engines from PLL_VE0/1), so a PLL found running at another rate is retuned, not shared. Found running at 324 MHz as
 * an integer PLL with its 4X gate open, it is used as it is. Otherwise the manual's enable method 2 (4.1.4.1), which
 * is also its frequency-change sequence: output gates closed, the fraction modes off, LDO, factors, enable, lock enable
 * written 0 then 1, the lock qualified (4.1.4.2, three LOCK reads in a row 3 us apart), 20 us, output gate opened, and
 * the 4X gate opened. The CSI and ISP module gates are closed throughout. */
static int video0_up(void)
{
    if((rd(PLL_VIDEO0)&PLL_FIELDS)==PLL_RUNNING&&video0_integer()&&video0_gated_out()){cam.info.pll=1;return 1;}
    if(!pll_set(BIT(27)|BIT(26),0)||!os_owner_update(PLL_VIDEO0+8,BIT(31),0)||
       !os_owner_update(PLL_VIDEO0+12,PAT1_FRACTION,0)||!pll_set(BIT(30),BIT(30))||!pll_set(PLL_FACTOR_FIELDS,PLL_FACTORS)||
       !pll_set(BIT(31),BIT(31))||!pll_set(BIT(29),0)||!pll_set(BIT(29),BIT(29)))return 0;
    /* The manual gives no lock time. The wait makes at most A733_PLL_LOCK_MAX_READS reads, at least 3 us apart (about
     * 400 us with this loop's 4 us sleeps), the board kernel's own bound (ccu_common.c ccu_helper_wait_for_lock with
     * udelay(3), about 300 us; a733_pll_lock.h): the vendor's figure, not a measured one. Every read must show the programmed word, so another writer ends the wait;
     * pll_lock_us records each bring-up's time. */
    struct a733_pll_lock l={0,0};
    const uint64_t t0=os_owner_now_us();
    for(unsigned reads=0;;++reads){
        if(reads==A733_PLL_LOCK_MAX_READS)return 0;
        const uint32_t v=rd(PLL_VIDEO0);
        if((v&PLL_FIELDS&~BIT(28))!=(PLL_RUNNING&~(BIT(28)|BIT(27))))return 0;
        if(a733_pll_lock_count(&l,os_owner_now_us(),(v&BIT(28))!=0))break;
        os_owner_sleep_us(A733_PLL_LOCK_GAP_US+1u);
    }
    const uint64_t settled=a733_pll_lock_settled(&l),now=os_owner_now_us();
    if(settled>now)os_owner_sleep_us(settled-now);
    cam.info.pll=2;cam.info.pll_lock_us=(uint32_t)(os_owner_now_us()-t0);
    return pll_set(BIT(27),BIT(27))&&os_owner_update(VIDEOPLL_GATE,BIT(16)|BIT(0),BIT(16)|BIT(0))&&video0_gated_out();
}
/* PLL_VIDEO0 off at close, the bring-up reversed: output gates, lock enable, then enable cleared; the LDO stays at its
 * reset value 1 and the factors as programmed. */
static int video0_down(void)
{return pll_set(BIT(27)|BIT(26),0)&&pll_set(BIT(29),0)&&pll_set(BIT(31),0);}
/* Module clocks gated and resets asserted: before every open and at close. */
static int hold_reset(void)
{
    const unsigned m=cam.bus->mclk;
    const int ok=os_owner_update(CSI_CLK,BIT(31),0)&&os_owner_update(ISP_CLK,BIT(31),0)&&
        os_owner_update(CSI_MASTER(m),BIT(31),0)&&os_owner_update(MBUS_ENABLES,BIT(8)|BIT(9),0)&&
        os_owner_update(CSI_BGR,BIT(0)|BIT(16),0)&&os_owner_update(VIDEO_IN_BGR,BIT(16),0)&&
        os_owner_update(cam.twi->bgr,BIT(0)|BIT(16),0);
    if(ok)cam.clocks_open=0;
    return ok;
}
/* The media clock's source order: resets released, module clocks configured while
 * gated, bus gates, then module gates. CSI from VIDEO0PLL4X (source 5), ISP from VIDEO0PLL4X (source 4), both
 * undivided; the sensor clock CSI_MASTERn from the 24 MHz oscillator (source 0) undivided, still gated. */
static int release_reset(void)
{
    const unsigned m=cam.bus->mclk;
    const int ok=os_owner_update(VIDEO_IN_BGR,BIT(16),BIT(16))&&os_owner_update(CSI_BGR,BIT(16),BIT(16))&&
        os_owner_update(CSI_CLK,UINT32_C(0x0700001f),UINT32_C(5)<<24)&&os_owner_update(ISP_CLK,UINT32_C(0x0700001f),UINT32_C(4)<<24)&&
        os_owner_update(CSI_MASTER(m),UINT32_C(0x87001f1f),0)&&os_owner_update(CSI_BGR,BIT(0),BIT(0))&&
        os_owner_update(MBUS_ENABLES,BIT(8)|BIT(9),BIT(8)|BIT(9))&&os_owner_update(CSI_CLK,BIT(31),BIT(31))&&
        os_owner_update(ISP_CLK,BIT(31),BIT(31));
    if(ok)cam.clocks_open=1;
    return ok;
}
/* The camera's own clock controller, CSIC CCU at 0x05800000 (manual 16.1.8; the vind node's second reg in
 * sun60iw2p1.dtsi), gates each block behind the module clocks: the combo PHY with its packet ports (0x04 bit 8), each
 * parser (0x04 bit n), the ISP and its bridge (0x08), POST0 (0x0c bit 16) with VIPP0 (bit 8) and capture DMA0's BK0
 * (bit 0). Its enables reset to 0, and a gated block ignores writes: on the board the first write to the analog TOP
 * word after the module clocks opened read back 0 (run 1797258089982367490-ac76fdea, F_ANALOG detail 0x10).
 *
 * The vendor VIN driver opens them at pipeline power-on, before any block is touched. vin_md_set_power (vin.c
 * 1088-1123) runs the module clocks, a 100 us hold, then vin_ccu_clk_gating_en(1) (vin.c 964, the sun60iw2 branch): the
 * gating registers in effect (0x00 bit 31 clear), ISP bridge channel gating in effect (0x08 bit 20 clear), parser and
 * post on the CSI clock (0x00 bits 1:0 set, their reset value), POST0 on; then the combo clock, and with the board
 * kernel's CONFIG_SUPPORT_ISP_TDM=y and ISP_600 (platform_cfg.h) parsers 0-2 and misp_isp_clk_en(0), ISP0 clock and
 * bridge (0x08 bits 0 and 4). vin_pipeline_s_power (vin.c 1418) then opens each element of the pipeline before its own
 * power call (__vin_subdev_set_power, vin.c 1366; vin_subdev_ccu_en, vin.c 1035-1055, the sun60iw2 branch): ISP device
 * 4 (this route's pass-through, hardware ISP1) as misp_isp_clk_en(4/ISP_VIRT_NUM = 1), bits 1 and 5; parser n; the
 * combo as combo_clk_en(mipi id/2 = 0); VIPP0 as vipp_clk_en(0/VIPP_VIRT_NUM); BK0 as bk_clk_en(0/VIPP_VIRT_NUM)
 * (ISP_VIRT_NUM and VIPP_VIRT_NUM are 4: isp600_reg_cfg.h, vipp200_reg.h; register functions top_reg.c 569-713). The
 * f2s/s2f bridge channel clocks (0x08 bits 12-19) are not set for this route: vin_bridge_ch_en returns before them when
 * the ISP is not hardware ISP0 (vin.c 766, isp_virtual_find_sel[4] = 1).
 *
 * The service opens what the route uses, in that order. Three departures from the vendor: only parser n, not all three
 * (the TDM build's blanket enable); no POST1 enable (vin_ccu_clk_gating_en writes 0x10 bit 16, but the manual's
 * register list has no 0x10 and the route is all in POST0); no write to 0x08 bit 21, ISP1 bridge gating, which the
 * manual marks reserved and whose reset value is the vendor's 0. ISP bits 1 and 5 are reserved in the manual too, yet
 * the vendor sets them for ISP device 4 on this SoC, and whether the ISP1 selector runs on them or on ISP0's bits 0 and
 * 4 cannot be pinned from the source, so all four are written as the vendor does and the documented two read back. The
 * MBUS reset bits (0x08 bits 9:8, 0x0c bits 21:20) stay as found: the vendor never writes them. */
struct ccu_step { uint8_t offset; uint32_t mask, value, check; };
/* 0 done, else the failing step; *word is the CSIC CCU word last read. */
static unsigned ccu_run(const struct ccu_step *s,unsigned count,uint32_t *word)
{
    for(unsigned i=0;i<count;++i){
        const uintptr_t a=CSIC_CCU+s[i].offset;
        wr(a,(rd(a)&~s[i].mask)|s[i].value);
        if(((*word=rd(a))&s[i].check)!=(s[i].value&s[i].check))return i+1;
    }
    return 0;
}
static unsigned ccu_open(uint32_t *word)
{
    const uint32_t parser=BIT(cam.bus->parser);
    const struct ccu_step s[]={
        {0,BIT(31)|3u,3u,BIT(31)|3u},{8,BIT(20),0,BIT(20)},{0xc,BIT(16),BIT(16),BIT(16)},{4,BIT(8),BIT(8),BIT(8)},
        {4,parser,parser,parser},{8,0x33u,0x33u,0x11u},{0xc,BIT(8),BIT(8),BIT(8)},{0xc,BIT(0),BIT(0),BIT(0)}};
    return ccu_run(s,sizeof s/sizeof *s,word);
}
/* The enables closed in the reverse order, while the module clocks still run (the vendor closes them before
 * vin_md_clk_disable, vin.c 1143-1151). The clock-mode word and bit 20 are left as opened, their reset value. */
static unsigned ccu_close(uint32_t *word)
{
    const uint32_t parser=BIT(cam.bus->parser);
    const struct ccu_step s[]={
        {0xc,BIT(0),0,BIT(0)},{0xc,BIT(8),0,BIT(8)},{8,0x33u,0,0x11u},{4,parser,0,parser},{4,BIT(8),0,BIT(8)},
        {0xc,BIT(16),0,BIT(16)}};
    return ccu_run(s,sizeof s/sizeof *s,word);
}
/* A CSIC CCU fault's detail: the step in bits 27:24, bit 28 set at close, under the word read (its fields lie in bits
 * 31 and 21:0). */
static uint32_t ccu_detail(unsigned step,int closing,uint32_t word)
{return (word&UINT32_C(0x803fffff))|(uint32_t)step<<24|(closing?BIT(28):0u);}
/* The shared analog PHY (A733 manual 16.1.10): trim 0xb00 with link mode 0, internal
 * reference and no PRBS while power and reset stay clear; software calibration with SET 0x10 (the automatic-calibration
 * RESETN bit kept as found); then PWDNZ, RSTN, VREF and LVLDO in that order. */
static unsigned analog_setup(void)
{
    const uint32_t cal=UINT32_C(0x102)|(rd(TOP+4)&4u);
    if(!set(TOP,UINT32_C(0x67001f0f),UINT32_C(0xb00)))return 1;
    wr(TOP+4,cal);
    if((rd(TOP+4)&UINT32_C(0x1f7))!=cal)return 2;
    for(unsigned b=0;b<4;++b)if(!set(TOP,BIT(b),BIT(b)))return 3+b;
    return (rd(TOP)&UINT32_C(0x67001f0f))==UINT32_C(0xb0f)?0:7;
}
/* In software mode RESULT (bits 20:16) reflects SET and FLAG (bit 3) reads one (manual 16.1.10.2): the manual
 * describes a reflection, not a calibration that runs, and gives it no time, so it is read once, after the four
 * enable writes and their readbacks. A board on which it lags would show here as F_CALIBRATION with the word read;
 * that the reflection is immediate is an inference from the manual's wording, moderately sure. */
static int calibrated(void){return (rd(TOP+4)&UINT32_C(0x1f0008))==UINT32_C(0x100008);}

/* --- the sensor's I2C controller ---------------------------------------------------------------------------------- */
/* Controller bits that settle within microseconds and raise no interrupt: polled at 20 us (os_owner_settle) to the 50 ms
 * bound the header I2C service (apps/os/i2c.c) uses. */
static int twi_idle(void *unused){(void)unused;return a733_i2c_engine_idle(&cam.engine);}
static int twi_reset_done(void *unused){(void)unused;return a733_i2c_engine_reset_done(&cam.engine);}
#define TWI_SETTLE(condition) os_owner_settle(condition,NULL,os_owner_now_us()+TWI_SETTLE_US,20)
static int twi_open(uint32_t input_hz)
{
    uint32_t word,rate;
    if(!a733_i2c_clock_word(input_hz,cam.twi->rate,&word,&rate)||!rate){note(F_PARENT,input_hz);return 0;}
    cam.i2c_rate=rate;
    /* Manual 18.11.6.1: reset low then high, then the gate, with the pins already in function. */
    if(!os_owner_update(cam.twi->bgr,BIT(16),BIT(16))){note(F_CCU,cam.twi->bgr);return 0;}
    os_owner_sleep_us(2);
    if(!os_owner_update(cam.twi->bgr,BIT(0),BIT(0))){note(F_CCU,cam.twi->bgr);return 0;}
    const uintptr_t base=cam.twi->base;
    if((rd(base+A733_I2C_CNTR)&0xfcu)||rd(base+A733_I2C_STAT)!=A733_I2C_STAT_IDLE){note(F_I2C_IDLE,rd(base+A733_I2C_STAT));return 0;}
    a733_i2c_engine_init(&cam.engine,&(struct a733_i2c_io){twi_read,
        twi_write,NULL});
    a733_i2c_engine_reset(&cam.engine);
    if(!TWI_SETTLE(twi_reset_done)){note(F_I2C_RESET,rd(base+A733_I2C_SRST));return 0;}
    a733_i2c_engine_enable(&cam.engine,word);
    if(!TWI_SETTLE(twi_idle)){note(F_I2C_IDLE,rd(base+A733_I2C_LCR)<<8|rd(base+A733_I2C_STAT));return 0;}
    atomic_store_explicit(&cam.i2c_live,1,memory_order_release);
    if(!os_owner_gic_enable(&cam.i2c_line)){note(F_GIC,cam.i2c_line.intid);return 0;}
    return 1;
}

/* --- close ---------------------------------------------------------------------------------------------------------- */
/* Back to the leases: I2C interrupt masked and controller disabled, the CSIC CCU enables closed while the module clocks
 * still run, every module clock gated and reset asserted, pins and clock returned. 1 closed; 0 leaves the service
 * RETAINED with what it holds. */
static int teardown(void)
{
    if(cam.twi&&atomic_load_explicit(&cam.i2c_live,memory_order_relaxed)){
        atomic_store_explicit(&cam.i2c_live,0,memory_order_release);
        if(!os_owner_gic_disable(&cam.i2c_line)){note(F_CLOSE,1);return 0;}
        a733_i2c_engine_disable(&cam.engine);
    }
    if(cam.clocks_open){
        uint32_t word=0;
        const unsigned c=ccu_close(&word);
        if(c){note(F_CSIC_CCU,ccu_detail(c,1,word));return 0;}
    }
    if(cam.clock.id&&!hold_reset()){note(F_CLOSE,2);return 0;}
    if(cam.pll_on){if(!video0_down()){note(F_CLOSE,5);return 0;}cam.pll_on=0;}
    if(!os_owner_pins_release(&cam.pins)){note(F_CLOSE,3);return 0;}
    if(!os_owner_clock_release(&cam.clock)){note(F_CLOSE,4);return 0;}
    cam.sensor_kind=SENSOR_NONE;cam.active_sensor=SENSOR_NONE;
    cam.phase=CLOSED;
    return 1;
}
static int give_up(void){if(!teardown())retain();return -1;}

/* --- open ----------------------------------------------------------------------------------------------------------- */
static const struct twi *bus_twi(const struct camera_sensor_bus *b)
{return b->i2c_controller==A733_TWI_MAIN11?&twi11:b->i2c_controller==A733_TWI_MAIN9?&twi9:NULL;}
struct open_args { unsigned connector; uint32_t ov5647_xclk_hz; };
static int open_op(void *p)
{
    const struct open_args *args=p;
    const unsigned connector=args->connector;
    if(cam.phase==OPEN||cam.phase==STREAMING)
        return connector==cam.connector&&args->ov5647_xclk_hz==cam.ov5647_xclk_hz?1:-1;
    if(cam.phase==RETAINED)return -1;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    if(connector>=board->camera_count||connector>=SS_CSI_CAMERA_CONNECTORS)return -1;
    const struct camera_sensor_bus *b=&board->camera[connector];
    const struct twi *t=bus_twi(b);
    /* The connector profile this service drives: two lanes on virtual channel 0, the parser of the same port, a
     * 24 MHz sensor clock, PWDN present and no reset line. Either OV5640 (0x3c) or OV5647 (0x36) may be attached. */
    if(!t||b->port>1||b->parser!=b->port||b->lanes!=2||b->virtual_channel||b->xclk_hz!=24000000u||
       !b->pwdn.present||b->reset.present||b->mclk<1||b->mclk>2)return -1;
    /* PWDN polarity identifies the control level only. The sensor may
     * use a local oscillator independently of the connector MCLK. */
    if(args->ov5647_xclk_hz!=b->xclk_hz&&args->ov5647_xclk_hz!=25000000u)return -1;
    cam.ov5647_xclk_hz=args->ov5647_xclk_hz;
    cam.info=(struct ss_csi_camera_info){.connector=connector,.slots=SLOTS};
    cam.bus=b;cam.twi=t;cam.connector=connector;cam.pwdn_active_high=b->pwdn.active_high;
    cam.sensor_kind=SENSOR_NONE;cam.active_sensor=SENSOR_NONE;
    cam.dma_line=(struct gicv3_spi){UINT32_C(0x03400000),DMA_INTID};
    cam.i2c_line=(struct gicv3_spi){UINT32_C(0x03400000),t->intid};
    const uint64_t t0=os_owner_now_us();
    /* The VI power domain on through the owner's row (which reads no VI gate), then the 24 MHz reference, which the
     * service checks and does not change. */
    uint32_t detail;
    if(!os_owner_domain_on(&cam.domain,os_pck_media_client(OS_PCK_CAMERA),OS_NO_DEADLINE_US,&detail)){note(F_POWER,detail);return -1;}
    if(!a733_clock_ref24_valid(rd(OSC),rd(CCU))){note(F_REFERENCE,rd(OSC));return -1;}
    a733_clock_mask_t shared;
    const uint32_t apb1=os_owner_apb1_hz(&shared);
    if(!apb1){note(F_PARENT,rd(CCU+0x518));return -1;}
    if(!os_owner_clock(OWNER_ID,shared,A733_CLOCK_VI|A733_CLOCK_PLL_VIDEO0|t->scope,&cam.clock)){note(F_CLOCK,0);return -1;}
    cam.phase=OPEN;
    /* The VI master gates (AHB 0x5c0 bit 2, MBUS 0x5e0 bit 24; reset value 1) opened if boot left them shut. The
     * manual (4.1.6.82-83) gives each gate its own R/W bit, so only that bit is written, not the vendor helper's key
     * constants, which overlap other masters' gates (as drivers/gpu/a733_gpu_resources.c does). The board kernel marks
     * both critical (ccu-sun60iw2.c vid_in_ahb_gate_clk, vid_in_mbus_gate_clk) and never closes them; close leaves them
     * open too. */
    if(!os_owner_update(AHB_GATES,BIT(2),BIT(2))||!os_owner_update(MBUS_GATES,BIT(24),BIT(24))){
        note(F_BUS_GATE,rd(AHB_GATES)<<16|rd(MBUS_GATES)>>16);return give_up();}
    if(!hold_reset()){note(F_CCU,1);return give_up();}
    cam.pll_on=1;
    if(!video0_up()){note(F_PLL,rd(PLL_VIDEO0));return give_up();}
    struct a733_pin_request_banked r[14];
    int retained;
    if(!os_owner_pins(OWNER_ID,r,pin_requests(b,t,r),&cam.pins,&retained)){
        note(F_PINS,(uint32_t)retained);
        if(retained){retain();return -1;}
        return give_up();
    }
    if(!release_reset()){note(F_CCU,2);return give_up();}
    /* The vendor's hold after the module clocks open (vin.c 1090, usleep_range(100, 120)), then the CSIC CCU enables,
     * before the first TOP, PHY, port or parser access. */
    os_owner_sleep_us(100);
    uint32_t word=0;
    const unsigned c=ccu_open(&word);
    if(c){note(F_CSIC_CCU,ccu_detail(c,0,word));return give_up();}
    /* Reset values after the release: no common power control, local PHY lanes or packet port enabled. */
    if((rd(TOP)&UINT32_C(0x6700100f))||(rd(PHY(b->port))&UINT32_C(0x040001f1))||(rd(PORT(b->port))&1u)){
        note(F_TOP_RESET,rd(TOP));return give_up();}
    const unsigned a=analog_setup();
    /* The step that failed in bits 6:4, under the TOP word's analog fields as read (0x67001f0f). */
    if(a){note(F_ANALOG,(rd(TOP)&UINT32_C(0x67001f0f))|a<<4);return give_up();}
    if(!calibrated()){note(F_CALIBRATION,rd(TOP+4));return give_up();}
    if(!twi_open(apb1))return give_up();
    /* The sensor clock last, then probe the connector's I2C bus to identify OV5640 or OV5647 by chip ID, returning
     * the sensor to power-down afterward so it stays down until start. */
    if(!os_owner_update(CSI_MASTER(b->mclk),BIT(31),BIT(31))){note(F_CCU,3);return give_up();}
    if(probe_sensor()<0){note(F_PINS,2);return give_up();}
    cam.info.open_us=(uint32_t)(os_owner_now_us()-t0);
    return 1;
}

/* --- modes ---------------------------------------------------------------------------------------------------------- */
static int is_raw(const struct camera_mode *m){return m->format==CAMERA_SBGGR10;}
static uint32_t fourcc_of(const struct camera_mode *m)
{return is_raw(m)?SUNSTONE_CAMERA_SBGGR10:SUNSTONE_CAMERA_NV16;}
static unsigned mode_count(enum sensor_kind kind)
{return kind==SENSOR_OV5640?OV5640_SIZES:kind==SENSOR_OV5647?OV5647_SIZES:0u;}
/* The receiver's limits: width a multiple of 16 up to 2592, even height up to 1944. */
static int mode_of(enum sensor_kind kind,unsigned size,unsigned vtotal,struct camera_mode *m)
{
    if(kind==SENSOR_OV5640){
        if(size>=OV5640_SIZES||ov5640_mode_get(m,(enum ov5640_size)size,OV5640_UYVY,vtotal)!=1)return 0;
    }else if(kind==SENSOR_OV5647){
        if(size>=OV5647_SIZES||ov5647_mode_get(m,(enum ov5647_size)size,cam.ov5647_xclk_hz)!=1)return 0;
    }else return 0;
    return m->width<=2592u&&!(m->width&15u)&&m->height<=1944u&&!(m->height&1u);
}
static void contract_mode(const struct camera_mode *m,struct sunstone_camera_mode *out)
{
    uint64_t num=(uint64_t)m->htotal*m->vtotal,den=m->pixel_hz;
    for(uint64_t x=num,y=den;;){if(!y){num/=x;den/=x;break;}const uint64_t z=x%y;x=y;y=z;}
    *out=(struct sunstone_camera_mode){m->width,m->height,fourcc_of(m),(uint32_t)num,(uint32_t)den};
}
/* The D-PHY receiver ignores the lanes for THS-SETTLE after HS entry; the specification allows 85 ns + 6 UI to
 * 145 ns + 10 UI. The PHY counts that window in CSI top-clock cycles (the vendor's automatic value is 145 ns of the top
 * clock plus a measured term, sunxi_mipi.c), so the service takes the middle of the window, 115 ns + 8 UI, with one UI
 * half a period of the clock lane (link_hz). */
static uint32_t settle_cycles(uint32_t link_hz)
{return (uint32_t)((uint64_t)CSI_HZ*115u/1000000000u+(uint64_t)CSI_HZ*4u/link_hz);}

/* --- start ---------------------------------------------------------------------------------------------------------- */
struct step { uintptr_t address; uint32_t mask, value; uint8_t kind; };
enum { RMW, W1C, EXACT };
static unsigned run(const struct step *s,unsigned count)
{
    for(unsigned i=0;i<count;++i){
        if(s[i].kind==W1C)wr(s[i].address,s[i].value);
        else if(s[i].kind==EXACT){wr(s[i].address,s[i].value);if(rd(s[i].address)!=s[i].value)return i+1;}
        else if(!set(s[i].address,s[i].mask,s[i].value))return i+1;
    }
    return 0;
}
/* Parser N -> ISP1 pass-through -> DMA0 (with VIPP0 at unity for YUV422, or VIPP0 left disabled for RAW Bayer as in
 * the vendor sunxi_scaler.c raw pass-through). */
static unsigned route_arm(void)
{
    const uint32_t v=rd(VIPP);
    if((v&0x53u)||rd(VIPP+0x20)||rd(VIPP+0x24)||(rd(ROUTE+4)&0x11u))return 0x80u|v;
    for(unsigned i=0;i<4;++i)if(rd(VIPP+0x40+0x40*i)&0x15u)return 0x90u+i;
    const struct step route[]={
        {ROUTE+0x40,0xf,(uint32_t)cam.bus->parser*4u,RMW},{ROUTE+0xa0,0xf,4,RMW}};
    unsigned r=run(route,sizeof route/sizeof *route);
    if(r||is_raw(&cam.mode))return r;
    if(!set(VIPP,0x13,1))return 3;
    wr(VIPP+0x30,UINT32_C(0xffffff03));
    if(rd(VIPP+0x30))return 0x20;
    const struct step t[]={
        {VIPP+0x40,0x15,0,RMW},{VIPP+0x50,UINT32_MAX,(uint32_t)(cam.parameter_iova>>2),EXACT},{VIPP,2,2,RMW}};
    if((r=run(t,sizeof t/sizeof *t)))return 0x30+r;
    /* PARA_READY (bit 2) may clear once the parameters load, so only CAP and BYPASS are read back. */
    wr(VIPP+0x40,(rd(VIPP+0x40)&~0x15u)|4u);
    if((rd(VIPP+0x40)&0x11u)!=0)return 0x40;
    if(!set(VIPP+0x40,1,1))return 0x41;
    return 0;
}
static void program_slot(unsigned k)
{
    const uint64_t y=cam.frame_iova+(uint64_t)k*cam.slot_bytes;
    wr(DMA_Y,(uint32_t)(y>>2));
    wr(DMA_UV,cam.uv_offset?(uint32_t)((y+cam.uv_offset)>>2):0u);
}
/* DMA0 channel 0 online: NV16 progressive (OUTPUT_FMT 4, two planes) or RAW10 (OUTPUT_FMT 1, single plane of 16-bit
 * LE pixels on FIFO0, stride 2*width). */
static unsigned dma_arm(void)
{
    if((rd(DMA)&1u)||rd(DMA+0x100))return 0x80;
    for(unsigned c=0;c<4;++c)if((rd(DMA+0x200+0x200*c)&0x183u)||rd(DMA+0x250+0x200*c))return 0x90+c;
    const int raw=is_raw(&cam.mode);
    const uint32_t w=cam.mode.width,h=cam.mode.height,st=cam.stride;
    const uint32_t cfg=raw?UINT32_C(0x00010800):UINT32_C(0x00040800);
    /* Select software stride before writing BUF_LEN (manual 16.1.14.1 and .33).
     * Neither format flips, so leave the flip geometry and address calculation to hardware. */
    const struct step s[]={
        {DMA,UINT32_C(0x70007301),BIT(29)|1,RMW},{DMA+4,1,0,RMW},{DMA+0x200,0x183,0,RMW},
        {DMA+0x204,UINT32_C(0x002f3ffc),cfg,RMW},
        {DMA+0x210,UINT32_C(0x3fff3fff),w<<16,RMW},{DMA+0x214,UINT32_C(0x3fff3fff),h<<16,RMW},
        {DMA+0x238,UINT32_C(0x3fff3fff),st<<16|st,RMW},
        {DMA+0x230,UINT32_MAX,0,EXACT},{DMA_STATUS,0,UINT32_C(0x2fe0e7),W1C}};
    unsigned r=run(s,sizeof s/sizeof *s);
    if(r)return r;
    program_slot(0);
    if(rd(DMA_STATUS))return 0x40;
    wr(DMA_INT_EN,DMA_EVENTS);
    return set(DMA+0x200,1,1)?0:0x41;
}
/* The port's PHY, packet port and parser for two lanes of YUV 4:2:2 8-bit (DT 0x1e, parser format 3) or RAW10 (DT
 * 0x2b, parser format 0) on virtual channel 0, cropping the mode's size from offset 0; packet port enabled last. */
static unsigned receiver_arm(void)
{
    const unsigned p=cam.bus->port;
    const uintptr_t phy=PHY(p),port=PORT(p),parser=PARSER(p);
    const int raw=is_raw(&cam.mode);
    const uint32_t seq=raw?0u:2u;  /* 2 = UYVY for OV5640; unused (0) for RAW */
    const uint32_t dt=cam.mode.csi_data_type;
    const uint32_t infmt=raw?0u:3u;  /* manual 16.1.13.10: 0 = RAW stream, 3 = YUV422 */
    const struct step s[]={
        {port+0x118,0,0x1fff,W1C},{parser+0x44,0,7,W1C},
        {phy,0x3f0,0x130,RMW},{phy,UINT32_C(0x34071000),UINT32_C(0x04041000),RMW},{phy+8,0x1010,0x1000,RMW},
        {phy+0xc,UINT32_C(0x01f00000),UINT32_C(0x01300000),RMW},{phy+0x20,UINT32_C(0x00ff003f),0,RMW},
        {phy+0x24,UINT32_C(0x00ff003f),0,RMW},{phy+0x28,UINT32_C(0x00ff030f),0x300u|cam.settle<<16,RMW},
        {phy+0x2c,0x3f04,0x1300,RMW},{phy+0x2c,BIT(16),p?0:BIT(16),RMW},{phy,1,1,RMW},{phy+0x34,1,1,RMW},
        {phy+0x18,UINT32_C(0x01f00000),cam.deskew<<20,RMW},
        {port+0x110,UINT32_C(0x400e000f),UINT32_C(0x000e000f),RMW},{port,UINT32_C(0x80030f00),0x200,RMW},
        {port+4,UINT32_MAX,p?0x54u:0x10u,EXACT},{port+8,0xffff,0,RMW},
        {port+0x100,UINT32_C(0x00030041),1u|seq<<16,RMW},{port+0x108,UINT32_MAX,dt,EXACT},
        {parser,0x8000,0x8000,RMW},{parser,1,1,RMW},{parser,1,0,RMW},{parser,1,1,RMW},{parser,2,2,RMW},
        {parser+8,0xe0,seq<<6,RMW},{parser,BIT(31),BIT(31),RMW},{parser+0x24,UINT32_MAX,infmt,EXACT},
        {parser+0x28,UINT32_C(0x1fff1fff),(uint32_t)cam.mode.width<<16,RMW},
        {parser+0x2c,UINT32_C(0x1fff1fff),(uint32_t)cam.mode.height<<16,RMW},
        {parser+0xc,UINT32_C(0x3c3c3c3c),0,RMW},{parser+0xc,3,2,RMW},
        {port,1,1,RMW}};
    return run(s,sizeof s/sizeof *s);
}
/* The receiver, VIPP (when YUV422 enabled it) and DMA back to disabled in the vendor's close order (vin.c: capture,
 * scaler, then CSI and MIPI), while frames still arrive, so that VIPP's capture-off reaches a frame boundary. 0 done. */
static unsigned path_disable(void)
{
    unsigned bad=0;
    /* CAP_STA reports capture activity. For interrupted frames, require
     * a fresh CD_PD after CAP_EN falls (manual 16.1.14.36-37). Keep DMA TOP
     * and the receiver running through the next expected frame boundary. */
    const int enabled=rd(DMA+0x200)&1u;
    if(enabled){
        wr(DMA_STATUS,DMA_CAPTURE_DONE);
        if(rd(DMA_STATUS)&DMA_CAPTURE_DONE)bad|=32;
    }
    if(!set(DMA+0x200,1,0))bad|=1;
    else if(enabled&&(cam.active!=NONE||(cam.info.dma_status&DMA_ERRORS)||
                      (rd(DMA_STATUS)&(DMA_VSYNC|DMA_ERRORS)))){
        if(!(rd(DMA_STATUS)&DMA_CAPTURE_DONE))os_owner_sleep_us(cam.frame_us);
        if(!(rd(DMA_STATUS)&DMA_CAPTURE_DONE))bad|=32;
    }
    if(!set(DMA,1,0))bad|=2;
    if(!is_raw(&cam.mode)){
        wr(VIPP+0x40,rd(VIPP+0x40)&~5u);
        /* vipp_chn_cap_disable_para_notready clears CAP and PARA_READY together. CAP can lag until a
         * frame boundary. Allow two frame periods and check both requests before accepting shutdown. */
        for(unsigned i=0;i<2&&(rd(VIPP+0x40)&5u);++i)os_owner_sleep_us(cam.frame_us);
        if(rd(VIPP+0x40)&5u)bad|=4;
        if(!set(VIPP,3,0))bad|=8;
    }
    const unsigned p=cam.bus->port;
    const struct step s[]={
        {PORT(p),1,0,RMW},{PARSER(p),BIT(31),0,RMW},{PARSER(p)+0xc,UINT32_C(0x03030303),0,RMW},{PARSER(p),1,0,RMW},
        {PARSER(p),0x8000,0,RMW},{PHY(p),1,0,RMW},{PHY(p)+0x34,1,0,RMW}};
    if(run(s,sizeof s/sizeof *s))bad|=16;
    return bad;
}

/* --- the DMA interrupt and the frame ring ------------------------------------------------------------------------- */
static unsigned take_free(void)
{
    for(unsigned k=0;k<cam.info.slots;++k)if(cam.state[k]==FREE){cam.state[k]=DMA_OWNED;return k;}
    return NONE;
}
void os_camera_irq(void)
{
    /* Once stop owns the status, a pending IRQ must leave completion latched. */
    if(!atomic_load_explicit(&cam.live,memory_order_acquire)){wr(DMA_INT_EN,0);return;}
    const uint32_t s=rd(DMA_STATUS);
    wr(DMA_STATUS,s);
    cam.info.dma_status|=s;
    int wake=0;
    if(s&DMA_ERRORS){
        atomic_store_explicit(&cam.stream_fault,s,memory_order_release);
        atomic_store_explicit(&cam.live,0,memory_order_release);
        wr(DMA_INT_EN,0);
        wake=1;
    }else{
        /* Frame done belongs to the frame that started before it: handled before a start in the same status. A frame
         * lasts milliseconds, so one status never holds a frame's own start and done. */
        if((s&DMA_FRAME_DONE)&&cam.active!=NONE){
            if(cam.next!=cam.active){
                const uint64_t now=sunstone_deadline_now_us();
                cam.completed_us[cam.active]=now;
                cam.dropped[cam.active]=cam.info.dropped;
                cam.state[cam.active]=READY;
                cam.ready[(cam.ready_head+cam.ready_count++)%SLOTS]=cam.active;
                if(!cam.info.delivered++)cam.info.first_frame_us=(uint32_t)(now-cam.started_us);
                atomic_fetch_add_explicit(&cam.pending,1,memory_order_release);
                wake=1;
            }else ++cam.info.dropped;  /* no free slot: the next frame is already overwriting it */
            cam.active=NONE;
        }
        if(s&DMA_VSYNC){
            /* A frame that never reported its end (a truncated one) is dropped, and its slot is free again. With no
             * free slot it was also the slot programmed for this start, and stays with the DMA. */
            if(cam.active!=NONE){
                ++cam.info.dropped;
                if(cam.active!=cam.next)cam.state[cam.active]=FREE;
            }
            /* The addresses latched at this start are the slot programmed before it. */
            cam.active=cam.next;
            cam.sequence[cam.active]=++cam.info.starts;
            const unsigned k=take_free();
            if(k!=NONE){cam.next=(uint8_t)k;program_slot(k);}
        }
    }
    TaskHandle_t waiter=wake?atomic_load_explicit(&cam.waiter,memory_order_relaxed):NULL;
    if(waiter){
        BaseType_t woken=pdFALSE;
        _Static_assert(sizeof(woken)==sizeof(long),"BaseType_t is long");
        os_application_wake_task_from_isr(waiter,(long *)&woken);
        portYIELD_FROM_ISR(woken);
    }
}

/* CAP_STA reports capture in progress (manual 16.1.14.35). It stays clear before the first frame even if DMA is
 * still enabled, and says nothing about VIPP parameter loads. Never switch the master to bypass after a failed
 * path disable or an uncertain translation. The same rule applies to partial starts that already armed DMA. */
static int detach_capture(unsigned disable_errors)
{
    if(disable_errors)return 0;
    const uint32_t active=rd(DMA_ACTIVE);
    if(active&1u){note(F_DRAIN,active);return 0;}
    if(!cam.attached)return 1;
    struct a733_iommu_owner_fault f;
    const int detached=os_iommu_detach_clean(A733_IOMMU_CSI_MASTER,&f);
    if(detached!=1){
        if(detached==0)cam.info.iommu_fault=f.micro_status?f.micro_status:1;
        note(F_IOMMU,detached==0?4:3);return 0;
    }
    cam.attached=0;
    return 1;
}

/* Both formats store two bytes per pixel. With width divisible by 16
 * and even height, rounding NV16's second plane up to a cache line
 * cannot cross a page boundary beyond the rounded two-plane extent. */
static uint32_t slot_size(const struct camera_mode *m)
{return ((uint32_t)m->width*m->height*2u+4095u)&~4095u;}
struct start_args {
    enum sensor_kind kind;
    unsigned size,vtotal,slots;
    uint8_t *frames;
    uint64_t frame_bytes,deadline;
    int keep_memory;
    uint32_t lines,gain_x16;
    int automatic;
};
static int start_fail(struct start_args *a,unsigned step,uint32_t detail)
{
    note(step,detail);
    atomic_store_explicit(&cam.live,0,memory_order_release);
    wr(DMA_INT_EN,0);
    (void)os_owner_gic_disable(&cam.dma_line);
    const unsigned bad=path_disable();
    if(cam.sensor_on){
        if(cam.active_sensor==SENSOR_OV5647){
            if(cam.sensor.ov5647.state==OV5647_STREAMING&&
               ov5647_stop(&cam.sensor.ov5647,os_owner_now_us()+sensor_stop_us())==1)(void)sensor_run();
        }else if(cam.sensor.ov5640.state==OV5640_STREAMING&&
                 ov5640_stop(&cam.sensor.ov5640,os_owner_now_us()+sensor_stop_us())==1)(void)sensor_run();
        if(!pwdn(1,OS_NO_DEADLINE_US))note(F_SENSOR,0xfe);
        cam.sensor_on=0;
    }
    if(!detach_capture(bad)){a->keep_memory=1;retain();return -1;}
    if(cam.frame_range.masters&&os_iommu_release(&cam.frame_range)!=1)a->keep_memory=1;
    if(cam.parameter_range.masters&&os_iommu_release(&cam.parameter_range)!=1)a->keep_memory=1;
    /* A live reservation still uses the owner's range record. Keep its backing
     * and refuse another start that would replace cam.frames. */
    if(a->keep_memory){retain();return -1;}
    cam.frames=NULL;
    return -1;
}
static int start_op(void *p)
{
    struct start_args *a=p;
    if(cam.phase!=OPEN)return -1;
    const enum sensor_kind kind=cam.sensor_kind!=SENSOR_NONE?cam.sensor_kind:a->kind;
    if((cam.sensor_kind!=SENSOR_NONE&&cam.sensor_kind!=a->kind)||!mode_of(kind,a->size,a->vtotal,&cam.mode))return -1;
    const uint64_t t0=os_owner_now_us();
    if(a->deadline<=t0)return -1;
    cam.active_sensor=kind;
    cam.started_us=t0;
    const int raw=is_raw(&cam.mode);
    cam.stride=raw?2u*cam.mode.width:cam.mode.width;
    cam.plane=cam.stride*cam.mode.height;
    cam.uv_offset=raw?0u:(cam.plane+63u)&~63u;
    cam.slot_bytes=slot_size(&cam.mode);
    if(a->slots<2||a->slots>SLOTS)return -1;
    cam.info.slots=a->slots;
    const uint64_t ring_bytes=(uint64_t)a->slots*cam.slot_bytes;
    cam.frame_us=(uint32_t)(((uint64_t)cam.mode.htotal*cam.mode.vtotal*1000000u+cam.mode.pixel_hz-1u)/cam.mode.pixel_hz);
    cam.settle=settle_cycles(cam.mode.link_hz);
    /* The vendor source's deskew defaults, 2 on port 0 and 7 on port 1 (combo_csi_reg.c). */
    cam.deskew=cam.bus->port?7u:2u;
    cam.info.width=cam.mode.width;cam.info.height=cam.mode.height;cam.info.csi_hz=CSI_HZ;
    cam.info.link_hz=cam.mode.link_hz;cam.info.pixel_hz=cam.mode.pixel_hz;
    cam.info.settle=cam.settle;cam.info.deskew=cam.deskew;cam.info.format=fourcc_of(&cam.mode);
    cam.info.starts=cam.info.delivered=cam.info.dropped=0;cam.info.dma_status=0;cam.info.first_frame_us=0;
    cam.exposure_after=0;
    if(cam.settle<1u||cam.settle>255u)return -1;
    const uint64_t need=ring_bytes+(raw?0u:4096u);
    if(need>a->frame_bytes||!a->frames||(uintptr_t)a->frames>A733_IOMMU_PHYSICAL_LIMIT-need)
        return start_fail(a,F_MEMORY,0);
    cam.frames=a->frames;
    if(!raw){
        /* The VIPP parameter image: the page after the slots, in the same extent (the application may read it; it holds
         * only the scaler's unity setting). */
        cam.parameters=cam.frames+ring_bytes;
        a733_vipp_unity_parameters(cam.parameters,cam.mode.width,cam.mode.height);
        if(!aarch64_device_cache(AARCH64_CACHE_CLEAN,(uintptr_t)cam.parameters,1024))return start_fail(a,F_MEMORY,2);
    }else{cam.parameters=NULL;cam.parameter_iova=0;}
    /* The allocator zeroed the slots through the cache: no line may be written back over a frame. */
    if(!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)cam.frames,ring_bytes))
        return start_fail(a,F_MEMORY,3);
    /* One unmapped guard page on each side of the slots: a DMA overrun faults in the IOMMU instead of landing in
     * other memory. */
    if(os_iommu_iova(ring_bytes,4096,&cam.frame_iova,&cam.frame_range,CAMERA_MASTERS,4096)!=1||
       (!raw&&os_iommu_iova(4096,4096,&cam.parameter_iova,&cam.parameter_range,CAMERA_MASTERS,0)!=1))
        return start_fail(a,F_IOMMU,1);
    const struct a733_iommu_span spans[2]={
        {cam.frame_iova,(uintptr_t)cam.frames,ring_bytes,A733_IOMMU_WRITE},
        {cam.parameter_iova,(uintptr_t)cam.parameters,4096,A733_IOMMU_READ}};
    const int attached=os_iommu_attach(CAMERA_MASTERS,spans,raw?1u:2u);
    if(attached==OS_IOMMU_ATTACH_RETAINED)cam.attached=1;
    if(attached!=1)return start_fail(a,F_IOMMU,2);
    cam.attached=1;
    /* The sensor: powered up, identified and prepared (OV5640 full config, OV5647 LP11 quiet) by the deadline. */
    const uint64_t s0=os_owner_now_us();
    if(kind==SENSOR_OV5647){
        struct ov5647_ops ops={s_now,s_acquire,s_pwdn,s_read,s_write,s_receiver,s_release};
        cam.sensor.ov5647=(struct ov5647){0};
        if(ov5647_init(&cam.sensor.ov5647,&ops,NULL,cam.mode.size,cam.mode.xclk_hz,0,
                       a->lines,a->gain_x16)!=1)return start_fail(a,F_SENSOR,1);
        if(ov5647_open(&cam.sensor.ov5647,a->deadline)!=1)return start_fail(a,F_SENSOR,2);
    }else{
        struct ov5640_ops ops={s_now,s_acquire,s_line,s_read,s_write,s_receiver,s_release,s_block};
        cam.sensor.ov5640=(struct ov5640){0};
        if(ov5640_init(&cam.sensor.ov5640,&ops,NULL,0)!=1||ov5640_pwdn_only(&cam.sensor.ov5640)!=1||
           ov5640_select(&cam.sensor.ov5640,&cam.mode)!=1)return start_fail(a,F_SENSOR,1);
        if(ov5640_open(&cam.sensor.ov5640,a->deadline)!=1)return start_fail(a,F_SENSOR,2);
    }
    cam.sensor_on=1;
    if(sensor_run()!=1)return start_fail(a,F_SENSOR,0x100u|sensor_state());
    cam.info.sensor_us=(uint32_t)(os_owner_now_us()-s0);
    /* The ring: slot 0 programmed for the first frame, the others free. */
    for(unsigned k=0;k<SLOTS;++k){cam.state[k]=FREE;cam.sequence[k]=0;}
    cam.state[0]=DMA_OWNED;cam.next=0;cam.active=NONE;cam.ready_head=cam.ready_count=0;
    atomic_store_explicit(&cam.pending,0,memory_order_relaxed);
    atomic_store_explicit(&cam.stream_fault,0,memory_order_relaxed);
    unsigned r=route_arm();
    if(r)return start_fail(a,F_ROUTE,r);
    if((r=dma_arm()))return start_fail(a,F_DMA,r);
    atomic_store_explicit(&cam.live,1,memory_order_release);
    if(!os_owner_gic_enable(&cam.dma_line))return start_fail(a,F_GIC,DMA_INTID);
    if((r=receiver_arm()))return start_fail(a,F_RECEIVER,r);
    const uint64_t s1=os_owner_now_us();
    const int begun=kind==SENSOR_OV5647?ov5647_start(&cam.sensor.ov5647,1,a->automatic,a->deadline):
                                        ov5640_start(&cam.sensor.ov5640,1,a->deadline);
    if(begun!=1||sensor_run()!=1)return start_fail(a,F_SENSOR,0x200u|sensor_state());
    if(kind==SENSOR_OV5647)cam.info.sensor_us+=(uint32_t)(os_owner_now_us()-s1);
    cam.phase=STREAMING;
    return 1;
}

/* Read the existing VSYNC counter on the IRQ's CPU. Never hold the
 * critical section over SCCB transactions or delay frame delivery. */
static uint64_t frame_starts(void)
{
    taskENTER_CRITICAL();
    const uint64_t n=cam.info.starts;
    taskEXIT_CRITICAL();
    return n;
}
struct exposure_args { struct ss_csi_exposure value; uint64_t deadline; };
static int exposure_op(struct exposure_args *a,int read)
{
    if(cam.phase!=STREAMING||cam.active_sensor!=SENSOR_OV5647||
       !atomic_load_explicit(&cam.live,memory_order_acquire)||os_owner_now_us()>=a->deadline)return -1;
    struct ss_csi_exposure *v=&a->value;
    struct ov5647 *s=&cam.sensor.ov5647;
    const uint64_t before=frame_starts();
    if(!read){
        if((v->lines||v->gain_x16)&&!ov5647_valid_exposure(&cam.mode,v->lines,v->gain_x16))return -1;
        if(before<cam.exposure_after)return 0;
    }
    const int rc=read?ov5647_get_exposure(s,&v->lines,&v->gain_x16,&v->automatic,a->deadline):
                      ov5647_set_exposure(s,v->lines,v->gain_x16,a->deadline);
    if(rc!=1){
        note(F_SENSOR,read?0x400u:0x401u);
        /* Stop delivery on a bus fault. Held frames remain releasable
         * and stop still owns the mapping and any unfinished group. */
        atomic_store_explicit(&cam.live,0,memory_order_release);
        atomic_store_explicit(&cam.stream_fault,1,memory_order_release);
        TaskHandle_t waiter=atomic_load_explicit(&cam.waiter,memory_order_acquire);
        if(waiter)os_application_wake_task(waiter);
        return -1;
    }
    if(!atomic_load_explicit(&cam.live,memory_order_acquire))return -1;
    const uint64_t after=frame_starts();
    if(read)return before==after;
    cam.exposure_after=after+1;
    return 1;
}

/* Frame numbers restart at one. Tokens count starts across all streams, including dropped frames. */
static uint64_t frame_token(unsigned k){return (cam.token_base+cam.sequence[k])*SLOTS+k;}

struct take_args {
    struct sunstone_camera_frame *frame;
    TaskHandle_t caller;
    uint64_t deadline;
    int waiting, failed;
};
static int take_op(void *p)
{
    struct take_args *a=p;
    /* Only this owner writes waiter. The DMA IRQ runs on the same CPU. A retry must still own
     * its registration, so a stopped waiter cannot take a frame after restart. */
    TaskHandle_t waiter=atomic_load_explicit(&cam.waiter,memory_order_relaxed);
    if(cam.phase!=STREAMING||waiter!=(a->waiting?a->caller:NULL))return -1;
    if(a->waiting){
        atomic_store_explicit(&cam.waiter,NULL,memory_order_relaxed);
        a->waiting=0;
    }
    if(a->failed)return -1;
    if(atomic_load_explicit(&cam.stream_fault,memory_order_acquire)){
        note(F_STREAM,atomic_load_explicit(&cam.stream_fault,memory_order_relaxed));return -1;}
    taskENTER_CRITICAL();
    unsigned k=NONE;
    if(cam.ready_count){
        k=cam.ready[cam.ready_head];cam.ready_head=(uint8_t)((cam.ready_head+1u)%SLOTS);--cam.ready_count;
        cam.state[k]=HELD;
        atomic_fetch_sub_explicit(&cam.pending,1,memory_order_relaxed);
    }else if(sunstone_deadline_now_us()<a->deadline){
        atomic_store_explicit(&cam.waiter,a->caller,memory_order_relaxed);
        a->waiting=1;
    }
    taskEXIT_CRITICAL();
    if(k==NONE)return 0;
    uint8_t *y=cam.frames+(size_t)k*cam.slot_bytes;
    /* The DMA wrote the slot behind the cache: drop any line a speculative read brought in meanwhile. */
    if(!aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)y,cam.slot_bytes)){note(F_MEMORY,4);return -1;}
    *a->frame=(struct sunstone_camera_frame){
        .plane={y,cam.uv_offset?y+cam.uv_offset:NULL},.bytes={cam.plane,cam.uv_offset?cam.plane:0},
        .stride={cam.stride,cam.uv_offset?cam.stride:0},.sequence=cam.sequence[k],.token=frame_token(k),
        .completed_us=cam.completed_us[k],.dropped=cam.dropped[k]};
    return 1;
}
static int release_op(void *p)
{
    const uint64_t token=*(const uint64_t *)p;
    const unsigned k=(unsigned)(token%SLOTS);
    if(cam.phase!=STREAMING)return -1;
    taskENTER_CRITICAL();
    const int held=cam.state[k]==HELD&&frame_token(k)==token;
    if(held)cam.state[k]=FREE;
    taskEXIT_CRITICAL();
    return held?1:-1;
}
/* Stop: the DMA interrupt off, the path disabled while the sensor still streams, then the sensor's stream off and
 * PWDN asserted, DMA idle confirmed, the IOMMU master scanned and detached. *release is set when the slots may go back
 * to the allocator. */
struct stop_args { uint8_t *release; };
static int stop_op(void *p)
{
    struct stop_args *a=p;
    a->release=NULL;
    if(cam.phase!=STREAMING)return cam.phase==OPEN?1:-1;
    const uint64_t t0=os_owner_now_us();
    atomic_store_explicit(&cam.live,0,memory_order_release);
    wr(DMA_INT_EN,0);
    TaskHandle_t waiter=atomic_load_explicit(&cam.waiter,memory_order_relaxed);
    if(waiter){
        atomic_store_explicit(&cam.waiter,NULL,memory_order_release);
        os_application_wake_task(waiter);
    }
    cam.token_base+=cam.info.starts;
    int ok=os_owner_gic_disable(&cam.dma_line);
    const unsigned bad=path_disable();
    if(bad)note(F_STOP,bad);
    const int stopped=cam.active_sensor==SENSOR_OV5647?
        (ov5647_stop(&cam.sensor.ov5647,os_owner_now_us()+sensor_stop_us())==1&&sensor_run()==1&&
         ov5647_close(&cam.sensor.ov5647,os_owner_now_us()+OS_OWNER_LEASE_US)==1&&sensor_run()==1):
        (ov5640_stop(&cam.sensor.ov5640,os_owner_now_us()+sensor_stop_us())==1&&sensor_run()==1&&
         ov5640_close(&cam.sensor.ov5640,os_owner_now_us()+OS_OWNER_LEASE_US)==1&&sensor_run()==1);
    if(!stopped){
        note(F_SENSOR,0x300u|sensor_state());ok=0;
        if(!pwdn(1,OS_NO_DEADLINE_US))note(F_SENSOR,0xfe);  /* the driver faulted before its release: power the sensor down here */
    }
    cam.sensor_on=0;
    if(!detach_capture(bad)){retain();return -1;}
    a->release=cam.frames;cam.frames=NULL;
    /* PWDN can retain sensor registers. An unconfirmed group exit
     * could divert the writes on the next start into that group. */
    if(cam.active_sensor==SENSOR_OV5647&&cam.sensor.ov5647.group_open){retain();return -1;}
    cam.phase=OPEN;
    cam.info.stop_us=(uint32_t)(os_owner_now_us()-t0);
    return ok?1:-1;
}
static int close_op(void *unused)
{
    (void)unused;
    if(cam.phase==CLOSED)return 1;
    if(cam.phase!=OPEN)return -1;
    return teardown()?1:-1;
}
/* A stop of the OS: the stream, then the camera. */
static int end(void)
{
    struct stop_args a;
    const int stopped=cam.phase==STREAMING?stop_op(&a):1;
    return close_op(NULL)==1?stopped:-1;
}

enum { CALL_START, CALL_TAKE, CALL_RELEASE, CALL_STOP, CALL_OPEN, CALL_CLOSE, CALL_GET_EXPOSURE, CALL_SET_EXPOSURE };
static int dispatch(unsigned call,void *arg)
{
    switch(call){
    case CALL_START:return start_op(arg);
    case CALL_TAKE:return take_op(arg);
    case CALL_RELEASE:return release_op(arg);
    case CALL_STOP:return stop_op(arg);
    case CALL_OPEN:return open_op(arg);
    case CALL_CLOSE:return close_op(arg);
    case CALL_GET_EXPOSURE:return exposure_op(arg,1);
    case CALL_SET_EXPOSURE:return exposure_op(arg,0);
    }
    return -1;
}
static void camera_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&owner,dispatch,end());
}
int os_camera_task_privileged(void (*entry)(void *),void *context){return !context&&entry==camera_task;}
/* Both connectors' pins, which only this service drives: PE5-PE10 and PE14-PE15 (sensor clocks, PWDN, TWI11) and
 * PK0-PK19 (the CSI lanes), from the board description. */
int os_camera_pins(struct a733_pin_handoff *pins)
{
    if(!pins)return 0;
    const struct sunstone_board_description *board=sunstone_board_orangepi_zero3w();
    for(size_t c=0;c<board->camera_count;++c){
        const struct camera_sensor_bus *b=&board->camera[c];
        for(unsigned i=0;i<10;++i)pins->authorized[b->csi[i].bank]|=BIT(b->csi[i].pin);
        pins->authorized[b->mclk_pin.bank]|=BIT(b->mclk_pin.pin);
        pins->authorized[b->pwdn.bank]|=BIT(b->pwdn.pin);
        pins->authorized[b->i2c_scl.bank]|=BIT(b->i2c_scl.pin);
        pins->authorized[b->i2c_sda.bank]|=BIT(b->i2c_sda.pin);
    }
    return 1;
}
int os_camera_start(void)
{
    /* The row is registered before the power service first runs; the first open requests it. */
    if(!os_owner_domain_register(&cam.domain,&owner,0,OWNER_ID))return 0;
    if(!os_owner_register(&owner,OS_QUIESCE_CAMERA,OS_SERVICE_CAMERA))return 0;
    owner.priority=OS_PRIORITY_CAMERA;
    return 1;
}
int os_camera_launch(void)
{
    StackType_t *stack;
    TaskHandle_t task=os_guarded_task_create_runtime(camera_task,"os-camera",4096,NULL,
        owner.priority,&owner_tcb,1,&stack);
    atomic_store_explicit(&owner.task,task,memory_order_release);
    return task!=NULL;
}

/* --- the application's side: the camera contract ------------------------------------------------------------------- */
static int csi_enumerate(void *c,unsigned index,struct sunstone_camera_mode *out)
{
    (void)c;
    struct camera_mode m;
    if(!out)return -1;
    const unsigned limit=mode_count(cam.sensor_kind);
    for(unsigned size=0,n=0;size<limit;++size){
        if(!mode_of(cam.sensor_kind,size,0,&m))continue;
        if(n++==index){contract_mode(&m,out);return 1;}
    }
    return 0;
}
static int start_stream(const struct sunstone_camera_mode *want,uint32_t lines,uint32_t gain_x16,int automatic,uint64_t deadline)
{
    if(!want||(automatic&&cam.sensor_kind!=SENSOR_OV5647))return -1;
    const enum sensor_kind kind=cam.sensor_kind!=SENSOR_NONE?cam.sensor_kind:
        want->format==SUNSTONE_CAMERA_SBGGR10?SENSOR_OV5647:
        want->format==SUNSTONE_CAMERA_NV16?SENSOR_OV5640:SENSOR_NONE;
    const unsigned limit=mode_count(kind);
    struct camera_mode m;
    unsigned size=0;
    for(;size<limit;++size){
        if(mode_of(kind,size,0,&m)&&fourcc_of(&m)==want->format&&
           m.width==want->width&&m.height==want->height)break;
    }
    if(size==limit)return -1;
    if(want->interval_num||want->interval_den){
        if(!want->interval_num||!want->interval_den)return -1;
        /* One line takes htotal pixel clocks. Compare before rounding so
         * even a fractional line outside the sensor range is refused. */
        const uint64_t ticks=(uint64_t)want->interval_num*m.pixel_hz;
        const uint64_t line=(uint64_t)want->interval_den*m.htotal;
        if(kind==SENSOR_OV5640){
            if(ticks<line*(m.height+OV5640_MIN_VBLANK)||ticks>line*OV5640_MAX_VTOTAL)return -1;
            m.vtotal=(uint16_t)((ticks+line/2)/line);
        }else if(ticks!=line*m.vtotal)return -1;
    }
    if((lines||gain_x16)&&(cam.sensor_kind!=SENSOR_OV5647||!ov5647_valid_exposure(&m,lines,gain_x16)))return -1;
    unsigned slots=SLOTS;
    const uint32_t parameters=is_raw(&m)?0u:4096u;
    uint64_t bytes=(uint64_t)slots*slot_size(&m)+parameters;
    void *frames;
    int status=os_memory_device_acquire(bytes,SS_MEMORY_READ,UMEM_DEV_CAMERA,&frames);
    if(status==SS_MEMORY_NO_SPACE){
        /* One slot must remain writable while the client holds the other.
         * If it keeps that frame, the IRQ drops repeats until release. */
        slots=2;
        bytes=(uint64_t)slots*slot_size(&m)+parameters;
        status=os_memory_device_acquire(bytes,SS_MEMORY_READ,UMEM_DEV_CAMERA,&frames);
    }
    if(status!=SS_MEMORY_OK){note(F_MEMORY,5);return -1;}
    struct start_args a={kind,size,m.vtotal,slots,frames,bytes,deadline,0,lines,gain_x16,automatic};
    const uint64_t now=sunstone_deadline_now_us();
    const int r=os_owner_call_for(&owner,CALL_START,&a,deadline>now?deadline-now:0);
    if(r!=1&&!a.keep_memory)(void)os_memory_held_release(frames);
    return r==1?1:-1;
}
static int csi_start(void *c,const struct sunstone_camera_mode *want,uint64_t deadline)
{
    (void)c;
    return start_stream(want,0,0,0,deadline);
}
int ss_csi_camera_start_manual(const struct sunstone_camera_mode *mode,uint32_t lines,uint32_t gain_x16,uint64_t deadline)
{
    if(!lines||!gain_x16)return -1;
    return start_stream(mode,lines,gain_x16,0,deadline);
}
int ss_csi_camera_start_auto(const struct sunstone_camera_mode *mode,uint64_t deadline)
{
    return start_stream(mode,0,0,1,deadline);
}
int ss_csi_camera_set_exposure(uint32_t lines,uint32_t gain_x16,uint64_t deadline)
{
    struct exposure_args a={.value={.lines=lines,.gain_x16=gain_x16},.deadline=deadline};
    const uint64_t now=sunstone_deadline_now_us();
    return deadline>now?os_owner_call_for(&owner,CALL_SET_EXPOSURE,&a,deadline-now):-1;
}
int ss_csi_camera_get_exposure(struct ss_csi_exposure *out,uint64_t deadline)
{
    const uint64_t now=sunstone_deadline_now_us();
    if(!out||deadline<=now)return -1;
    struct exposure_args a={.deadline=deadline};
    const int r=os_owner_call_for(&owner,CALL_GET_EXPOSURE,&a,deadline-now);
    if(r==1)*out=a.value;
    return r;
}
static int frame_waiting(void *context)
{
    const struct take_args *a=context;
    if(atomic_load_explicit(&cam.waiter,memory_order_acquire)!=a->caller)return 1;
    return atomic_load_explicit(&cam.pending,memory_order_acquire)||atomic_load_explicit(&cam.stream_fault,memory_order_acquire);
}
static int csi_next(void *c,struct sunstone_camera_frame *frame,uint64_t deadline)
{
    (void)c;
    if(!frame)return -1;
    struct take_args a={.frame=frame,.caller=xTaskGetCurrentTaskHandle(),.deadline=deadline};
    for(;;){
        const int r=os_owner_call(&owner,CALL_TAKE,&a);
        if(r||!a.waiting)return r;
        a.failed=os_application_wait_ready(deadline,frame_waiting,&a)==SUNSTONE_DEADLINE_ERROR;
    }
}
static int csi_release(void *c,uint64_t token,uint64_t deadline)
{
    (void)c;(void)deadline;
    return os_owner_call(&owner,CALL_RELEASE,&token)==1?1:-1;
}
static int csi_stop(void *c,uint64_t deadline)
{
    (void)c;(void)deadline;
    struct stop_args a={NULL};
    const int r=os_owner_call(&owner,CALL_STOP,&a);
    if(a.release)(void)os_memory_held_release(a.release);
    return r==1?1:-1;
}
static const struct sunstone_camera_ops csi_ops={csi_enumerate,csi_start,csi_next,csi_release,csi_stop};

int ss_csi_camera_open(unsigned connector,uint32_t ov5647_xclk_hz,struct sunstone_camera *camera)
{
    if(!camera)return -1;
    struct open_args args={connector,ov5647_xclk_hz};
    const int r=os_owner_open(&owner,CALL_OPEN,&args);
    if(r==1)*camera=(struct sunstone_camera){&csi_ops,NULL};
    return r;
}
int ss_csi_camera_current_mode(struct sunstone_camera_mode *out)
{
    if(!out||cam.phase!=STREAMING)return -1;
    contract_mode(&cam.mode,out);
    return 1;
}
int ss_csi_camera_info(struct ss_csi_camera_info *info)
{
    if(!info)return -1;
    *info=cam.info;
    return 1;
}
int ss_csi_camera_close(void)
{
    if(cam.phase==STREAMING&&csi_stop(NULL,0)!=1)return -1;
    return os_owner_call(&owner,CALL_CLOSE,NULL);
}
