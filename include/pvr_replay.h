#ifndef SUNSTONE_PVR_REPLAY_H
#define SUNSTONE_PVR_REPLAY_H
/* A recorded Vulkan frame (tools/gpu-vulkan.py package, replay.bin) and the
 * firmware records the kernel builds for it, as drm/imagination builds them
 * at CREATE_HWRT_DATASET, CREATE_FREE_LIST and SUBMIT. Pure byte work, no
 * memory ownership: the render path (platform/a733/gpu_render.c) admits the
 * memory and places the records. */
#include "pvr_ccb.h"
#include <stddef.h>
#include <stdint.h>

#define PVR_REPLAY_HEADER_BYTES 416u /* through the HWRT arguments, common to both versions */
#define PVR_REPLAY_RECORD_BYTES 32u
#define PVR_REPLAY_PAGE 4096u
#define PVR_REPLAY_GEOMETRY_BYTES 112u
#define PVR_REPLAY_FRAGMENT_BYTES 480u
#define PVR_REPLAY_HWRT_ARGS_BYTES 136u
#define PVR_REPLAY_SWITCH_WORDS 23u
#define PVR_REPLAY_FREE_LIST_BYTES 64u

/* One buffer object: its GPU address and size, its contents at offset in the
 * package (a 4 KiB page boundary), and its drm/imagination flags (bit 0
 * bypasses the device cache, bit 1 protects the page for the PM and firmware,
 * bit 2 allows CPU access). */
struct pvr_replay_buffer { uint64_t address, bytes, offset; uint32_t flags; };
struct pvr_replay_free_list { uint64_t address; uint32_t initial, maximum, grow, threshold; };
/* The header. Buffers follow it, sorted by GPU address, contents in package
 * order; end is the first byte after the last buffer's page-rounded contents. */
struct pvr_replay_package {
    uint32_t buffers, image_buffer, image_offset, row_pitch, width, height;
    uint64_t callstack, switch_registers[PVR_REPLAY_SWITCH_WORDS];
    struct pvr_replay_free_list global, local;
    unsigned char hwrt[PVR_REPLAY_HWRT_ARGS_BYTES];
    unsigned char geometry[PVR_REPLAY_GEOMETRY_BYTES];
    unsigned char partial_render[PVR_REPLAY_FRAGMENT_BYTES], fragment[PVR_REPLAY_FRAGMENT_BYTES];
    uint64_t end;
};

/* Check the package of `bytes` bytes and fill out. Every buffer must lie
 * inside the package and the GPU's 40-bit address space, without overlap; the
 * image, callstack, free lists and every address of the HWRT arguments must
 * lie inside a buffer. One sample and one layer only. The commands' fields
 * that the kernel fills (the HWRT data address and the partial-render fence)
 * must be zero. Returns 1, or 0 with out unchanged. */
int pvr_replay_parse(const void *package, uint64_t bytes, struct pvr_replay_package *out);
/* Buffer i of a parsed package. */
struct pvr_replay_buffer pvr_replay_buffer_at(const void *package, uint32_t i);

/* The HWRT common record (88 bytes) and its two data records (384 bytes),
 * from the recorded arguments, as pvr_hwrt.c builds them for this core:
 * 16-pixel tiles and parameter format 2. Free list 0 is local, 1 global. */
void pvr_hwrt_records(const unsigned char args[PVR_REPLAY_HWRT_ARGS_BYTES], uint32_t common_firmware,
    uint32_t local_firmware, uint32_t global_firmware, unsigned char common[88], unsigned char data[2][384]);
void pvr_replay_hwrt(const struct pvr_replay_package *, uint32_t common_firmware,
    uint32_t local_firmware, uint32_t global_firmware, unsigned char common[88],
    unsigned char data[2][384]);
/* The firmware free-list record (struct rogue_fwif_freelist) after the initial
 * pages are inserted, as free_list_fw_init writes it. The initial pages fill
 * the last `initial` entries of the list (pvr_free_list_insert_pages_locked);
 * *first receives the index of the first. */
void pvr_replay_free_list(const struct pvr_replay_free_list *, uint32_t id,
    unsigned char record[PVR_REPLAY_FREE_LIST_BYTES], uint32_t *first);
/* The three commands with the fields the kernel fills: the HWRT data address
 * in each, and the geometry command's partial-render fence, the geometry
 * timeline at one less than this frame's value (pvr_queue.c). */
/* Growth on the firmware's request, as pvr_free_list_process_grow_req does:
 * the firmware has consumed the list's ready pages; when grow pages fit under
 * the list's maximum and in the available pages, the list gains them and holds
 * back its ready share again. Writes the FREELIST_GROW_UPDATE command for the
 * record at firmware and returns the pages added (0 when refused); *start is
 * the entry index of the first new page. */
uint32_t pvr_replay_grow(const struct pvr_replay_free_list *, uint32_t firmware, uint32_t available,
    uint32_t *active, uint32_t *ready, uint32_t *start, unsigned char response[PVR_CCB_COMMAND_BYTES]);
void pvr_replay_commands(const struct pvr_replay_package *, uint32_t hwrt_data_firmware,
    uint32_t geometry_timeline, uint32_t frame, unsigned char geometry[PVR_REPLAY_GEOMETRY_BYTES],
    unsigned char partial_render[PVR_REPLAY_FRAGMENT_BYTES],
    unsigned char fragment[PVR_REPLAY_FRAGMENT_BYTES]);
#endif
