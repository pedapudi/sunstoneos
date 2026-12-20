#ifndef A733_USB0_DETACH_H
#define A733_USB0_DETACH_H
/* Soft disconnect of USB0 for the code that ends a boot (apps/os/boot.c a733_smp_stop, at EL3).
 *
 * Why: a board that stops answering while still attached leaves the host's transfers to time out (the xHCI stop
 * endpoint command times out after 5 s) and invites a host-side port reset. Dropping the D+ pull-up first gives the host
 * an immediate, clean disconnect, and the watchdog reset that follows finds nothing in flight.
 *
 * How: SoftConn, PCTL (USB0+0x40) bit 6, is the controller's own pull-up switch (the same bit TinyUSB's dcd_disconnect and
 * the USB0 provider's takeover clear, docs/designs/usb-session-takeover.md). It is a byte register: the store is one
 * byte, never the 32-bit word, which would write DEVCTL, EPIND and VEND0 as well (drivers/usb/a733_usb_platform.h).
 *
 * What it must not depend on: no allocation, no lock, no task and no driver state, because the failure it follows may
 * have broken any of them. It reads only the clock gate and reset bits first, since an access to a controller whose
 * gate is closed or whose reset is asserted may never complete, and the reset it precedes would then never come from
 * software. A controller that is not running has nothing attached to detach.
 *
 * How long: the store is complete once SoftConn reads back clear. The host then needs the bus to look disconnected to its
 * hub port. USB 2.0 (usb_20.pdf) section 7.1.7.3 and Table 7-13: a low- or full-speed port flags a disconnect after SE0
 * for TDDIS, 2.0 to 2.5 us; a high-speed port samples its disconnection envelope detector once per SOF, at the lengthened
 * EOP that ends it (section 7.1.7.3), so once per 125 us microframe. Two microframes, 250 us, hold one sample at or after
 * the store whatever its phase, and cover TDDIS a hundred times over. The host-side event after that is the host
 * controller's own, in microseconds. That is the whole delay this adds before the reset. The 150 ms of
 * a733_usb_prepare is the driver's own, inherited, and not derived from these figures. */
#include <stdint.h>
#define A733_USB0_BASE UINT32_C(0x04100000)
#define A733_USB0_PCTL (A733_USB0_BASE+0x40u)
#define A733_USB0_SOFTCONN UINT8_C(0x40)
#define A733_USB0_CCU_PHY UINT32_C(0x02003300)   /* CCU+0x1300, bit 30: PHY reset released */
#define A733_USB0_CCU_BUS UINT32_C(0x02003304)   /* CCU+0x1304, bit 8: bus gate open, bit 24: device reset released */
#define A733_USB0_DETACH_HOLD_US 250u
#define A733_USB0_DETACH_TRIES 3u
enum a733_usb0_detach_result {
    A733_USB0_DETACH_NOT_RUNNING,   /* gate closed or reset asserted: no MMIO of USB0 was issued */
    A733_USB0_DETACH_ALREADY,       /* SoftConn was already clear */
    A733_USB0_DETACH_DONE,          /* cleared, read back clear, and held for A733_USB0_DETACH_HOLD_US */
    A733_USB0_DETACH_STUCK          /* SoftConn still read set after every try (another writer set it again) */
};
struct a733_usb0_detach_io {
    uint32_t (*read32)(uintptr_t);
    uint8_t (*read8)(uintptr_t);
    void (*write8)(uintptr_t,uint8_t);   /* one byte store, completed (DSB) before it returns */
    uint64_t (*counter)(void);
    uint64_t counter_hz;
};
static inline enum a733_usb0_detach_result a733_usb0_detach(const struct a733_usb0_detach_io *io)
{
    const uint32_t bus=io->read32(A733_USB0_CCU_BUS),phy=io->read32(A733_USB0_CCU_PHY);
    if(!(bus&(UINT32_C(1)<<8))||!(bus&(UINT32_C(1)<<24))||!(phy&(UINT32_C(1)<<30)))return A733_USB0_DETACH_NOT_RUNNING;
    uint8_t pctl=io->read8(A733_USB0_PCTL);
    if(!(pctl&A733_USB0_SOFTCONN))return A733_USB0_DETACH_ALREADY;
    for(unsigned i=0;i<A733_USB0_DETACH_TRIES;++i){
        io->write8(A733_USB0_PCTL,(uint8_t)(pctl&~A733_USB0_SOFTCONN));
        pctl=io->read8(A733_USB0_PCTL);
        if(!(pctl&A733_USB0_SOFTCONN)){
            const uint64_t from=io->counter(),ticks=io->counter_hz*A733_USB0_DETACH_HOLD_US/1000000u;
            while(io->counter()-from<ticks){}
            return A733_USB0_DETACH_DONE;
        }
    }
    return A733_USB0_DETACH_STUCK;
}
#endif
