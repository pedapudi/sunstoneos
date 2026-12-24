/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_TYPEC_H
#define SUNSTONE_A733_TYPEC_H
#include <stdint.h>
#include <stdatomic.h>
#include "a733_twi.h"
#include "a733_typec_pd.h"

#define A733_TYPEC_FRESH_US UINT64_C(10000)
/* Attached monitoring publishes at this interval, inside the FRESH_US lease, from INT_N (PL9) alone while it stays
 * high: RISE unmasked VBUSOK, comparator and OCP/temperature changes, and their interrupt bits hold INT_N low until
 * read, so a high pin means the last status read still holds. */
#define A733_TYPEC_REFRESH_US (A733_TYPEC_FRESH_US/2)
/* STATUS0 and STATUS1 are read again at this interval even while INT_N stays high, against an interrupt path that
 * failed. Half the shortest CC debounce (tCCDebounce, 100 ms; Type-C 2.0 section 4.11.2), so a change it missed is
 * still found within the time the specification lets a port take to notice an attach or a detach. Reading them
 * every REFRESH_US cost 200 transfers a second (entry 1797289299816978834-a28e27f4). */
#define A733_TYPEC_STATUS_US UINT64_C(50000)
/* No deadline: beyond any reading of the microsecond clock (the 24 MHz counter / 24), and still convertible back to
 * counter ticks without overflow. The bring-up's lease acquisitions take it; each FUSB302 transfer has its own bound. */
#define A733_TYPEC_NO_DEADLINE (UINT64_MAX/24)
struct a733_typec;
/* Copied observation of the present attachment. */
struct a733_typec_token {
    uintptr_t provider;
    uint64_t owner,generation,observed_us;
    unsigned polarity; /* 1: CC1, 2: CC2. Fixed source/DFP. */
    unsigned pd_ma; /* Negotiated operating current at 5 V. Zero until an explicit contract. */
};
struct a733_typec_ops {
    int (*outside)(void *,const void *,unsigned long); /* Exclude native private backing. */
    int (*now)(void *,uint64_t *); /* Same concurrent-safe clock as host. */
    int (*servicing)(void *); /* Designated provider task, no interrupt/critical nesting. */
    int (*prepare)(void *,uint64_t); /* Actual native resources and TWI: 1/0/-1. */
    int (*live)(void *); /* Actual provider authority: 1/0/-1. No MMIO. */
    int (*vbus)(void *,unsigned,uint64_t); /* Actual PL8 write/readback: 1/0/-1. */
    int (*irq)(void *,unsigned *,uint64_t); /* Actual PL9 level: 1/0/-1. */
    void (*revoked)(void *); /* Optional: wake the owners after the first revoke, from wherever it came. */
};
struct a733_typec_config {
    struct a733_typec_ops ops;
    void *context;
    struct a733_twi *bus;
    uint64_t owner,generation;
    /* Image-qualified electrical facts, not values learned by the token.
     * SY6280 (not A) populated; disabled reverse blocking and discharge qualified.
     * Code0 VBUS comparator upper threshold must be <=800mV across conditions.
     * Board VCC5V and wiring must support default USB current (at least500mA).
     * GPIO/bus initial ownership excludes all remote/other role writers.
     */
    unsigned source_min_mv,source_max_mv,source_ma,zero_threshold_max_mv;
    /* D+/D- only, no VCONN or SuperSpeed. 500 mA selects default USB.
     * 1200 mA selects PD2 only for a qualified 5 V supply, settled within
     * 100 ms of VBUSOK and able to sustain the full offer under board load. */
    unsigned usb2_only;
    unsigned displayport; /* Opt-in PD2 5V/500mA and four-lane DP C/E profile. */
    /* FUSB302MPX Device ID (register 0x01): an exact version/revision in 0x80..0x82, or 0 to admit any of them as read.
     * The provider records the identity it read in struct a733_typec.device_id. */
    uint8_t device_id;
};
enum a733_typec_state {
    A733_TYPEC_NEW,A733_TYPEC_PREPARE,A733_TYPEC_OFF,A733_TYPEC_ID,
    A733_TYPEC_RESET,A733_TYPEC_SETUP,A733_TYPEC_LOOK,A733_TYPEC_MEASURE,
    A733_TYPEC_CLASSIFY,A733_TYPEC_DEBOUNCE,A733_TYPEC_SAFE0,A733_TYPEC_ENABLE,
    A733_TYPEC_RISE,A733_TYPEC_MONITOR,A733_TYPEC_SHUTDOWN,
    A733_TYPEC_DISCHARGE,A733_TYPEC_OFF_RETAINED,A733_TYPEC_UNCERTAIN,
    A733_TYPEC_REOFF /* VBUS did not come up, or the sink left: off and discharged before the port starts again. */
};
/* Private platform-lifetime storage. Only the provider task touches service
 * fields. snapshot/validate use immutable fields, an atomic revocation flag and
 * the short publication lock; they never read service fields concurrently.
 * All pointed-to storage stays at its original address and private to this owner.
 */
struct a733_typec {
    struct a733_typec *self;
    struct a733_typec_config config;
    atomic_uint entered,publishing,revoked;
    /* Current available to the USB2 host in mA. Zero between attachments.
     * Like power_until, this is published by the CC owner. */
    atomic_uint usb2_ma;
    atomic_uint_fast64_t progress_until,power_until;
    struct a733_typec_token published;
    struct a733_typec_dp_token dp_published;
    struct a733_typec_pd pd;
    unsigned pd_turn;
    uint64_t now,transaction_deadline,until,
        candidate_since,shutdown_deadline,cycle_start,status_at,stop_deadline;
    enum a733_typec_state state,after_measure;
    unsigned step,substep,transaction,measuring,candidate,polarity,cc[2],
        measure_result,classification_step,irq_level,
        debug_accessory, /* The candidate shows Rd on both CC lines (see CLASSIFY in a733_typec.c). */
        /* Toggle results abandoned at each check, saturating at 255: CLASSIFY found no candidate; at either measurement in
         * DEBOUNCE the candidate line read open; I_COMP_CHNG latched during DEBOUNCE; the CC pair changed; in SAFE0
         * the attached line lost Rd before VBUS was applied; in RISE VBUS did not come up or the sink left; attached, the sink left or VBUS fell. */
        dropped[7],
        enabled,prepared,bus_failed,shutdown_attempted;
    uint8_t value,status,measure_switch,measure_word;
    uint8_t device_id; /* The Device ID register as read in the ID state; 0 before. */
    uintptr_t revoked_by; /* The return address of the first a733_typec_revoke call: a diagnostic. */
    /* Diagnostic: why a consumer's observation revoked first, and what the provider was waiting for. 0xc0000000 |
     * reason (bits 29:28: 1 clock or deadline, 2 stale publication, 3 publication from the future) | where the
     * provider task last was (27:24) and the milliseconds since (23:18), from the OS's a733_typec_diagnostic | an I2C transfer in flight (17) | the wait its last poll asked for, wait_until minus that
     * poll's time, in 100 us units (16:8; 511 at or past 51 ms) | the time since that poll in milliseconds (7:0). */
    uint32_t observation_revoke;
    /* The provider at its first fault, a diagnostic: bit 31 set, state in bits 4:0, step 8:5, the last measurement's
     * result in bit 9, STATUS0 as last read in 17:10, the measurement's MEASURE word in 24:18 and its switch's MEAS_CC
     * and pull-up bits (Switches0 7:2) in 30:25. A failed transfer before LOOK puts the I2C engine's last status in 17:10,
     * the byte it had reached (a733_twi index) in 24:18 and its address-NACK restarts (up to 63) in 30:25. */
    uint32_t fault_record;
    /* When the provider task next calls a733_typec_poll, set by each poll: 0 at once (the poll made progress, or an
     * I2C transfer is in flight), UINT64_MAX on an event only, otherwise an absolute time in microseconds. wait_irq
     * asks for the INT_N interrupt during the wait: the PL9 level then carries the event the provider waits for. */
    uint64_t wait_until;
    unsigned wait_irq;
};
/* Zero private storage once, before concurrency. No hardware access. */
int a733_typec_init(struct a733_typec *,const struct a733_typec_config *);
/* Returns 0 when the provider starts, -1 on refusal. From then on the port follows its sinks: when one leaves, VBUS goes
 * off and the port looks for the next. No role swap or release. */
int a733_typec_begin(struct a733_typec *);
/* Independent provider task continues this call after host failure; wait_until and wait_irq say when. 0 pending,
 * 1 active observation, -1 permanently revoked: a fault or the stop, never a sink that left (shutdown may still be pending).
 * Keep polling until OFF_RETAINED or UNCERTAIN; neither permits resource reuse.
 * If I2C faults, GPIO shutdown remains independent of the retained controller I2C mutex;
 * discharge cannot then be observed and remains uncertain.
 */
int a733_typec_poll(struct a733_typec *);
/* Provider task only. Finish the current bus transaction before revocation,
 * then use the ordinary GPIO-off and discharge sequence. No new attachment or
 * PD work starts. 1 discharged, 0 pending, -1 uncertain; deadline never grows. */
int a733_typec_stop_poll(struct a733_typec *,uint64_t absolute_deadline);
/* Independent power task may close admission atomically; it never edits service
 * fields. It lowers GPIO through its own actual pin-manager path. */
void a733_typec_revoke(struct a733_typec *);
/* Concurrent host-side metadata: 1 live,0 publication busy/not attached,-1 lost.
 * Output stays unchanged on refusal. Caller storage must be private/disjoint.
 * Clock failure, expiry or identity mismatch revokes access.
 */
int a733_typec_snapshot(struct a733_typec *,struct a733_typec_token *,uint64_t deadline);
int a733_typec_validate(struct a733_typec *,const struct a733_typec_token *,uint64_t deadline);
/* 1 while the provider serves the port, attached or not; -1 once it failed or stopped. Lock-free. */
int a733_typec_live(const struct a733_typec *);
#endif
