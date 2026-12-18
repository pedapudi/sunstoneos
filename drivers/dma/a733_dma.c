#include "a733_dma.h"
#include "a733_clock_reference.h"
#include "a733_range.h"
#include "dma_address_width.h"

_Static_assert(sizeof(struct a733_dma_descriptor) == 64, "descriptor stride");

static uint64_t endpoint_bytes(const struct a733_dma_endpoint *endpoint,
                               uint32_t bytes)
{
    return endpoint->request ? endpoint->width : bytes;
}

static enum a733_dma_result validate_endpoint(
    const struct a733_dma_endpoint *endpoint, uint32_t bytes)
{
    if (endpoint->request > A733_DMA_MAX_REQUEST ||
        (endpoint->width != 1 && endpoint->width != 2 && endpoint->width != 4) ||
        (endpoint->burst != 1 && endpoint->burst != 4 &&
         endpoint->burst != 8 && endpoint->burst != 16))
        return A733_DMA_FORMAT;
    if (endpoint->address % endpoint->width || bytes % endpoint->width)
        return A733_DMA_ALIGNMENT;
    if (endpoint->address >= A733_DMA0_DATA_LIMIT ||
        endpoint_bytes(endpoint, bytes) > A733_DMA0_DATA_LIMIT - endpoint->address)
        return A733_DMA_ADDRESS;
    return A733_DMA_OK;
}

static uint32_t endpoint_configuration(const struct a733_dma_endpoint *endpoint)
{
    unsigned width = endpoint->width == 4 ? 2 : endpoint->width == 2 ? 1 : 0;
    unsigned burst = endpoint->burst == 16 ? 3 : endpoint->burst == 8 ? 2 :
                     endpoint->burst == 4 ? 1 : 0;
    return endpoint->request | (burst << 6) |
           ((endpoint->request != 0) << 8) | (width << 9);
}

static void put32(uint8_t *destination, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        destination[i] = (uint8_t)(value >> (i * 8));
}

enum a733_dma_result a733_dma_build(
    struct a733_dma_descriptor *output, size_t capacity, uint64_t descriptor_bus,
    const struct a733_dma_segment *segments, size_t count)
{
    if (!output || !segments || !count || count > A733_DMA_MAX_SEGMENTS ||
        capacity < count)
        return A733_DMA_ARGUMENT;
    size_t output_bytes = count * sizeof(*output);
    size_t input_bytes = count * sizeof(*segments);
    uintptr_t output_address = (uintptr_t)output;
    uintptr_t input_address = (uintptr_t)segments;
    if (output_address % 64 || descriptor_bus % 64 ||
        input_address % _Alignof(struct a733_dma_segment))
        return A733_DMA_ALIGNMENT;
    if (output_address > UINTPTR_MAX - output_bytes ||
        input_address > UINTPTR_MAX - input_bytes ||
        descriptor_bus >= A733_DMA0_DESCRIPTOR_LIMIT ||
        output_bytes > A733_DMA0_DESCRIPTOR_LIMIT - descriptor_bus)
        return A733_DMA_ADDRESS;
    if (a733_extents_overlap_prechecked(output_address, output_bytes,
                                        input_address, input_bytes))
        return A733_DMA_ALIAS;

    /* Validate every segment before any descriptor mutation. */
    for (size_t i = 0; i < count; ++i) {
        const struct a733_dma_segment *segment = &segments[i];
        if (!segment->bytes || segment->bytes > A733_DMA_MAX_SEGMENT_BYTES ||
            (segment->source.request && segment->destination.request))
            return A733_DMA_FORMAT;
        const struct a733_dma_endpoint *ends[] = {
            &segment->source, &segment->destination
        };
        for (unsigned e = 0; e < 2; ++e) {
            enum a733_dma_result status = validate_endpoint(ends[e], segment->bytes);
            if (status != A733_DMA_OK) return status;
            if (a733_extents_overlap_prechecked(ends[e]->address,
                                                endpoint_bytes(ends[e], segment->bytes),
                                                descriptor_bus, output_bytes))
                return A733_DMA_ALIAS;
        }
    }
    /* Prevent dependent copies and overlapping writes across the entire chain.
     * Request-zero memory and fixed port ranges must also be disjoint. */
    for (size_t i = 0; i < count; ++i) {
        const struct a733_dma_endpoint *ends[] = {
            &segments[i].source, &segments[i].destination
        };
        for (unsigned e = 0; e < 2; ++e) {
            if (ends[e]->request) continue;
            for (size_t j = 0; j < count; ++j) {
                const struct a733_dma_endpoint *others[] = {
                    &segments[j].source, &segments[j].destination
                };
                for (unsigned o = 0; o < 2; ++o) {
                    if (i == j && e == o) continue;
                    if (!e && !o && !others[o]->request) continue;
                    if (a733_extents_overlap_prechecked(
                            ends[e]->address, segments[i].bytes, others[o]->address,
                            endpoint_bytes(others[o], segments[j].bytes)))
                        return A733_DMA_ALIAS;
                }
            }
        }
    }

    for (size_t i = 0; i < count; ++i) {
        const struct a733_dma_segment *segment = &segments[i];
        uint8_t *descriptor = output[i].bytes;
        for (size_t j = 0; j < sizeof(*output); ++j) descriptor[j] = 0;
        put32(descriptor, endpoint_configuration(&segment->source) |
              (endpoint_configuration(&segment->destination) << 16));
        put32(descriptor + 4, (uint32_t)segment->source.address);
        put32(descriptor + 8, (uint32_t)segment->destination.address);
        put32(descriptor + 12, segment->bytes);
        put32(descriptor + 16, 8u |
              (uint32_t)((segment->source.address >> 32) << 11) |
              (uint32_t)((segment->destination.address >> 32) << 15));
        put32(descriptor + 20, i + 1 == count ? (uint32_t)A733_DMA0_DESCRIPTOR_LIMIT :
              (uint32_t)(descriptor_bus + (i + 1) * sizeof(*output)));
    }
    return A733_DMA_OK;
}

/* Pinned sunxi-dma cyclic builder closes the last descriptor onto the first. */
enum a733_dma_result a733_dma_build_cyclic(struct a733_dma_descriptor *output,
    size_t capacity,uint64_t bus,const struct a733_dma_segment *segments,size_t count)
{
    if(!segments || count<2 || count>A733_DMA_MAX_SEGMENTS)return A733_DMA_ARGUMENT;
    unsigned receive=segments[0].source.request!=0;
    const struct a733_dma_endpoint *first=receive?&segments[0].source:&segments[0].destination;
    for(size_t i=0;i<count;++i) {
        const struct a733_dma_endpoint *fifo=receive?&segments[i].source:&segments[i].destination;
        const struct a733_dma_endpoint *ram=receive?&segments[i].destination:&segments[i].source;
        if(ram->request || !fifo->request || segments[i].bytes!=segments[0].bytes ||
           fifo->address!=first->address || fifo->request!=first->request ||
           fifo->width!=first->width || fifo->burst!=first->burst)return A733_DMA_FORMAT;
    }
    enum a733_dma_result r=a733_dma_build(output,capacity,bus,segments,count);
    if(r==A733_DMA_OK)put32(output[count-1].bytes+20,(uint32_t)bus);
    return r;
}

int a733_dma_parents_valid(uint32_t osc, uint32_t ref, uint32_t peri0, uint32_t pat0, uint32_t pat1,
    uint32_t gate_cfg, uint32_t gate_stat, const uint32_t fabric[3], const uint32_t expected_fabric[3],
    uint32_t dma_bus, uint32_t mbus_gate)
{
    static const uint32_t fabric_masks[3] = {UINT32_C(0x0300001f), UINT32_C(0x8700001f), UINT32_C(0x8700001f)};
    static const uint32_t parent_mhz[3][8] = {
        {24, 0, 0, 600, 0, 0, 0, 0},
        {24, 0, 800, 600, 480, 0, 0, 0},
        {24, 600, 0, 480, 400, 0, 0, 0},
    };
    if (!fabric || !expected_fabric || !a733_clock_ref24_valid(osc, ref)) return 0;
    if ((dma_bus & UINT32_C(0x10001)) != UINT32_C(0x10001) || !(mbus_gate & 1u)) return 0;
    unsigned need_peri0 = 0;
    unsigned selected_mhz[3];
    for (unsigned i = 0; i < 3u; ++i) {
        if ((fabric[i] & fabric_masks[i]) != expected_fabric[i]) return 0;
        if (i && !(expected_fabric[i] & (UINT32_C(1) << 31))) return 0;
        selected_mhz[i] = parent_mhz[i][(expected_fabric[i] >> 24) & 7u];
        if (!selected_mhz[i]) return 0;
        if (selected_mhz[i] != 24u) need_peri0 = 1;
    }
    if (!need_peri0) return 1;
    if (!a733_clock_peri0_valid(peri0) || (pat0 & (UINT32_C(1) << 31)) || (pat1 & (UINT32_C(1) << 27)))
        return 0;
    const unsigned n = ((peri0 >> 8) & 255u) + 1u;
    if (n < 53u || n > 105u) return 0;
    for (unsigned i = 0; i < 3u; ++i) {
        unsigned divisor, branches;
        switch (selected_mhz[i]) {
        case 24u:  continue;
        case 600u: divisor = (((peri0 >> 20) & 7u) + 1u) * 2u; branches = (UINT32_C(1) << 11) | (UINT32_C(1) << 9); break;
        case 400u: divisor = (((peri0 >> 20) & 7u) + 1u) * 3u; branches = (UINT32_C(1) << 11) | (UINT32_C(1) << 2) | (UINT32_C(1) << 1); break;
        case 800u: divisor = ((peri0 >> 16) & 7u) + 1u; branches = UINT32_C(1) << 10; break;
        case 480u: divisor = ((peri0 >> 2) & 7u) + 1u; branches = (UINT32_C(1) << 8) | (UINT32_C(1) << 7); break;
        default:   return 0;
        }
        const uint32_t enabled = branches << 16, required = branches | enabled;
        if ((gate_cfg & required) != required || (gate_stat & enabled) != enabled ||
            24u * n != selected_mhz[i] * divisor)
            return 0;
    }
    return 1;
}
