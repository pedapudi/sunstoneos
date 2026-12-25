#ifndef SUNSTONE_APP_NPU_QUEUE_H
#define SUNSTONE_APP_NPU_QUEUE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The ring holds as many jobs as the open asks for (depth), at most the in_flight the application declared at ss_npu_open
 * (struct ss_npu_config; docs/designs/npu-resources.md): its entries are carved with its other tables when the NPU opens,
 * and a queue open deeper than that is refused. */
/* The queue has a handle for every resident graph the application declares and as many tensors in a handle as its graph has:
 * their tables, buffer groups and edges are allocated when the queue opens, from the NPU pool and sized by
 * the declaration (docs/designs/npu-resources.md). Only the ring's depth is fixed (above): a full ring is backpressure. */
/* Optional immutable image composition. Prepared-entry and tensor indices
 * are zero based. Every declared output/input pair has identical shape and
 * representation. Connected handles share one buffer lease. The OS copies and admits this table before scheduling. */
struct ss_npu_queue_edge { uint32_t producer, output, consumer, input; };
struct ss_npu_queue_edges { const struct ss_npu_queue_edge *edges; size_t count; };
extern const struct ss_npu_queue_edges ss_npu_queue_edges;
struct ss_npu_queue;
typedef uint32_t ss_npu_handle;
struct ss_npu_fence { struct ss_npu_queue *queue; uint64_t value; };
struct ss_npu_tensor { void *data; size_t bytes; };
enum ss_npu_tensor_kind { SS_NPU_INPUT, SS_NPU_OUTPUT };
/* One trusted EL0 producer, pinned to the NPU IRQ core, owns one queue for
 * its entire lifetime. Open is a slow asynchronous request: repeat until 1
 * (ready), 0 (pending), or -1 (refused/retained). depth and sequences (the
 * joined sequences the application will register) are fixed at open; each
 * must lie within the in_flight and sequences the application declared at
 * ss_npu_open, for which the NPU's memory was reserved before its page tables
 * were fixed. They are declared ahead because the NPU's memory cannot yet be
 * mapped while it runs; once it can, the queue open alone will size them. */
int ss_npu_queue_open(unsigned depth, unsigned sequences, struct ss_npu_queue **);
/* The same open, with tensor links chosen at run time instead of the image's constant table: after the scheduler has
 * started, the application passes up to the links edges it declared at ss_npu_open (docs/designs/npu-resources.md). The OS
 * copies the table once, checks every edge against the loaded graphs (same representation and size, one producer for each
 * consumer input) and links them before the ring becomes ready. A refused table refuses the open (-1). The table is read
 * only on the first call; later calls poll. */
int ss_npu_queue_open_linked(unsigned depth, unsigned sequences, const struct ss_npu_queue_edge *, size_t count,
                             struct ss_npu_queue **);
/* Slow lookup of an image-prepared resident entry; handles remain immutable.
 * 1 success, 0 unknown index. No command stream or device address is exposed. */
int ss_npu_queue_register(struct ss_npu_queue *, unsigned prepared_entry, ss_npu_handle *);
/* Join resident handles into one job: a slow asynchronous registration, made before the first submit, like the open: repeat
 * until 1 (registered: *out is the new handle), 0 (pending) or -1 (refused, or the queue is retained). The list is read only
 * on the first call; later calls poll. parts are distinct handles of resident graphs (ss_npu_queue_register), in execution
 * order, and at most as many as the open asked for (ss_npu_queue_open's sequences) can be registered. One submit of the new handle runs every part in that order as one device job: each part keeps its
 * device flush and stall, so a part reads what the parts before it wrote (tensor links pass them without a copy), and only
 * the last part completes, with one fence. The parts stay registered and usable on their own. The new handle has no tensors
 * of its own: read and write them through the parts' handles. Registration joins the parts' tensor groups, so acquiring
 * any of them waits for the last use of all of them (ss_npu_queue_acquire_handle). The 524,280-byte limit applies to each
 * hardware fetch. The runtime joins longer streams with forward LINK commands within the reserved command
 * allocation. All fetches share the job's timeout and fence. */
int ss_npu_queue_register_sequence(struct ss_npu_queue *, const ss_npu_handle *parts, size_t count, ss_npu_handle *out);
int ss_npu_queue_tensor(struct ss_npu_queue *, ss_npu_handle,
                       enum ss_npu_tensor_kind, unsigned, struct ss_npu_tensor *);
/* Record CPU writes after acquisition. Initial tensor contents are all dirty;
 * later leases clean only marked ranges. Mark every written input/output byte
 * before submit. Calls merge ranges per tensor in constant time. A returned
 * tensor pointer alone does not mark it dirty. 1 marked, 0 invalid/owned. */
int ss_npu_queue_dirty(struct ss_npu_queue *, ss_npu_handle,
    enum ss_npu_tensor_kind, unsigned index, size_t offset, size_t bytes);
#define SS_NPU_QUEUE_TIMEOUT_MAX_US UINT64_C(1000000)
enum { SS_NPU_QUEUE_INVALID = -2, SS_NPU_QUEUE_EXPIRED = -3 };
/* FIFO dependencies are zero or an already-published fence of this queue.
 * Each job has 1 through SS_NPU_QUEUE_TIMEOUT_MAX_US microseconds from
 * device start. This bounds the supervised wait for a lost interrupt.
 * 1 accepted. On 0, release a completed receipt or collect a pending
 * sequence registration before retrying. SS_NPU_QUEUE_INVALID means a bad
 * argument or exhausted fence numbers. Neither refusal changes the output
 * fence or transfers buffers. On -1 the queue is unavailable or retained,
 * and the device may already own the buffers. No allocation or syscall
 * occurs while the consumer is active; idle-to-active publication rings one
 * SVC doorbell. A failed doorbell retains the published entry and buffers.
 * First submission transfers the connected handles' tensor allocation sets to
 * the device after cache handoff. Repeats use unchanged inputs. No CPU may
 * touch that allocation set until acquire succeeds for its last queued use. */
int ss_npu_queue_submit(struct ss_npu_queue *, ss_npu_handle, struct ss_npu_fence after,
                        uint64_t timeout_us, struct ss_npu_fence *);
/* After the same checks for validity and capacity, read ss_counter_ticks()
 * once before cache handoff. At or past before_ticks, return SS_NPU_QUEUE_EXPIRED
 * without changing buffer ownership or writing the fence. Reuse the absolute
 * cutoff on retries. Accepted jobs stay in FIFO order even after the cutoff.
 * timeout_us still runs from device start. */
int ss_npu_queue_submit_before(struct ss_npu_queue *, ss_npu_handle, struct ss_npu_fence after,
    uint64_t before_ticks, uint64_t timeout_us, struct ss_npu_fence *);
/* 0 pending, 1 complete, -1 invalid/retained. Completion alone gives no CPU
 * buffer ownership. A fence remains queryable after its receipt is released. */
int ss_npu_queue_status(struct ss_npu_queue *, struct ss_npu_fence);
/* Acquire the handle's outputs after all its published uses complete. The
 * live receipt fence identifies a use of that handle; a later pending repeat refuses CPU
 * access. Completion is acquired before cache maintenance. 1 acquired,
 * 0 pending, -1 invalid/retained. Read outputs before submitting that handle
 * again. Input and output pointers are unavailable while device-owned. */
int ss_npu_queue_acquire(struct ss_npu_queue *, struct ss_npu_fence);
/* Acquire by resident handle after releasing or wrapping its receipt. This
 * waits for the current last use of every handle connected by image edges.
 * It never reads a recycled receipt. 1 acquired, 0 pending, -1 invalid/fault. */
int ss_npu_queue_acquire_handle(struct ss_npu_queue *, ss_npu_handle);
/* Release completed receipts in FIFO order. This returns ring capacity only;
 * it never gives the CPU access to buffers. A handle lease remains pinned
 * even when every receipt has been released. 1 released, 0 pending/invalid. */
int ss_npu_queue_release(struct ss_npu_queue *, struct ss_npu_fence);
/* Optional final-fence wait: a persistent direct IRQ notification, no service
 * hop or tick polling. Each job's own submit timeout (at most 1 s) bounds a lost interrupt. */
int ss_npu_queue_wait(struct ss_npu_queue *, struct ss_npu_fence);
/* Release every receipt and acquire every used handle or connected group. Repeat until
 * 1 closed, 0 pending, -1 retained. A fault never authorizes resource release. */
int ss_npu_queue_close(struct ss_npu_queue *);
#ifdef __cplusplus
}
#endif
#endif
