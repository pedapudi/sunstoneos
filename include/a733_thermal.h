#ifndef SUNSTONE_A733_THERMAL_H
#define SUNSTONE_A733_THERMAL_H
#include <stdatomic.h>
#include <stdint.h>
#define A733_THERMAL_SENSORS 5u
#define A733_THERMAL_INTID 71u /* GIC INTID, equivalent to SPI 39. */
enum a733_thermal_result { A733_THERMAL_PENDING, A733_THERMAL_BUSY,
    A733_THERMAL_READY, A733_THERMAL_AGAIN, A733_THERMAL_SAMPLE,
    A733_THERMAL_RETAINED, A733_THERMAL_INVALID, A733_THERMAL_STOPPED };
/* Physical channel order: CPUB, DDR, NPU, CPUL, GPU. Thresholds use calibrated
 * 12-bit hardware codes. Lower codes indicate hotter temperatures within each
 * branch. The source temperature formula has a discontinuity at code 1769; no
 * smooth inverse is implied by this interface. The board policy below compares
 * converted readings. */
struct a733_thermal_calibration {
    uint16_t factory_tenth_c, factory_code[A733_THERMAL_SENSORS];
    uint16_t correction[A733_THERMAL_SENSORS];
};
struct a733_thermal_sample {
    uint64_t observed_us;
    uint32_t sequence;
    uint8_t valid, alarm, alarm_off, critical;
    uint16_t code[A733_THERMAL_SENSORS];
    int32_t millicelsius[A733_THERMAL_SENSORS];
};
/* Pure A733-specific packed eFuse decoding. Missing/erased sensor words or an
 * unrepresentable correction fail without changing output; no guessed trim.
 * The final word's upper 24 bits belong to other functions and are ignored. */
int a733_thermal_calibrate(const uint32_t words[3],struct a733_thermal_calibration *);
int a733_thermal_temperature(uint16_t code,int32_t *millicelsius);
/* Fixed board thermal policy over THS samples. Trips are the pinned sun60iw2p1
 * thermal zones: CPUB, CPUL and GPU throttle at 90 C (CPU hysteresis 2 C, GPU
 * 3.304 C) and every channel is critical at 110 C. DDR also throttles at 85 C
 * with 2 C hysteresis, a board trip for the LPDDR5 standard-refresh limit; the
 * THS DDR channel is a proxy with an unknown offset from the DRAM die. All
 * trips lie in the code<=1769 branch, so the conversion discontinuity cannot
 * reorder them. Hardware alarm/critical events are not inputs: their raw
 * thresholds are per-boot configuration. A channel with no valid reading for
 * 1 s throttles and for 5 s is critical. Controller failure, an unexpected
 * result, a replayed sample or backward time is critical. CRITICAL is terminal
 * until power removal. The policy changes no clock, voltage, power or THS state. */
#define A733_THERMAL_STALE_US UINT64_C(1000000) /* The thermal zones' polling delay. */
#define A733_THERMAL_LOST_US UINT64_C(5000000) /* Stop after five seconds without a reading. */
enum a733_thermal_level { A733_THERMAL_NORMAL, A733_THERMAL_THROTTLE, A733_THERMAL_CRITICAL };
enum a733_thermal_cooling { A733_THERMAL_COOL_NONE, A733_THERMAL_COOL_STEP, A733_THERMAL_COOL_FLOOR };
struct a733_thermal_policy {
    /* Owner task, once per level change. THROTTLE asks for reduced load that
     * still makes watchdog-credited progress; NORMAL lifts it. Both are hints
     * and the result is ignored. For CRITICAL return 1 once new work is refused
     * and a stop or power-off request is issued, 0 to be asked again on the
     * next update, or any other value for an uncertain outcome, which is
     * retained and never asked again (request 1 pending, 2 done, 3 uncertain). */
    int (*notify)(void *,enum a733_thermal_level);
    void *cookie;
    atomic_uint level;
    uint64_t start_us,last_us,seen_us[A733_THERMAL_SENSORS];
    int32_t millicelsius[A733_THERMAL_SENSORS];
    uint32_t sequence,cpu_critical_millicelsius,cpu_passive_millicelsius;
    /* Channel masks: valid reading seen, at passive trip, without a reading
     * for 1 s, critical (trip reached or no reading for 5 s). Frozen at CRITICAL. */
    uint8_t seen,passive,stale,critical,sensor,updated;
    enum a733_thermal_cooling cooling;
    unsigned initialized,request;
    atomic_uint published_seen; /* seen, published after the level for other tasks. */
};
/* Zeroed storage once; now_us starts every channel's staleness window. */
int a733_thermal_policy_init(struct a733_thermal_policy *,uint64_t now_us,
    int (*notify)(void *,enum a733_thermal_level),void *cookie);
/* Before the first update, optionally lower the CPU channels (CPUB 0, CPUL 3)
 * critical trip. Zero selects the vendor trip; values above it are refused. */
int a733_thermal_policy_cpu_limit(struct a733_thermal_policy *,uint32_t millicelsius);
/* Before the first update, lower the CPU passive trip for a thermal exercise.
 * Zero selects the vendor trip. The floor threshold keeps its production reference. */
int a733_thermal_policy_cpu_passive(struct a733_thermal_policy *,uint32_t millicelsius);
/* Owner task only, after each THS read, with now_us read after that call.
 * The sample is read only for SAMPLE. Bounded: at most one notify call.
 * Returns the level now in force. */
enum a733_thermal_level a733_thermal_policy_update(struct a733_thermal_policy *,uint64_t now_us,
    enum a733_thermal_result,const struct a733_thermal_sample *);
/* Any task or core, for example a scheduler choosing its worker count. */
enum a733_thermal_level a733_thermal_policy_level(const struct a733_thermal_policy *);
/* Owner task only. THROTTLE starts at STEP for a CPU/GPU passive trip, reaches
 * FLOOR halfway to critical, and starts at FLOOR for DDR or stale channels.
 * FLOOR lasts until every trip clears. NORMAL and terminal CRITICAL return NONE. */
enum a733_thermal_cooling a733_thermal_policy_cooling(const struct a733_thermal_policy *);
/* Any task or core: the channels that have had at least one valid reading,
 * as bits in physical channel order. A level read after this call reflects
 * at least the update that published these channels. Zero before
 * initialization. */
unsigned a733_thermal_policy_seen(const struct a733_thermal_policy *);
#endif
