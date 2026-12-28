#ifndef SUNSTONE_NPU_CANCEL_H
#define SUNSTONE_NPU_CANCEL_H

/* The call borrows the callback and context. Return nonzero to stop.
 * Supply NULL instead of a token to disable cancellation. */
struct npu_cancel {
    int (*requested)(void *context);
    void *context;
};

static inline int npu_cancelled(const struct npu_cancel *cancel)
{
    return cancel && (!cancel->requested || cancel->requested(cancel->context));
}
#endif
