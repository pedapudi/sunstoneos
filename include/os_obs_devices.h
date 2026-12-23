#ifndef OS_OBS_DEVICES_H
#define OS_OBS_DEVICES_H

#include "sunstone_obs.h"
#include <stdatomic.h>

struct a733_pmic_snapshot;
struct a733_thermal_policy;
struct umem;
struct os_obs_device {
    struct ss_obs_writer writer;
    unsigned class_id, admitted, phase, fault, detail;
    _Atomic uint64_t port_fault;  /* The first recorded fault, including IRQ failures. */
};
enum os_obs_device_class {
    OS_OBS_SENSOR, OS_OBS_I2C, OS_OBS_SERIAL, OS_OBS_HEADER, OS_OBS_RTC,
    OS_OBS_ENGINE, OS_OBS_AUDIO, OS_OBS_RADIO, OS_OBS_USB, OS_OBS_STORAGE,
    OS_OBS_POWER, OS_OBS_DMA, OS_OBS_DISPLAY, OS_OBS_CAMERA, OS_OBS_PCIE, OS_OBS_SPI
};
int os_obs_devices_start(void);
int os_obs_device_register(struct os_obs_device *, const char *name,
                           enum os_obs_device_class, int admitted, int has_phase);
void os_obs_device_state(struct os_obs_device *, unsigned phase, unsigned fault, unsigned detail);
static inline void os_obs_port_fault(struct os_obs_device *d,unsigned step,unsigned detail)
{
    atomic_store_explicit(&d->port_fault,((uint64_t)step<<32)|detail,memory_order_relaxed);
}
static inline void os_obs_port_state(struct os_obs_device *d,unsigned phase)
{
    uint64_t fault=atomic_load_explicit(&d->port_fault,memory_order_relaxed);
    os_obs_device_state(d,phase,fault>>32,(unsigned)fault);
}
int os_i2c_obs_start(void);
int os_serial_obs_start(void);
int os_hio_obs_start(void);
int os_rtc_obs_start(void);
int os_g2d_obs_start(void);
void os_cpu_obs_publish(void);
void os_obs_clock(unsigned domain, uint64_t hz, unsigned source);
int os_obs_clock_register(struct ss_obs_writer *, const char *path);
void os_obs_clock_readback(struct ss_obs_writer *, uint64_t hz, unsigned source, int enabled);
void os_obs_thermal(const struct a733_thermal_policy *, unsigned level);
void os_obs_ledger(const struct umem *);
void os_obs_pmic(const struct a733_pmic_snapshot *);
void os_obs_usb_attach(struct ss_obs_writer *, unsigned root_port, unsigned route,
                       unsigned class_code, unsigned vendor, unsigned product);
struct ss_usb_serial_stats;
void os_obs_serial_stats(struct ss_obs_writer *, unsigned port, uint64_t generation, int attached,
                         const struct ss_usb_serial_stats *);
#endif
