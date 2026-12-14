/* Native Vulkan VM with the real ledger. A second copy of DRAM exposes only
 * table bytes the worker has published to the GPU. */
#include "a733_gpu_vulkan_space.h"
#include "pvr_internal.h"
#include "sunstone_app.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE UINT64_C(0x50000000)
#define VA UINT64_C(0x8000000000)
#define RW (SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE)
static _Alignas(4096) unsigned char cpu_ram[6 * UMEM_CHUNK], gpu_ram[sizeof(cpu_ram)];
static unsigned fail_clean;
static void *cpu(void *ctx, uint64_t pa)
{
    (void)ctx;
    assert(pa >= BASE && pa - BASE < sizeof(cpu_ram));
    return cpu_ram + (pa - BASE);
}
static int convert(void *ctx, uint64_t pa, unsigned policy)
{
    (void)ctx;
    assert(pa >= BASE && !(pa % UMEM_CHUNK) && pa - BASE < sizeof(cpu_ram));
    assert(policy == UMEM_NC || policy == UMEM_WB);
    return 0;
}
static int maintain(void *ctx, enum umem_op op, uint64_t pa, uint64_t bytes)
{
    (void)ctx;
    assert(pa >= BASE && pa - BASE < sizeof(cpu_ram) && bytes <= sizeof(cpu_ram) - (pa - BASE));
    if (op == UMEM_OP_ZERO) memset(cpu(NULL, pa), 0, bytes);
    if (op == UMEM_OP_CLEAN || op == UMEM_OP_CLEAN_INVALIDATE) {
        assert(!((pa | bytes) & 63));
        if (fail_clean) return -1;
        memcpy(gpu_ram + (pa - BASE), cpu(NULL, pa), bytes);
    }
    return 0;
}
static const unsigned char *visible(uint64_t pa)
{
    assert(pa >= BASE && pa - BASE < sizeof(gpu_ram) && !(pa % UMEM_PAGE));
    return gpu_ram + (pa - BASE);
}
static uint64_t walk(const unsigned char context[32], uint64_t va)
{
    uint32_t cat = pvr_get32(visible(pvr_get64(context)) + 4 * (va >> 30));
    if (!(cat & 1)) return 0;
    uint64_t dir = pvr_get64(visible((uint64_t)(cat & ~1u) << 8) + 8 * ((va >> 21) & 511));
    if (!(dir & 1)) return 0;
    assert(!(dir & 6)); /* 4 KiB pages */
    return pvr_get64(visible(dir & ~UINT64_C(4095)) + 8 * ((va >> 12) & 511));
}
static struct umem_buf alloc_bo(struct umem *u, uint16_t owner, unsigned policy, unsigned access)
{
    struct umem_buf b;
    const struct umem_request rq = {.bytes = UMEM_CHUNK, .align = UMEM_CHUNK, .owner = owner,
        .policy = policy, .access = access | (policy == UMEM_NC ? SS_ACCESS_UNCACHED : 0)};
    assert(umem_alloc(u, &rq, &b) == UMEM_OK);
    int ready;
    do ready = umem_prepare_step(u, &b, UMEM_CHUNK); while (!ready);
    assert(ready == 1);
    return b;
}

int main(void)
{
    struct umem u;
    void *cells = calloc(512, umem_cell_bytes());
    uint8_t chunks[6];
    const struct umem_hooks hooks = {.phys_to_virt = cpu, .convert_chunk = convert, .maintain = maintain};
    const struct umem_range bank = {BASE, sizeof(cpu_ram)};
    assert(cells && umem_init(&u, &hooks, cells, 512, chunks, BASE, 6, &bank, 1) == UMEM_OK);
    const uint64_t initial = umem_free_bytes(&u);
    struct umem_buf block = alloc_bo(&u, 3, UMEM_NC, RW);
    struct umem_buf wrong = alloc_bo(&u, 4, UMEM_NC, RW);
    struct umem_buf wb = alloc_bo(&u, 3, UMEM_WB, RW);
    struct a733_vk_vm vm = {0};
    unsigned char fw[32];
    assert(a733_vk_vm_init(&vm, &u, 3, fw) == SS_GPU_VK_OK);
    struct ss_gpu_vk_map map = {.block = block.base, .offset = UMEM_PAGE, .bytes = 3 * UMEM_PAGE,
        .va = VA, .flags = SS_GPU_VK_BYPASS_CACHE};
    struct ss_gpu_vk_map other = map;
    other.block = wrong.base;
    assert(a733_vk_vm_map(&vm, &other) == SS_GPU_VK_REFUSED);
    other.block = wb.base;
    assert(a733_vk_vm_map(&vm, &other) == SS_GPU_VK_REFUSED);
    other = map;
    other.offset = UMEM_CHUNK;
    assert(a733_vk_vm_map(&vm, &other) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_map(&vm, &map) == SS_GPU_VK_OK && a733_vk_vm_map(&vm, &map) == SS_GPU_VK_REFUSED);
    const uint64_t bits = 9; /* SLC bypass and VALID */
    assert(walk(fw, VA) == ((block.base + UMEM_PAGE) | bits));
    assert(walk(fw, VA + 2 * UMEM_PAGE) == ((block.base + 3 * UMEM_PAGE) | bits));
    assert(!walk(fw, VA + 3 * UMEM_PAGE));
    assert(a733_vk_vm_cpu(&vm, VA + 45, 11, 0) == cpu(NULL, block.base + UMEM_PAGE + 45));
    assert(!a733_vk_vm_cpu(&vm, VA + 45, 11, SS_GPU_VK_PM_PROTECT));
    assert(!a733_vk_vm_cpu(&vm, VA - 1, 2, 0) && !a733_vk_vm_cpu(&vm, VA + 3 * UMEM_PAGE - 4, 5, 0));
    assert(a733_vk_vm_pin(&vm, VA + 32, 24) == SS_GPU_VK_OK && a733_vk_vm_unmap_begin(&vm, &map) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_unpin(&vm, VA + 32, 24) == SS_GPU_VK_OK);
    assert(a733_vk_vm_finish(&vm) == SS_GPU_VK_REFUSED && umem_free(&u, &block) == UMEM_BUSY);

    /* Enabling the GPU SLC changes the leaf's bypass bit. The CPU mapping
     * still comes from the admitted Normal-NC block. */
    struct ss_gpu_vk_map cached = {.block = block.base, .offset = 4 * UMEM_PAGE,
        .bytes = UMEM_PAGE, .va = VA + UMEM_CHUNK};
    assert(a733_vk_vm_map(&vm, &cached) == SS_GPU_VK_OK);
    assert(walk(fw, cached.va) == ((block.base + cached.offset) | 1));
    assert(a733_vk_vm_cpu(&vm, cached.va, 4, 0) == cpu(NULL, block.base + cached.offset));
    assert(a733_vk_vm_unmap_begin(&vm, &cached) == SS_GPU_VK_OK);
    assert(!walk(fw, cached.va));
    assert(a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK);

    /* Disjoint VAs can alias a BO with identical protection and caching. */
    other = map;
    other.va += 2 * UMEM_CHUNK;
    other.flags = 0;
    assert(a733_vk_vm_map(&vm, &other) == SS_GPU_VK_REFUSED);
    other.flags = map.flags;
    assert(a733_vk_vm_map(&vm, &other) == SS_GPU_VK_OK && walk(fw, VA) == walk(fw, other.va));
    assert(umem_device_maps(&u, &block) == 2);
    assert(a733_vk_vm_unmap_begin(&vm, &map) == SS_GPU_VK_OK && !walk(fw, VA));
    assert(!a733_vk_vm_cpu(&vm, VA, 1, 0) && umem_device_maps(&u, &block) == 2);
    assert(a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK && umem_device_maps(&u, &block) == 1);

    /* The PM ID cannot name a shared block, and a kernel PM buffer's physical
     * base cannot be remapped through either the public or the private API. */
    uint64_t id, second;
    const uint64_t pm_bytes = 33*UMEM_PAGE;
    assert(a733_vk_vm_pm_create(&vm,pm_bytes,&id) == SS_GPU_VK_PENDING && !id);
    assert(a733_vk_vm_pm_create(&vm,pm_bytes,&id) == SS_GPU_VK_PENDING && !id);
    assert(a733_vk_vm_pm_create(&vm,pm_bytes,&id) == SS_GPU_VK_OK && id);
    struct ss_gpu_vk_map pm = {.block=id,.va=VA+3*UMEM_CHUNK,.bytes=pm_bytes,
                               .flags=SS_GPU_VK_PM_PROTECT|SS_GPU_VK_BYPASS_CACHE};
    struct ss_gpu_vk_map forged = pm;
    forged.block = block.base;
    assert(a733_vk_vm_map(&vm,&forged) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_map(&vm,&pm) == SS_GPU_VK_OK);
    const uint64_t fw_protect = UINT64_C(1)<<62;
    const uint64_t private_pa = walk(fw,pm.va) & ~(bits | fw_protect);
    assert(walk(fw,pm.va) == (private_pa | bits | fw_protect));
    assert(umem_owner_of(&u,private_pa) == UMEM_OWNER_KERNEL);
    assert(!memcmp(cpu(NULL,private_pa),(char[4096]){0},4096));
    uint32_t *entries = a733_vk_vm_cpu(&vm,pm.va,8,SS_GPU_VK_PM_PROTECT);
    assert(entries == cpu(NULL,private_pa));
    entries[1] = 42;
    forged.block = private_pa; forged.va += UMEM_CHUNK;
    assert(a733_vk_vm_map(&vm,&forged) == SS_GPU_VK_REFUSED);
    forged.flags = SS_GPU_VK_BYPASS_CACHE;
    assert(a733_vk_vm_map(&vm,&forged) == SS_GPU_VK_REFUSED);
    struct ss_gpu_vk_map alias = pm;
    alias.va += UMEM_CHUNK;
    assert(a733_vk_vm_map(&vm,&alias) == SS_GPU_VK_OK && walk(fw,alias.va) == walk(fw,pm.va));
    assert(a733_vk_vm_pm_drop(&vm,id) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_unmap_begin(&vm,&pm) == SS_GPU_VK_OK && a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK);
    assert(a733_vk_vm_unmap_begin(&vm,&alias) == SS_GPU_VK_OK && a733_vk_vm_pm_drop(&vm,id) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK);
    assert(a733_vk_vm_map(&vm,&pm) == SS_GPU_VK_OK && entries[1] == 42);
    assert(a733_vk_vm_unmap_begin(&vm,&pm) == SS_GPU_VK_OK && a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK);
    assert(a733_vk_vm_pm_drop(&vm,id) == SS_GPU_VK_OK && a733_vk_vm_pm_drop(&vm,id) == SS_GPU_VK_REFUSED);
    assert(a733_vk_vm_pm_create(&vm,UMEM_PAGE,&second) == SS_GPU_VK_OK && second != id);
    assert(a733_vk_vm_map(&vm,&pm) == SS_GPU_VK_REFUSED);
    pm.block=second; pm.bytes=UMEM_PAGE;
    assert(a733_vk_vm_map(&vm,&pm) == SS_GPU_VK_OK); /* reset must release this PM mapping and BO */

    /* Grow past the first host bookkeeping page and use more than one page
     * directory. Every mapping is to a live suballocation of the block. */
    for (unsigned i = 0; i < 96; ++i) {
        map.va = VA + (i + UINT64_C(1)) * UMEM_GIB;
        assert(a733_vk_vm_map(&vm, &map) == SS_GPU_VK_OK);
        assert(walk(fw, map.va) == ((block.base + UMEM_PAGE) | bits));
    }
    /* The allocator cannot supply a directory below the narrowed test GPU
     * aperture. The existing table set and all ledger records remain valid. */
    assert(umem_device_limit_set(&u, 1, UMEM_GIB) == UMEM_OK);
    map.va += UMEM_GIB;
    assert(a733_vk_vm_map(&vm, &map) == SS_GPU_VK_NO_MEMORY);
    assert(!walk(fw, map.va) && umem_device_maps(&u, &block) == 97);
    assert(umem_device_limit_set(&u, 1, UINT64_C(1) << 36) == UMEM_OK);
    fail_clean = 1;
    assert(a733_vk_vm_map(&vm, &map) == SS_GPU_VK_LOST);
    assert(a733_vk_vm_finish(&vm) == SS_GPU_VK_LOST && umem_device_maps(&u, &block) == 98);
    assert(umem_free(&u, &block) == UMEM_BUSY);
    fail_clean = 0;
    assert(a733_vk_vm_reset_stopped(&vm) == SS_GPU_VK_OK && umem_device_maps(&u, &block) == 0);
    assert(a733_vk_vm_init(&vm, &u, 3, fw) == SS_GPU_VK_OK);
    assert(a733_vk_vm_map(&vm, &map) == SS_GPU_VK_OK);
    assert(a733_vk_vm_unmap_begin(&vm, &map) == SS_GPU_VK_OK && umem_free(&u, &block) == UMEM_BUSY);
    assert(a733_vk_vm_unmap_end(&vm) == SS_GPU_VK_OK && umem_free(&u, &block) == UMEM_OK);
    assert(a733_vk_vm_finish(&vm) == SS_GPU_VK_OK && !vm.space.ledger);
    assert(umem_free(&u, &wrong) == UMEM_OK && umem_free(&u, &wb) == UMEM_OK);
    assert(!umem_check(&u) && umem_free_bytes(&u) == initial);
    free(cells);
    puts("Vulkan VM mapping, alias protection, publication and retirement passed");
}
