#ifndef SUNSTONE_BT_CLASSIC_MEMORY_H
#define SUNSTONE_BT_CLASSIC_MEMORY_H

#include "bt_acl.h"
#include "bt_memory.h"

/* Registration checks exact typed extents. Ownership checks in the data path
 * include the extent that moved out of each protocol's control object. */
static inline int bt_classic_array(const void *base,size_t count,size_t width,size_t alignment)
{
    return count<=SIZE_MAX/width&&(uintptr_t)base%alignment==0&&a733_span_incl_nonempty(base,count*width);
}
#define bt_classic_span(base, count, type) bt_classic_array((base),(count),sizeof(type),_Alignof(type))

static inline int bt_acl_storage_disjoint(const struct bt_acl *a, const void *p, size_t n)
{
    return bt_range_disjoint_empty(a,sizeof(*a),p,n) &&
        bt_range_disjoint_empty(a->links,a->link_count*sizeof(*a->links),p,n);
}

static inline int bt_acl_lower_disjoint(const struct bt_acl *a, const void *p, size_t n)
{
    const struct bt_hci *h=a->hci;
    return bt_acl_storage_disjoint(a,p,n)&&bt_range_disjoint_empty(h,sizeof(*h),p,n)&&
        bt_range_disjoint_empty(h->transport.binding.uart,sizeof(struct a733_uart),p,n)&&
        bt_h4_receive_disjoint(&h->transport,p,n);
}
#endif
