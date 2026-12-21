#ifndef SUNSTONE_OS_QUIESCE_H
#define SUNSTONE_OS_QUIESCE_H
#include <stdatomic.h>
#include <stdint.h>
#include "sunstone_crumb.h"

enum os_quiesce_result { OS_QUIESCE_PENDING, OS_QUIESCE_DONE, OS_QUIESCE_FAULT };
/* WORK is the application's own finish (a stop's first step); QUEUES the services that drain requests into devices
 * (the storage service, GPU and NPU queues); then the devices, the CPU clock, thermal and the PMIC, the last class. */
enum os_quiesce_order {
    OS_QUIESCE_WORK, OS_QUIESCE_QUEUES, OS_QUIESCE_DEVICES, OS_QUIESCE_CLOCK,
    OS_QUIESCE_THERMAL, OS_QUIESCE_PMIC
};
enum os_quiesce_owner {
    OS_QUIESCE_NPU=SUNSTONE_CRUMB_QUIESCE_NPU,
    OS_QUIESCE_GPU=SUNSTONE_CRUMB_QUIESCE_GPU,
    OS_QUIESCE_USB=SUNSTONE_CRUMB_QUIESCE_USB,
    OS_QUIESCE_RADIO=SUNSTONE_CRUMB_QUIESCE_RADIO,
    OS_QUIESCE_AUDIO=SUNSTONE_CRUMB_QUIESCE_AUDIO,
    OS_QUIESCE_STORAGE=SUNSTONE_CRUMB_QUIESCE_STORAGE,
    OS_QUIESCE_DMA=SUNSTONE_CRUMB_QUIESCE_DMA,
    OS_QUIESCE_CPU_CLOCK=SUNSTONE_CRUMB_QUIESCE_CPU_CLOCK,
    OS_QUIESCE_THERMAL_OWNER=SUNSTONE_CRUMB_QUIESCE_THERMAL_OWNER,
    OS_QUIESCE_PMIC_OWNER=SUNSTONE_CRUMB_QUIESCE_PMIC_OWNER,
    OS_QUIESCE_USB0=SUNSTONE_CRUMB_QUIESCE_USB0,
    OS_QUIESCE_I2C=SUNSTONE_CRUMB_QUIESCE_I2C,
    OS_QUIESCE_RTC=SUNSTONE_CRUMB_QUIESCE_RTC,
    OS_QUIESCE_G2D=SUNSTONE_CRUMB_QUIESCE_G2D,
    OS_QUIESCE_VIDEO_DECODE=SUNSTONE_CRUMB_QUIESCE_VIDEO_DECODE,
    OS_QUIESCE_SERIAL=SUNSTONE_CRUMB_QUIESCE_SERIAL,
    OS_QUIESCE_VIDEO_ENCODE=SUNSTONE_CRUMB_QUIESCE_VIDEO_ENCODE,
    OS_QUIESCE_HIO=SUNSTONE_CRUMB_QUIESCE_HIO,
    OS_QUIESCE_BLUETOOTH=SUNSTONE_CRUMB_QUIESCE_BLUETOOTH,
    OS_QUIESCE_CE=SUNSTONE_CRUMB_QUIESCE_CE,
    OS_QUIESCE_APPLICATION=SUNSTONE_CRUMB_QUIESCE_APPLICATION,
    OS_QUIESCE_STORAGE_SERVICE=SUNSTONE_CRUMB_QUIESCE_STORAGE_SERVICE,
    OS_QUIESCE_ADC=SUNSTONE_CRUMB_QUIESCE_ADC,
    OS_QUIESCE_SPI=SUNSTONE_CRUMB_QUIESCE_SPI,
    OS_QUIESCE_DEINTERLACE=SUNSTONE_CRUMB_QUIESCE_DEINTERLACE,
    OS_QUIESCE_PCIE=SUNSTONE_CRUMB_QUIESCE_PCIE,
    OS_QUIESCE_CAMERA=SUNSTONE_CRUMB_QUIESCE_CAMERA,
    OS_QUIESCE_DISPLAY=SUNSTONE_CRUMB_QUIESCE_DISPLAY,
};
/* Each service owns one descriptor for the boot. Registration precedes
 * task creation or device access. The supervisor alone invokes step, which
 * must never wait. Hardware work stays on the task authorized to perform it.
 * requested is published before step; result and fault_state publish owner
 * replies. After DONE, step only observes the stopped proof; a late fault
 * revokes it without restarting hardware work. FAULT is final. A failed owner
 * keeps its resources and its first fault record. */
struct os_quiesce {
    struct os_quiesce *next;
    enum os_quiesce_result (*step)(struct os_quiesce *);
    /* Optional. The supervisor calls it once, at the return's bound, while the owner's result is still PENDING: an owner
     * that has stopped cannot report its own failure, so this records where it stood through os_quiesce_fault. It must
     * not wait or touch hardware. */
    void (*expired)(struct os_quiesce *);
    enum os_quiesce_owner owner;
    enum os_quiesce_order order;
    /* Microseconds this owner may take to stop once its class is requested, derived beside its step from its own source;
     * 0 takes the stop's shared bound. The class's bound is the largest of its owners'. */
    uint64_t bound_us;
    atomic_uint requested, result, fault_state;
    /* Set by the owner, before it records a fault, when that fault left its device contained (include/a733_fault_block.h:
     * its own block in reset with its own gates off, or never opened): nothing of it runs any more. The supervisor's
     * overrun never sets it, since an owner still pending at the bound may still be working. */
    atomic_uint contained;
    uint32_t site, value;
    const void *caller;
    unsigned registered, visited;
    /* A device owner: OS_QUIESCE_DEVICE(service), the OS service (apps/os/os-services.h) its device serves, or
     * OS_QUIESCE_DEVICE_ONLY for a device with no service of its own (the CPU clock). Outside a stop its fault is a "no
     * device", not the board's: the record is kept, the service reports unavailable and the OS runs on. 0 is an owner
     * whose fault outside a stop stops the board (the PMIC, USB0, the application, the stop's terminals). */
    unsigned device;
    /* The fault's number (include/a733_fault_order.h): the driver's, or one taken when the OS recorded the fault. Faults
     * are noted lowest number first, so a knock-on fault cannot take the first record from the fault that caused it.
     * own_site: the note is the site as recorded (a device's own note, or a fault outside a stop), not the stop's owner. */
    uint32_t fault_order;
    unsigned own_site;
};
#define OS_QUIESCE_DEVICE(service) ((unsigned)(service) + 1u)
#define OS_QUIESCE_DEVICE_ONLY 0xffffu
int os_quiesce_register(struct os_quiesce *);
int os_quiesce_requested(const struct os_quiesce *);
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *);
void os_quiesce_complete(struct os_quiesce *);
/* Returns 1 during a failure window or a requested normal-return step,
 * capturing the fault instead of closing board admission. Outside a stop, a device owner's fault returns 2: the record
 * is kept, its service reports unavailable (os_service_absent) and the fault is noted in number order; the board runs
 * on. Any other owner's returns 0, and the caller keeps its board failure. os_quiesce_fault takes the fault's number
 * when the OS records it; os_quiesce_fault_at carries the driver's (0 for none). */
int os_quiesce_fault(struct os_quiesce *,uint32_t site,uint32_t value,const void *caller);
int os_quiesce_fault_at(struct os_quiesce *,uint32_t order,uint32_t site,uint32_t value,const void *caller);
/* A device's own fault note (a driver's retained note): kept as the owner's record if it is the first, and noted in
 * number order, never ahead of a lower-numbered fault (outside a stop at once, in a stop by the supervisor's pass). The
 * owner's result is unchanged: the owner's own failure path decides it. */
void os_quiesce_record(struct os_quiesce *,uint32_t order,uint32_t site,uint32_t value,const void *caller);
/* A driver's fault number whose fault is noted without an owner record (a failed open noted directly) or inside another
 * owner's record (Type-C's beside the USB host's): marked recorded, so later faults do not stand aside for it. The
 * supervisor's next pass notes those it held. */
void os_quiesce_order_noted(uint32_t order);
/* Whether a stop holds this owner's faults (os_quiesce_fault's 1). */
int os_quiesce_stopping(const struct os_quiesce *);
/* Whether the owner has a fault record (from a stop or before one). */
int os_quiesce_recorded(const struct os_quiesce *);
/* Note the recorded faults not noted yet, lowest number first. Unless ALL, a fault stands aside while a lower number
 * has been taken and not recorded yet: its cause may still be on its way. The supervisor calls this on every pass,
 * with ALL before a stop record that ends the boot. */
void os_quiesce_note_recorded(void (*note)(uint32_t,uint32_t,const void *),int all);
/* An owner's fault left its device contained (the field above). Call before the fault is recorded. */
void os_quiesce_contained(struct os_quiesce *);
/* 1 when every owner of an earlier class has finished: DONE, or FAULT with its device contained.
 * The caller must run on the supervisor after registration is sealed or observe the published halt first. */
int os_quiesce_drained_before(enum os_quiesce_order);
void os_quiesce_note_faults(void (*note)(uint32_t,uint32_t,const void *));
/* Supervisor only, at the return's bound, before the faults are noted: each owner still PENDING records its progress. */
void os_quiesce_expire(void);
/* One supervisor pass over the classes up to CEILING. Faults are reported once and other owners still run.
 * DONE means every owner completed; FAULT means all steps ran but at least
 * one owner could not establish safe retirement. *AT is the class still pending, or CEILING + 1 when none is. */
enum os_quiesce_result os_quiesce_step_to(void (*note)(uint32_t,uint32_t,const void *),enum os_quiesce_order ceiling,
    unsigned *at);
/* Owners the stop leaves running (1 << owner); they are never requested and count as drained. */
void os_quiesce_exclude(unsigned owners);
/* The bound of a class: its owners' largest bound_us, SHARED_US for an owner that declares none. */
uint64_t os_quiesce_class_bound(enum os_quiesce_order,uint64_t shared_us);
/* Supervisor only, ELAPSED_US after a stop asked for the class: each owner still PENDING past its own bound (SHARED_US
 * for one that declares none) records where it stood (its expired callback) and is then FAULT with SITE, so the later
 * classes run. An owner's long bound (the storage service's writes) does not extend another's. Returns how many. */
unsigned os_quiesce_overrun(enum os_quiesce_order,uint64_t elapsed_us,uint64_t shared_us,uint32_t site);
/* The owners whose result is FAULT or that recorded a fault before the stop, 1 << owner. */
uint32_t os_quiesce_faulted(void);
#endif
