#include "iommu-space.h"
#include "dma_address_width.h"

#define PAGE UINT64_C(4096)

static int real(uint16_t masters)
{
    return masters && !(masters & ~A733_IOMMU_REAL_MASTERS);
}

int os_iommu_space_reserve(struct os_iommu_space *s, uint64_t bytes, uint64_t align, uint64_t *iova,
                           struct os_iommu_iova *range, uint16_t masters, uint64_t guard)
{
    const uint64_t limit = A733_IOMMU_IOVA_LIMIT;
    if(!range || range->masters || !iova || !real(masters) || s->owner.state == A733_IOMMU_OWNER_FAULT ||
       !bytes || bytes > limit || guard > (limit - bytes) / 2 || ((guard | bytes) & (PAGE - 1)) ||
       align < PAGE || align > limit || (align & (align - 1))) return -1;
    /* Each master's reservations have one detach boundary. */
    for(const struct os_iommu_iova *r = s->ranges; r; r = r->next)
        if((r->masters & masters) && r->masters != masters) return -1;

    /* First fit in the gaps between live reservations. Alignment applies to the mapped address. */
    struct os_iommu_iova **slot = &s->ranges;
    uint64_t left = OS_IOMMU_IOVA_BASE;
    for(;;) {
        const uint64_t right = *slot ? (*slot)->first : limit;
        const uint64_t at = (left + guard + align - 1) & ~(align - 1);
        if(at <= right && bytes + guard <= right - at) {
            *range = (struct os_iommu_iova){.next = *slot, .first = at - guard, .end = at + bytes + guard,
                                         .iova = at, .bytes = bytes, .masters = masters};
            *slot = range;
            *iova = at;
            return 1;
        }
        if(!*slot) return -1;
        left = (*slot)->end;
        slot = &(*slot)->next;
    }
}

static void forget(struct os_iommu_iova **slot)
{
    struct os_iommu_iova *r = *slot;
    *slot = r->next;
    *r = (struct os_iommu_iova){0};
}

static struct os_iommu_iova **find_range(struct os_iommu_space *s, const struct os_iommu_iova *range)
{
    struct os_iommu_iova **slot = &s->ranges;
    while(*slot && *slot != range) slot = &(*slot)->next;
    return slot;
}

static int unmap(struct os_iommu_space *s, struct os_iommu_iova *range)
{
    if(a733_iommu_owner_unmap(&s->owner, range->masters, &range->mapped, 1) != 1) return -1;
    range->mapped = (struct a733_iommu_span){0};
    return 1;
}

int os_iommu_space_unmap(struct os_iommu_space *s, struct os_iommu_iova *range)
{
    if(!range || !range->mapped.bytes || !*find_range(s, range)) return -1;
    return unmap(s, range);
}

int os_iommu_space_release(struct os_iommu_space *s, struct os_iommu_iova *range)
{
    if(!range) return -1;
    if(!range->masters) return 1;
    struct os_iommu_iova **slot = find_range(s, range);
    if(!*slot || s->owner.state == A733_IOMMU_OWNER_FAULT) return -1;
    if(range->mapped.bytes && unmap(s, range) != 1) return -1;
    forget(slot);
    return 1;
}

static struct os_iommu_iova *pending(struct os_iommu_space *s, uint16_t masters, const struct a733_iommu_span *span)
{
    for(struct os_iommu_iova *r = s->ranges; r; r = r->next)
        if(r->masters == masters && r->iova == span->iova && span->bytes && span->bytes <= r->bytes && !r->mapped.bytes) return r;
    return NULL;
}

static int install(struct os_iommu_space *s, uint16_t masters, const struct a733_iommu_span *spans,
                   unsigned count, int attach)
{
    if(!real(masters) || !spans || !count) return -1;
    for(unsigned i = 0; i < count; ++i)
        if(!pending(s, masters, &spans[i])) return -1;
    const int result = attach ? a733_iommu_owner_attach(&s->owner, masters, spans, count) :
        a733_iommu_owner_map(&s->owner, masters, spans, count);
    if(result == 1)
        for(unsigned i = 0; i < count; ++i) pending(s, masters, &spans[i])->mapped = spans[i];
    return result;
}

int os_iommu_space_attach(struct os_iommu_space *s, uint16_t masters, const struct a733_iommu_span *spans, unsigned count)
{
    if(s->owner.state == A733_IOMMU_OWNER_FAULT) return -1;
    const int result = install(s, masters, spans, count, 1);
    /* A later attach can fault after publishing leaves to a live directory
     * but before touching the new masters or setting their attached bits. */
    return s->owner.state == A733_IOMMU_OWNER_FAULT ? OS_IOMMU_ATTACH_RETAINED : result;
}

int os_iommu_space_map(struct os_iommu_space *s, uint16_t masters, const struct a733_iommu_span *spans, unsigned count)
{
    return install(s, masters, spans, count, 0);
}

int os_iommu_space_detach(struct os_iommu_space *s, uint16_t masters, int require_clean)
{
    if(!real(masters)) return -1;
    for(const struct os_iommu_iova *r = s->ranges; r; r = r->next)
        if((r->masters & masters) && r->masters != masters) return -1;
    if(require_clean || (s->owner.attached & masters)) {
        const int result = a733_iommu_owner_detach(&s->owner, masters, require_clean);
        if(result != 1) return result;
    }
    /* Even after bypass, peers can still walk a failed update. Keep the
     * ranges and their backing until the last detach retires the tables. */
    if(s->owner.state == A733_IOMMU_OWNER_FAULT && (s->owner.directory || s->owner.clock_held)) return -1;
    struct os_iommu_iova **slot = &s->ranges;
    while(*slot) {
        struct os_iommu_iova *r = *slot;
        if(r->masters != masters) {
            slot = &r->next;
            continue;
        }
        if(s->owner.attached && r->mapped.bytes && unmap(s, r) != 1) return -1;
        forget(slot);
    }
    return 1;
}
