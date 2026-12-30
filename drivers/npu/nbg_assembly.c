#include "nbg_assembly.h"
#include "nbg_matmul.h"
#include "nbg_image.h"
#include "nbg_pointwise.h"
#include "nbg_relocation.h"
#include "nbg_checksum.h"
#include "a733_npu_controller.h"
#include "nbg_command.h"
#include "a733_range.h"
#include <string.h>

#define VIP_SRAM_BASE 0x400000u
#define VIP_SRAM_BYTES 0x80000u

static const uint32_t state[] = {
    0x08010e4c, 0x0491e040, 0x08010e5a, 0x00451440,
    0x08010428, 1, 0x08010429, 0
};

static int separate(const void *a, size_t an, const void *b, size_t bn)
{
    return a733_extents_disjoint_prechecked((uintptr_t)a, an, (uintptr_t)b, bn);
}
static int result_space(const struct nbg_model *m, const void *out, size_t bytes)
{
    return a733_span_excl_nonempty(m, sizeof(*m)) && a733_span_excl_nonempty(out, bytes) &&
           separate(out, bytes, m, sizeof(*m)) &&
           separate(out, bytes, m->data, m->bytes);
}
static uint32_t buffer_count(const struct nbg_assembly_layout *p)
{
    return nbg_layout_buffers(p);
}
static int requirement(struct nbg_allocation_requirement *r, uint64_t payload,
                       uint64_t minimum)
{
    if (!payload || minimum < payload || minimum > UINT32_MAX) return 0;
    uint64_t allocation = (minimum + NBG_ASSEMBLY_PAGE - 1) & ~(uint64_t)(NBG_ASSEMBLY_PAGE - 1);
    if (allocation > UINT32_MAX) return 0;
    *r = (struct nbg_allocation_requirement){(uint32_t)payload, (uint32_t)minimum,
                                            (uint32_t)allocation};
    return 1;
}
/* A stream-processor state is 0x08010e5b and its operand, 1..16 pairs of 0x08010e5c and 0x08010e5d
 * words, then the 32-byte tail of the other kinds (see operation()). */
#define MAX_STATE_BYTES (8u + 16u * 16u + 32u)
/* A shader state stream has no length limit of its own (loader rule 7): it must fit in one fetch segment with its
 * link (see segment_place()). The loader keeps no copy of it and no table of its packets: it reads the stream where
 * it lies in the model and writes the patched copy straight into the command allocation, so a stream costs no stack. */
/* The command fetch is a 16-bit count of 8-byte units (A733_NPU_FETCH_BYTES, 524,280 bytes). A command stream longer
 * than one fetch is cut between operations into segments. A segment ends with a LINK command, two words: opcode 8 in
 * bits 31:27 and the size of the next fetch in 8-byte units in the low bits, then the device address of the next
 * segment (the vendor's cmd_link, vip_drv_hardware.c; the vendor's linker libNBGlinker.so inserts the same command to
 * split a big command buffer, "nbglk_insert_link"). The next segment starts on a 64-byte boundary of the same
 * allocation; the bytes between the link and it are END words. */
/* The reason of the last refusal that has one, for a message (advisory: it is not synchronized, and a caller that runs
 * admissions concurrently may read another's). */
static uint32_t refusal_reason, refusal_operation;
static void refused(uint32_t reason, uint32_t operation) { refusal_reason = reason; refusal_operation = operation; }
uint32_t nbg_assembly_refusal(uint32_t *operation)
{
    if (operation) *operation = refusal_operation;
    return refusal_reason;
}
#define LINK_BYTES 8u
#define SEGMENT_ALIGN 64u
/* The longest segment, link included. A test build lowers it to split small graphs (checks/nbg-command-link.py). */
#ifndef NBG_SEGMENT_BYTES
#define NBG_SEGMENT_BYTES A733_NPU_FETCH_BYTES
#endif
/* The offset at which an item of this many bytes goes, given the stream so far ends at offset and its current
 * segment began at *segment. When the item and a link after it would not fit in the segment, a link goes at offset and
 * the item starts the next segment (the caller writes the link). UINT64_MAX: the item fits in no segment. */
static uint64_t segment_place(uint64_t offset, uint64_t *segment, uint64_t bytes)
{
    if (bytes + LINK_BYTES > NBG_SEGMENT_BYTES - SEGMENT_ALIGN) return UINT64_MAX;
    if (offset - *segment + bytes + LINK_BYTES > NBG_SEGMENT_BYTES) {
        offset = (offset + LINK_BYTES + SEGMENT_ALIGN - 1) & ~(uint64_t)(SEGMENT_ALIGN - 1);
        *segment = offset;
    }
    return offset;
}
/* Write the link at offset from to the segment at offset to, and END words between. The fetch of the next segment is
 * the rest of the allocation, at most one fetch. */
static void write_link(unsigned char *commands, size_t allocation, uint32_t device, uint32_t from, uint32_t to)
{
    size_t window = allocation - to;
    if (window > A733_NPU_FETCH_BYTES) window = A733_NPU_FETCH_BYTES;
    put(commands + from + 4, device + to);
    put(commands + from, UINT32_C(0x40000000) | (uint32_t)(window >> 3));
    for (uint32_t i = from + LINK_BYTES; i < to; i += 8) { put(commands + i, 0x10000000); put(commands + i + 4, 0); }
}
#define UNIFORM_FIRST 0xd800u
#define UNIFORM_END 0xd900u
/* A 16-bit signed tensor in dynamic fixed point: values are the integers scaled by 2^-fixed_position. The position is
 * metadata. A matrix product uses the three positions together to verify its multiplier. A tensor of large
 * values has a negative position (-2 is a step of 4). */
static int dynamic_fixed_point(const struct nbg_tensor *t)
{
    return t->quantization == 1 && t->format == 5;
}
/* Shader and NT graph ports use byte pitches. The assembler checks
 * their extents, not the arithmetic inside a shader program. */
static int tensor_format(const struct nbg_tensor *t, int f32_ports, int nt_only, int shader_only)
{
    if (!t->quantization)
        return (t->format == 1 || (t->format == 0 && f32_ports) ||
                (nt_only && nbg_format_bits(t->format) >= 8) ||
                (shader_only && ((t->format >= 2 && t->format <= 5) ||
                                 (t->format >= 7 && t->format <= 12) || t->format == 16))) &&
               !t->fixed_position && !t->zero_point && !t->scale_bits;
    return dynamic_fixed_point(t) || (t->quantization == 2 &&
           (t->format == 1 || t->format == 2 || t->format == 3 || t->format == 5));
}
static int patch_fields(const struct nbg_patch *p)
{
    return p->transformed <= 1 && !p->name_word && !p->high_destination &&
           !p->high_mask && !p->destination_base;
}

/* Slots identify the observed pointer fields, not arbitrary patch destinations.
 * Circular sizes and ends are in 64-byte units in both the Mesa NN layout and
 * the pinned HAL transpose encoder. Checking the encoded ring does not prove
 * that all device accesses (including prefetch) remain within it. */
enum pointer_slot { WEIGHTS, INPUT, OUTPUT, OUTPUT_END, INPUT_END, INPUT2, INPUT2_END, POINTER_COUNT };

/* The SDK also uses a dynamic row as writable shader scratch (mode
 * 14). Bind an exclusively scratch, zero-initialized row to the pool
 * initialized at load. Code and ordinary inputs stay read-only. */
static int shader_scratch(const struct nbg_model *m, struct nbg_assembly_layout *plan)
{
    int scratch = 0, input = 0;
    for (uint32_t i = 0; i < m->sections[NBG_PATCH].bytes / 28; ++i) {
        struct nbg_patch patch;
        if (!nbg_model_patch(m, i, &patch)) return 0;
        if (patch.source != 6) continue;
        if (patch.transformed == 14) scratch = 1;
        else input = 1;
    }
    if (!scratch) return 1;
    struct nbg_span row;
    if (input || m->header.pool_bytes || m->sections[NBG_DYNA_IO_TABLE].bytes != 8 ||
        !nbg_model_table(m, NBG_DYNA_IO_TABLE, 0, &row)) return 0;
    for (size_t i = 0; i < row.bytes; ++i)
        if (row.data[i]) return 0;
    return requirement(&plan->buffers[NBG_ALLOC_POOL], row.bytes, row.bytes);
}

/* Profile checks are intentionally narrower than structural container decoding.
 * The INIT bytes are recognized before being omitted, as in the SDK capture.
 * Their equivalence to a cold native bootstrap is still unqualified. */
static int profile(const struct nbg_model *m, struct nbg_assembly_layout *p, int checked)
{
    const struct nbg_model_header *h = &m->header;
    int directory = h->version == NBG_MODEL_DIRECTORY_VERSION;
    struct nbg_checksum checksum;
    if (checked && nbg_checksum_verify(m->data, m->bytes, &checksum) != NBG_CHECKSUM_MATCH) return 0;
    if ((!directory && h->version != NBG_MODEL_VERSION) || h->target != 0x1000003b ||
        h->flags != (directory ? 0x0aU : 0x02d00027U) || h->core_count != 1 || h->nn_bytes != 192 ||
        !h->output_count ||
        (uint64_t)NBG_LAYOUT_ENTRIES(h->input_count, h->output_count) > p->capacity ||
        h->operation_count < 2 ||
        h->pool_alignment != 64 || h->pool_base || h->axi_sram_base ||
        h->axi_sram_bytes || h->vip_sram_base || !h->vip_sram_bytes ||
        h->vip_sram_bytes > VIP_SRAM_BYTES) return 0;
    for (unsigned i = 0; i < NBG_SECTION_COUNT; ++i) {
        switch (i) {
        case NBG_INPUT: case NBG_OUTPUT: case NBG_LAYER: case NBG_OPERATION:
        case NBG_NN: case NBG_PATCH: case NBG_LOAD_STATES:
        case NBG_COEFF_TABLE: case NBG_COEFF: case NBG_LOAD_STATES_TABLE: break;
        case NBG_DYNA_IO: case NBG_DYNA_IO_TABLE:
        case NBG_SH: case NBG_PPU_INSTR: case NBG_PPU_INSTR_TABLE:
            if (!directory && m->sections[i].bytes) return 0;
            break;
        case NBG_NETWORK_INFO: case NBG_MEMORY_POOL: case NBG_VIP_SRAM:
        case NBG_AXI_SRAM: case NBG_SECTION_CHECKSUM:
            if (!directory && m->sections[i].bytes) return 0;
            break;
        default: if (m->sections[i].bytes) return 0;
        }
    }
    {   /* The table is the caller's: clear it and keep it. */
        struct nbg_allocation_requirement *const table = p->buffers;
        const uint32_t capacity = p->capacity;
        memset(table, 0, capacity * sizeof(*table));
        memset(p, 0, sizeof(*p));
        p->buffers = table; p->capacity = capacity;
    }
    p->inputs = h->input_count; p->outputs = h->output_count;
    p->nn_operations = h->operation_count - 1;
    /* Shader operations (kind 1) have no neural-network record: they take their program from the shader table. */
    uint32_t shaders = 0;
    int shader_nt = directory, f32_ports = directory;
    for (uint32_t i = 1; i <= p->nn_operations; ++i) {
        struct nbg_operation q;
        if (!nbg_model_operation(m, i, &q)) return 0;
        if (q.kind == 1) ++shaders;
        else if (q.kind != 8) {
            shader_nt = 0;
            if (q.kind != 6) f32_ports = 0;
        }
    }
    /* A graph without runtime inputs copies a single embedded tensor.
     * Each NT operation must cover the next contiguous output range. */
    if (!p->inputs && (!shader_nt || shaders || p->outputs != 1 || h->pool_bytes ||
        m->sections[NBG_COEFF].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes != 8)) return 0;
    if (m->sections[NBG_NN].bytes != (uint64_t)(p->nn_operations - shaders) * 192 ||
        m->sections[NBG_LOAD_STATES_TABLE].bytes != h->operation_count * 8) return 0;
    if (shaders ? (!directory || !m->sections[NBG_SH].bytes || !m->sections[NBG_PPU_INSTR].bytes ||
                   (m->sections[NBG_PPU_INSTR].bytes & 255) || !m->sections[NBG_PPU_INSTR_TABLE].bytes ||
                   m->sections[NBG_PPU_PARAM].bytes) :
                  (m->sections[NBG_SH].bytes || m->sections[NBG_PPU_INSTR].bytes ||
                   m->sections[NBG_PPU_INSTR_TABLE].bytes)) return 0;
    /* The body is the prefix plus every operation's state; operation()
     * later admits only the 24- and 32-byte state forms. */
    uint64_t body = sizeof(prefix), segment = 0;
    for (uint32_t i = 1; i <= p->nn_operations; ++i) {
        struct nbg_span state_span;
        if (!nbg_model_table(m, NBG_LOAD_STATES_TABLE, i, &state_span)) return 0;
        body = segment_place(body, &segment, state_span.bytes);
        if (body == UINT64_MAX) return 0;
        body += state_span.bytes;
    }
    /* The footer starts where the last operation ends, or in a segment of its own after a link. */
    body = segment_place(body, &segment, sizeof(footer));
    if (body > UINT32_MAX - sizeof(footer)) return 0;
    p->command_body_bytes = (uint32_t)body;
    uint32_t command_bytes = p->command_body_bytes + (uint32_t)sizeof(footer);
    /* The allocation holds the stream and an END pair after it, rounded to a page. The first fetch is at most
     * A733_NPU_FETCH_BYTES; a longer stream continues through links. */
    uint64_t fetch = (uint64_t)command_bytes + NBG_COMMAND_TAIL_BYTES;
    if (fetch < A733_NPU_MIN_COMMAND_BYTES) fetch = A733_NPU_MIN_COMMAND_BYTES;
    /* A graph of shader operations only has no neural-network record; its slot then holds one unused page. */
    const uint32_t nn_bytes = m->sections[NBG_NN].bytes ? m->sections[NBG_NN].bytes : 192;
    if (!requirement(&p->buffers[NBG_ALLOC_NN], nn_bytes, nn_bytes) ||
        /* A graph without coefficients (an element-wise or activation-free graph) has an empty slot. */
        (m->sections[NBG_COEFF].bytes && !requirement(&p->buffers[NBG_ALLOC_COEFF], m->sections[NBG_COEFF].bytes,
                     (uint64_t)m->sections[NBG_COEFF].bytes + 128)) ||
        (h->pool_bytes && !requirement(&p->buffers[NBG_ALLOC_POOL], h->pool_bytes, h->pool_bytes)) ||
        !requirement(&p->buffers[NBG_ALLOC_COMMAND], command_bytes, fetch)) return 0;
    /* Allocate from the decoded byte count in input then output order. */
    for (uint32_t i = 0; i < p->inputs + p->outputs; ++i) {
        struct nbg_tensor t;
        int output = i >= p->inputs;
        uint32_t index = output ? i - p->inputs : i;
        if (!nbg_model_tensor(m, output ? NBG_OUTPUT : NBG_INPUT, index, &t) || t.buffer_type != 0) return 0;
        if (!tensor_format(&t, f32_ports, shader_nt && !shaders, shaders == p->nn_operations)) {
            refused(output ? NBG_REFUSED_OUTPUT_FORMAT : NBG_REFUSED_INPUT_FORMAT, index);
            return 0;
        }
        if (!requirement(&p->buffers[NBG_ALLOC_INPUT + i], t.logical_bytes,
                         (((uint64_t)t.logical_bytes + 63) & ~UINT64_C(63)) + 64)) return 0;
    }
    if (m->sections[NBG_DYNA_IO].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes || shaders) {
        if ((m->sections[NBG_DYNA_IO].bytes || m->sections[NBG_DYNA_IO_TABLE].bytes) &&
            (!directory || !m->sections[NBG_DYNA_IO].bytes || !m->sections[NBG_DYNA_IO_TABLE].bytes)) return 0;
        /* The dynamic-input section, then the program section at a multiple of 256, in one read-only allocation. */
        uint64_t payload = m->sections[NBG_DYNA_IO].bytes;
        if (shaders) {
            if (payload && !shader_scratch(m, p)) return 0;
            uint64_t program_offset = (payload + 255) & ~UINT64_C(255);
            if (program_offset > UINT32_MAX) return 0;
            p->program_offset = (uint32_t)program_offset;
            p->program_bytes = m->sections[NBG_PPU_INSTR].bytes;
            payload = program_offset + p->program_bytes;
        }
        p->dynamic = 1;
        if (!requirement(&p->buffers[nbg_layout_dynamic_index(p)], payload, payload + 128)) return 0;
    }
    uint64_t total = 0;
    for (unsigned i = 0; i < buffer_count(p); ++i) total += p->buffers[i].allocation_bytes;
    /* Buffer placements share the 32-bit device address space with the reserved low range and VIP SRAM. */
    if (total > (UINT64_C(1) << 32) - NBG_ASSEMBLY_LOW_RESERVED - VIP_SRAM_BYTES) return 0;

    struct nbg_operation op;
    struct nbg_span span;
    struct nbg_patch patch;
    if (!nbg_model_operation(m, 0, &op) || op.kind != 0xffff || op.index != 0xffff ||
        op.layer != (directory ? UINT32_MAX : 0xffffU) || op.state || op.first_patch || op.patch_count != 1 ||
        op.auxiliary[0] || op.auxiliary[1] != UINT32_MAX ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, 0, &span) ||
        span.bytes != sizeof(initial)) return 0;
    for (unsigned i = 0; i < sizeof(initial) / 4; ++i)
        if (word(span.data + i * 4) != initial[i]) return 0;
    if (!nbg_model_patch(m, 0, &patch) || !patch_fields(&patch) || patch.kind != 1 ||
        patch.destination != 20 || patch.source != 8 || patch.index != -1 ||
        patch.source_offset || patch.transformed) return 0;
    return 1;
}

struct window { uint32_t lo, hi; };

/* Each scratch descriptor is private. A later operation's refusal therefore
 * cannot leave an earlier caller-owned descriptor partially assembled. */
/* nn_slot: the index of the operation's descriptor in the descriptor section, UINT32_MAX for a shader operation. */
struct operation_image {
    unsigned char nn[192], command[MAX_STATE_BYTES];
    uint32_t command_bytes, nn_slot;
    /* A linked Add or a literal copy partitions the output. Other writers cannot mix with it. */
    uint32_t band_start, band_bytes;
    int writes_output;
};

static int ring(const unsigned char *descriptor, struct nbg_relocation *nn,
                const uint32_t *slot, const uint32_t *source, unsigned tensor,
                unsigned end_slot, unsigned size_word)
{
    uint64_t size = (uint64_t)(word(descriptor + size_word * 4) & 0x03ffffff) << 6;
    if (slot[tensor] == UINT32_MAX) {
        /* An operation without this tensor (a stream-processor step that only computes on its program
         * and constants) keeps an unpatched pointer word inside the first page, which the page tables
         * never map: the table builder refuses a region at device address 0 and every region it accepts starts
         * at or above its page size (checks/npu-mmu.c, "page zero"; checks/os-npu-service.c walks the runtime's
         * own tables), and placed() requires buffers at device addresses of at least NBG_ASSEMBLY_LOW_RESERVED. The ring stays disabled. */
        return slot[end_slot] == UINT32_MAX && !size &&
            word(descriptor + (size_word == 20 ? 24 : 28)) < NBG_ASSEMBLY_LOW_RESERVED &&
            (word(descriptor + (size_word + 1) * 4) & 0x03ffffff) == 0x03ffffff;
    }
    if (!size)
        return slot[end_slot] == UINT32_MAX &&
            (word(descriptor + (size_word + 1) * 4) & 0x03ffffff) == 0x03ffffff;
    if (slot[end_slot] == UINT32_MAX) return 0;
    struct nbg_relocation *address = &nn[slot[tensor]], *end = &nn[slot[end_slot]];
    uint64_t limit = end->source_offset;
    if (source[slot[tensor]] != source[slot[end_slot]] ||
        address->source_device != end->source_device || address->source_bytes != end->source_bytes ||
        size > limit || limit > end->source_bytes ||
        address->source_offset < limit - size || address->source_offset >= limit) return 0;
    end->source_offset = (uint32_t)(limit - size);
    end->referenced_bytes = size;
    end->encoding = NBG_ADDRESS_END_SHIFT6;
    return 1;
}

/* The byte range an input or output pointer occupies in its region after ring() and the second-input ring have
 * run: the ring when it has an end field, else its bounded linear span (1 byte when only the base is checked). */
static void extent(const struct nbg_relocation *nn, const uint32_t *slot, unsigned pointer, unsigned end,
                   uint64_t *begin, uint64_t *stop)
{
    if (slot[end] != UINT32_MAX) {
        *begin = nn[slot[end]].source_offset; *stop = *begin + nn[slot[end]].referenced_bytes;
    } else {
        *begin = nn[slot[pointer]].source_offset; *stop = *begin + nn[slot[pointer]].referenced_bytes;
    }
}
/* Only a neural-network operation can consume its first input ring as
 * it writes behind it. Other accesses must touch disjoint bytes, even
 * when the bounding spans of two strided copies intersect. */
static int aliased(const struct nbg_relocation *nn, const uint32_t *slot, const uint32_t *source,
                   const int32_t *index, uint32_t kind, const unsigned char *d)
{
    if (slot[OUTPUT] == UINT32_MAX) return 0;
    uint64_t ob, oe;
    extent(nn, slot, OUTPUT, OUTPUT_END, &ob, &oe);
    for (unsigned which = 0; which < 2; ++which) {
        const unsigned pointer = which ? INPUT2 : INPUT, end = which ? INPUT2_END : INPUT_END;
        if (slot[pointer] == UINT32_MAX || (!which && kind == 2) || source[slot[pointer]] != source[slot[OUTPUT]] ||
            index[slot[pointer]] != index[slot[OUTPUT]] ||
            nn[slot[pointer]].source_device != nn[slot[OUTPUT]].source_device) continue;
        uint64_t ib, ie;
        extent(nn, slot, pointer, end, &ib, &ie);
        if (ib >= oe || ob >= ie) continue;
        /* Expand doubles a prefix inside each output plane. For a one-cell
         * NT copy, equal linear spans imply equal pitch. The gap must fit
         * one cell on either side, including across plane boundaries. */
        if (kind == 8 && source[slot[pointer]] == 2 && slot[INPUT2] == UINT32_MAX &&
            slot[INPUT_END] == UINT32_MAX && slot[OUTPUT_END] == UINT32_MAX &&
            word(d + 4) == ((1u << 19) | (1u << 6)) && ie - ib == oe - ob) {
            uint32_t planes = word(d + 16), cell = word(d + 20);
            uint64_t gap = ib > ob ? ib - ob : ob - ib;
            if (planes > 1 && gap >= cell && (gap + cell) * (planes - 1) <= ie - ib - cell)
                continue;
        }
        return 1;
    }
    return 0;
}
/* Shader operations (kind 1): docs/hardware/npu-command-formats.md, "Loader specification (shader operations)". The
 * state stream is a sequence of load-state, stall and pad packets (S1). It may write only the registers the compiler
 * writes (S2a, checked per operand register) and the uniform bank (S4); the loader-owned flush and synchronization writes
 * are pinned, and the MMU, cache-flush and command-fetch registers are not in the set. The program is the row of the
 * program table that the shader table names (S9); patches name regions of the job (S6) and descriptors stay inside them
 * (S7, S8). The program words are not interpreted. */
static const uint16_t shader_registers[] = {
    0x5580, 0x0e02, 0x02a4, 0x0420, 0x0416, 0x0409, 0x021f, 0x0424, 0x040a, 0x021a, 0x0425, 0x0427, 0x0402, 0x0403, 0x0404,
    0x0228, 0x028c, 0x0e07, 0x040c, 0x020c, 0x0201, 0x02aa, 0x0e22, 0x0412, 0x0e27, 0x0240, 0x0249, 0x022e, 0x0247, 0x024b,
    0x024d, 0x024f, 0x0256, 0x0257, 0x0258, 0x0250, 0x0251, 0x0252, 0x0253, 0x0254, 0x0255, 0x0248, 0x0e03};
static int shader_register(uint32_t r)
{
    for (unsigned i = 0; i < sizeof(shader_registers) / sizeof(*shader_registers); ++i)
        if (shader_registers[i] == r) return 1;
    return 0;
}
/* The packet at word i of a state stream: the register and operand count of a load-state packet, or 0 for anything else. */
struct shader_packet { uint32_t first, reg, count; };
/* Find the load-state packet that has an operand at word w; returns 0 when w is not an operand word. */
static int shader_packet_of(const unsigned char *state, uint32_t n, uint32_t w, struct shader_packet *out)
{
    for (uint32_t i = 0; i < n;) {
        const uint32_t h = word(state + 4 * i);
        if ((h >> 27) == 1) {
            const uint32_t cnt = (h >> 16) & 0x7ff;
            if (w > i && w <= i + cnt) { *out = (struct shader_packet){i + 1, h & 0xffff, cnt}; return 1; }
            i += 1 + cnt + ((1 + cnt) & 1);
        } else i += 2;
    }
    return 0;
}
/* Find the load-state packet whose first register is reg and that has exactly cnt operands. */
static int shader_packet_at(const unsigned char *state, uint32_t n, uint32_t reg, uint32_t cnt, struct shader_packet *out)
{
    for (uint32_t i = 0; i < n;) {
        const uint32_t h = word(state + 4 * i);
        if ((h >> 27) == 1) {
            const uint32_t c = (h >> 16) & 0x7ff;
            if ((h & 0xffff) == reg && c == cnt) { *out = (struct shader_packet){i + 1, reg, c}; return 1; }
            i += 1 + c + ((1 + c) & 1);
        } else i += 2;
    }
    return 0;
}
/* command_out is the place the patched stream goes (the command allocation), or NULL when only the layout is wanted.
 * The model is read in place; the only memory this function adds to the stack is a few words. */
static int shader_operation(const struct nbg_model *m, uint32_t number, uint32_t first,
                            const struct nbg_assembly_buffer *buffers, const struct nbg_assembly_layout *plan,
                            const struct nbg_operation *op, struct operation_image *image, uint32_t *count,
                            unsigned char *command_out, size_t command_room, struct window resident)
{
    struct nbg_span state, program;
    if (!plan->program_bytes || op->state != number || op->first_patch != first || !op->patch_count ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op->state, &state) ||
        state.bytes < 8 || state.bytes > A733_NPU_FETCH_BYTES || (state.bytes & 7) || (command_out && state.bytes > command_room)) return 0;
    /* A patch names one operand word of the stream, so there are at most as many patches as operand words. */
    const uint32_t n = (uint32_t)state.bytes / 4;
    if (op->patch_count > n) return 0;
    /* S9: the shader table row, its program row and the program inside the program section. */
    const struct nbg_section *sh = &m->sections[NBG_SH];
    if ((uint64_t)op->index * 8 + 8 > sh->bytes) return 0;
    const unsigned char *row = m->data + sh->offset + (size_t)op->index * 8;
    if (word(row + 4) || !nbg_model_table(m, NBG_PPU_INSTR_TABLE, word(row), &program)) return 0;
    const uint64_t start = (uint64_t)(program.data - (m->data + m->sections[NBG_PPU_INSTR].offset));
    if ((start & 255) || !program.bytes || (program.bytes & 15) || start + program.bytes > plan->program_bytes) return 0;
    /* S1, S2a, S4: the packets. The uniform bank is the register range 0xd800 to 0xd8ff (S4), 256 words, one bit each. */
    uint8_t uniform_seen[(UNIFORM_END - UNIFORM_FIRST) / 8] = {0};
    uint32_t instructions = 0, last_pc = 0;
    unsigned have_count = 0, have_last = 0, have_program = 0, finished = 0;
    for (uint32_t i = 0; i < n;) {
        const uint32_t h = word(state.data + 4 * i);
        if (resident.hi && i + 6 == n) {
            /* Finish reading this tile before the next filter reuses SRAM. */
            static const uint32_t finish[] = {0x08010e03, 0x24, 0x08010e02, 0x701, 0x48000000, 0x701};
            finished = !memcmp(state.data + 4 * i, finish, sizeof finish);
        }
        if ((h >> 27) == 1) {
            /* S1: a load-state packet has 1 to 64 operands. The count field is ten bits wide (1023); 64 is the
             * specification's bound, which every compiled stream observed keeps. */
            const uint32_t cnt = (h >> 16) & 0x7ff, reg = h & 0xffff;
            if ((h & 0x04000000) || cnt < 1 || cnt > 64 || i + 1 + cnt > n) return 0;
            const int uniform = reg >= UNIFORM_FIRST && reg + cnt <= UNIFORM_END;
            if (uniform) {
                /* S4: a uniform packet has 1 to 4 operands (the specification's bound), and no word is written twice. */
                if (cnt > 4) return 0;
                for (uint32_t k = 0; k < cnt; ++k) {
                    const uint32_t bit = reg - UNIFORM_FIRST + k;
                    if (uniform_seen[bit / 8] & (1u << (bit % 8))) return 0;
                    uniform_seen[bit / 8] |= (uint8_t)(1u << (bit % 8));
                }
            }
            for (uint32_t k = 0; k < cnt; ++k) {
                const uint32_t r = reg + k, v = word(state.data + 4 * (i + 1 + k));
                if (!uniform && !shader_register(r)) return 0; /* S2a: the MMU, flush, fetch and control registers are not in the set */
                if ((r == 0x0e02 && v != 0x701) || (r == 0x0e03 && v != 0x24)) return 0; /* loader-owned writes, pinned */
                if (r == 0x0424) { if (have_count) return 0; have_count = 1; instructions = v; }
                if (r == 0x0425) { if (have_last) return 0; have_last = 1; last_pc = v; }
                if (r == 0x040a) { if (have_program) return 0; have_program = 1; }
            }
            i += 1 + cnt;
            if ((1 + cnt) & 1) { if (i >= n) return 0; ++i; } /* the pad word, rewritten below */
        } else if (h == 0x48000000) {
            if (i + 1 >= n || word(state.data + 4 * (i + 1)) != 0x701) return 0;
            i += 2;
        } else return 0;
    }
    if (resident.hi && (!finished || op->patch_count != 4)) return 0;
    /* S5: the instruction count and the program length. */
    if (!have_count || !have_last || !have_program || !instructions || last_pc != instructions - 1 ||
        (uint64_t)instructions * 16 != program.bytes) return 0;
    /* S6, S7, S8: the patches and their regions. Each relocation is computed on a one-word cell and then written into
     * the patched stream, so the model is never copied. */
    unsigned program_patch = 0;
    int program_at = -1, data_at = -1;
    const uint32_t extra = buffers ? buffers[nbg_layout_dynamic_index(plan)].device : 0x1000;
    unsigned char *const out = command_out;
    if (out) memcpy(out, state.data, state.bytes);
    for (uint32_t i = 0; i < op->patch_count; ++i) {
        struct nbg_patch p;
        if (!nbg_model_patch(m, op->first_patch + i, &p) || p.kind != 0 || p.name_word || p.high_destination ||
            p.high_mask || p.destination_base || (p.destination & 3) || p.destination / 4 >= n) return 0;
        for (uint32_t j = 0; j < i; ++j) { /* no word is patched twice */
            struct nbg_patch q;
            if (!nbg_model_patch(m, op->first_patch + j, &q) || q.destination == p.destination) return 0;
        }
        struct shader_packet packet;
        if (!shader_packet_of(state.data, n, p.destination / 4, &packet)) return 0;
        const uint32_t reg = packet.reg + (p.destination / 4 - packet.first);
        struct nbg_relocation r = {0};
        r.destination_offset = 0; r.encoding = NBG_ADDRESS_WORD; r.source_offset = p.source_offset;
        if (p.source == 0) {
            /* The program patch: the only source-0 patch, on the program address, which the loader writes. */
            if (reg != 0x040a || p.index != -1 || p.source_offset || p.transformed || program_patch) return 0;
            program_patch = 1; program_at = (int)p.destination;
            r.source_device = extra + plan->program_offset + (uint32_t)start; r.source_bytes = program.bytes;
            r.referenced_bytes = program.bytes;
        } else {
            if (reg < UNIFORM_FIRST || reg >= UNIFORM_END) return 0;
            if (p.transformed && !(p.transformed == 14 && p.source == 6)) return 0;
            uint64_t region = 0;
            int word_image = 0, packed_bytes = 0, wide_output = 0;
            switch (p.source) {
            case 1: case 2: {
                struct nbg_tensor t;
                const uint32_t count_of = p.source == 1 ? plan->inputs : plan->outputs;
                if (p.index < 0 || (uint32_t)p.index >= count_of ||
                    !nbg_model_tensor(m, p.source == 1 ? NBG_INPUT : NBG_OUTPUT, (uint32_t)p.index, &t)) return 0;
                const unsigned id = NBG_ALLOC_INPUT + (uint32_t)p.index + (p.source == 1 ? 0 : plan->inputs);
                region = t.logical_bytes;
                wide_output = nbg_format_bits(t.format) == 64 && p.source == 2;
                word_image = t.format == 0 || (t.format >= 8 && t.format <= 12);
                if (t.format == 16 || t.format == 7 || (!t.quantization && t.format >= 2 && t.format <= 5))
                    packed_bytes = nbg_format_bits(t.format) / 8;
                r.source_device = buffers ? buffers[id].device : 0x1000; r.source_bytes = plan->buffers[id].minimum_bytes;
                break;
            }
            case 3:
                if (p.index != -1) return 0;
                region = m->header.pool_bytes;
                r.source_device = buffers ? buffers[NBG_ALLOC_POOL].device : 0x1000; r.source_bytes = region;
                break;
            case 5: {
                struct nbg_span row_span;
                if (p.index < 0 || !nbg_model_table(m, NBG_COEFF_TABLE, (uint32_t)p.index, &row_span)) return 0;
                const uint64_t offset = (uint64_t)(row_span.data - (m->data + m->sections[NBG_COEFF].offset));
                const uint64_t base = buffers ? buffers[NBG_ALLOC_COEFF].device : 0x1000;
                if (base + offset > UINT32_MAX) return 0;
                region = row_span.bytes;
                r.source_device = (uint32_t)(base + offset); r.source_bytes = region;
                break;
            }
            case 6: {
                struct nbg_span row_span;
                if (!m->sections[NBG_DYNA_IO].bytes || p.index < 0 ||
                    !nbg_model_table(m, NBG_DYNA_IO_TABLE, (uint32_t)p.index, &row_span)) return 0;
                const uint64_t offset = (uint64_t)(row_span.data - (m->data + m->sections[NBG_DYNA_IO].offset));
                if ((uint64_t)extra + offset > UINT32_MAX) return 0;
                region = row_span.bytes;
                r.source_device = p.transformed == 14 ?
                    (buffers ? buffers[NBG_ALLOC_POOL].device : 0x1000) : (uint32_t)(extra + offset);
                r.source_bytes = region;
                break;
            }
            case 8:
                if (p.index != -1) return 0;
                region = m->header.vip_sram_bytes;
                r.source_device = 0x400000; r.source_bytes = region;
                break;
            default: return 0;
            }
            r.referenced_bytes = 1;
            /* S7, S8: a patched word that opens a tensor descriptor (two 4-operand uniform packets) names an extent. */
            struct shader_packet next;
            if (p.source != 6 && packet.first == p.destination / 4 && packet.count == 4 && !((reg - UNIFORM_FIRST) & 3) &&
                shader_packet_at(state.data, n, reg + 4, 4, &next)) {
                const uint32_t stride = word(state.data + 4 * (packet.first + 1)), hw = word(state.data + 4 * (packet.first + 2));
                const uint32_t plane = word(state.data + 4 * next.first), depth = word(state.data + 4 * (next.first + 1));
                /* The channel stride is the row stride times the height, and the word hw holds the width in its low
                 * half and the height in its high half. The compiler computes width + (height << 16) in 32 bits without
                 * masking, so a tensor with a width or a height of 65,536 or more has a word that reads as another shape
                 * (T = 184 whole-length attention: width 67,528 and four rows give 0x000507c8, which the shader reads as
                 * width 1,992 and height 5). The engine's shader reads 16-bit fields, so it cannot run such a tensor
                 * correctly and the output depends on what the pool held. The SDK simulator computes with the 32-bit
                 * values and agrees with the compiler, so its agreement does not cover this. The height is the channel
                 * stride over the row stride; the loader refuses a width or height of 65,536 or more with the reason
                 * NBG_REFUSED_DIMENSION, and below that requires hw >> 16 to be the height. */
                if (!stride || !depth || plane % stride) return 0;
                const uint64_t height = plane / stride;
                const uint32_t width = hw - (uint32_t)(height << 16);
                if (!height || width > stride) return 0;
                if (word_image && (!width || width > stride / 4)) return 0;
                if (word_image && p.source == 2) {
                    /* Scalar integer stores left stale words on the A733.
                     * Use the scalar raw-word layout even for INT32 results. */
                    uint32_t format = word(state.data + 4 * (packet.first + 3));
                    if ((format & ~0x1000u) != 0x44404032) {
                        refused(NBG_REFUSED_WORD_STORE, number);
                        return 0;
                    }
                }
                if (packed_bytes) {
                    /* Packed raw images have no row padding. */
                    uint32_t format = packed_bytes == 1 ? 0x444041f0 : 0x44404071;
                    if (height > 1) format |= 0x1000;
                    if ((uint64_t)width * packed_bytes != stride ||
                        word(state.data + 4 * (packet.first + 3)) != format) return 0;
                }
                if (height >= 65536 || width >= 65536) { refused(NBG_REFUSED_DIMENSION, number); return 0; }
                const uint64_t extent = (uint64_t)plane * depth;
                if ((uint64_t)p.source_offset + extent > region) return 0;
                if (resident.hi) {
                    /* Three distinct descriptor addresses plus the program patch.
                     * The first descriptor reads exactly the preceding signed tile. */
                    if (reg == UNIFORM_FIRST) {
                        uint32_t format = 0x444040f1u | (height > 1 || depth > 1 ? 0x1000u : 0);
                        if (p.source != 8 || p.source_offset != resident.lo || extent != resident.hi - resident.lo ||
                            stride != width * 2 || word(state.data + 4 * (packet.first + 3)) != format) return 0;
                    } else if (reg == UNIFORM_FIRST + 8) {
                        if (p.source != 5) return 0;
                    } else if (reg != UNIFORM_FIRST + 16 || p.source != 2) return 0;
                }
                /* Each 64-bit result covers the entire port in adjacent pairs of raw words. */
                if (wide_output && ((width & 1) || stride != width * 4 || extent != region)) return 0;
                r.referenced_bytes = extent ? extent : 1;
            } else if (resident.hi || word_image || packed_bytes) return 0; /* A scalar uniform proves no image extent. */
            if (data_at < 0 && (p.source == 1 || p.source == 2)) data_at = (int)p.destination;
        }
        unsigned char cell[4] = {0};
        if (!nbg_relocate(cell, sizeof(cell), &r, 1)) return 0;
        if (out) memcpy(out + p.destination, cell, 4);
    }
    (void)program_at; (void)data_at; /* used by the fault-test hook only */
    if (!program_patch) return 0;
    if (out)
        for (uint32_t i = 0; i < n;) { /* pad words are written as 0x18000000 whatever the graph holds */
            const uint32_t h = word(state.data + 4 * i);
            if ((h >> 27) == 1) {
                const uint32_t cnt = (h >> 16) & 0x7ff;
                i += 1 + cnt;
                if ((1 + cnt) & 1) put(out + 4 * i++, 0x18000000);
            } else i += 2;
        }
    image->command_bytes = (uint32_t)state.bytes; image->nn_slot = UINT32_MAX;
#ifdef SUNSTONE_NPU_FAULT_HOOK
    /* NEGATIVE-TEST IMAGES ONLY (docs/reference-backsolve-npu.md, "NPU MMU exceptions"). Hook slot 100 aims the first
     * tensor descriptor's address word of the first shader operation, and slot 101 its program address (register
     * 0x040a), at an address the NPU page tables do not map (apps/os/npu.c sets the slot before each LOAD). */
    extern int sunstone_npu_hook_slot;
    extern uint32_t sunstone_npu_hook_address;
    extern unsigned char sunstone_npu_canary[];
    if (number == 1 && (sunstone_npu_hook_slot == 100 || sunstone_npu_hook_slot == 101)) {
        const int at = sunstone_npu_hook_slot == 100 ? data_at : program_at;
        if (at < 0) return 0; /* a test build must never silently skip its fault */
        if (out) put(out + at, sunstone_npu_hook_address ? sunstone_npu_hook_address :
            (uint32_t)(uintptr_t)(sunstone_npu_canary + 0x10000));
    }
#endif
    *count = op->patch_count;
    return 1;
}

static uint64_t plane_span(uint32_t width, uint32_t height, uint32_t planes,
                           uint32_t cell, uint32_t row, uint32_t plane)
{
    if (!planes || !cell || !width || !height) return 0;
    const uint64_t line = (uint64_t)width * cell;
    const uint64_t tile = (uint64_t)(height - 1) * row + line;
    if (line > row || tile > plane) return 0;
    return (uint64_t)(planes - 1) * plane + tile;
}

/* A tiled transfer includes the gaps between rows and planes, but
 * no padding after the last element. NT transposes blocks of bytes;
 * SP callers pass the decoded element width in bytes. */
static uint64_t linear_span(const unsigned char *d, unsigned field, int transpose, uint32_t cell)
{
    if (field != INPUT && field != OUTPUT) return 0;
    const uint32_t in = word(d + 4), out = word(d + 12);
    const uint32_t shape = field == INPUT ? in : out;
    const uint32_t width = (shape >> 6) & 8191, height = shape >> 19;
    uint32_t planes = word(d + 16);
    uint32_t row = word(d + (field == INPUT ? 64 : 68)) & 65535;
    uint32_t plane = word(d + (field == INPUT ? 64 : 32)) >> 16;
    if (transpose) {
        cell = word(d + 20);
        const uint32_t high = word(d + (field == INPUT ? 44 : 48));
        if (word(d) != (1u << 31) || (word(d + 124) & 3) != 2 || (in & 63) ||
            out != (((in >> 6 & 8191) << 19) | ((in >> 19) << 6) | 8u) ||
            planes > 8191 || high >> 28) return 0;
        row |= (high & 4095) << 16;
        /* NT sign-extends bit 27. This span only bounds forward rows. */
        if (height > 1 && row >= (1u << 27)) return 0;
        plane |= (high >> 12) << 16;
        if (planes > 1 && plane >= (1u << 28)) return 0;
    } else {
        planes &= 0x3fff;
        const uint32_t high = word(d + 104);
        plane |= field == INPUT ? high << 16 : high & 0xffff0000u;
    }
    return plane_span(width, height, planes, cell, row, plane);
}

/* Element width encoded in a stream-processor descriptor for float transfers.
 * Simulator mutations confirm d[3] width bounds output bytes and d[15] bit 19
 * selects FP32 vs 16-bit input; the remaining type bits are inferred and
 * cross-checked together against the port format. */
static uint32_t sp_cell(const unsigned char *d, unsigned field)
{
    const uint32_t w1 = word(d + 4), w15 = word(d + 60);
    if (field == INPUT) {
        const uint32_t type = w1 & 15u, hi = w15 & 0x00180000u, f32 = word(d + 76) >> 31;
        if (type == 3u && hi == 0x00080000u && f32 == 1u) return 4u;
        if (type == 5u && !hi && !f32) return 2u;
        return 0;
    }
    if (field == OUTPUT) {
        const uint32_t mode = w1 & 0x30u, out = word(d + 12) & 63u, f32 = (word(d + 80) >> 26) & 1u;
        if (out != 4u || (w15 & (1u << 21))) return 0;
        if (!mode && f32) return 4u;
        if (mode == 0x10u && !f32) return 2u;
    }
    return 0;
}

/* Bound an SP operation touching an FP32 graph port or a DYNA_IO input:
 * prove exact active byte spans, element alignment, refill cache bounds,
 * PWL table size, and absence of external rings or unproven second inputs. */
static int sp_external(const struct nbg_model *m, const struct operation_image *image,
                       struct nbg_relocation *nn, const uint32_t *slot,
                       const uint32_t *source, const int32_t *index, int second, int f32_port)
{
    uint32_t d[48];
    memcpy(d, image->nn, sizeof d);
    const int ext_in = slot[INPUT] != UINT32_MAX && source[slot[INPUT]] != 8;
    const int ext_out = slot[OUTPUT] != UINT32_MAX && source[slot[OUTPUT]] != 8;
    if (f32_port && (second || (ext_in && source[slot[INPUT]] == 3) ||
                     (ext_out && source[slot[OUTPUT]] == 3))) return 0;
    const uint32_t c = d[4] & 16383u, tx = (d[4] >> 18) & 127u, ty = d[4] >> 25;
    const uint32_t low27 = d[27] & 15u;
    if (d[0] != 0x80100046u || (d[2] & 0x03ffffffu) || (d[4] & 0x3c000u) != 0x4000u ||
        !c || !tx || !ty || (d[8] & 0xffffu) != (0x1000u | (uint32_t)ext_in) ||
        d[9] || d[10] || d[11] || d[12] || (d[15] & 0x0007ffffu) ||
        (d[17] & 0x00ff0000u) || (d[18] >> 26) != 4u || (d[19] & 0x70000000u) ||
        (d[20] >> 27) != (second ? 0u : 7u) || (d[22] & 0xfc03ffffu) != 0x00020000u ||
        d[24] || d[25] || ((d[27] >> 4) & 255u) != word(image->command + 4) ||
        (low27 != 0u && low27 != 8u && low27 != 9u) ||
        (d[27] & (second ? 0x3ffff000u : 0xbffff000u)) != 0x00015000u ||
        (second ? d[28] != 0x1c000000u : (d[28] != 0x04000000u && d[28] != 0x14000000u)) ||
        (d[31] & ~0xf800u) || !(d[31] & 0x8000u))
        return 0;
    for (unsigned i = 37; i < 48; ++i)
        if (d[i]) return 0;
    if (slot[WEIGHTS] != UINT32_MAX) {
        if (nn[slot[WEIGHTS]].source_offset || nn[slot[WEIGHTS]].source_bytes != 4108u ||
            (d[23] & 0x01ffffffu) != 2u) return 0;
        nn[slot[WEIGHTS]].referenced_bytes = 4108u;
    } else if (second ? (d[23] & 0x01ffffffu) != 0u : d[23] != 0u) return 0;

    /* Alignment flags describe plane pitches. An SP band can start
     * at an element boundary within such a plane (e.g. +352 in 704). */
    uint32_t in_cell = 0;
    if (ext_in) {
        const uint32_t s = source[slot[INPUT]];
        if (slot[INPUT_END] != UINT32_MAX || (d[20] & 0x03ffffffu) || d[21] != 0x03ffffffu) return 0;
        in_cell = sp_cell(image->nn, INPUT);
        if (!in_cell) return 0;
        if (s == 1 || s == 2) {
            struct nbg_tensor t;
            if (!nbg_model_tensor(m, s == 1 ? NBG_INPUT : NBG_OUTPUT, (uint32_t)index[slot[INPUT]], &t) ||
                t.quantization || in_cell != (t.format == 0 ? 4u : t.format == 1 ? 2u : 0u)) return 0;
            nn[slot[INPUT]].source_bytes = t.logical_bytes;
        } else if (s != 6) return 0;
        const uint32_t in_row = d[16] & 65535u, in_plane = (d[16] >> 16) | (d[26] << 16);
        const uint64_t span = linear_span(image->nn, INPUT, 0, in_cell);
        const uint32_t start = nn[slot[INPUT]].source_device + nn[slot[INPUT]].source_offset;
        if (!span || ((start | in_row | in_plane) & (in_cell - 1u)) ||
            ((d[19] & (1u << 26)) && (in_plane & 63u))) return 0;
        nn[slot[INPUT]].referenced_bytes = span;

        const uint64_t need = ((uint64_t)in_cell * tx * ty + 255u) & ~UINT64_C(255);
        if (d[13] < 96u * 1024u || d[13] >= d[14] || d[14] > m->header.vip_sram_bytes ||
            ((d[13] | d[14]) & 255u) || d[14] - d[13] < need) return 0;
        const unsigned ends[3] = {INPUT_END, OUTPUT_END, INPUT2_END};
        for (unsigned i = 0; i < 3; ++i) {
            if (slot[ends[i]] == UINT32_MAX || source[slot[ends[i]]] != 8) continue;
            const uint32_t lo = nn[slot[ends[i]]].source_offset;
            const uint32_t hi = lo + (uint32_t)nn[slot[ends[i]]].referenced_bytes;
            if (d[13] < hi && lo < d[14]) return 0;
        }
    } else if (d[13] || d[14]) return 0;

    if (ext_out) {
        if (source[slot[OUTPUT]] != 2 || slot[OUTPUT_END] != UINT32_MAX ||
            (d[18] & 0x03ffffffu) || (d[19] & 0x03ffffffu) != 0x03ffffffu) return 0;
        const uint32_t out_cell = sp_cell(image->nn, OUTPUT);
        struct nbg_tensor t;
        if (!out_cell || !nbg_model_tensor(m, NBG_OUTPUT, (uint32_t)index[slot[OUTPUT]], &t) ||
            t.quantization || out_cell != (t.format == 0 ? 4u : t.format == 1 ? 2u : 0u)) return 0;
        const uint32_t out_row = d[17] & 65535u, out_plane = (d[8] >> 16) | (d[26] & 0xffff0000u);
        const uint64_t span = linear_span(image->nn, OUTPUT, 0, out_cell);
        const uint32_t start = nn[slot[OUTPUT]].source_device + nn[slot[OUTPUT]].source_offset;
        if (!span || ((start | out_row | out_plane) & (out_cell - 1u)) ||
            ((d[19] & (1u << 27)) && (out_plane & 63u))) return 0;
        nn[slot[OUTPUT]].source_bytes = t.logical_bytes;
        nn[slot[OUTPUT]].referenced_bytes = span;
    }

    if (second) {
        if (source[slot[INPUT2]] != 6 || slot[INPUT2_END] != UINT32_MAX || d[35] != 0x87ffffffu) return 0;
        const uint32_t wi = (d[1] >> 6) & 8191u, hi = d[1] >> 19;
        const uint32_t row2 = d[32] & 65535u, plane2 = (d[32] >> 16) | (d[36] & 0xffff0000u);
        const uint64_t span2 = plane_span(wi, hi, c, 4u, row2, plane2);
        const uint32_t start = nn[slot[INPUT2]].source_device + nn[slot[INPUT2]].source_offset;
        if (!span2 || ((start | row2 | plane2) & 3u) ||
            ((d[33] & 1u) && (plane2 & 63u))) return 0;
        nn[slot[INPUT2]].referenced_bytes = span2;
    } else if (d[32] || d[33] || d[35] != 0x07ffffffu || d[36]) return 0;
    return 1;
}

/* Each active core consumes one line-rounded stream. Signed filters
 * include a scale next to each bias. */
static int image_bank(struct nbg_span bank, uint32_t channels, int sign)
{
    if (bank.bytes < 64 || (word(bank.data) & 255) != 16) return 0;
    uint64_t bytes = 64 + (((sign ? 8 : 4) * channels + 63) & ~63u);
    for (unsigned core = 0; core < 8; ++core) {
        uint64_t bits = word(bank.data + 28 + 4*core);
        if (!!bits != (core < channels)) return 0;
        bytes += (bits + 511) / 512 * 64;
    }
    return bytes == bank.bytes;
}

/* A residual reads one complete rounded band written by the preceding
 * convolution. Its two live images and kernel cache must be disjoint. */
static int projection(const struct nbg_model *m, uint32_t n, const struct nbg_tensor *out,
                      uint32_t start, uint32_t end, uint32_t *zero)
{
    struct nbg_operation op;
    struct nbg_patch p[4], weights;
    struct nbg_span cmd, bank;
    /* All linked producers must request two-input capacity before Add.
     * A 32-byte command ends the previous group. */
    for (uint32_t i = n; i; --i) {
        if (!nbg_model_table(m, NBG_LOAD_STATES_TABLE, i, &cmd)) return 0;
        if (i + 1 < n && cmd.bytes != 24) break;
        if (cmd.bytes != 24 || word(cmd.data + 4) != 0x04b3e040) return 0;
    }
    if (n < 2 || out->logical_bytes > VIP_SRAM_BYTES - 96*1024 ||
        !nbg_model_operation(m, n, &op) || op.kind != 2 || op.index != n-1 ||
        op.patch_count != 6 ||
        !nbg_model_patch(m, op.first_patch + 5, &weights) || weights.kind != 1 ||
        weights.destination != 20 || weights.source != 5 || weights.source_offset ||
        !nbg_model_table(m, NBG_COEFF_TABLE, weights.index, &bank) || !bank.bytes) return 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (!nbg_model_patch(m, op.first_patch + i + 1, p+i) || p[i].kind != 1 || p[i].source != 8 ||
            p[i].destination != (uint32_t[]){24,28,84,76}[i]) return 0;
    }
    uint32_t input = p[0].source_offset, limit = p[2].source_offset;
    /* The projection itself reads an SRAM edge. A broken link here
     * would let it read a previous band's contents. */
    struct nbg_operation feeder;
    struct nbg_patch dst, stop;
    if (!nbg_model_operation(m, n-1, &feeder) || feeder.kind != 2 ||
        (feeder.patch_count != 5 && feeder.patch_count != 6) ||
        !nbg_model_patch(m, feeder.first_patch + 2, &dst) ||
        !nbg_model_patch(m, feeder.first_patch + feeder.patch_count - 2, &stop) ||
        dst.kind != 1 || dst.destination != 28 || dst.source != 8 || dst.source_offset != input ||
        stop.kind != 1 || stop.destination != 76 || stop.source != 8 || stop.source_offset != limit)
        return 0;
    if (p[1].source_offset != start || p[3].source_offset != end ||
        input < 96*1024 || start < 96*1024 || ((input | start | limit | end) & 255) ||
        end > m->header.vip_sram_bytes || limit > m->header.vip_sram_bytes ||
        input >= limit || start >= end || end - start != ((out->logical_bytes + 255u) & ~255u)) return 0;
    uint32_t d[48];
    memcpy(d, m->data + m->sections[NBG_NN].offset + op.index*192, sizeof d);
    unsigned w = out->sizes[0], h = out->sizes[1], step = 1 + (d[20] >> 30 & 1);
    unsigned sign = out->format == 3;
    if ((d[0] & 0xf8000003) != 0xe0000002 || (d[1] & 63) != (sign ? 0x2a : 0) || d[24] || d[25] ||
        (d[15] & 0x003ffc03) || (sign && ((d[22] & 255) || (d[8] & 4095) != 4)) ||
        !image_bank(bank, d[4] & 16383, sign) ||
        d[28] || memcmp(d + 40, (uint32_t[8]){0}, 32) ||
        d[13] || d[14] || d[19] || d[21] || d[31] != 15u << 11 || (d[8] & 1) ||
        (d[18] >> 26 & 7) != 4 + sign || (d[20] & ~(1u << 30)) != (limit-input)/64 ||
        (d[18] & 0x03ffffff) != (end-start)/64 || ((d[11] | d[12]) & 255) ||
        d[11] >= d[12] || d[12]-d[11] < 2560 ||
        ((d[8] & 4) && bank.bytes > d[12]-d[11]-192) ||
        (!(limit <= d[11] && d[12] <= start) && !(end <= d[11] && d[12] <= input))) return 0;
    *zero = (d[22] >> 8 & 255) ^ (sign * 128);
    return w < 8192/step && h < 8192/step && d[3] == ((h*step << 19) | (w*step << 6) | 8) &&
           (d[17] & 65535) == w && ((d[8] >> 16) | (d[26] & 0xffff0000)) == w*h &&
           (d[4] & 16383) == out->sizes[2];
}

/* Recover arithmetic fields only. Both sources, the output and every
 * packed stride must match the canonical layout. */
static int image_add(const struct nbg_model *m, const unsigned char *d, uint32_t number,
                     const struct nbg_tensor *left, const struct nbg_tensor *right,
                     struct nbg_relocation *a, struct nbg_relocation *b, struct nbg_relocation *y,
                     uint32_t end, int secondary)
{
    struct nbg_tensor out;
    uint32_t bias = right->format == 3 ? 128 : 0;
    /* a is the compact projection, b the external skip. Keep declared
     * operand order when restoring the two different arithmetic paths. */
    if (!nbg_model_tensor(m, NBG_OUTPUT, 0, &out) || (right->format != 2 && !bias) || right->quantization != 2 ||
        out.format != right->format || out.quantization != 2 || right->zero_point + bias > 255 ||
        b->source_offset != y->source_offset || right->dimensions != out.dimensions ||
        memcmp(right->sizes, out.sizes, out.dimensions * sizeof(uint32_t))) return 0;
    uint32_t zero, actual[48], expected[48];
    memcpy(actual, d, sizeof actual);
    if (left) {
        uint32_t grid[3];
        if (m->header.operation_count != 2 || left->dimensions != out.dimensions ||
            a->source_offset || y->source_offset ||
            memcmp(left->sizes, out.sizes, out.dimensions * sizeof(uint32_t)) ||
            !nbg_byte_grid(grid, out.dimensions, out.sizes)) return 0;
        memcpy(out.sizes, grid, sizeof grid);
        if (left->zero_point + bias > 255) return 0;
        zero = (uint8_t)left->zero_point;
    } else if (out.dimensions != 4 || out.sizes[3] != 1) return 0;
    uint32_t width = out.sizes[0], pitch = width*out.sizes[1];
    if (!left) {
        uint32_t rows = actual[1] >> 19, start = y->source_offset;
        if (!width || width >= 8192 || !rows || rows > out.sizes[1] || out.sizes[1] >= 8192 ||
            start % width || start > pitch - rows*width ||
            (number + 1 == m->header.operation_count) != (start + rows*width == pitch)) return 0;
        out.sizes[1] = rows;
        out.logical_bytes = width*rows*out.sizes[2];
        if (!projection(m, number-1, &out, a->source_offset, end, &zero)) return 0;
    }
    uint32_t input = secondary ? (uint8_t)right->zero_point : zero;
    uint8_t correction = secondary ? zero : (uint8_t)right->zero_point;
    uint32_t bytes = nbg_restore_add(expected, actual, out.sizes, input, out.zero_point + bias,
                                     bias != 0, correction);
    if (!bytes || m->header.vip_sram_bytes < bytes) return 0;
    if (secondary) {
        if (!nbg_link_secondary_add(expected, pitch, a->source_offset, end - a->source_offset) ||
            expected[14] > m->header.vip_sram_bytes) return 0;
    } else if (!left) {
        nbg_add_pitch(expected, pitch);
        nbg_link_primary(expected, end - a->source_offset);
    }
    if (memcmp(actual, expected, sizeof expected)) return 0;
    uint64_t span = (uint64_t)(out.sizes[2]-1)*pitch + width*out.sizes[1];
    if (y->source_offset + span > right->logical_bytes) return 0;
    a->referenced_bytes = out.logical_bytes;
    b->referenced_bytes = y->referenced_bytes = span;
    return 1;
}

/* A broadcast walks contiguous slices of both inputs. Verify the packed
 * strides and full span of each patch, even for a sub-cache-line slice. */
static int broadcast_pair(const struct nbg_model *m, const struct operation_image *image, uint32_t index,
                          const struct nbg_tensor *left, const struct nbg_tensor *right,
                          struct nbg_relocation *a, struct nbg_relocation *b, struct nbg_relocation *y,
                          int stream)
{
    struct nbg_tensor out;
    struct nbg_pointwise p;
    const unsigned char *d = image->nn;
    if (m->header.layer_count != 1 || m->header.input_count != 2 || m->header.output_count != 1 ||
        !nbg_model_tensor(m, NBG_OUTPUT, 0, &out) ||
        (stream ? left->format != 1 || left->quantization : !dynamic_fixed_point(left)) ||
        !nbg_pointwise(&p, left->dimensions, left->sizes, right->dimensions, right->sizes) ||
        p.rank != out.dimensions || memcmp(p.sizes, out.sizes, p.rank * sizeof(uint32_t))) return 0;
    int half = stream && out.format == 1 && !out.quantization;
    if (half) {
        /* Both ports retain their two-byte pitches. The half store has
         * unit input scales and selects the six-pair program just loaded. */
        uint32_t position = (6 * index) & 255;
        if (image->command_bytes != 136 || word(image->command + 4) != position ||
            word(d + 2*4) != 0xf8000000 || word(d + 15*4) != 0x30000000 ||
            word(d + 23*4) != 0xfe000000 || (word(d + 27*4) & ~(1u << 29)) != (0x15000 | position << 4) ||
            word(d + 28*4) != 0x0c000000 || word(d + 29*4) != 0x7f800000 ||
            word(d + 30*4) != 0xff800000 || word(d + 35*4) != 0x17ffffff) return 0;
    } else if (!dynamic_fixed_point(&out)) return 0;
    /* A complete tensor operation may repeat on the same buffers. A
     * sliced operation must visit each output slice exactly once. */
    if (p.count == 1) index = 0;
    else if (p.count != m->header.operation_count - 1 || index >= p.count) return 0;
    uint32_t extent = p.rows << 19 | p.cols << 6, row = p.cols * 2, plane = row * p.rows;
    uint32_t high = plane & 0xffff0000u;
    if (word(d) != 0x80100046 || word(d + 4) != (extent | (half ? 21u : stream ? 5u : 0u)) ||
        word(d + 12) != (extent | (stream ? 4u : 0u)) || (word(d + 16) & 0x3ffff) != (0x4000 | p.channels) ||
        word(d + 32) != (plane << 16 | 0x1001) || word(d + 64) != (plane << 16 | row) ||
        word(d + 68) != row || word(d + 88) != 1u << 17 || word(d + 104) != (high | high >> 16) ||
        word(d + 128) != (plane << 16 | row) || word(d + 144) != high) return 0;
    uint32_t x, z;
    nbg_pointwise_offsets(&p, index, &x, &z);
    a->referenced_bytes = b->referenced_bytes = y->referenced_bytes = p.bytes;
    return x == a->source_offset && z == b->source_offset && index * p.bytes == y->source_offset;
}

/* Rebuild the descriptor from the declared [R,K],
 * [K,C], [R,C] tensors and bind each patch to exactly its batch slice. */
static int matrix_product(const struct nbg_model *m, const unsigned char *descriptor, uint32_t index,
                          const struct nbg_tensor *left, const struct nbg_tensor *right,
                          struct nbg_relocation *a, struct nbg_relocation *b, struct nbg_relocation *y)
{
    struct nbg_tensor output;
    if (m->header.input_count != 2 || m->header.output_count != 1 ||
        !nbg_model_tensor(m, NBG_OUTPUT, 0, &output) ||
        !dynamic_fixed_point(left) || !dynamic_fixed_point(right) || !dynamic_fixed_point(&output) ||
        output.dimensions < 2) return 0;
    struct nbg_matmul_batch plan;
    if (!nbg_matmul_batch(&plan, left->dimensions, left->sizes, right->dimensions, right->sizes) ||
        plan.rank != output.dimensions || memcmp(plan.sizes, output.sizes, plan.rank * sizeof(uint32_t)) ||
        plan.count != m->header.operation_count - 1 || index >= plan.count) return 0;
    int64_t shift = nbg_matmul_shift(left->fixed_position, right->fixed_position, output.fixed_position);
    uint32_t r = plan.rows, k = left->sizes[0], c = right->sizes[0], expected[48];
    /* The layer ID after the 64-byte name selects the same activation
     * for every batch member. Check each descriptor against that ID. */
    int relu = m->header.layer_count == 1 &&
               word(m->data + m->sections[NBG_LAYER].offset + 64) == NBG_MATMUL_RELU_ID;
    uint32_t bytes = nbg_matmul_descriptor(expected, r, k, c, shift, relu);
    if (!bytes || m->header.vip_sram_bytes < bytes || memcmp(descriptor, expected, sizeof expected)) return 0;
    /* Tensor decoding already checks the complete products for overflow. */
    a->referenced_bytes = 2 * r * k;
    b->referenced_bytes = 2 * k * c;
    y->referenced_bytes = 2 * r * c;
    uint32_t x, z;
    nbg_matmul_offsets(&plan, index, k, &x, &z);
    return x == a->source_offset && z == b->source_offset && index * y->referenced_bytes == y->source_offset;
}

/* A fused projection consumes a private SRAM edge and either a packed
 * row of the pool or the input of a three-filter residual in SRAM.
 * Only this profile needs the following proof. Keep three recent writes
 * and one dense pool producer through the admission walk. LOAD takes the
 * authenticated copy of that graph (nbg_assembly.h). */
struct image_write {
    struct window ring, kernel, refill;
    uint32_t at, pixels, pitch, channels;
    int projection, depthwise, linked;
};
struct projection_rows {
    const unsigned char *first;
    struct window ring[3];
    unsigned done;
    int bank;
};
struct residual_group {
    struct projection_rows stripe;
    struct image_write recent[3], pool;
    uint32_t lanes, read, added, bank, inputs;
    struct window saved_kernel, result, resident;
    int invalid, fused, signed_ports;
};

static int apart(struct window a, struct window b)
{
    return a.hi <= b.lo || b.hi <= a.lo;
}
static int untouched(struct window a, const struct image_write *w)
{
    return w->ring.hi && apart(a, w->ring) && apart(a, w->kernel) && apart(a, w->refill);
}
static int same_edge(struct image_write a, struct image_write b)
{
    return a.at == b.at && a.ring.hi == b.ring.hi && a.ring.lo == b.ring.lo && a.pixels == b.pixels &&
           a.pitch == b.pitch && a.channels == b.channels;
}

/* ring() has normalized each end relocation to a complete allocation.
 * The moving pointer need not be aligned and the image can wrap once. */
static struct window window_of(const struct nbg_relocation *nn, uint32_t end)
{
    if (end == UINT32_MAX) return (struct window){0};
    uint32_t lo = nn[end].source_offset;
    return (struct window){lo, lo + nn[end].referenced_bytes};
}

/* Double-buffer one whole tile per lane, with the simulator minimum
 * of three cache lines per lane. */
static unsigned transpose_bytes(const uint32_t *d, unsigned lanes)
{
    unsigned tx = (d[4] >> 18 & 127) | ((d[28] >> 31) << 7), ty = d[4] >> 25;
    unsigned lines = 2 * ((tx * ty + 63) / 64);
    return 64 * lanes * (lines < 3 ? 3 : lines);
}

static int image_windows(const struct nbg_model *m, const struct window *live, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        struct window a = live[i];
        if (!a.lo && !a.hi) continue;
        if (a.lo < 96 * 1024 || a.lo >= a.hi || a.hi > m->header.vip_sram_bytes || ((a.lo | a.hi) & 255)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!apart(a, live[j])) return 0;
    }
    return 1;
}

static int projection_quantization(const uint32_t *d)
{
    return !(d[23] & 3) && nbg_add_right(d) >= 0x00800000 && nbg_add_right(d) < 0x7f800000 &&
           d[29] < 0x7f800000 &&
           d[30] >= 0x80000000 && d[30] < 0xff800000 &&
           (d[36] & 255) == ((d[21] >> 26) | ((d[27] >> 26 & 3) << 6)) &&
           (d[36] & 65535) < 31u << 9;
}

/* Rebuild the byte Add from its arithmetic and shape. Either both
 * secondary and output are planar pool images, or both use SRAM. */
static int internal_add(const struct nbg_model *m, const unsigned char *descriptor, struct nbg_relocation *nn,
                        const uint32_t *slot, const uint32_t *source)
{
    uint32_t d[48], expected[48];
    memcpy(d, descriptor, sizeof d);
    uint32_t size[] = {d[1] >> 6 & 8191, d[1] >> 19, d[4] & 16383};
    if (!nbg_add_descriptor(expected, size, d[22] & 255, d[22] >> 8 & 255,
                            nbg_add_left(d), nbg_add_right(d), d[36] & 65535, d[29], d[30], 0, 0)) return 0;
    unsigned index[] = {slot[INPUT], slot[INPUT2], slot[OUTPUT]};
    int local = source[index[1]] == 8;
    uint64_t bytes = (uint64_t)size[0] * size[1] * size[2];
    struct window live[] = {window_of(nn, slot[INPUT2_END]), window_of(nn, slot[OUTPUT_END]), {d[13], d[14]}};
    if (!image_windows(m, live, 3) || slot[INPUT_END] != UINT32_MAX) return 0;
    if (local) {
        if (bytes > live[0].hi - live[0].lo || bytes > live[1].hi - live[1].lo ||
            d[14] - d[13] != expected[14] - expected[13]) return 0;
        expected[13] = d[13];
        expected[14] = d[14];
        expected[18] |= (live[1].hi - live[1].lo) / 64;
        expected[19] = 0;
        expected[33] = (live[0].hi - live[0].lo) / 32;
        expected[35] = 0x04000000;
    } else {
        if (live[0].hi || live[1].hi) return 0;
        expected[31] |= 0x6000;
    }
    if (memcmp(d, expected, sizeof d)) return 0;
    struct window pool[3];
    for (unsigned i = 0; i < 3; ++i) {
        struct nbg_relocation *r = &nn[index[i]];
        if (i && local) {
            if (source[index[i]] != 8 || r->source_offset != live[i-1].lo) return 0;
            r->referenced_bytes = bytes;
        } else {
            uint64_t padded = (bytes + 63) & ~UINT64_C(63);
            if (source[index[i]] != 3 || (r->source_offset & 63) || r->source_offset + padded > r->source_bytes) return 0;
            r->referenced_bytes = padded;
            pool[i] = (struct window){r->source_offset, r->source_offset + padded};
            for (unsigned j = 0; j < i; ++j)
                if (!apart(pool[i], pool[j])) return 0;
        }
    }
    return 1;
}

/* In a branched image graph each pointwise projection can load its own
 * bank and consume complete images. Bound these operands locally. The
 * striped path must also prove cross-launch reuse. */
static int internal_projection(struct projection_rows *s, const struct nbg_model *m, const unsigned char *descriptor,
                               struct nbg_relocation *nn, const uint32_t *slot, const uint32_t *source, int bank)
{
    uint32_t d[48];
    memcpy(d, descriptor, sizeof d);
    unsigned w = d[1] >> 6 & 8191, h = d[1] >> 19;
    unsigned ci = d[0] >> 6 & 16383, co = d[4] & 16383, scaled = d[18] >> 26 & 1;
    int external = source[slot[INPUT]] == 3;
    int store = source[slot[OUTPUT]] == 3;
    int stripe = d[28] == 0x1c, reuse = stripe && (d[22] & 0x10000);
    if (stripe && (h != 1 || d[24] || d[25] || d[26] || d[36] >> 16 || d[19] || d[27] >> 31 || d[33] >> 26 || d[35] != 0x04000000)) return 0;
    struct window pack = {d[24] & ~15u, d[25] & ~15u};
    /* A packed input can feed the transpose scratch. The high bits
     * of its lane word name the scratch base, checked in live below. */
    d[24] &= 255;
    /* In scaled projections the high bit of the second multiplier
     * occupies bit 31 of word 27. Check it before the common controls. */
    if (!projection_quantization(d)) return 0;
    if (scaled) d[27] &= 0x7fffffff;
    if (d[31] != 0x1000 && !(scaled && external && d[31] == (store ? 0x6000u : 0x4000u))) return 0;
    if (!nbg_image_byte_controls(d, 1, 0, scaled, 0) || (d[0] & 0xf800003f) != 0xe0000006 ||
        !(d[0] >> 20 & 127) || !ci || co < 8 || (d[1] & 63) != scaled * 2 || (d[2] & 0x03ffffff) ||
        d[3] != ((d[1] & ~63u) | 8) || (d[4] & 0xc000) != 0x4000 || (d[15] & 0x003ffc03) ||
        (d[19] & 0x03ffffff) != (store ? 0x03ffffffu : 0u) ||
        (d[21] & 0x03ffffff) != (external ? 0x03ffffffu : 0u) ||
        d[20] >> 30 || (d[22] & (stripe ? 0x20000 : 0x30000)) || (!stripe && d[28]) || d[40] != 0x80000000 ||
        (d[8] & 4095) != (reuse ? 0u : 4u + external) || external != !!d[14] || (d[16] & 65535) != w ||
        (d[17] & 65535) != w || (d[32] & 65535) != w) return 0;

    struct nbg_span filters;
    if (nn[slot[WEIGHTS]].source_offset || !nbg_model_table(m, NBG_COEFF_TABLE, bank, &filters) ||
        !image_bank(filters, co, scaled) || word(filters.data) != 16 ||
        (uint64_t)d[11] + filters.bytes + 192 > d[12]) return 0;
    nn[slot[WEIGHTS]].referenced_bytes = filters.bytes;
    struct window live[] = {{d[11], d[12]}, {d[13], d[14]}, pack, window_of(nn, slot[INPUT_END]),
                            window_of(nn, slot[INPUT2_END]), window_of(nn, slot[OUTPUT_END])};
    if (!image_windows(m, live, 6)) return 0;
    unsigned lanes[] = {1 + (d[24] & 15), 1 + (d[33] >> 27 & 15), 1 + (d[25] & 15)};
    unsigned pitch[] = {(d[16] >> 16) | (d[26] << 16), (d[32] >> 16) | (d[36] & 0xffff0000),
                        (d[8] >> 16) | (d[26] & 0xffff0000)};
    unsigned index[] = {slot[INPUT], slot[INPUT2], slot[OUTPUT]};
    /* The low bit of the secondary ring size doubles as a line-alignment flag. */
    unsigned aligned[] = {d[19] >> 26 & 1, d[33] & 1, d[19] >> 27 & 1};
    /* Cache one complete input tile, including the last padded group. */
    unsigned tile = (d[4] >> 18 & 127) * (d[4] >> 25);
    if (external && tile * ((ci + lanes[0] - 1) / lanes[0] * lanes[0]) > d[14] - d[13]) return 0;
    /* A striped projection consumes one row per launch. Both input
     * pointers advance modulo their rings. The result accumulates
     * without wrapping. End relocations already span each allocation. */
    if (stripe) {
        for (unsigned i = 0; i < 3; ++i) {
            unsigned size = live[3+i].hi - live[3+i].lo;
            if (source[index[i]] != 8 || lanes[i] != 1 || !pitch[i] || pitch[i] % w ||
                size != pitch[i] * (i ? co : ci) ||
                (s && nn[index[i]].source_offset != live[3+i].lo + s->done % size)) return 0;
        }
        if (!s) return 1; /* LOAD uses the admitted graph. */
        if (reuse != !!s->done) return 0;
        if (!reuse) {
            s->first = descriptor;
            s->bank = bank;
            memcpy(s->ring, live + 3, sizeof s->ring);
        } else {
            d[8] |= 4;
            d[22] &= ~(1u << 16);
            if (s->bank != bank || memcmp(s->ring, live + 3, sizeof s->ring) ||
                memcmp(d, s->first, sizeof d)) return 0;
        }
        s->done += w;
        if (s->done == pitch[2]) s->done = 0;
        return 1;
    }
    if ((lanes[2] > 1) != !!pack.hi) return 0;
    if (lanes[2] > 1 && pack.hi - pack.lo < transpose_bytes(d, lanes[2])) return 0;
    struct window pool[3] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        struct nbg_relocation *r = &nn[index[i]];
        unsigned l = lanes[i], c = i ? co : ci;
        if (pitch[i] != w * h * l || (aligned[i] && (source[index[i]] != 3 || (pitch[i] & 63)))) return 0;
        uint64_t bytes = (uint64_t)((c + l - 1) / l) * pitch[i];
        struct window ring = live[3 + i];
        if (source[index[i]] == 8) {
            if (l != 1 || r->source_offset != ring.lo || bytes > ring.hi - ring.lo ||
                (i == 1 && (d[33] >> 26 || d[35] != 0x04000000))) return 0;
        } else {
            /* Include padding in the final group and its last cache line. */
            bytes = (bytes + 63) & ~UINT64_C(63);
            if (source[index[i]] != 3 || ring.hi || (l != 1 && l != 9 && l != 16) ||
                (r->source_offset & 63) || r->source_offset + bytes > r->source_bytes) return 0;
            pool[i] = (struct window){r->source_offset, r->source_offset + bytes};
            for (unsigned j = 0; j < i; ++j)
                if (!apart(pool[i], pool[j])) return 0;
        }
        r->referenced_bytes = bytes;
    }
    return 1;
}

/* A 2x2 shuffle maps four adjacent output channels to one plane
 * with twice the width and height, preserving the total byte count. */
static int depth_to_space(const struct nbg_model *m, const unsigned char *descriptor,
                          struct nbg_relocation *nn, const uint32_t *slot, const uint32_t *source, int bank)
{
    if (slot[INPUT] == UINT32_MAX || slot[OUTPUT] == UINT32_MAX || slot[INPUT2_END] != UINT32_MAX ||
        source[slot[INPUT]] != 3 || slot[INPUT_END] != UINT32_MAX) return 0;
    uint32_t d[48];
    memcpy(d, descriptor, sizeof d);
    unsigned w = d[1] >> 6 & 8191, h = d[1] >> 19, pixels = w * h;
    unsigned ci = d[0] >> 6 & 16383, co = d[4] & 16383, lanes = 1 + (d[24] & 15);
    struct window pack = {d[24] & ~15u, d[25] & ~15u};
    /* The output lane field holds sx-1 and the extension holds sy-1.
     * Check these before applying the ordinary byte controls to the
     * remaining fields, including the unused secondary operand. */
    if (d[28] != (1u << 29) || d[36] != (1u << 14) || (d[25] & 255) != 1 ||
        (lanes != 1 && lanes != 16) || !ci || ci % lanes || co < 8 || co % 4) return 0;
    d[28] = d[36] = 0;
    d[24] &= 255;
    d[25] &= ~15u;
    if (!nbg_image_byte_controls(d, 0, 1, 0, 0) || (d[0] & 0xf800003f) != 0xe000000a ||
        !(d[0] >> 20 & 127) || (d[1] & 63) || (d[2] & 0x03ffffff) || d[3] != (d[1] | 8) ||
        (d[4] & 0xc000) != 0x4000 || (d[8] & 4095) != 5 || (d[15] & 0x003ffc03) ||
        (d[16] & 65535) != w || (d[17] & 65535) != w || d[20] || d[21] != 0x03ffffff ||
        (d[22] & 0x30000) || d[29] != 0x7f800000 || d[30] != 0xff800000 ||
        ((d[16] >> 16) | (d[26] << 16)) != pixels * lanes ||
        ((d[8] >> 16) | (d[26] & 0xffff0000)) != pixels * 4) return 0;

    struct window ring = window_of(nn, slot[OUTPUT_END]);
    struct window live[] = {{d[11], d[12]}, {d[13], d[14]}, pack, ring};
    struct nbg_span filters;
    if (!image_windows(m, live, 4) || pack.hi - pack.lo < transpose_bytes(d, 2) ||
        nn[slot[WEIGHTS]].source_offset || !nbg_model_table(m, NBG_COEFF_TABLE, bank, &filters) ||
        !image_bank(filters, co, 0) || (uint64_t)d[11] + filters.bytes + 192 > d[12]) return 0;
    nn[slot[WEIGHTS]].referenced_bytes = filters.bytes;
    struct nbg_relocation *x = &nn[slot[INPUT]], *y = &nn[slot[OUTPUT]];
    x->referenced_bytes = ((uint64_t)pixels * ci + 63) & ~UINT64_C(63);
    y->referenced_bytes = (uint64_t)pixels * co;
    if ((x->source_offset & 63) || x->referenced_bytes > d[14] - d[13]) return 0;
    if (source[slot[OUTPUT]] == 8)
        return y->source_offset == ring.lo && y->referenced_bytes == ring.hi - ring.lo && !d[19];
    y->referenced_bytes = (y->referenced_bytes + 63) & ~UINT64_C(63);
    return source[slot[OUTPUT]] == 3 && !ring.hi && !(y->source_offset & 63) &&
           d[19] == (0x03ffffffu | (((4 * pixels) % 64 == 0) << 27)) &&
           (x->source_offset + x->referenced_bytes <= y->source_offset ||
            y->source_offset + y->referenced_bytes <= x->source_offset);
}

static int image_step(struct residual_group *g, const struct operation_image *op, const struct nbg_relocation *nn,
                      const uint32_t *slot, const uint32_t *source, int32_t bank, const struct nbg_model *m,
                      const struct nbg_assembly_layout *plan, int fused, uint32_t number)
{
    int last = number == plan->nn_operations;
    /* All launches in this profile reserve two-input capacity. */
    if (slot[INPUT] == UINT32_MAX || slot[OUTPUT] == UINT32_MAX || op->command_bytes != (last ? 32u : 24u) ||
        word(op->command + 4) != (fused ? 0x04b3f040u : 0x04b3e040u))
        return 0;
    uint32_t d[48];
    memcpy(d, op->nn, sizeof d);
    unsigned w = (d[3] >> 6) & 8191, h = d[3] >> 19, step = 1 + (d[20] >> 30 & 1);
    unsigned wi = d[1] >> 6 & 8191, hi = d[1] >> 19;
    unsigned ci = d[0] >> 6 & 16383, co = d[4] & 16383;
    int depthwise = d[22] >> 17 & 1, reuse = d[22] >> 16 & 1;
    if (depthwise && ci != 1) return 0;
    if (depthwise) ci = co;
    /* The SDK converts signed ports at the boundaries. Internal images
     * are unsigned. Signed kernels carry a scale with each bias. */
    if (number == 1) {
        struct nbg_tensor t;
        if (!nbg_model_tensor(m, NBG_INPUT, 0, &t)) return 0;
        g->signed_ports = t.format == 3;
    }
    unsigned scaled = g->signed_ports && (d[18] & (1u << 26));
    unsigned types = scaled << 1;
    if (g->signed_ports && number == 1) types |= 8;
    if (g->signed_ports && last) types |= 32;
    int reduction = g->signed_ports && last && w == 1 && h == 1;
    if (reduction && (wi != (d[0] >> 2 & 15) || hi != (d[8] >> 12 & 15) ||
                      (d[2] & 63) || depthwise || step != 1)) return 0;
    if (!nbg_image_byte_controls(d, fused, 0, scaled, reduction) || (d[0] & 0xf8000003) != 0xe0000002 ||
        (d[1] & 63) != types || (d[3] & 63) != 8 ||
        !(d[0] >> 20 & 127) || (d[2] & 0x02ffffc0) || (d[4] & 0xc000) != 0x4000 || (d[15] & 0x003ffc03) || !wi || !hi ||
        !ci || !co || w % step || h % step || (d[16] & 65535) != wi || (d[17] & 65535) != w / step ||
        (!fused && (d[29] != 0x7f800000 || d[30] != 0xff800000 || slot[INPUT2_END] != UINT32_MAX)))
        return 0;
    /* One line-rounded stream per core between header and biases. For
     * resident banks retain the SDK three-line cache allowance. */
    const struct nbg_relocation *coeff = &nn[slot[WEIGHTS]];
    struct nbg_span filters;
    if (coeff->source_offset || !nbg_model_table(m, NBG_COEFF_TABLE, bank, &filters) ||
        co < 8 || !image_bank(filters, co, scaled) ||
        ((d[8] & 8) == 0 && (uint64_t)d[11] + filters.bytes + 192 > d[12]))
        return 0;
    struct image_write x = {
        .ring = window_of(nn, slot[INPUT_END]), .at = nn[slot[INPUT]].source_offset,
        .pixels = wi * hi, .pitch = (d[16] >> 16) | (d[26] << 16), .channels = ci};
    struct image_write y = {
        .ring = window_of(nn, slot[OUTPUT_END]), .at = nn[slot[OUTPUT]].source_offset,
        .pixels = w / step * (h / step), .pitch = (d[8] >> 16) | (d[26] & 0xffff0000), .channels = co,
        .kernel = {d[11], d[12]}, .refill = {d[13], d[14]}};
    y.depthwise = depthwise && (d[0] & 63) == 14 && step == 1;
    y.projection = (d[0] & 63) == 6 && !depthwise && (fused || !reuse) && !(d[2] & 0x03ffffff) && word(filters.data) == 16 &&
                   step == 1 && wi == w && hi == h && !d[13] && !d[14] && !(d[8] & 8);
    struct window skip = window_of(nn, slot[INPUT2_END]);
    /* The two packed lane words also delimit the output transpose scratch. */
    struct window pack = {d[24] & ~15u, d[25] & ~15u};
    struct window live[] = {x.ring, y.ring, y.kernel, y.refill, skip, pack};
    if (!image_windows(m, live, 6)) return 0;
    unsigned in = source[slot[INPUT]], out = source[slot[OUTPUT]];
    unsigned il = (d[24] & 15) + 1, ol = (d[25] & 15) + 1;
    y.linked = in == 8 && same_edge(x, g->recent[0]);
    if (!y.kernel.hi || (in == 1) != (number == 1) || (out == 2) != last || (ol > 1) != !!pack.hi || (il > 1 && ol > 1))
        return 0;
    /* Only external inputs refill. Bit 2 loads a resident filter, bit 3
     * selects a streaming filter. A fused projection always uses a resident bank. */
    unsigned cache = d[8] & 4095;
    uint32_t end_word = out == 3 ? 0x0bffffffu : out == 2 ? 0x03ffffffu : (uint32_t)(in != 8) << 26;
    if ((in != 8) != !!y.refill.hi || d[19] != end_word ||
        (d[21] & 0x03ffffff) != (in == 8 ? 0u : 0x03ffffffu)) return 0;
    if (reduction) {
        /* A full-image filter can reshape the preceding dense result,
         * but must consume the same contiguous bytes in the same ring. */
        const struct image_write *prev = g->recent;
        if (in != 8 || reuse || x.at != prev->at || x.ring.lo != prev->ring.lo || x.ring.hi != prev->ring.hi ||
            x.pitch != x.pixels || prev->pitch != prev->pixels ||
            (uint64_t)ci * x.pitch != (uint64_t)prev->channels * prev->pitch) return 0;
    }
    if (cache & 8) {
        /* Bits 11:6 are the partial-cache pattern. The mode and unit
         * are in bits 5:0. The cache window is checked separately. */
        if (fused || in != 8 || out == 3 || depthwise || reuse || (!reduction && (d[0] & 63) != 6) ||
            (cache & 63) != 8 || !(cache >> 6)) return 0;
        if (g->signed_ports) {
            unsigned size = d[12] - d[11];
            if (size < 2560 || filters.bytes <= size) return 0;
        } else if (cache != (last ? 0xa08u : 0xc8u)) return 0;
    } else if (cache != (unsigned)(in != 8) + (reuse ? 0 : 4)) return 0;
    /* A packed producer and its two reads can use different spatial
     * reshapes. Compare strides and track coverage in bytes per group. */
    if (in == 8) {
        if (il != 1 || x.pitch < x.pixels || (uint64_t)(ci - 1) * x.pitch + x.pixels > x.ring.hi - x.ring.lo) return 0;
    } else if (in == 3) {
        if (x.ring.hi || il != g->lanes || ci != g->pool.channels || x.pitch != g->pool.pitch ||
            x.at != g->pool.at + g->read || il * x.pixels > x.pitch - g->read)
            return 0;
        g->read += il * x.pixels;
    } else if (in != 1 || x.ring.hi || x.at || il != (g->signed_ports ? 1 : ci) || x.pitch != il * x.pixels ||
               (uint64_t)ci * x.pixels != plan->buffers[NBG_ALLOC_INPUT].payload_bytes)
        return 0;
    if (out == 8) {
        if (ol != 1 || y.pitch < y.pixels || (uint64_t)(co - 1) * y.pitch + y.pixels > y.ring.hi - y.ring.lo) return 0;
    } else if (out == 3) {
        uint64_t end = y.at + (uint64_t)((co + ol - 1) / ol) * y.pitch;
        if (y.ring.hi || (y.at & 63) || y.pitch != ol * y.pixels ||
            ((end + 63) & ~UINT64_C(63)) > nn[slot[OUTPUT]].source_bytes || g->read != g->pool.pitch || g->added ||
            !y.linked || (ol != 9 && ol != 16) || step != 1 || pack.hi - pack.lo < transpose_bytes(d, ol) || reuse)
            return 0;
        g->pool = y;
        g->lanes = ol;
        g->read = 0;
    } else if (out != 2 || !last || y.ring.hi || y.at || ol != 1 || y.pitch != y.pixels ||
               (uint64_t)co * y.pitch != plan->buffers[NBG_ALLOC_OUTPUT].payload_bytes)
        return 0;

    /* The first row loads its filters. No intervening output, refill
     * or filter load may overwrite them or the accumulated rows. */
    struct image_write *p = g->recent;
    if (g->added && g->added < g->pool.pitch &&
        (skip.hi || (!fused && (!untouched(g->saved_kernel, &y) || !untouched(g->result, &y)))))
        return 0;
    if (fused) {
        const struct nbg_relocation *b = &nn[slot[INPUT2]];
        unsigned pitch = (d[32] >> 16) | (d[36] & 0xffff0000);
        int packed = source[slot[INPUT2]] == 3;
        if (in != 8 || out != 8 || !y.projection || x.pitch != x.pixels || d[26] || d[40] != 0x80000000 ||
            reuse != (packed && g->added) || (d[31] & ~0x1000u) || (d[32] & 65535) != w ||
            d[28] != (packed ? 0x1cu : 0u) || !projection_quantization(d)) return 0;
        /* A packed expansion can be interleaved after the primary. */
        if (d[31]) {
            if (!p[0].depthwise || !y.linked) return 0;
        } else if (!packed || !p[1].depthwise || !same_edge(x, p[1]) || !untouched(x.ring, p)) return 0;
        if (packed) {
            unsigned lanes = g->lanes;
            if (!g->pool.projection || lanes != 9 || d[33] != (1u | ((lanes - 1) << 27)) || d[35] != 0x07ffffff ||
                skip.hi || h != 1 || co != g->pool.channels || pitch != g->pool.pitch || pitch != lanes * y.pitch ||
                b->source_offset != g->pool.at + g->added || lanes * w > pitch - g->added ||
                y.at != y.ring.lo + g->added / lanes || (uint64_t)co * y.pitch > y.ring.hi - y.ring.lo)
                return 0;
            if (!g->added) {
                g->inputs = ci; g->bank = bank;
                g->saved_kernel = y.kernel; g->result = y.ring;
            } else if (g->inputs != ci || g->bank != (uint32_t)bank || g->saved_kernel.lo != d[11] ||
                       g->saved_kernel.hi != d[12] || g->result.lo != y.ring.lo || g->result.hi != y.ring.hi)
                return 0;
            g->added += lanes * w;
        } else {
            if (source[slot[INPUT2]] != 8) return 0;
            struct image_write z = {
                .ring = skip, .at = b->source_offset, .pixels = y.pixels, .pitch = pitch, .channels = co};
            /* The skip was produced before expansion and depthwise.
             * Neither of those operations may have overwritten it. */
            if (d[33] >> 26 || (d[33] & 1) || d[35] != 0x04000000 || pitch != y.pixels || y.pitch != pitch ||
                y.at != y.ring.lo || z.at != skip.lo || !p[2].projection || !same_edge(z, p[2]) ||
                !p[0].linked || !p[1].linked || !untouched(skip, p) || !untouched(skip, p + 1))
                return 0;
        }
    }
    p[2] = p[1]; p[1] = p[0]; p[0] = y;
    return !last || (g->read == g->pool.pitch && (!g->added || g->added == g->pool.pitch));
}

/* A max reduction has no filter record. Bound each linear transfer
 * independently. SDK strips can read and write circular images with
 * larger parent pitches, whose actual windows are checked by ring(). */
static int max_transfers(const unsigned char *bytes, const struct nbg_assembly_layout *plan,
                         struct nbg_relocation *nn, const uint32_t *slot,
                         const uint32_t *source, const int32_t *index)
{
    uint32_t d[48];
    memcpy(d, bytes, sizeof d);
    uint32_t x = slot[INPUT], y = slot[OUTPUT];
    if (x == UINT32_MAX || y == UINT32_MAX) return 0;
    if (slot[INPUT_END] != UINT32_MAX && slot[OUTPUT_END] != UINT32_MAX) return 1;
    uint32_t w = d[1] >> 6 & 8191, h = d[1] >> 19, c = d[4] & 16383;
    uint32_t u = d[3] >> 6 & 8191, v = d[3] >> 19;
    if ((d[3] & 55) || !c || !u || u > w || !v || v > h) return 0;
    uint32_t k = 2 + (d[0] >> 29 & 1), step = 1 + (d[31] >> 2 & 1);
    u += (d[31] >> 3 & 3) + (d[31] >> 7 & 3);
    v += (d[31] >> 5 & 3) + (d[31] >> 9 & 3);
    if (u < k || v < k) return 0;
    for (unsigned out = 0; out < 2; ++out) {
        uint32_t i = out ? y : x;
        if (slot[out ? OUTPUT_END : INPUT_END] != UINT32_MAX) continue;
        uint32_t width = out ? 1 + (u-k)/step : w, rows = out ? 1 + (v-k)/step : h;
        uint32_t row = d[out ? 17 : 16] & 65535;
        uint32_t pitch = out ? (d[8] >> 16) | (d[26] & 0xffff0000) : (d[16] >> 16) | (d[26] << 16);
        uint32_t last = (rows - 1)*row + width;
        if (row < width || pitch < last) return 0;
        if (source[i] == 1 || source[i] == 2) {
            unsigned id = NBG_ALLOC_INPUT + index[i] + (source[i] == 2 ? plan->inputs : 0);
            nn[i].source_bytes = plan->buffers[id].payload_bytes;
        }
        nn[i].referenced_bytes = (uint64_t)(c-1)*pitch + last;
    }
    if (source[x] != source[y] || index[x] != index[y] ||
        slot[INPUT_END] != UINT32_MAX || slot[OUTPUT_END] != UINT32_MAX) return 1;
    return nn[x].source_offset + nn[x].referenced_bytes <= nn[y].source_offset ||
           nn[y].source_offset + nn[y].referenced_bytes <= nn[x].source_offset;
}

/* An external UINT8 filter writing signed 16-bit output (type 4 with word 15
 * bit 21) doubles output element width. Bound input/output byte spans, pitches,
 * alignment, coefficients and SRAM caches via plane_span, image_bank and nbg_image_filter. */
static int mixed_image(const struct nbg_model *m, const unsigned char *bytes,
                       struct nbg_relocation *nn, const uint32_t *slot,
                       const uint32_t *source, const int32_t *index, int second,
                       struct residual_group *group)
{
    if (m->header.version != NBG_MODEL_DIRECTORY_VERSION || second ||
        slot[WEIGHTS] == UINT32_MAX || slot[INPUT] == UINT32_MAX || slot[OUTPUT] == UINT32_MAX ||
        slot[INPUT_END] != UINT32_MAX || slot[OUTPUT_END] != UINT32_MAX ||
        source[slot[INPUT]] != 1)
        return 0;
    struct nbg_tensor x;
    struct nbg_span bank;
    if (!nbg_model_tensor(m, NBG_INPUT, (uint32_t)index[slot[INPUT]], &x) ||
        x.format != 2 || x.quantization != 2 ||
        nn[slot[WEIGHTS]].source_offset ||
        !nbg_model_table(m, NBG_COEFF_TABLE, (uint32_t)index[slot[WEIGHTS]], &bank))
        return 0;
    uint32_t d[48];
    memcpy(d, bytes, sizeof d);
    uint32_t wi = (d[1] >> 6) & 8191, hi = d[1] >> 19, inputs = (d[0] >> 6) & 16383;
    uint32_t w_span = (d[3] >> 6) & 8191, h_span = d[3] >> 19, co = d[4] & 16383;
    uint32_t step = 1 + ((d[20] >> 30) & 1);
    int depthwise = (d[22] >> 17) & 1;
    if (!nbg_image_filter(d, 0) || (d[0] & 0xf8000003u) != 0xe0000002u || !(d[0] >> 20 & 127) ||
        (d[1] & 63) || (d[3] & 63) != 8 || (d[4] & 0xc000u) != 0x4000u ||
        (d[15] & 0x003ffc03u) != (1u << 21) || d[24] || d[25] ||
        /* Linear planes only, without a ring, packed channels or cached weights. */
        (d[19] & 0x03ffffffu) != 0x03ffffffu || d[21] != 0x03ffffffu ||
        (d[22] & (1u << 16)) || d[27] != (0x15000u | (uint32_t)depthwise << 21) ||
        d[28] || d[31] ||
        (depthwise && inputs != 1) || (w_span % step) || (h_span % step) ||
        !image_bank(bank, co, 0))
        return 0;
    uint32_t in_row = d[16] & 65535u, in_plane = (d[16] >> 16) | (d[26] << 16);
    uint32_t out_row = d[17] & 65535u, out_plane = (d[8] >> 16) | (d[26] & 0xffff0000u);
    uint64_t in_span = plane_span(wi, hi, depthwise ? co : inputs, 1, in_row, in_plane);
    uint64_t out_span = plane_span(w_span / step, h_span / step, co, 2, out_row, out_plane);
    uint32_t cache = d[8] & 4095u;
    if (!in_span || !out_span || ((nn[slot[OUTPUT]].source_offset | out_row | out_plane) & 1u) ||
        ((d[19] & (1u << 26)) && ((in_plane | nn[slot[INPUT]].source_offset) & 63u)) ||
        ((d[19] & (1u << 27)) && ((out_plane | nn[slot[OUTPUT]].source_offset) & 63u)) ||
        (cache != 5u && cache != 1u) ||
        d[13] < 96 * 1024 || d[13] >= d[14] || d[14] > d[11] || d[11] >= d[12] ||
        d[12] > m->header.vip_sram_bytes || ((d[11] | d[12] | d[13] | d[14]) & 255u) ||
        d[12] - d[11] < 2560u || ((cache & 4u) && (uint64_t)d[11] + bank.bytes + 192 > d[12]))
        return 0;
    nn[slot[WEIGHTS]].referenced_bytes = bank.bytes;
    nn[slot[INPUT]].source_bytes = x.logical_bytes;
    nn[slot[INPUT]].referenced_bytes = in_span;
    struct nbg_relocation *out = &nn[slot[OUTPUT]];
    if (source[slot[OUTPUT]] == 8) {
        /* Contiguous halfwords above both caches, with no ring wrap. */
        uint64_t end = out->source_offset + out_span;
        if (out_row != 2 * (w_span / step) || out_plane != out_row * (h_span / step) ||
            (out->source_offset & 255) || out->source_offset < d[12] || end > m->header.vip_sram_bytes) return 0;
        if (group) group->resident = (struct window){out->source_offset, (uint32_t)end};
    } else {
        struct nbg_tensor y;
        if (source[slot[OUTPUT]] != 2 || !nbg_model_tensor(m, NBG_OUTPUT, (uint32_t)index[slot[OUTPUT]], &y) ||
            y.format != 5 || y.quantization != 2) return 0;
        out->source_bytes = y.logical_bytes;
    }
    out->referenced_bytes = out_span;
    return 1;
}

/* Interleaved RGB byte graph input on an NN filter: input type (word 1 bits
 * 3:2, independent of weight/output signedness), single-group [3, W, H, 1]
 * layout, pixel row stride, group byte pitch, alignment, byte span and
 * bounded disjoint SRAM windows (including output-transpose scratch). */
static int rgb_input(const struct nbg_model *m, const unsigned char *bytes,
                     const struct nbg_tensor *t, struct nbg_relocation *nn,
                     const uint32_t *slot, const uint32_t *source)
{
    uint32_t d[48];
    memcpy(d, bytes, sizeof d);
    uint32_t d24 = d[24], d25 = d[25];
    uint32_t il = (d24 & 15u) + 1u, ol = (d25 & 15u) + 1u;
    uint32_t shape = d[1], width = (shape >> 6) & 8191u, height = shape >> 19;
    uint32_t wt_type = shape & 3u, in_type = (shape >> 2) & 3u, out_type = (shape >> 4) & 3u;
    uint32_t inputs = (d[0] >> 6) & 16383u, depthwise = (d[22] >> 17) & 1u;
    uint32_t in_row = d[16] & 65535u;
    uint32_t in_plane = (d[16] >> 16) | ((d[26] & 65535u) << 16);
    struct nbg_relocation *x = &nn[slot[INPUT]];
    if (m->header.version != NBG_MODEL_DIRECTORY_VERSION || slot[WEIGHTS] == UINT32_MAX ||
        slot[INPUT_END] != UINT32_MAX || t->quantization != 2 ||
        (t->format != 2 && t->format != 3) ||
        in_type != (t->format == 3 ? 2u : 0u) || (wt_type && wt_type != 2u) ||
        (out_type && out_type != 2u) || (d[15] & (1u << 20)) ||
        il != 3u || (d24 & 0xf0u) || (d25 & 0xf0u) ||
        t->dimensions != 4 || t->sizes[0] != 3u || t->sizes[1] != in_row || t->sizes[3] != 1u ||
        !width || !height || in_row < width ||
        (depthwise ? inputs != 1u || (d[4] & 16383u) != 3u : inputs != 3u) ||
        x->source_offset % 3u || ((x->source_offset / 3u) % in_row) + width > in_row)
        return 0;
    uint64_t tile_bytes = ((uint64_t)(height - 1u) * in_row + width) * 3u;
    if (tile_bytes > in_plane || in_plane > t->logical_bytes ||
        ((d[19] & (1u << 26)) && ((in_plane | x->source_offset) & 63u)))
        return 0;
    struct window pack = {d24 & ~15u, d25 & ~15u}, out_ring = {0}, in2_ring = {0};
    if (ol == 1u) {
        if (pack.lo || d25) return 0;
    } else {
        uint32_t tx = (d[4] >> 18 & 127u) | ((d[28] >> 31) << 7), ty = d[4] >> 25;
        if (!pack.hi || !tx || tx > (d[3] >> 6 & 8191u) || !ty || ty > (d[3] >> 19) ||
            pack.lo >= pack.hi || (uint64_t)(pack.hi - pack.lo) < transpose_bytes(d, ol))
            return 0;
    }
    if (slot[OUTPUT] != UINT32_MAX && source[slot[OUTPUT]] == 8) {
        if (slot[OUTPUT_END] == UINT32_MAX || source[slot[OUTPUT_END]] != 8) return 0;
        uint64_t rsize = (uint64_t)(d[18] & 0x03ffffffu) << 6;
        uint32_t rlim = nn[slot[OUTPUT_END]].source_offset;
        if (!rsize || rsize > rlim) return 0;
        out_ring = (struct window){(uint32_t)(rlim - rsize), rlim};
    }
    if (slot[INPUT2] != UINT32_MAX && source[slot[INPUT2]] == 8) {
        if (slot[INPUT2_END] == UINT32_MAX || source[slot[INPUT2_END]] != 8) return 0;
        in2_ring = window_of(nn, slot[INPUT2_END]);
    }
    struct window live[] = {out_ring, in2_ring, {d[11], d[12]}, {d[13], d[14]}, pack};
    if (!image_windows(m, live, 5)) return 0;
    x->source_bytes = t->logical_bytes;
    x->referenced_bytes = tile_bytes;
    return 1;
}

static int operation(const struct nbg_model *m, uint32_t number, uint32_t first,
                     const struct nbg_assembly_buffer *buffers,
                     const struct nbg_assembly_layout *plan, struct operation_image *image,
                     uint32_t *count, unsigned char *command_out, size_t command_room, uint32_t nn_slot,
                     struct residual_group *group)
{
    struct nbg_operation op;
    struct nbg_span span;
    int directory = m->header.version == NBG_MODEL_DIRECTORY_VERSION;
    /* Kind 2 is a neural-network operation. Observed only in the directory format: kind 8, a neural
     * transpose step, and kind 7, a neural-network step with an activation table in the weight slot,
     * use the same 192-byte descriptor and pointer fields (kind 8 without coefficients); kind 6, a
     * stream-processor step, precedes the same tail with a program (docs/designs/npu-encoder-loader.md). */
    if (!nbg_model_operation(m, number, &op)) return 0;
    if (group && op.kind != 2) {
        if (group->stripe.done) return 0;
        group->invalid = 1;
    }
    image->band_bytes = 0;
    image->writes_output = op.kind == 1;
    if (op.kind == 1) {
        struct window resident = group ? group->resident : (struct window){0};
        if (group) group->resident = (struct window){0};
        return directory && shader_operation(m, number, first, buffers, plan, &op, image, count,
                                             command_out, command_room, resident);
    }
    if (group && group->resident.hi) return 0;
    /* The descriptor of an engine operation is numbered among the engine operations: shader operations have none. The
     * caller counts the engine operations before this one (a count by scanning the operations before it made a graph of
     * n operations cost n squared steps: seconds for the 8,000 operations of a layer of 512 frames). */
    image->nn_slot = nn_slot;
    const int engine = op.kind == 2 || (directory && (op.kind == 8 || op.kind == 7 || op.kind == 6));
    if (!engine ||
        op.index != nn_slot ||
        op.state != number || op.first_patch != first || !op.patch_count ||
        op.patch_count > POINTER_COUNT + 1 || op.auxiliary[0] ||
        !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &span)) return 0;
    int last = number == plan->nn_operations;
    /* Whether the descriptor has a second input: both of its pointer fields are patched. */
    int second = 0, reads_port = 0;
    for (uint32_t i = 0; i < op.patch_count; ++i) {
        struct nbg_patch q;
        if (!nbg_model_patch(m, first + i, &q)) return 0;
        if (q.kind == 1 && q.destination == 136) second = 1;
        if (q.kind == 1 && q.destination == 24 && (q.source == 1 || q.source == 2)) reads_port = 1;
        if (q.kind == 1 && q.destination == 28 && q.source == 2) image->writes_output = 1;
    }
    const int row = op.kind == 6 && !second && m->header.layer_count == 1 &&
                    plan->inputs == 2 && plan->outputs == 1;
    uint32_t tail = 0, command_destination = 20;
    if (op.kind == 6) {
        /* Program: 0x08010e5b and its operand, then alternating 0x08010e5c and 0x08010e5d words,
         * then the 32-byte tail. The pair words are the program; no other register is written. */
        if (!directory || span.bytes < 8 + 16 + 32 || span.bytes > MAX_STATE_BYTES || (span.bytes & 15) != 8 ||
            word(span.data) != 0x08010e5b) return 0;
        tail = (uint32_t)span.bytes - 32;
        /* The operand of 0x08010e5b is the position of the program in the 256-entry program memory (the number of
         * instructions of the preceding stream-processor operations, modulo 256, in 2903 of 2903 operations of twelve
         * graphs). The program words are not interpreted: whatever they are, the engine reaches memory only through the
         * page tables, which map the job's own buffers, as the unmapped-address runs on a board show for the stream
         * processor too (docs/designs/npu-loader-admission.md). The operand must fit the memory. */
        if (word(span.data + 4) > 255) return 0;
        for (uint32_t at = 8; at < tail; at += 8)
            if (word(span.data + at) != (((at - 8) & 8) ? 0x08010e5d : 0x08010e5c)) return 0;
        if (((tail - 8) / 8) & 1) return 0; /* complete pairs */
        command_destination = tail + 20;
    } else {
        /* The 24-byte state sets word 5 and runs straight into the next operation. The 32-byte state
         * clears it and appends a second pair; the compiler emits it for the last operation and, in
         * the directory format, for every operation of graphs that contain transpose steps. */
        if (span.bytes != 32 && (last || span.bytes != 24)) return 0;
        if (span.bytes == 32 && !last && !directory) return 0;
    }
    const unsigned char *raw = m->data + m->sections[NBG_NN].offset + op.index * 192;
    memcpy(image->nn, raw, 192);
    int shuffle = directory && op.kind == 2 && (word(image->nn + 28 * 4) & (1u << 29));
    image->command_bytes = (uint32_t)span.bytes;
    const unsigned tail_words = op.kind == 6 ? 8 : (unsigned)span.bytes / 4;
    for (unsigned i = 0; i < tail_words; ++i) {
        uint32_t expected = i == 5 && (span.bytes == 32 || op.kind == 6) ? 0 : state[i];
        // The observed directory profile changes bit 17 of this state value.
        // Its hardware meaning remains unresolved; require the captured bytes.
        // Bit 21 can span a group. Bit 12 selects the 192-byte descriptor.
        if (i == 1 && directory) {
            const uint32_t seen = word(span.data + tail + 4);
            if (seen != 0x0493e040 && seen != 0x04b3e040 && seen != 0x04b3f040) return 0;
            if (!!(seen & 0x1000) != (second || shuffle)) return 0;
            expected = seen;
        }
        if (word(span.data + tail + i * 4) != expected) return 0;
    }
    memcpy(image->command, span.data, span.bytes);
    struct nbg_relocation nn[POINTER_COUNT], command = {0};
    uint32_t slot[POINTER_COUNT], source[POINTER_COUNT];
    int32_t tensor_index[POINTER_COUNT];
    for (unsigned i = 0; i < POINTER_COUNT; ++i) slot[i] = UINT32_MAX;
    uint32_t nn_count = 0, command_count = 0;
    for (uint32_t i = 0; i < op.patch_count; ++i) {
        struct nbg_patch p;
        if (!nbg_model_patch(m, first + i, &p) || !patch_fields(&p)) return 0;
        struct nbg_relocation r = {0};
        if (p.kind == 0) {
            if (command_count || p.source || p.index || p.source_offset ||
                p.destination != command_destination || p.transformed != 1) return 0;
            command = (struct nbg_relocation){plan->buffers[NBG_ALLOC_NN].payload_bytes,
                192, buffers ? buffers[NBG_ALLOC_NN].device : 0x1000,
                op.index * 192, command_destination, NBG_ADDRESS_FLAGS6};
            ++command_count;
        } else {
            if (p.kind != 1 || nn_count == POINTER_COUNT) return 0;
            unsigned field;
            switch (p.destination) {
            case 20:
                /* Weights (kind 2), the activation table (kind 7) or the stream-processor constants (kind 6). */
                if ((op.kind != 2 && op.kind != 7 && op.kind != 6) || p.source != 5 || p.transformed != 1) return 0;
                field = WEIGHTS; break;
            case 136: case 140:
                /* Second input and its end: observed only in VIP SRAM (source 8), 17 kind 2 and 1 kind 6
                 * operations of the layer graph; the end is an address shifted by 6 as for the first input. */
                /* A graph input (source 1), a range of the memory pool (source 3; the compiler puts the second input of an
                 * attention product there once the scores no longer fit VIP SRAM) or a dynamic input (source 6, kind 6)
                 * has no end field; an input in VIP SRAM (source 8) has one. */
                if (p.destination == 136 ? (p.source != 8 && p.source != 1 && p.source != 2 && p.source != 3 && !(p.source == 6 && op.kind == 6)) :
                    p.source != 8) return 0;
                if (p.transformed != (p.destination == 140)) return 0;
                field = p.destination == 136 ? INPUT2 : INPUT2_END; break;
            case 24:
                /* A graph input, the pool, a dynamic input, VIP SRAM, or a graph output that an earlier operation wrote and a
                 * later one reads again (source 2: a tensor that is both an intermediate and a result of the graph). */
                if ((p.source != 1 && p.source != 2 && p.source != 3 && p.source != 6 && p.source != 8) || p.transformed) return 0;
                if (p.source == 6 && op.kind != 6 && op.kind != 8) return 0;
                field = INPUT; break;
            case 28:
                if ((p.source != 2 && p.source != 3 && p.source != 8) || p.transformed) return 0;
                field = OUTPUT; break;
            case 76: case 84:
                if ((p.source != 1 && p.source != 2 && p.source != 3 && p.source != 8) ||
                    p.transformed != 1) return 0;
                field = p.destination == 76 ? OUTPUT_END : INPUT_END; break;
            default: return 0;
            }
            if (slot[field] != UINT32_MAX) return 0;
            slot[field] = nn_count;
            source[nn_count] = p.source;
            tensor_index[nn_count] = p.index;
            unsigned id;
            r.referenced_bytes = 1; /* Rings are expanded below. */
            switch (p.source) {
            case 1: case 2:
                if (p.index < 0 || (uint32_t)p.index >= (p.source == 1 ? plan->inputs : plan->outputs))
                    return 0;
                id = NBG_ALLOC_INPUT + (uint32_t)p.index + (p.source == 1 ? 0 : plan->inputs);
                r.source_device = buffers ? buffers[id].device : 0x1000;
                r.source_bytes = plan->buffers[id].minimum_bytes;
                if (op.kind == 8 || row) {
                    struct nbg_tensor t;
                    if (!nbg_model_tensor(m, p.source == 1 ? NBG_INPUT : NBG_OUTPUT, (uint32_t)p.index, &t)) return 0;
                    /* An NT copy between graph ports has a linear span
                     * on both sides, regardless of the stored code type. */
                    if (op.kind == 8 ? (!plan->inputs || !t.quantization || (reads_port && image->writes_output) ||
                        t.format == 0 || t.format == 1 || t.format == 2 || t.format == 3) : t.format != 0) {
                        r.source_bytes = t.logical_bytes;
                        r.referenced_bytes = linear_span(image->nn, field, op.kind == 8, 2);
                        if (!r.referenced_bytes) return 0;
                    }
                }
                break;
            case 3:
                if (p.index != -1) return 0;
                r.source_device = buffers ? buffers[NBG_ALLOC_POOL].device : 0x1000;
                r.source_bytes = m->header.pool_bytes;
                break;
            case 5: {
                if (p.index < 0 || !nbg_model_table(m, NBG_COEFF_TABLE, (uint32_t)p.index, &span)) return 0;
                uint64_t offset = (uint64_t)(span.data - (m->data + m->sections[NBG_COEFF].offset));
                uint64_t base = buffers ? buffers[NBG_ALLOC_COEFF].device : 0x1000;
                if (base + offset > UINT32_MAX) return 0;
                r.source_device = (uint32_t)(base + offset);
                r.source_bytes = span.bytes;
                break;
            }
            case 6: {
                /* Dynamic input: one table record of the model's dynamic-input section, copied into
                 * the last allocation. The record bounds the reference. */
                if (!plan->dynamic || p.index < 0 ||
                    !nbg_model_table(m, NBG_DYNA_IO_TABLE, (uint32_t)p.index, &span)) return 0;
                uint64_t offset = (uint64_t)(span.data - (m->data + m->sections[NBG_DYNA_IO].offset));
                uint64_t base = buffers ? buffers[nbg_layout_dynamic_index(plan)].device : 0x1000;
                if (base + offset > UINT32_MAX) return 0;
                r.source_device = (uint32_t)(base + offset);
                r.source_bytes = span.bytes;
                if (op.kind == 8) {
                    r.referenced_bytes = linear_span(image->nn, field, 1, 0);
                    if (!r.referenced_bytes) return 0;
                }
                break;
            }
            case 8:
                if (p.index != -1) return 0;
                r.source_device = 0x400000;
                r.source_bytes = m->header.vip_sram_bytes;
                break;
            default: return 0;
            }
            r.source_offset = p.source_offset;
            r.destination_offset = p.destination;
            r.encoding = p.transformed ? NBG_ADDRESS_SHIFT6 : NBG_ADDRESS_WORD;
            nn[nn_count++] = r;
        }
    }
    if (!plan->inputs) {
        /* With one block per plane, a packed span excludes gaps.
         * linear_span checked both pitches. Relocation checks both ends. */
        uint32_t x = slot[INPUT], y = slot[OUTPUT], cell = word(image->nn + 20);
        if (nn_count != 2 || x == UINT32_MAX || y == UINT32_MAX || source[x] != 6 || source[y] != 2 ||
            word(image->nn + 4) != ((1u << 19) | (1u << 6)) || cell > UINT16_MAX ||
            nn[x].source_bytes != nn[y].source_bytes || nn[x].source_offset != nn[y].source_offset ||
            nn[x].referenced_bytes != nn[y].referenced_bytes ||
            nn[x].referenced_bytes != cell * word(image->nn + 16)) return 0;
        image->band_start = nn[y].source_offset;
        image->band_bytes = nn[y].referenced_bytes;
    }
    /* Word 33 is zero for an absent operand. In VIP SRAM it holds
     * the ring size in 32-byte units. Elsewhere the ordinary linear
     * form is 1 (0 for a batched matrix product), with a disabled end.
     * Fused byte pointwise projections keep both the primary and
     * result in SRAM. Unlike an ordinary secondary, a packed skip
     * uses bits 30:27 of word 33 to encode channels per group. */
    int fused = 0;
    if (second != (slot[INPUT2] != UINT32_MAX)) return 0;
    if (second && directory && op.kind == 2 && plan->inputs == 1 && plan->outputs == 1 &&
        slot[WEIGHTS] != UINT32_MAX && slot[OUTPUT] != UINT32_MAX && source[slot[OUTPUT]] == 8 &&
        (source[slot[INPUT2]] == 3 || source[slot[INPUT2]] == 8)) {
        struct nbg_tensor x, y;
        if (!nbg_model_tensor(m, NBG_INPUT, 0, &x) || !nbg_model_tensor(m, NBG_OUTPUT, 0, &y)) return 0;
        /* Signed SRAM-only skips already have a separate admission path.
         * A packed pool operand requires the full image proof, including
         * every SRAM skip before and after it. */
        fused = (x.format == 2 || (x.format == 3 && source[slot[INPUT2]] == 3)) &&
                y.format == x.format && x.quantization == 2 && y.quantization == 2;
    }
    int internal_image = second && directory && op.kind == 2 && plan->inputs == 1 && plan->outputs > 1 &&
                         slot[INPUT] != UINT32_MAX && slot[OUTPUT] != UINT32_MAX;
    if (internal_image) {
        struct nbg_tensor t;
        if (!nbg_model_tensor(m, NBG_INPUT, 0, &t)) return 0;
        internal_image = t.format == 2 && t.quantization == 2;
    }
    if (!second) {
        if (word(image->nn + 132)) return 0;
    } else if (internal_image && source[slot[INPUT2]] == 3) {
        if (slot[INPUT2_END] != UINT32_MAX || (word(image->nn + 132) & ~0x78000001u) ||
            word(image->nn + 140) != 0x07ffffff) return 0;
    } else if (fused && source[slot[INPUT2]] == 3) {
        uint32_t lanes = 1 + (word(image->nn + 132) >> 27 & 15);
        uint32_t channels = word(image->nn + 16) & 16383, width = word(image->nn + 12) >> 6 & 8191;
        uint32_t pitch = (word(image->nn + 128) >> 16) | (word(image->nn + 144) & 0xffff0000);
        if (slot[INPUT2_END] != UINT32_MAX || !channels || !width || !pitch ||
            (word(image->nn + 132) & ~0x78000000u) != 1 || word(image->nn + 140) != 0x07ffffff) return 0;
        nn[slot[INPUT2]].referenced_bytes = (uint64_t)((channels-1)/lanes)*pitch + width*lanes;
    } else if (source[slot[INPUT2]] != 8) {
        if (slot[INPUT2_END] != UINT32_MAX || word(image->nn + 132) > 1 ||
            (word(image->nn + 140) & 0x03ffffff) != 0x03ffffff) {
            refused(NBG_REFUSED_SECOND_INPUT, number);
            return 0;
        }
    } else {
        if (slot[INPUT2_END] == UINT32_MAX) return 0;
        struct nbg_relocation *start = &nn[slot[INPUT2]], *end = &nn[slot[INPUT2_END]];
        const uint64_t size = (uint64_t)(word(image->nn + 132) & 0x03ffffff) << 5, limit = end->source_offset;
        if (!size || size > limit || limit > end->source_bytes || start->source_device != end->source_device ||
            start->source_bytes != end->source_bytes || start->source_offset < limit - size ||
            start->source_offset >= limit) return 0;
        end->source_offset = (uint32_t)(limit - size);
        end->referenced_bytes = size;
        end->encoding = NBG_ADDRESS_END_SHIFT6;
    }
    /* An input taken from a graph input names no more bytes than the tensor holds (word 16 for the first
     * input, word 32 for the second: the byte count in the upper half). Broadcasts and matrix
     * products also check the starting address of each slice. */
    int byte_input = 0;
    for (unsigned which = 0; which < 2; ++which) {
        const unsigned field = which ? INPUT2 : INPUT, word_index = which ? 32 : 16;
        if (slot[field] == UINT32_MAX || source[slot[field]] != 1) continue;
        struct nbg_tensor t;
        if (!nbg_model_tensor(m, NBG_INPUT, (uint32_t)tensor_index[slot[field]], &t) ||
            (word(image->nn + word_index * 4) >> 16) > t.logical_bytes) return 0;
        if (!which) byte_input = t.format == 2 || t.format == 3;
        if (!which && op.kind == 2 && (word(image->nn + 24*4) & 255u) &&
            !rgb_input(m, image->nn, &t, nn, slot, source)) {
            refused(NBG_REFUSED_RGB_LAYOUT, number);
            return 0;
        }
    }
    /* A 3x3 max reduction shares the 1x1 matrix opcode. It uses
     * a depthwise identity stream (bit 27) without a kernel operand. */
    int max_pool = !second && slot[WEIGHTS] == UINT32_MAX && m->header.input_count == 1 &&
                   word(image->nn) == 0xa8100046u && (word(image->nn + 88) & (1u << 17));
    uint32_t types = word(image->nn + 4) & 63;
    if (op.kind == 2 && !second && slot[WEIGHTS] == UINT32_MAX && (types == 0 || types == 0x2a) &&
        !word(image->nn + 24*4) && !word(image->nn + 25*4) &&
        nbg_image_maximum(word(image->nn), word(image->nn + 28*4), word(image->nn + 31*4)) &&
        !max_transfers(image->nn, plan, nn, slot, source, tensor_index)) return 0;
    /* The simulator preserves 32-bit convolution sums in mode 9. The
     * A733 clips them to 16 bits. Refuse this mode even on a byte port. */
    if (op.kind == 2 && (types & 48) == 16 && !(word(image->nn + 60) & (1u << 21)) &&
        (word(image->nn + 80) & (1u << 26))) return 0;
    if (op.kind == 2) {
        /* Check both the store instruction and its port. A disagreement
         * must not fall through to a byte transfer. Mode 3 also serves DFP. */
        uint32_t mode = (word(image->nn + 60) >> 20) & 3u;
        int mixed = mode == 2 || (mode == 3 && byte_input);
        if (slot[OUTPUT] != UINT32_MAX && source[slot[OUTPUT]] == 2) {
            struct nbg_tensor y;
            if (!nbg_model_tensor(m, NBG_OUTPUT, (uint32_t)tensor_index[slot[OUTPUT]], &y)) return 0;
            if ((y.format == 5 && (byte_input || y.quantization == 2)) ||
                (mode == 3 && (y.format == 2 || y.format == 3))) mixed = 1;
        }
        if (mixed && !mixed_image(m, image->nn, nn, slot, source, tensor_index, second, group)) return 0;
        if (group && group->resident.hi && (last || image->command_bytes != 32)) return 0;
    }
    int matrix = op.kind == 2 && !max_pool && (word(image->nn) & 0xe000003fu) == 0xa0000006u;
    int external_pair = slot[INPUT] != UINT32_MAX && slot[INPUT2] != UINT32_MAX &&
                        source[slot[INPUT]] == 1 && source[slot[INPUT2]] == 1;
    /* A standalone binary descriptor takes both graph inputs. The SDK
     * can also use two single-input SP passes to broadcast a row. */
    int pair = second && m->header.layer_count == 1 && m->header.input_count == 2 &&
               m->header.output_count == 1 && (op.kind == 2 || op.kind == 6);
    if ((pair || (matrix && m->header.layer_count == 1)) && !external_pair) return 0;
    /* A terminal image Add consumes a complete projection band in SRAM
     * and the original graph input. Internal SDK skips can stay in SRAM. */
    if (second && !fused && !internal_image && directory && m->header.input_count == 1 && op.kind == 2) {
        struct nbg_tensor x;
        if (!nbg_model_tensor(m, NBG_INPUT, 0, &x)) return 0;
        int internal = slot[INPUT] != UINT32_MAX && source[slot[INPUT]] == 8 &&
                       source[slot[INPUT2]] == 8 && slot[OUTPUT] != UINT32_MAX && source[slot[OUTPUT]] == 8;
        if (x.format == 2 || (x.format == 3 && !internal)) {
            int secondary = source[slot[INPUT2]] == 8;
            uint32_t projected = slot[secondary ? INPUT2 : INPUT], skip = slot[secondary ? INPUT : INPUT2];
            uint32_t end = slot[secondary ? INPUT2_END : INPUT_END];
            if (image->command_bytes != 32 || m->header.output_count != 1 || nn_count != 4 ||
                projected == UINT32_MAX || source[projected] != 8 || skip == UINT32_MAX || source[skip] != 1 ||
                end == UINT32_MAX || source[end] != 8 || slot[OUTPUT] == UINT32_MAX ||
                source[slot[OUTPUT]] != 2) return 0;
            uint32_t limit = nn[end].source_offset;
            if (secondary) {
                /* Unlike INPUT_END, the second ring is already normalized. */
                if (nn[projected].source_offset != limit) return 0;
                limit += nn[end].referenced_bytes;
            }
            if (!image_add(m, image->nn, number, NULL, &x, &nn[projected], &nn[skip],
                           &nn[slot[OUTPUT]], limit, secondary)) return 0;
            image->band_start = nn[slot[OUTPUT]].source_offset;
            image->band_bytes = x.sizes[0] * (word(image->nn + 4) >> 19);
        }
    }
    if (external_pair) {
        struct nbg_tensor a, b;
        if (!nbg_model_tensor(m, NBG_INPUT, (uint32_t)tensor_index[slot[INPUT]], &a) ||
            !nbg_model_tensor(m, NBG_INPUT, (uint32_t)tensor_index[slot[INPUT2]], &b) ||
            a.format != b.format || a.quantization != b.quantization ||
            (matrix && nn_count != 3)) return 0;
        if (matrix) {
            if (slot[OUTPUT] == UINT32_MAX || source[slot[OUTPUT]] != 2 ||
                tensor_index[slot[INPUT2]] != 0 || tensor_index[slot[INPUT]] != 1 ||
                !matrix_product(m, image->nn, number - 1, &b, &a, &nn[slot[INPUT2]],
                                &nn[slot[INPUT]], &nn[slot[OUTPUT]])) return 0;
        } else if (pair || a.format == 2) {
            if (!pair || nn_count != 3 || slot[OUTPUT] == UINT32_MAX || source[slot[OUTPUT]] != 2 ||
                tensor_index[slot[INPUT]] != 0 || tensor_index[slot[INPUT2]] != 1) return 0;
            if (a.format == 2 || a.format == 3) {
                if (!directory || op.kind != 2 || !image_add(m, image->nn, number, &a, &b, &nn[slot[INPUT]],
                                               &nn[slot[INPUT2]], &nn[slot[OUTPUT]], 0, 0)) return 0;
            } else if (!broadcast_pair(m, image, number - 1, &a, &b, &nn[slot[INPUT]],
                                       &nn[slot[INPUT2]], &nn[slot[OUTPUT]], op.kind == 6)) return 0;
        } else if (a.logical_bytes != b.logical_bytes) return 0;
    }
    if ((slot[WEIGHTS] == UINT32_MAX && word(image->nn + 20) >= NBG_ASSEMBLY_LOW_RESERVED) ||
        (slot[INPUT2] == UINT32_MAX && word(image->nn + 136) >= NBG_ASSEMBLY_LOW_RESERVED)) return 0;
    if (!ring(image->nn, nn, slot, source, INPUT, INPUT_END, 20) ||
        !ring(image->nn, nn, slot, source, OUTPUT, OUTPUT_END, 18)) return 0;
    if (op.kind == 6) {
        int f32_port = 0, dyna = 0;
        const unsigned ports[3] = {INPUT, OUTPUT, INPUT2};
        for (unsigned i = 0; i < 3; ++i) {
            if (slot[ports[i]] == UINT32_MAX) continue;
            const uint32_t s = source[slot[ports[i]]];
            if (s == 6) dyna = 1;
            else if (s == 1 || s == 2) {
                struct nbg_tensor t;
                if (!nbg_model_tensor(m, s == 1 ? NBG_INPUT : NBG_OUTPUT,
                                      (uint32_t)tensor_index[slot[ports[i]]], &t)) return 0;
                if (t.format == 0) f32_port = 1;
            }
        }
        if ((f32_port || dyna) &&
            !sp_external(m, image, nn, slot, source, tensor_index, second, f32_port)) return 0;
    }
    if (aliased(nn, slot, source, tensor_index, op.kind, image->nn) || command_count != 1) return 0;
    if (shuffle && (second || slot[WEIGHTS] == UINT32_MAX ||
        !depth_to_space(m, image->nn, nn, slot, source, tensor_index[slot[WEIGHTS]]))) return 0;
    struct projection_rows *stripe = group ? &group->stripe : NULL;
    if (stripe && stripe->done) {
        if (second) {
            if (!internal_image || slot[WEIGHTS] == UINT32_MAX || word(raw + 112) != 0x1c) return 0;
        } else {
            /* Interleaved producers must leave both the resident
             * filter and the partial result untouched. */
            uint32_t d[48];
            memcpy(d, raw, sizeof d);
            struct window writes[] = {window_of(nn, slot[OUTPUT_END]), {d[11], d[12]}, {d[13], d[14]}};
            struct window kernel = {word(stripe->first + 44), word(stripe->first + 48)};
            if (slot[OUTPUT] == UINT32_MAX || source[slot[OUTPUT]] != 8 || !writes[0].hi ||
                !nbg_image_byte_controls(d, 0, 0, d[18] >> 26 & 1, 0) || d[24] > 15 || d[25] ||
                !image_windows(m, writes, 3)) return 0;
            for (unsigned i = 0; i < 3; ++i)
                if (!apart(writes[i], kernel) || !apart(writes[i], stripe->ring[2])) return 0;
        }
    }
    if (internal_image) {
        if (slot[WEIGHTS] == UINT32_MAX) {
            if (!internal_add(m, raw, nn, slot, source)) return 0;
        } else if (!internal_projection(stripe, m, raw, nn, slot, source, tensor_index[slot[WEIGHTS]])) return 0;
    }
    /* Track the candidate from the first launch. Only a graph that
     * actually contains a fused projection depends on this check. */
    if (group) {
        group->fused |= fused;
        if (!group->invalid && (slot[WEIGHTS] == UINT32_MAX ||
            !image_step(group, image, nn, slot, source, tensor_index[slot[WEIGHTS]], m, plan, second, number)))
            group->invalid = 1;
    }
    if (!nbg_relocate(image->command, image->command_bytes, &command, 1) ||
        (nn_count && !nbg_relocate(image->nn, sizeof(image->nn), nn, nn_count))) return 0;
#ifdef SUNSTONE_NPU_FAULT_HOOK
    /* NEGATIVE-TEST IMAGES ONLY (docs/reference-backsolve-npu.md, "NPU MMU exceptions"). Point one descriptor
     * pointer of the first operation at an address that the NPU page tables do not map, to show that the NPU's own
     * access faults. The image sets the pointer slot (sunstone_npu_hook_slot: 1 first input, 2 output, 5 second
     * input; negative for none) and the address before each LOAD (apps/os/npu.c). Address 0 means 64 KiB into the
     * image's canary buffer, a DRAM region that the tables do not map. A pointer with an end field keeps its extent:
     * the end moves by the same distance. The new values are encoded as the relocation of the field would. */
    extern int sunstone_npu_hook_slot;
    extern uint32_t sunstone_npu_hook_address;
    extern unsigned char sunstone_npu_canary[];
    if (number == 1 && sunstone_npu_hook_slot >= 0 && sunstone_npu_hook_slot < 100) {
        const unsigned field = (unsigned)sunstone_npu_hook_slot;
        if (field >= POINTER_COUNT || slot[field] == UINT32_MAX) return 0; /* a test build must never silently skip its fault */
        const unsigned end_field = field == INPUT ? INPUT_END : field == OUTPUT ? OUTPUT_END :
            field == INPUT2 ? INPUT2_END : POINTER_COUNT;
        const struct nbg_relocation *r = &nn[slot[field]];
        unsigned char *d = image->nn + r->destination_offset;
        const int shifted = r->encoding == NBG_ADDRESS_SHIFT6 || r->encoding == NBG_ADDRESS_END_SHIFT6;
        const uint32_t before = word(d), target = sunstone_npu_hook_address ? sunstone_npu_hook_address :
            (uint32_t)(uintptr_t)(sunstone_npu_canary + 0x10000);
        uint32_t value = shifted ? (before & UINT32_C(0xfc000000)) | (target >> 6) : target;
        d[0] = (unsigned char)value; d[1] = (unsigned char)(value >> 8);
        d[2] = (unsigned char)(value >> 16); d[3] = (unsigned char)(value >> 24);
        if (end_field != POINTER_COUNT && slot[end_field] != UINT32_MAX) {
            unsigned char *e = image->nn + nn[slot[end_field]].destination_offset;
            const uint32_t old_start = shifted ? (before & 0x03ffffffu) : before >> 6, old_end = word(e) & 0x03ffffffu;
            const uint32_t end_units = old_end + (target >> 6) - old_start;
            value = (word(e) & UINT32_C(0xfc000000)) | (end_units & 0x03ffffffu);
            e[0] = (unsigned char)value; e[1] = (unsigned char)(value >> 8);
            e[2] = (unsigned char)(value >> 16); e[3] = (unsigned char)(value >> 24);
        }
    }
#endif
    if (command_out) {
        if (image->command_bytes > command_room) return 0;
        memcpy(command_out, image->command, image->command_bytes);
    }
    *count = op.patch_count;
    return 1;
}

static int inspect(const struct nbg_model *m, const struct nbg_assembly_buffer *b,
                   struct nbg_assembly_layout *p)
{
    struct residual_group group = {0};
    uint32_t first = 1, slot = 0, produced = 0;
    int other_writer = 0;
    for (uint32_t i = 1; i <= p->nn_operations; ++i) {
        struct operation_image scratch;
        uint32_t count;
        if (!operation(m, i, first, b, p, &scratch, &count, NULL, 0, slot, &group)) return 0;
        if (group.fused && group.invalid) return 0;
        if (scratch.band_bytes) {
            if (other_writer || scratch.band_start != produced) return 0;
            produced += scratch.band_bytes;
        } else {
            if (scratch.writes_output) other_writer = 1;
            if (produced && (other_writer || i == p->nn_operations)) return 0;
        }
        first += count;
        if (scratch.nn_slot != UINT32_MAX) ++slot;
    }
    if (group.stripe.done) return 0;
    if (!p->inputs && produced != p->buffers[NBG_ALLOC_INPUT].payload_bytes) return 0;
    unsigned patch_bytes = m->header.version == NBG_MODEL_DIRECTORY_VERSION ? 28 : 40;
    if (first != m->sections[NBG_PATCH].bytes / patch_bytes) return 0;
    p->state_patches = p->nn_operations;
    p->descriptor_patches = first - 1 - p->state_patches;
    return 1;
}

size_t nbg_assembly_layout_entries(const struct nbg_model *m)
{
    const uint32_t in = m->header.input_count, out = m->header.output_count;
    if (!out || (uint64_t)in + out > UINT32_MAX / 2) return 0;
    return NBG_LAYOUT_ENTRIES(in, out);
}
/* The caller's table of a layout: valid, and apart from the model and the result. */
static int table_space(const struct nbg_model *m, const struct nbg_assembly_layout *out)
{
    return out->buffers && out->capacity &&
           a733_span_excl_nonempty(out->buffers, (size_t)out->capacity * sizeof(*out->buffers)) &&
           separate(out->buffers, (size_t)out->capacity * sizeof(*out->buffers), out, sizeof(*out)) &&
           separate(out->buffers, (size_t)out->capacity * sizeof(*out->buffers), m, sizeof(*m)) &&
           separate(out->buffers, (size_t)out->capacity * sizeof(*out->buffers), m->data, m->bytes);
}
int nbg_assembly_layout(const struct nbg_model *m, struct nbg_assembly_layout *out)
{
    struct nbg_assembly_layout p;
    refusal_reason = NBG_REFUSED_NONE; refusal_operation = 0;
    if (!result_space(m, out, sizeof(*out)) || !table_space(m, out)) return 0;
    p.buffers = out->buffers; p.capacity = out->capacity;
    if (!profile(m, &p, 1) || !inspect(m, NULL, &p)) return 0;
    *out = p;
    return 1;
}

/* Placement rules shared by the one-call and stepwise assemblers. Forced
 * inlining keeps the one-call assembler as compact as before the stepwise
 * form existed; only images that link the stepwise form carry the copies. */
static inline __attribute__((always_inline)) int placed(const struct nbg_model *m, const struct nbg_assembly_buffer *b, size_t count,
                  const struct nbg_assembly_layout *p, const void *out, size_t out_bytes)
{
    const size_t metadata_bytes = count * sizeof(*b);
    for (unsigned i = 0; i < count; ++i) {
        if (!p->buffers[i].allocation_bytes) {
            if (b[i].cpu || b[i].bytes || b[i].device) return 0;
            continue;
        }
        if (b[i].bytes != p->buffers[i].allocation_bytes || !a733_span_excl_nonempty(b[i].cpu, b[i].bytes) ||
            ((uintptr_t)b[i].cpu & 4095) || b[i].device < NBG_ASSEMBLY_LOW_RESERVED || (b[i].device & 4095) ||
            b[i].bytes > (UINT64_C(1) << 32) - b[i].device ||
            a733_extents_overlap_prechecked(b[i].device, b[i].bytes, VIP_SRAM_BASE, VIP_SRAM_BYTES) ||
            !separate(b[i].cpu, b[i].bytes, out, out_bytes) ||
            !separate(b[i].cpu, b[i].bytes, b, metadata_bytes) ||
            !separate(b[i].cpu, b[i].bytes, m, sizeof(*m)) ||
            !separate(b[i].cpu, b[i].bytes, m->data, m->bytes)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (b[j].bytes && (!separate(b[i].cpu, b[i].bytes, b[j].cpu, b[j].bytes) ||
                a733_extents_overlap_prechecked(b[i].device, b[i].bytes, b[j].device, b[j].bytes))) return 0;
    }
    return 1;
}

int nbg_assemble_layout(const struct nbg_model *m, const struct nbg_assembly_buffer *b,
                        size_t count, struct nbg_assembly_layout *out)
{
    struct nbg_assembly_layout p;
    const size_t metadata_bytes = count * sizeof(*b);
    if (!result_space(m, out, sizeof(*out)) || !table_space(m, out) ||
        !a733_span_excl_nonempty(b, metadata_bytes) || !separate(out, sizeof(*out), b, metadata_bytes) ||
        (p.buffers = out->buffers, p.capacity = out->capacity, 0) ||
        !profile(m, &p, 1) || count != buffer_count(&p) || !placed(m, b, count, &p, out, sizeof(*out)) ||
        !inspect(m, b, &p)) return 0;

    /* All caller-visible failure paths precede mutation. Immutable input and
     * metadata make the repeated operation construction infallible here. */
    for (unsigned i = 0; i < count; ++i)
        if (b[i].bytes) memset(b[i].cpu, 0, b[i].bytes);
    if (p.buffers[NBG_ALLOC_COEFF].payload_bytes)
        memcpy(b[NBG_ALLOC_COEFF].cpu, m->data + m->sections[NBG_COEFF].offset,
               p.buffers[NBG_ALLOC_COEFF].payload_bytes);
    if (p.dynamic) {
        if (m->sections[NBG_DYNA_IO].bytes)
            memcpy(b[nbg_layout_dynamic_index(&p)].cpu, m->data + m->sections[NBG_DYNA_IO].offset,
                   m->sections[NBG_DYNA_IO].bytes);
        if (p.program_bytes)
            memcpy((unsigned char *)b[nbg_layout_dynamic_index(&p)].cpu + p.program_offset,
                   m->data + m->sections[NBG_PPU_INSTR].offset, p.program_bytes);
    }
    unsigned char *commands = b[NBG_ALLOC_COMMAND].cpu;
    for (size_t i = 0; i < b[NBG_ALLOC_COMMAND].bytes; i += 8) put(commands + i, 0x10000000);
    words(commands, prefix, sizeof(prefix) / 4);
    uint32_t first = 1, offset = (uint32_t)sizeof(prefix), slot = 0;
    uint64_t segment = 0;
    for (uint32_t i = 1; i <= p.nn_operations; ++i) {
        struct operation_image scratch;
        struct nbg_span state_span;
        uint32_t used = 0;
        (void)nbg_model_table(m, NBG_LOAD_STATES_TABLE, i, &state_span);
        const uint32_t at = (uint32_t)segment_place(offset, &segment, state_span.bytes);
        if (at != offset) write_link(commands, b[NBG_ALLOC_COMMAND].bytes, b[NBG_ALLOC_COMMAND].device, offset, at);
        offset = at;
        (void)operation(m, i, first, b, &p, &scratch, &used, commands + offset, p.command_body_bytes - offset, slot, NULL);
        if (scratch.nn_slot != UINT32_MAX) { memcpy((unsigned char *)b[NBG_ALLOC_NN].cpu + scratch.nn_slot * 192, scratch.nn, 192); ++slot; }
        first += used;
        offset += scratch.command_bytes;
    }
    {
        const uint32_t at = (uint32_t)segment_place(offset, &segment, sizeof(footer));
        if (at != offset) write_link(commands, b[NBG_ALLOC_COMMAND].bytes, b[NBG_ALLOC_COMMAND].device, offset, at);
        offset = at;
    }
    words(commands + offset, footer, sizeof(footer) / 4);
    *out = p;
    return 1;
}

int nbg_assembly_begin(const struct nbg_model *m, const struct nbg_assembly_buffer *b, size_t count,
                       struct nbg_assembly_layout *out, struct nbg_assembly_cursor *cursor)
{
    struct nbg_assembly_layout p;
    const size_t metadata_bytes = count * sizeof(*b);
    if (!result_space(m, out, sizeof(*out)) || !result_space(m, cursor, sizeof(*cursor)) ||
        !table_space(m, out) || (p.buffers = out->buffers, p.capacity = out->capacity, 0) ||
        !a733_span_excl_nonempty(b, metadata_bytes) ||
        !separate(out, sizeof(*out), b, metadata_bytes) || !separate(cursor, sizeof(*cursor), b, metadata_bytes) ||
        !separate(out, sizeof(*out), cursor, sizeof(*cursor)) ||
        !profile(m, &p, 0) || count != buffer_count(&p) || !placed(m, b, count, &p, out, sizeof(*out)) ||
        !placed(m, b, count, &p, cursor, sizeof(*cursor))) return 0;
    *out = p;
    *cursor = (struct nbg_assembly_cursor){1, 1, (uint32_t)sizeof(prefix), 0, 0};
    return 1;
}

int nbg_assembly_next(const struct nbg_model *m, const struct nbg_assembly_buffer *b,
                      struct nbg_assembly_layout *p, struct nbg_assembly_cursor *cursor,
                      unsigned operations)
{
    if (!cursor->operation || cursor->operation > p->nn_operations + 1 || !operations) return -1;
    unsigned char *commands = b[NBG_ALLOC_COMMAND].cpu;
    if (cursor->operation == 1 && cursor->offset == sizeof(prefix))
        words(commands, prefix, sizeof(prefix) / 4);
    for (; operations && cursor->operation <= p->nn_operations; --operations) {
        struct operation_image scratch;
        struct nbg_span state_span;
        uint32_t used = 0;
        uint64_t segment = cursor->segment;
        if (cursor->offset > p->command_body_bytes ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, cursor->operation, &state_span)) return -1;
        const uint64_t at = segment_place(cursor->offset, &segment, state_span.bytes);
        if (at > p->command_body_bytes) return -1;
        if (at != cursor->offset)
            write_link(commands, b[NBG_ALLOC_COMMAND].bytes, b[NBG_ALLOC_COMMAND].device, cursor->offset, (uint32_t)at);
        if (!operation(m, cursor->operation, cursor->patch, b, p, &scratch, &used, commands + at,
                       p->command_body_bytes - at, cursor->slot, NULL)) return -1;
        if (scratch.nn_slot != UINT32_MAX) { memcpy((unsigned char *)b[NBG_ALLOC_NN].cpu + scratch.nn_slot * 192, scratch.nn, 192); ++cursor->slot; }
        cursor->patch += used; cursor->offset = (uint32_t)at + scratch.command_bytes; cursor->segment = (uint32_t)segment;
        ++cursor->operation;
    }
    if (cursor->operation <= p->nn_operations) return 0;
    if (cursor->offset == p->command_body_bytes + sizeof(footer)) return 1;
    unsigned patch_bytes = m->header.version == NBG_MODEL_DIRECTORY_VERSION ? 28 : 40;
    uint64_t footer_segment = cursor->segment;
    const uint64_t footer_at = segment_place(cursor->offset, &footer_segment, sizeof(footer));
    if (footer_at != p->command_body_bytes || cursor->offset > footer_at ||
        cursor->patch != m->sections[NBG_PATCH].bytes / patch_bytes) return -1;
    if (footer_at != cursor->offset)
        write_link(commands, b[NBG_ALLOC_COMMAND].bytes, b[NBG_ALLOC_COMMAND].device, cursor->offset, (uint32_t)footer_at);
    words(commands + footer_at, footer, sizeof(footer) / 4);
    cursor->offset = (uint32_t)footer_at + (uint32_t)sizeof(footer);
    p->state_patches = p->nn_operations;
    p->descriptor_patches = cursor->patch - 1 - p->state_patches;
    return 1;
}

/* The six-slot interface keeps its single UINT8 input/output contract. */
static int single(const struct nbg_model *m, const struct nbg_assembly_layout *p)
{
    struct nbg_tensor input, output;
    return p->inputs == 1 && p->outputs == 1 &&
        nbg_model_tensor(m, NBG_INPUT, 0, &input) && input.format == 2 &&
        nbg_model_tensor(m, NBG_OUTPUT, 0, &output) && output.format == 2;
}
static void narrow(const struct nbg_assembly_layout *l, struct nbg_assembly_plan *p)
{
    memcpy(p->buffers, l->buffers, sizeof(p->buffers)); /* a single-tensor layout has at least these entries */
    p->nn_operations = l->nn_operations; p->descriptor_patches = l->descriptor_patches;
    p->state_patches = l->state_patches; p->command_body_bytes = l->command_body_bytes;
}

int nbg_assembly_requirements(const struct nbg_model *m, struct nbg_assembly_plan *out)
{
    struct nbg_allocation_requirement table[NBG_LAYOUT_ENTRIES(1, 1)];
    struct nbg_assembly_layout l = {.buffers = table, .capacity = NBG_LAYOUT_ENTRIES(1, 1)};
    if (!result_space(m, out, sizeof(*out)) || !nbg_assembly_layout(m, &l) || !single(m, &l))
        return 0;
    narrow(&l, out);
    return 1;
}

int nbg_assemble(const struct nbg_model *m, const struct nbg_assembly_buffer b[NBG_ALLOCATION_COUNT],
                 struct nbg_assembly_plan *out)
{
    struct nbg_allocation_requirement table[NBG_LAYOUT_ENTRIES(1, 1)];
    struct nbg_assembly_layout l = {.buffers = table, .capacity = NBG_LAYOUT_ENTRIES(1, 1)};
    if (!result_space(m, out, sizeof(*out)) ||
        !a733_span_excl_nonempty(b, NBG_ALLOCATION_COUNT * sizeof(*b)) ||
        !separate(out, sizeof(*out), b, NBG_ALLOCATION_COUNT * sizeof(*b)) ||
        !nbg_assembly_layout(m, &l) || !single(m, &l)) return 0;
    for (unsigned i = 0; i < NBG_ALLOCATION_COUNT; ++i)
        if (b[i].bytes && !separate(b[i].cpu, b[i].bytes, out, sizeof(*out))) return 0;
    if (!nbg_assemble_layout(m, b, NBG_ALLOCATION_COUNT, &l)) return 0;
    narrow(&l, out);
    return 1;
}
