#ifndef SUNSTONE_A733_DMA_H
#define SUNSTONE_A733_DMA_H

#include <stddef.h>
#include <stdint.h>

#define A733_DMA_DESCRIPTOR_BYTES 64u
/* The descriptor's source and destination DRQ fields are six bits each.
 * Request zero selects incrementing memory. See docs/dma.md. */
#define A733_DMA_MAX_REQUEST ((1u << 6) - 1u)
/* The byte-counter field of a descriptor is 25 bits wide (A733 User Manual
 * V1.00, section 13.1.4.2: "The maximum value is (2^25-1) bytes"). */
#define A733_DMA_MAX_SEGMENT_BYTES ((1u << 25) - 1u)
/* Descriptors are linked by a 32-bit bus address below 0xfffff800, the end of
 * chain marker, and each occupies 64 bytes, so a chain holds at most
 * 0xfffff800 / 64 descriptors. The caller's descriptor capacity bounds it
 * further. */
#define A733_DMA_MAX_SEGMENTS (0xfffff800u / A733_DMA_DESCRIPTOR_BYTES)

struct a733_dma_endpoint {
    uint64_t address;       /* DMA bus address, never an inferred CPU pointer. */
    unsigned request;      /* 0: incrementing memory; 1..63: fixed FIFO port. */
    unsigned width;        /* Bytes per bus access: 1, 2, or 4. */
    unsigned burst;        /* Bus accesses per burst: 1, 4, 8, or 16. */
};

struct a733_dma_segment {
    struct a733_dma_endpoint source, destination;
    uint32_t bytes;
};

/* One private 64-byte cache line per hardware descriptor. Align the allocation
 * to 64 bytes. Only the first 24 bytes contain hardware fields. */
struct a733_dma_descriptor {
    uint8_t bytes[A733_DMA_DESCRIPTOR_BYTES];
};

enum a733_dma_result {
    A733_DMA_OK,
    A733_DMA_ARGUMENT,
    A733_DMA_FORMAT,
    A733_DMA_ADDRESS,
    A733_DMA_ALIGNMENT,
    A733_DMA_ALIAS
};

/* Build a finite chain without MMIO, allocation, or cache operations.
 * On error, output is unchanged. Capacity is in descriptor slots.
 * Input and output must remain exclusively accessible during this call.
 *
 * Data ranges end at or below A733_DMA0_DATA_LIMIT (2^35). Linked descriptors
 * end at or below A733_DMA0_DESCRIPTOR_LIMIT (0xfffff800), the end-of-chain
 * marker; wider descriptor addressing is unverified (dma_address_width.h).
 * Source memory may be shared among segments; destinations must not overlap
 * any source or destination.
 * Fixed FIFO ports may be reused. Memory-to-memory, memory-to-FIFO, and
 * FIFO-to-memory segments are accepted. FIFO-to-FIFO transfers are rejected.
 *
 * This encoder does not establish DMA ownership or validate RAM mappings,
 * peripheral request IDs, bus reachability, or cache coherence. A controller
 * service must do so before execution and retain mappings and buffers until
 * hardware quiescence is verified. See docs/dma.md. No hardware is started.
 */
enum a733_dma_result a733_dma_build(
    struct a733_dma_descriptor *output, size_t capacity, uint64_t descriptor_bus,
    const struct a733_dma_segment *segments, size_t count);

/* Concrete immutable cyclic ring. Same validation/atomic failure contract;
 * every segment shares the same FIFO endpoint and equal payload sizes. */
enum a733_dma_result a733_dma_build_cyclic(struct a733_dma_descriptor *,size_t,
    uint64_t,const struct a733_dma_segment *,size_t);

/* Verify the adopted DMA0 parent clocks, fabric selectors and gates from a snapshot
 * of OSC (0x07090160), PLL_REF (CCU+0x00), PLL_PERI0 (CCU+0xa0/a8/ac/1908/1988),
 * fabric AHB/NSI/MBUS (CCU+0x500/580/588), DMA0 BGR (CCU+0x704) and MBUS gate (CCU+0x5e4).
 * Pure register-word check; no MMIO or locking. */
int a733_dma_parents_valid(uint32_t osc, uint32_t ref, uint32_t peri0, uint32_t pat0, uint32_t pat1,
    uint32_t gate_cfg, uint32_t gate_stat, const uint32_t fabric[3], const uint32_t expected_fabric[3],
    uint32_t dma_bus, uint32_t mbus_gate);
#endif
