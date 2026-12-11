#include "probe.h"
#include "boot.h"
#include "sunstone_probe.h"
#include "a733_mmio.h"

/* The common monitor owns all bank-wide enable state. This wrapper owns only
 * the disabled DI SPI's group, priority byte, trigger mode and route. */
#define SPI_WORD (4u * (DI_PROBE_INTID / 32u))
#define SPI_BIT (1u << (DI_PROBE_INTID % 32u))
#define GROUP (GICD_BASE + 0x80 + SPI_WORD)
#define MODIFIER (GICD_BASE + 0xd00 + SPI_WORD)
#define ENABLE (GICD_BASE + 0x100 + SPI_WORD)
#define PENDING (GICD_BASE + 0x200 + SPI_WORD)
#define ACTIVE (GICD_BASE + 0x300 + SPI_WORD)
#define CONFIG (GICD_BASE + 0xc00 + 4u * (DI_PROBE_INTID / 16u))
#define CONFIG_BITS (3u << (2u * (DI_PROBE_INTID % 16u)))
#define PRIORITY (*(volatile uint8_t *)(GICD_BASE + 0x400 + DI_PROBE_INTID))
#define ROUTE (*(volatile uint64_t *)(GICD_BASE + 0x6000 + 8u * DI_PROBE_INTID))
#define DI_PRIORITY 0xd8u /* Secure view of the port's Nonsecure 0xb0 API floor. */

static struct { uint64_t route; uint32_t group, modifier, config; uint8_t priority; }
    saved __attribute__((section(".monitor_state")));

void di_probe_monitor_init(void);
uint64_t di_probe_monitor_restore(void);
void di_probe_platform_irq(uint64_t);

static uint32_t rd(uintptr_t a) { return a733_mmio_read32_dsb_sy_both(a); }
static void wr(uintptr_t a, uint32_t value) { a733_mmio_write32_dsb_sy_both(a, value); }

static int settled(void)
{
    const uint64_t until = counter() + COUNTER_HZ / 10; /* Common monitor GIC bound. */
    while (rd(GICD_BASE) & (1u << 31))
        if (counter() >= until) return 0;
    return 1;
}

static uint32_t spi_state(void)
{
    return (rd(ENABLE) | rd(PENDING) | rd(ACTIVE)) & SPI_BIT;
}

static int configure(uint32_t group, uint32_t modifier, uint32_t config,
                     uint8_t priority, uint64_t route)
{
    if (!settled() || spi_state()) return 0;
    const uint32_t ctl = rd(GICD_BASE);
    if ((ctl & 0x70u) != 0x30u) return 0;
    wr(GICD_BASE, ctl & ~7u);
    if (!settled() || (rd(GICD_BASE) & 7u)) return 0;
    wr(GROUP, group);
    wr(MODIFIER, modifier);
    wr(CONFIG, config);
    PRIORITY = priority;
    ROUTE = route;
    __asm__ volatile("dsb sy" ::: "memory");
    if (rd(GROUP) != group || rd(MODIFIER) != modifier || rd(CONFIG) != config ||
        PRIORITY != priority || ROUTE != route || spi_state()) return 0;
    wr(GICD_BASE, ctl);
    return settled() && rd(GICD_BASE) == ctl;
}

void monitor_init(void)
{
    if (!settled() || spi_state()) sunstone_probe_fault(DI_PROBE_ROUTE, spi_state(), 0, GICD_BASE);
    saved.group = rd(GROUP);
    saved.modifier = rd(MODIFIER);
    saved.config = rd(CONFIG);
    saved.priority = PRIORITY;
    saved.route = ROUTE;
    RESULT->mode = 0;
    di_probe_monitor_init();
    if (!configure(saved.group | SPI_BIT, saved.modifier & ~SPI_BIT,
                   saved.config & ~CONFIG_BITS, DI_PRIORITY, 0))
        sunstone_probe_fault(DI_PROBE_ROUTE, spi_state(), 0, GICD_BASE);
}

uint64_t sunstone_probe_restore_interrupts(void)
{
    if (!configure(saved.group, saved.modifier, saved.config, saved.priority, saved.route))
        return 0;
    return di_probe_monitor_restore();
}

void vApplicationFPUSafeIRQHandler(uint64_t intid)
{
    if (intid == DI_PROBE_INTID) di_probe_interrupt();
    else di_probe_platform_irq(intid);
}
