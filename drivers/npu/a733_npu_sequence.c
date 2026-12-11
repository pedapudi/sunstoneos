#include "a733_npu_sequence.h"
#include "a733_npu_controller.h"
#include "a733_range.h"
#include <string.h>

static const uint32_t tail[] = {
    0x08010e02, 0x30000701, 0x48000000, 0x30000701,
    0x08010e03, 0xc23, 0x08010e01, 0x40, 0x10000000, 0, 0, 0, 0, 0
};
#define PAIR_BYTES 8u
#define LINK_ALIGNMENT 64u
#define LOAD_STATE_OPCODE UINT32_C(0x08000000)
#define LINK_OPCODE UINT32_C(0x40000000)
#define OPCODE_MASK UINT32_C(0xf8000000)
#define FETCH_UNITS UINT32_C(0xffff)
#define COMPLETION_BYTES 32u

static int overlap(const void *a, size_t an, const void *b, size_t bn)
{ return a733_extents_intersect((uintptr_t)a, an, (uintptr_t)b, bn); }

static size_t next_segment(size_t offset)
{ return (offset + PAIR_BYTES + LINK_ALIGNMENT - 1u) & ~(size_t)(LINK_ALIGNMENT - 1u); }

static void write_link(unsigned char *out, uint32_t device, size_t capacity, size_t from, size_t to)
{
    size_t fetch = capacity - to;
    if (fetch > A733_NPU_FETCH_BYTES) fetch = A733_NPU_FETCH_BYTES;
    const uint32_t link[] = {LINK_OPCODE | (uint32_t)(fetch / PAIR_BYTES), device + (uint32_t)to};
    memcpy(out + from, link, sizeof link);
}

/* The assembled part uses word pairs and forward links to the next aligned
 * segment. Removing completion keeps every link and flush/stall inside it. */
static int part_links(const struct a733_npu_sequence_part *p, size_t *last,
                      unsigned char *out, uint32_t device, size_t capacity, size_t base)
{
    const unsigned char *source = p->cpu;
    const size_t body = p->bytes - COMPLETION_BYTES;
    size_t fetch_end = A733_NPU_FETCH_BYTES;
    *last = 0;
    for (size_t offset = 0; offset < body;) {
        if (offset >= fetch_end) return 0;
        uint32_t pair[2];
        memcpy(pair, source + offset, sizeof pair);
        const uint32_t opcode = pair[0] & OPCODE_MASK;
        if (opcode == LOAD_STATE_OPCODE) {
            /* The header, operands and pad occupy whole pairs. An operand can look like a LINK. */
            const unsigned operands = (pair[0] >> 16) & 0x7ff;
            const size_t packet = (1u + operands + 1u) / 2u * PAIR_BYTES;
            if (!operands || packet > body - offset || packet > fetch_end - offset) return 0;
            offset += packet;
            continue;
        }
        if (opcode != LINK_OPCODE) { offset += PAIR_BYTES; continue; }
        const size_t next = next_segment(offset);
        const size_t fetch = (pair[0] & FETCH_UNITS) * PAIR_BYTES;
        if ((pair[0] & ~(LINK_OPCODE | FETCH_UNITS)) || !fetch ||
            (p->device & (LINK_ALIGNMENT - 1u)) || next >= body ||
            (uint64_t)p->device + next != pair[1])
            return 0;
        if (out) write_link(out, device, capacity, base + offset, base + next);
        *last = next;
        offset = next;
        fetch_end = next + fetch;
    }
    return p->bytes <= fetch_end;
}

/* A short part can share the current fetch. A part with links starts at an
 * aligned boundary and keeps its internal layout. A new link and padding
 * before a part consume at most LINK_ALIGNMENT bytes. */
static int build(unsigned char *out, uint32_t device, size_t capacity,
                 const struct a733_npu_sequence_part *parts, size_t count, size_t *bytes)
{
    size_t at = 0, segment = 0;
    for (size_t i = 0; i < count; ++i) {
        const struct a733_npu_sequence_part *p = &parts[i];
        size_t last;
        if (!part_links(p, &last, NULL, 0, 0, 0)) return 0;
        size_t start = at;
        if (at && (last || p->bytes > A733_NPU_FETCH_BYTES - (at - segment)))
            start = next_segment(at);
        if (start > capacity || p->bytes > capacity - start) return 0;
        if (out) {
            if (start != at) write_link(out, device, capacity, at, start);
            memcpy(out + start, p->cpu, p->bytes - COMPLETION_BYTES);
            if (last && !part_links(p, &last, out, device, capacity, start)) return 0;
        }
        if (last || start != at) segment = start + last;
        at = start + p->bytes - COMPLETION_BYTES;
    }
    if (out) memcpy(out + at, (const unsigned char *)tail + sizeof(tail) - COMPLETION_BYTES, COMPLETION_BYTES);
    *bytes = at + COMPLETION_BYTES;
    return 1;
}

int a733_npu_sequence_prepare(void *destination, uint32_t device, size_t capacity,
    const struct a733_npu_sequence_part *parts, size_t count, size_t *stream_bytes)
{
    if (!destination || !parts || !count || !stream_bytes ||
        (((uintptr_t)destination | device) & (LINK_ALIGNMENT - 1u)) ||
        (capacity & (PAIR_BYTES - 1u)) || capacity > UINT32_MAX ||
        (uint64_t)device + capacity > (UINT64_C(1) << 32) ||
        !a733_span_incl_nonempty(destination, capacity) || count > SIZE_MAX / sizeof(*parts) ||
        !a733_span_incl_nonempty(parts, count * sizeof(*parts)) ||
        !a733_span_incl_nonempty(stream_bytes, sizeof(*stream_bytes)) ||
        overlap(destination, capacity, parts, count * sizeof(*parts)) ||
        overlap(destination, capacity, stream_bytes, sizeof(*stream_bytes)) ||
        overlap(parts, count * sizeof(*parts), stream_bytes, sizeof(*stream_bytes))) return 0;
    for (size_t i = 0; i < count; ++i) {
        const struct a733_npu_sequence_part *p = &parts[i];
        if (!a733_span_incl_nonempty(p->cpu, p->bytes) || (p->bytes & (PAIR_BYTES - 1u)) ||
            p->bytes < sizeof(tail) || p->bytes > UINT32_MAX ||
            overlap(destination, capacity, p->cpu, p->bytes) ||
            overlap(stream_bytes, sizeof(*stream_bytes), p->cpu, p->bytes) ||
            memcmp((const unsigned char *)p->cpu + p->bytes - sizeof(tail), tail, sizeof(tail))) return 0;
    }
    size_t total;
    if (!build(NULL, device, capacity, parts, count, &total)) return 0;
    /* Slow construction only: every fetch byte outside the live stream is
     * a safe END pair before the sequence is registered and published. */
    for (size_t at = 0; at < capacity; at += PAIR_BYTES) {
        const uint64_t end = 0x10000000;
        memcpy((unsigned char *)destination + at, &end, sizeof end);
    }
    return build(destination, device, capacity, parts, count, stream_bytes);
}
