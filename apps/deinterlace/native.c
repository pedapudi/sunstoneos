#include "deinterlace.h"
#include "a733_clock_reference.h"
#include "a733_storage_digest.h"
#include "aarch64_device_memory.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "a733_range.h"
#include "boot.h"
#include "gicv3_spi.h"
#include "irq_table.h"
#include "sunstone_deadline.h"
#include <string.h>
struct deinterlace_application deinterlace;
#define CCU UINT32_C(0x02002000)
#define DI_START (A733_DEINTERLACE_BASE + 0x10u)
#define DI_IRQ (A733_DEINTERLACE_BASE + 0x14u)
#define DI_STATUS (A733_DEINTERLACE_BASE + 0x18u)
#define DI_FINISH 1u
#define DI_BUSY (1u << 8)
#define DI_MASTER (1u << 9)
#define DI_INTID 84u
#define DI_SPI_WORD (4u * (DI_INTID / 32u))
#define DI_SPI_BIT (1u << (DI_INTID % 32u))
#define GICD UINT32_C(0x03400000)
#define GIC_SETTLE_US 100000u /* Match the monitor GIC RWP deadline. */
static const struct gicv3_spi spi = {GICD, DI_INTID};
enum irq_delivery { IRQ_IDLE, IRQ_FINISH_HINT, IRQ_FAULT };

static void complete_irq(void)
{
    const unsigned valid = gicv3_spi_mask(&spi) && atomic_load_explicit(&deinterlace.armed, memory_order_acquire);
    atomic_store_explicit(&deinterlace.irq, valid ? IRQ_FINISH_HINT : IRQ_FAULT, memory_order_release);
    if (deinterlace.handle) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(deinterlace.handle, &woken);
        portYIELD_FROM_ISR(woken);
    }
}

const struct a733_irq_route a733_irq_routes[] = {
    {DI_INTID, 0, A733_IRQ_TABLE_MIN_PRIORITY, complete_irq},
};
const unsigned a733_irq_route_count = 1;
static uint64_t deadline(void){return board.session.deadline_us-10000;}
static int now(void *v,uint64_t *out)
{return v==&deinterlace&&board_live(NULL)&&a733_counter_clock_now(&providers.shared.counter,out)==1;}
static int live(void)
{
    uint64_t t;return now(&deinterlace,&t)==1&&a733_deadline_admit(t,&deinterlace.last_now,deadline());
}
static int device(uintptr_t a)
{
    /* Device identity mapping; the write translation must be outer shareable. */
    static const struct a733_mapping_rule rule={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_OUTER}},0,1};
    return a733_mapping_check(aarch64_device_translate,a,a,&rule);
}
static int di_address(uintptr_t address,unsigned writing,uint32_t value)
{
 if(address<A733_DEINTERLACE_BASE||address>=A733_DEINTERLACE_BASE+0x40000)return 1;
 unsigned off=(unsigned)(address-A733_DEINTERLACE_BASE);
 if(off==0x10)return !writing||value==1;
 if(off==0x14)return 1;
 if(off==0x18)return !writing||value==1;
 size_t n;const struct a733_deinterlace_word *w=deinterlace.session.mode==A733_DEINTERLACE_TNR?
  a733_deinterlace_tnr_words(&n):a733_deinterlace_words(&n);
 for(size_t i=0;i<n;i++)if(off==w[i].offset)return 1;
 /* A sequence also reads, and never writes, the source's statistics. */
 if(writing||!deinterlace.session.repeats)return 0;
 w=a733_deinterlace_statistics(&n);
 for(size_t i=0;i<n;i++)if(off==w[i].offset)return 1;
 return 0;
}
static int load(uintptr_t a,uint32_t *v)
{
    if(!v||!di_address(a,0,0)||!live()||!device(a))return 0;
    *v=a733_mmio_read32_dsb_sy_both(a);return live();
}
static int store(uintptr_t a,uint32_t v)
{
    if(!di_address(a,1,v)||!live()||!device(a))return 0;
    a733_mmio_write32_dsb_sy_after(a,v);return live();
}
static int bits(uintptr_t a,uint32_t mask,uint32_t value)
{uint32_t v;return load(a,&v)&&(v&mask)==value;}
static int update(uintptr_t a,uint32_t mask,uint32_t value)
{
    uint32_t v,r;return load(a,&v)&&store(a,(v&~mask)|(value&mask))&&load(a,&r)&&r==((v&~mask)|(value&mask));
}
static int wait_us(uint64_t until)
{
    if (until > deadline()) until = deadline();
    while (sunstone_deadline_now_us() < until)
        if (sunstone_deadline_wait_until(until) == SUNSTONE_DEADLINE_ERROR) return 0;
    return live();
}
static int enter(void)
{
    const uint64_t tick_us = (1000000u + configTICK_RATE_HZ - 1u) / configTICK_RATE_HZ;
    for (;;) {
        const int locked = a733_platform_lock_step(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK, deadline());
        if (locked != 0) return locked == 1;
        /* The mutex wakes a contended waiter on release. Near the deadline
         * the provider cannot block for a whole tick, so retry on the counter. */
        const uint64_t t = sunstone_deadline_now_us();
        if (t >= deadline()) return 0;
        if (deadline() - t < tick_us && !wait_us(t + 10)) return 0;
    }
}
static void leave(void){a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static int retain(void)
{
    (void)a733_platform_lock_retain(&providers.shared.locks, A733_PLATFORM_REGISTER_LOCK);
    return -1;
}
static int iommu_read(void *v,uint64_t token,uint32_t off,uint32_t *out,uint64_t d)
{return v==&deinterlace&&token==deinterlace.session.authority&&d==deadline()&&off<0x20000&&!(off&3)&&load(A733_IOMMU_BASE+off,out)?1:-1;}
static int iommu_write(void *v,uint64_t token,uint32_t off,uint32_t value,uint64_t d)
{
    uint32_t ignored;if(iommu_read(v,token,off,&ignored,d)!=1||enter()!=1)return -1;
    if(!store(A733_IOMMU_BASE+off,value))return retain();leave();return 1;
}
static int publish(void *v,uint64_t token,const void *p,size_t n,uint64_t d)
{
    if(v!=&deinterlace||token!=deinterlace.session.authority||p!=deinterlace.table||n!=deinterlace.tables.bytes||d!=deadline())return -1;
    __asm__ volatile("dsb sy":::"memory");return live()?1:-1;
}
static int admit(void *v,const struct a733_iommu_tables *t,uint64_t d,struct a733_iommu_admission *a)
{
    if(v!=&deinterlace||t->words!=deinterlace.table||d!=deadline()||!live()||
       a733_clock_token_status(&providers.shared.clocks,&deinterlace.clock)!=A733_CLOCK_OK)return -1;
    *a=(struct a733_iommu_admission){.token=deinterlace.session.authority,
        .excluded_masters=A733_IOMMU_REAL_MASTERS,.powered_masters=0x200,
        .inherited_resolved=1,.transactions_drained=1,.clocks_held=1,.retained_power_removal=1};
    /* The sealed initial-isolation evidence supplies drain/exclusion. Neither
     * register idle readback nor a CPU barrier establishes these facts. */
    return 1;
}
static int parents(void)
{
    uint32_t xo,ref,peri;
    if(!load(0x07090160,&xo)||!load(CCU,&ref)||!a733_clock_ref24_valid(xo,ref)||
       !load(CCU+0xa0,&peri)||!a733_clock_peri0_valid(peri)||
       !bits(CCU+0xa8,0x80000000,0)||!bits(CCU+0xac,0x8e000000,0))return 0;
    if(!bits(CCU+0x1908,0x0a000a00,0x0a000a00)||
       !bits(CCU+0x1988,0x0a000000,0x0a000000))return 0;
    /* Stable domain1 and fabric leaf gates are inherited under authority. */
    if(!bits(0x07061000,15,8)||!bits(0x07061008,15,8)||
       !bits(CCU+0x5c0,1u<<5,1u<<5)||!bits(CCU+0x5e0,1u<<11,1u<<11))return 0;
    static const unsigned offsets[]={0x500,0x580,0x588};
    static const unsigned masks[]={0x0300001f,0x8700001f,0x8700001f};
    for(unsigned i=0;i<3;++i)if(!bits(CCU+offsets[i],masks[i],deinterlace.session.board.fabric[i]))return 0;
    for(unsigned i=0;i<2;++i)if(!bits(CCU+(i?0x5b4:0x58c),0x10007,deinterlace.session.iommu_gates[i]))return 0;
    return 1;
}
static int clocks(void)
{
    if (enter() != 1) return -1;
    /* A refusal before the first write has no uncertain register state. */
    if (!parents() || !bits(CCU + 0xa20, 0x80000000, 0) ||
        (deinterlace.session.mode != A733_DEINTERLACE_WEAVE && !bits(CCU + 0xa24, 0x10001, 0))) {
        leave();
        return -1;
    }
    /* Vendor di_clk_enable: shared and dedicated reset, rate, bus, module. */
    static const struct { unsigned offset, mask, value; } changes[] = {
        {0xa74, 0x10000, 0x10000}, {0xa24, 0x10000, 0x10000},
        {0xa20, 0x0700001f, A733_DEINTERLACE_MODULE}, {0xa24, 1, 1}, {0xa20, 0x80000000, 0x80000000},
    };
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); ++i)
        if (!update(CCU + changes[i].offset, changes[i].mask, changes[i].value)) return retain();
    leave();
    return 1;
}
static int setup(void)
{
    enum a733_rail_result rr;
    if(!deinterlace.rail.id)rr=a733_rail_acquire(&providers.shared.rails,deinterlace.session.owner,
       A733_RAIL_BIT(A733_RAIL_DCDC2),0,deadline(),&deinterlace.rail);
    else rr=a733_rail_poll(&providers.shared.rails,&deinterlace.rail);
    if(rr==A733_RAIL_BUSY||rr==A733_RAIL_PENDING)return 0;if(rr!=A733_RAIL_READY)return -1;
    enum a733_pmic_status pr;
    if(!deinterlace.request.id){pr=a733_pmic_submit(&providers.shared.pmic,deinterlace.session.owner,&deinterlace.rail,
      A733_RAIL_DCDC2,deadline(),&deinterlace.request);return pr==A733_PMIC_PENDING||pr==A733_PMIC_BUSY?0:-1;}
    pr=a733_pmic_result(&providers.shared.pmic,&deinterlace.request,&deinterlace.supply);
    if(pr==A733_PMIC_PENDING||pr==A733_PMIC_BUSY)return 0;
    if(pr!=A733_PMIC_COMPLETE||deinterlace.supply.rail!=A733_RAIL_DCDC2||deinterlace.supply.page_before||
       deinterlace.supply.page_after||deinterlace.supply.chip!=3||deinterlace.supply.revision||!deinterlace.supply.enabled||
       !deinterlace.supply.decoded||deinterlace.supply.programmed_uv!=800000||
       !(deinterlace.supply.enable&2)||(deinterlace.supply.selector&127)!=30)return -1;
    if(!deinterlace.clock.id){enum a733_clock_result r=a733_clock_acquire(&providers.shared.clocks,deinterlace.session.owner,
       A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC|A733_POWER_DCDC2,
       A733_CLOCK_DE_SYS|A733_CLOCK_IOMMU_SYS|A733_CLOCK_VI|A733_CLOCK_VE_DEC|A733_CLOCK_VE_ENC,
       deadline(),&deinterlace.clock);if(r==A733_CLOCK_BUSY)return 0;if(r!=A733_CLOCK_OK)return -1;}
    if(!deinterlace.power_token){enum a733_gpu_resource_result r=a733_gpu_resources_acquire(&providers.shared.gpu,
       (unsigned)deinterlace.session.pck_client,A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,deadline(),
       &deinterlace.power_token,&deinterlace.power_ready);if(r==A733_GPU_RESOURCE_BUSY)return 0;if(r!=A733_GPU_RESOURCE_OK)return -1;}
    int r=clocks();if(r!=1)return r;
    struct a733_iommu_ops ops={now,admit,iommu_read,iommu_write,publish};
    if(!deinterlace_allocate()||a733_iommu_init_deinterlace(&deinterlace.iommu,&ops,&deinterlace,&deinterlace.tables)!=1||
       a733_iommu_open(&deinterlace.iommu,deadline())!=1)return -1;
    return 1;
}
static int spi_quiet(void)
{
    const uint64_t until = sunstone_deadline_now_us() + GIC_SETTLE_US;
    while (live()) {
        const int masked = gicv3_spi_masked(&spi);
        if (masked < 0) return 0;
        if (masked == 1) {
            uint32_t active, pending;
            if (!load(GICD + 0x300 + DI_SPI_WORD, &active) ||
                !load(GICD + 0x200 + DI_SPI_WORD, &pending)) return 0;
            if (!((active | pending) & DI_SPI_BIT)) return 1;
        }
        /* GIC RWP and EOI have no completion notification. */
        const uint64_t t = sunstone_deadline_now_us();
        if (t >= until || !wait_us(until - t < 10 ? until : t + 10)) return 0;
    }
    return 0;
}

static int launch(void)
{
    if (!deinterlace_guards() || !a733_deinterlace_plan_valid(&deinterlace.plan) || !parents() ||
        !spi_quiet() || enter() != 1) return 0;
    if (!bits(DI_STATUS, DI_BUSY, 0) || !bits(DI_START, 1, 0)) {
        leave();
        return 0;
    }
    if (!update(DI_IRQ, DI_FINISH, 0) || !store(DI_STATUS, DI_FINISH) || !bits(DI_STATUS, DI_FINISH | DI_BUSY, 0))
        return retain();
    size_t count;
    const struct a733_deinterlace_word *words = a733_deinterlace_words(&count);
    if (deinterlace.session.mode == A733_DEINTERLACE_WEAVE) count = A733_DEINTERLACE_WEAVE_WORDS;
    if (deinterlace.session.mode == A733_DEINTERLACE_TNR) words = a733_deinterlace_tnr_words(&count);
    for (size_t i = 0; i < count; ++i) {
        const struct a733_deinterlace_word *row = &words[i];
        if (!update(A733_DEINTERLACE_BASE + row->offset, row->mask, deinterlace.plan.words[row->offset / 4]))
            return retain();
    }
    atomic_store_explicit(&deinterlace.irq, IRQ_IDLE, memory_order_relaxed);
    atomic_store_explicit(&deinterlace.armed, 1, memory_order_release);
    if (!update(DI_IRQ, DI_FINISH, DI_FINISH) || gicv3_spi_rearm(&spi) != 1 || !store(DI_START, 1))
        return retain();
    deinterlace.strengths[deinterlace.job] = (uint8_t)deinterlace.plan.words[0x4000 / 4];
    leave();
    return 1;
}

static int finish(void)
{
    unsigned irq;
    while ((irq = atomic_load_explicit(&deinterlace.irq, memory_order_acquire)) == IRQ_IDLE) {
        if (!live()) return 0;
        if (sunstone_deadline_wait_until(deadline()) == SUNSTONE_DEADLINE_ERROR) return 0;
    }
    if (irq != IRQ_FINISH_HINT || !atomic_load_explicit(&deinterlace.armed, memory_order_acquire) || enter() != 1)
        return 0;
    uint32_t status;
    if (!load(DI_STATUS, &status) || (status & (DI_FINISH | DI_BUSY)) != DI_FINISH || !bits(DI_START, 1, 0)) {
        leave();
        return 0;
    }
    if (!update(DI_IRQ, DI_FINISH, 0) || !store(DI_STATUS, DI_FINISH) || !bits(DI_STATUS, DI_FINISH | DI_BUSY, 0))
        return retain();
    leave();
    atomic_store_explicit(&deinterlace.armed, 0, memory_order_release);
    if (!spi_quiet()) return 0;
    deinterlace.status = status;
    deinterlace.complete = 1;
    return 1;
}

/* The finish interrupt of the pinned driver reads these after every job.
 * Values land in the CPU register image, which DI never reads. */
static int statistics(void)
{
    size_t n;
    const struct a733_deinterlace_word *words = a733_deinterlace_statistics(&n);
    for (size_t i = 0; i < n; ++i)
        if (!load(A733_DEINTERLACE_BASE + words[i].offset, &deinterlace.plan.words[words[i].offset / 4])) return 0;
    return 1;
}

static int stable(void)
{
    return deinterlace.complete && live() && deinterlace_guards() &&
        atomic_load_explicit(&deinterlace.irq, memory_order_acquire) == IRQ_FINISH_HINT &&
        bits(DI_IRQ, DI_FINISH, 0) && bits(DI_STATUS, DI_FINISH | DI_BUSY, 0);
}

static int iommu_ready(void)
{
    int r;
    while ((r = a733_iommu_poll(&deinterlace.iommu)) == 0)
        if (!wait_us(deinterlace.iommu.wait_until)) return 0;
    return r == 1;
}

static int scan(void)
{
    return a733_iommu_scan(&deinterlace.iommu, deadline()) == 1 && iommu_ready() &&
        deinterlace.iommu.fault.scanned_masters == DI_MASTER;
}

static int capture(void)
{
    const uint64_t provider_interval_us = (1000000u + configTICK_RATE_HZ - 1u) / configTICK_RATE_HZ;
    while (!deinterlace_input_ready(&deinterlace.supplied)) {
        if (!live() || sunstone_deadline_wait_until(deadline()) == SUNSTONE_DEADLINE_ERROR) return 0;
    }
    /* The PMIC owner advances asynchronous reads on ticks. Only startup
     * waits at that provider cadence. */
    while (!atomic_load_explicit(&providers.shared.pmic_ready, memory_order_acquire))
        if (!wait_us(sunstone_deadline_now_us() + provider_interval_us)) return 0;
    int r;
    while ((r = setup()) == 0)
        if (!wait_us(sunstone_deadline_now_us() + provider_interval_us)) return 0;
    if (r != 1 || !iommu_ready()) return 0;
    for (;; ++deinterlace.job) {
        const int more = deinterlace.job < deinterlace.session.repeats;
        if (launch() != 1 || finish() != 1 || (more && !statistics()) || !scan() || !stable()) return 0;
        uint8_t *copy = deinterlace.payload + (size_t)deinterlace.job * deinterlace.bytes;
        memcpy(copy, deinterlace.output, deinterlace.bytes);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!scan() || !stable() || !deinterlace_inputs_intact()) return 0;
        if (!more) break;
        if (!a733_deinterlace_next(&deinterlace.plan, &deinterlace.session) || !deinterlace_refill() || !stable())
            return 0;
        deinterlace.complete = 0;
        deinterlace.status = 0;
    }
    uint8_t hash[32];
    storage_digest_bytes(deinterlace.supplied.bytes, a733_deinterlace_input_bytes(&deinterlace.session), hash);
    if (memcmp(hash, deinterlace.session.fixture, 32) || !stable()) return 0;
    storage_digest_bytes(deinterlace.payload, a733_deinterlace_jobs(&deinterlace.session) * deinterlace.bytes, deinterlace.digest);
    if (!stable()) return 0;
    deinterlace.guards_ok = 1;
    return 1;
}

void deinterlace_task(void *unused)
{
    (void)unused;
    const int copied = sunstone_deadline_register() && capture();
    /* Keep live or uncertain DI/DMA state and mappings owned. Mask the SPI
     * on failure so a late finish cannot restart or interrupt the session. */
    if (!copied && atomic_exchange_explicit(&deinterlace.armed, 0, memory_order_acq_rel))
        (void)gicv3_spi_mask(&spi);
    atomic_store_explicit(&deinterlace.result, copied ? 1u : 2u, memory_order_release);
    /* The USB result stays immutable while this retained application owns it. */
    for (;;) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
