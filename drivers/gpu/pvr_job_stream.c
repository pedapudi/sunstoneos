/* SPDX-License-Identifier: MIT */
#include "pvr_job_stream.h"
#include "pvr_internal.h"
#include <string.h>

/* In stream order, runs of fields that are adjacent in both layouts.
 * BXM-4-64 selects GPU_MULTICORE_SUPPORT and TPU_DM_GLOBAL_REGISTERS.
 * The field-by-field derivation is in docs/designs/gpu-vulkan-streams.md
 * (pvr_stream_defs.c:46–259, pvr_rogue_fwif_client_check.h:16–131). */
struct field_run { uint16_t offset, bytes; };

static const struct field_run geometry[] = {
    {16, 16}, {44, 8}, {56, 4}, {68, 4}
};
static const struct field_run fragment[] = {
    {112, 48}, {168, 224}, {416, 24}, {20, 32}, {16, 4}, {52, 12},
    {68, 4}, {76, 4}, {84, 8}, {96, 4}, {468, 12}
};
static const struct field_run compute[] = {
    {8, 8}, {40, 16}, {60, 4}, {72, 4}, {92, 4}
};
static const struct field_run transfer[] = {
    {80, 104}, {8, 36}, {48, 28}
};

/* Firmware flags indexed by the bit position in the DRM job flags.
 * The partial-render flag selects a task opcode outside the payload. */
static const uint32_t geometry_flags[] = {1u, 1u << 1, 1u << 3};
static const uint32_t fragment_flags[] = {
    1u << 3, 1u << 7, 1u << 8, 1u << 26, 1u << 19, 1u << 5, 0, 1u << 15
};
static const uint32_t compute_flags[] = {1u << 2, 1u << 5};
static const uint32_t transfer_flags[] = {1u << 1};

struct job_layout {
    const struct field_run *fields;
    const uint32_t *flags;
    size_t field_count, flag_count, command_bytes, flags_offset;
};
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define LAYOUT(fields, bytes, offset) \
    {fields, fields##_flags, COUNT(fields), COUNT(fields##_flags), bytes, offset}

static const struct job_layout layouts[] = {
    [PVR_JOB_GEOMETRY] = LAYOUT(geometry, PVR_JOB_GEOMETRY_BYTES, 80),
    [PVR_JOB_FRAGMENT] = LAYOUT(fragment, PVR_JOB_FRAGMENT_BYTES, 464),
    [PVR_JOB_COMPUTE] = LAYOUT(compute, PVR_JOB_COMPUTE_BYTES, 80),
    [PVR_JOB_TRANSFER] = LAYOUT(transfer, PVR_JOB_TRANSFER_BYTES, 184)
};

int pvr_job_stream_decode(enum pvr_job_kind kind, uint32_t flags, const void *stream,
                          size_t stream_bytes, void *command, size_t command_bytes)
{
    if ((unsigned)kind >= COUNT(layouts)) return 0;
    const struct job_layout *layout = &layouts[kind];
    const unsigned char *src = stream;
    unsigned char *dst = command;
    size_t expected = 8;
    for (size_t i = 0; i < layout->field_count; ++i) expected += layout->fields[i].bytes;
    if (stream_bytes != expected || command_bytes < layout->command_bytes ||
        !a733_ranges_disjoint(src, expected, dst, layout->command_bytes) ||
        pvr_get32(src) != expected || pvr_get32(src + 4) || (flags >> layout->flag_count))
        return 0;

    memset(dst, 0, layout->command_bytes);
    src += 8;
    for (size_t i = 0; i < layout->field_count; ++i) {
        const struct field_run field = layout->fields[i];
        memcpy(dst + field.offset, src, field.bytes);
        src += field.bytes;
    }
    uint32_t firmware_flags = 0;
    for (size_t i = 0; i < layout->flag_count; ++i)
        if (flags & (1u << i)) firmware_flags |= layout->flags[i];
    pvr_put32(dst + layout->flags_offset, firmware_flags);
    return 1;
}
