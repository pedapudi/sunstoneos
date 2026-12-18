// SPDX-License-Identifier: GPL-2.0
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/* Copyright (C) 2019 frank@allwinnertech.com */
#include "a733_thermal.h"
#include "a733_range.h"
#include <stddef.h>
#define BIT(n) (UINT32_C(1)<<(n))
#define MASK UINT32_C(31)
int a733_thermal_temperature(uint16_t code,int32_t *out)
{
    if (!out || !code || code>4095) return 0;
    *out=code>1769 ? ((int32_t)code-2822)*-62 : ((int32_t)code-2835)*-59;
    return 1;
}
int a733_thermal_calibrate(const uint32_t words[3],struct a733_thermal_calibration *out)
{
    if (!a733_ranges_disjoint(words,3*sizeof(*words),out,sizeof(*out))) return 0;
    struct a733_thermal_calibration c={0};
    c.factory_tenth_c=words[0]&4095;
    if (!c.factory_tenth_c || c.factory_tenth_c==4095) return 0;
    for (unsigned i=0;i<5;++i) {
        unsigned bit=(i+1)*12,index=bit/32,shift=bit%32;
        uint32_t code=words[index]>>shift;
        if (shift>20) code|=words[index+1]<<(32-shift);
        c.factory_code[i]=(uint16_t)(code&4095);
        int32_t temperature;
        if (c.factory_code[i]==4095 || !a733_thermal_temperature(c.factory_code[i],&temperature)) return 0;
        /* C signed division truncates toward zero, matching the A733 source. */
        int32_t delta=((int32_t)c.factory_tenth_c*100-temperature)/-62;
        int32_t correction=2048-delta;
        if (correction<0 || correction>4095) return 0;
        c.correction[i]=(uint16_t)correction;
    }
    *out=c;return 1;
}

/* sun60iw2p1.dtsi thermal-zones: the second passive trip of each CPU/GPU zone
 * is the one bound to a CPU or GPU cooling device; the first only starts fans
 * and power accounting. The NPU zone has a critical trip only. The DDR zone
 * has only the 110 C critical trip there; the passive trip at 85 C is this
 * board's, because JEDEC LPDDR5 standard refresh covers die temperatures up
 * to 85 C and no decoded boot0 field shows derated refresh
 * (docs/designs/dram-controller.md). The GPU recovery band is 56 hot-region
 * codes at 59 mC each, covering the 3286 mC reversal in the board captures. */
static const struct { int32_t passive,hysteresis,critical; } trips[A733_THERMAL_SENSORS]={
    {90000,2000,110000},{85000,2000,110000},{0,0,110000},{90000,2000,110000},{90000,56*59,110000}};
#define LOST_US UINT64_C(5000000)
int a733_thermal_policy_init(struct a733_thermal_policy *p,uint64_t now,
    int (*notify)(void *,enum a733_thermal_level),void *cookie)
{
    if (!p || p->initialized || !notify) return 0;
    *p=(struct a733_thermal_policy){.notify=notify,.cookie=cookie,.start_us=now,.last_us=now,.initialized=1,.cpu_critical_millicelsius=110000};
    atomic_init(&p->level,A733_THERMAL_NORMAL);atomic_init(&p->published_seen,0);return 1;
}
int a733_thermal_policy_cpu_limit(struct a733_thermal_policy *p,uint32_t limit)
{
    if (!p || !p->initialized || p->updated || limit>(uint32_t)trips[0].critical ||
        (limit && p->cpu_passive_millicelsius>=limit)) return 0;
    p->cpu_critical_millicelsius=limit ? limit : (uint32_t)trips[0].critical;
    return 1;
}
int a733_thermal_policy_cpu_passive(struct a733_thermal_policy *p,uint32_t limit)
{
    if (!p || !p->initialized || p->updated || (limit &&
        (limit<=(uint32_t)trips[0].hysteresis || limit>(uint32_t)trips[0].passive ||
         limit>=p->cpu_critical_millicelsius))) return 0;
    p->cpu_passive_millicelsius=limit;
    return 1;
}
enum a733_thermal_cooling a733_thermal_policy_cooling(const struct a733_thermal_policy *p)
{
    return p && p->initialized ? p->cooling : A733_THERMAL_COOL_NONE;
}
unsigned a733_thermal_policy_seen(const struct a733_thermal_policy *p)
{
    if (!p || !p->initialized) return 0;
    return atomic_load_explicit(&p->published_seen,memory_order_acquire);
}
enum a733_thermal_level a733_thermal_policy_level(const struct a733_thermal_policy *p)
{
    if (!p || !p->initialized) return A733_THERMAL_CRITICAL;
    return (enum a733_thermal_level)atomic_load_explicit(&p->level,memory_order_acquire);
}
enum a733_thermal_level a733_thermal_policy_update(struct a733_thermal_policy *p,uint64_t now,
    enum a733_thermal_result r,const struct a733_thermal_sample *s)
{
    if (!p || !p->initialized) return A733_THERMAL_CRITICAL;
    p->updated=1;
    unsigned old=atomic_load_explicit(&p->level,memory_order_relaxed);
    if (old!=A733_THERMAL_CRITICAL) {
        int floor=p->cooling==A733_THERMAL_COOL_FLOOR;
        if (now<p->last_us || (r==A733_THERMAL_SAMPLE ? !s || (s->valid&~MASK) ||
            s->sequence<=p->sequence || s->observed_us<p->last_us || s->observed_us>now :
            r!=A733_THERMAL_AGAIN && r!=A733_THERMAL_BUSY)) p->sensor=1;
        else {
            p->last_us=now;
            if (r==A733_THERMAL_SAMPLE) {
                p->sequence=s->sequence;
                for (unsigned i=0;i<A733_THERMAL_SENSORS;++i) if (s->valid&BIT(i)) {
                    p->millicelsius[i]=s->millicelsius[i];p->seen_us[i]=s->observed_us;p->seen|=(uint8_t)BIT(i);
                }
            }
            for (unsigned i=0;i<A733_THERMAL_SENSORS;++i) {
                uint8_t bit=(uint8_t)BIT(i);
                uint64_t age=now-((p->seen&bit) ? p->seen_us[i] : p->start_us);
                int32_t t=p->millicelsius[i];
                p->stale=(uint8_t)(age>A733_THERMAL_STALE_US ? p->stale|bit : p->stale&~bit);
                const int cpu=i==0 || i==3;
                int32_t critical=cpu ? (int32_t)p->cpu_critical_millicelsius : trips[i].critical;
                if (age>LOST_US || ((p->seen&bit) && t>=critical)) p->critical|=bit;
                if (!trips[i].passive || !(p->seen&bit)) continue;
                int32_t passive=cpu && p->cpu_passive_millicelsius ?
                    (int32_t)p->cpu_passive_millicelsius : trips[i].passive;
                if (t>=passive) {
                    p->passive|=bit;
                    /* A fixture can move the first CPU trip. The second still
                     * uses the production passive trip and the effective stop. */
                    if (i==1 || t>=trips[i].passive+(critical-trips[i].passive)/2) floor=1;
                } else if (t<passive-trips[i].hysteresis) p->passive&=(uint8_t)~bit;
            }
        }
        unsigned level=p->sensor || p->critical ? A733_THERMAL_CRITICAL :
            p->passive || p->stale ? A733_THERMAL_THROTTLE : A733_THERMAL_NORMAL;
        if (level!=A733_THERMAL_THROTTLE) p->cooling=A733_THERMAL_COOL_NONE;
        else p->cooling=floor || p->stale ? A733_THERMAL_COOL_FLOOR : A733_THERMAL_COOL_STEP;
        /* Channels publish after the level, so a reader that sees a channel
         * also sees the level that its reading produced. */
        if (level!=old) atomic_store_explicit(&p->level,level,memory_order_release);
        atomic_store_explicit(&p->published_seen,p->seen,memory_order_release);
        if (level==old) return (enum a733_thermal_level)level;
        if (level!=A733_THERMAL_CRITICAL) {
            (void)p->notify(p->cookie,(enum a733_thermal_level)level);return (enum a733_thermal_level)level;
        }
        p->request=1;
    }
    if (p->request==1) {
        int ok=p->notify(p->cookie,A733_THERMAL_CRITICAL);
        p->request=ok==1 ? 2 : ok==0 ? 1 : 3;
    }
    return A733_THERMAL_CRITICAL;
}
