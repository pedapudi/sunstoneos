#ifndef SUNSTONE_NPU_RUNTIME_H
#define SUNSTONE_NPU_RUNTIME_H
#include "a733_npu_native.h"
#include "a733_npu_startup.h"
#include "npu_service.h"
#include "a733_storage_digest.h"
#include "npu_declaration.h"
#include "npu_pool.h"
#include "a733_npu_sequence.h"
#ifndef UINT_MAX
#define UINT_MAX 0xffffffffu
#endif
#include "nbg_assembly.h"

/* Compiled models loaded into fixed slots at runtime and run concurrently on
 * the one NPU (docs/designs/npu-breadth.md). Up to eight client tasks each
 * own one slot. A slot holds one catalogue model at a time; its client loads
 * a model by catalogue index, writes inputs in place, submits, and reads
 * outputs in place. Jobs of different slots share the NPU with round-robin
 * starts. The catalogue is fixed at preparation; the runtime admits each model by its structure and addresses
 * (nbg_assembly.h), not by a table of digests. */
/* No fixed count of slots, graphs or tensors: the runtime's tables are carved from the reservation at prepare, sized by the
 * declaration and the graphs (docs/designs/npu-resources.md). NPU_RUNTIME_NONE is "no slot". */
#define NPU_RUNTIME_NONE UINT_MAX
#define NPU_RUNTIME_DEVICE_BASE 0x10000000u
/* One hardware fetch rounded up to a page. Used by single-fetch diagnostics and as the legacy registration budget. */
#define NPU_RUNTIME_COMMAND_BYTES \
    ((A733_NPU_FETCH_BYTES + A733_NPU_MIN_COMMAND_BYTES - 1u) & ~(A733_NPU_MIN_COMMAND_BYTES - 1u))
#define NPU_RUNTIME_GROUP_BYTES 0x200000u
/* Bulk work runs in steps sized to fit 80 us at the design's worst-case rates
 * at 494 MHz: copied, hashed and checked LOAD chunks with the portable
 * SHA-256; streaming CRC32C and END compares; cache maintenance, END filling
 * and pool zeroing with its clean and invalidate; assembled operations. */
#define NPU_RUNTIME_LOAD_CHUNK 1024u
#define NPU_RUNTIME_READ_CHUNK 32768u
#define NPU_RUNTIME_CACHE_CHUNK 16384u
/* An image built with SUNSTONE_NPU_OP_TIMING=N (the most operations of any of its graphs) assembles one operation a step and
 * keeps where each operation's commands end, so that a job can run a graph's first operations only (npu_runtime_queue.c). */
#ifdef SUNSTONE_NPU_OP_TIMING
#define NPU_RUNTIME_ASSEMBLY_STEP 1u
#else
#define NPU_RUNTIME_ASSEMBLY_STEP 8u
#endif

/* A model as an address and a length. A graph handed over at run time (npu_runtime_register) is copied into kernel-owned memory
 * and the catalogue entry names that copy; a model given at prepare (a host check's) is read where it is and must stay
 * unchanged. No digest admits a model: the runtime admits by structure and addresses, and the NPU MMU confines it.
 * shares: 0 for a graph of its own; k + 1 when the entry is a second registration of entry k, an earlier graph of its own with
 * the same data and bytes. A copy needs per_graph slots: its slot maps no coefficients of its own and its jobs read entry k's,
 * in slot k, which LOAD requires to hold entry k already. It is decoded and laid out once, as entry k. */
struct npu_runtime_model { const void *data; size_t bytes; unsigned shares; };
/* Why npu_runtime_register refused a graph (the values of enum ss_npu_register_refusal in include/sunstone_app.h). */
enum { NPU_REGISTER_NONE, NPU_REGISTER_NOT_ADMISSIBLE, NPU_REGISTER_TOO_LARGE, NPU_REGISTER_FULL, NPU_REGISTER_SEALED,
       NPU_REGISTER_MEMORY };
/* One parent allocation of exactly npu_runtime_requirements bytes, 2 MiB
 * aligned in CPU and physical addresses, write-back cached and mapped at EL1.
 * The catalogue models stay outside it, live and unchanged for the runtime's
 * lifetime; LOAD authenticates each copy it makes. */
/* Graphs loaded after preparation (npu_runtime_register): capacity more catalogue entries, each model at most graph_bytes
 * long with no tensor larger than tensor_bytes. command_bytes bounds the assembled stream including its LINKs. When zero,
 * the legacy registration allocation is one fetch rounded to a page. */
/* per_graph: slot i holds catalogue model i for the whole run (a queue image keeps one graph resident in each slot) and its
 * regions are sized from that graph alone; 0 sizes every slot for the largest graph. It needs capacity 0, because a graph
 * registered later could go to any slot, and at most as many slots as graphs. LOAD refuses a graph that does not fit its slot. */
/* scratch, scratch_bytes: work memory for a sizing call (npu_runtime_reservation_with, npu_runtime_requirements_with), which
 * admits the graphs without a reservation to put their layouts in: npu_runtime_scratch_bytes says how much. Prepare takes
 * its work memory from the reservation and ignores them. */
/* queue: reserve the tables of the EL0 queue too (ss_npu_queue_tables_bytes): the links an application may ask for at run
 * time (queue_links), the edges the image's constant table holds (queue_image_links) and the ring's entries, one for each
 * job the application declares in flight (queue_depth). */
/* sequences: the joined command sequences the application may register (npu_runtime_sequence_build): one command allocation
 * sized from the admitted slots, mapped readable by the NPU from prepare on, and one more handle in the queue's tables for
 * each. A joined stream can continue through multiple hardware fetches. */
struct npu_runtime_bounds { unsigned capacity; size_t graph_bytes, tensor_bytes; unsigned per_graph;
                            void *scratch; size_t scratch_bytes; unsigned queue, queue_links, queue_image_links, queue_depth;
                            unsigned sequences; size_t command_bytes; };
struct npu_runtime_config {
    const struct npu_runtime_model *models; /* count entries; the caller keeps them alive until prepare returns */
    unsigned count, slots;
    struct npu_runtime_bounds bounds;
    uintptr_t cpu;
    uint64_t physical;
    size_t bytes;
    uintptr_t register_cpu;
    uint64_t register_physical;
    void (*fatal)(void *);
    void *fatal_cookie;
    /* The EL1-private allocator for the metadata (include/npu_pool.h): sized by npu_runtime_meta_bytes_with. */
    struct npu_meta *meta;
    /* Optional clock for the timing of prepare's parts (npu_runtime_prepare_parts): microseconds, any epoch. Prepare runs
     * before the scheduler, so the caller supplies the clock that is up then. */
    uint64_t (*now_us)(void *);
    void *now_cookie;
};
/* Where prepare's time went, in microseconds (zero without config.now_us). decode: opening and checking each graph's container
 * (twice per graph: the entry counts, then the plan); layout: the loader's plan of each graph; carve: the tables taken from
 * the reservation and the metadata; place: the device and CPU placement of the regions; fill: the slot regions' records and
 * END pairs; native: the NPU controller, memory layer and page tables, the commands and the checksums. */
struct npu_runtime_prepare_parts { uint64_t decode_us, layout_us, carve_us, place_us, fill_us, native_us; };
/* Slot states, written by preparation before bind, then by the worker. Clients
 * read with acquire
 * ordering. A client may write its inputs and read its outputs only while its
 * slot is READY and it has no request pending. */
enum npu_runtime_state {
    NPU_RUNTIME_EMPTY, NPU_RUNTIME_LOADING, NPU_RUNTIME_READY, NPU_RUNTIME_QUEUED,
    NPU_RUNTIME_PREPARED, NPU_RUNTIME_RUNNING, NPU_RUNTIME_FINISHED, NPU_RUNTIME_CHECKING,
    NPU_RUNTIME_CLOSED
};
/* One tensor of the loaded model: its decoded descriptor and its bytes in
 * the slot's read window (inputs) or write window (outputs). */
struct npu_runtime_tensor {
    void *data;
    size_t bytes;
    struct nbg_tensor tensor;
};
/* Preparation/worker counts for host models and board diagnostics. */
enum npu_runtime_step {
    NPU_RUNTIME_STEP_LOAD, NPU_RUNTIME_STEP_PREPARE, NPU_RUNTIME_STEP_POOL,
    NPU_RUNTIME_STEP_START, NPU_RUNTIME_STEP_CHECK, NPU_RUNTIME_STEP_KINDS
};
struct npu_runtime_counters {
    /* longest: the longest step of each kind in microseconds of the native
     * counter; the start step includes G and the trigger, not the LOAD step
     * that follows it. */
    uint64_t steps[NPU_RUNTIME_STEP_KINDS], longest[NPU_RUNTIME_STEP_KINDS], loads, refused_loads, jobs;
    uint64_t table_bytes, address_bytes, tail_bytes, readonly_bytes, reference_bytes;
    uint64_t zeroed_bytes, copied_bytes, cache_lines;
    /* Graph registrations (npu_runtime_register): how many, the bytes copied into kernel memory, and the microseconds spent in
     * the copy, in the decode of the copy's container and in the layout (the plan). The sums over all registrations. */
    uint64_t registered, registered_bytes, register_copy_us, register_decode_us, register_layout_us;
    /* NPU register accesses through the backend; on the board each one also
     * makes one AT translation in the native adapter's mapping check. */
    uint64_t register_reads, register_writes;
    uint64_t faulted_jobs; /* jobs that failed with an NPU MMU exception and were recovered from */
};

/* Private storage, public only so the platform can reserve it without a heap.
 * Application code must not modify these fields. */
struct npu_runtime_region { uintptr_t cpu; uint64_t physical; size_t bytes; uint32_t device; };
struct npu_runtime_span { uintptr_t cpu; size_t bytes; };
/* A joined command sequence: its command allocation, the bytes of its stream (0 until it is built) and the CRC of the stream,
 * the reference of its integrity check (npu_runtime_command_admitted). */
struct npu_runtime_sequence { struct npu_runtime_region command; uint32_t stream_bytes, crc; };
struct npu_runtime_slot {
    _Alignas(64) atomic_uint state;
    unsigned model, phase, span;
    size_t offset;
    struct npu_runtime_region command, constant, read, write;
    /* The slot's own tables, in the reservation: as many entries as the graphs of this slot need (layout.capacity). */
    struct nbg_assembly_buffer *targets;
    struct nbg_assembly_layout layout;
    struct npu_runtime_tensor *tensors;
    unsigned tensor_capacity;
    uint32_t stream_bytes, end_mark, address_crc, readonly_crc, crc;
    uint64_t timeout_us, finished;
    enum npu_service_result outcome; /* completion to publish after checking the read-only regions */
    /* Client-written fields stay on their own cache lines. */
    _Alignas(64) TaskHandle_t client;
    uint64_t pending;
    enum npu_service_operation pending_operation;
    unsigned opened, closed;
    unsigned job_failed;    /* npu_job.c: a request of this slot failed; written only by the slot's client */
    unsigned reopen_state;  /* the state the slot closed from (READY or EMPTY), which a restart gives back */
    unsigned resident_load; /* the load was made by the owner (npu_runtime_load_resident): no client waits for a reply */
#ifdef SUNSTONE_NPU_OP_TIMING
    /* The command offset where operation k + 1 of the graph ends, for its operations but the last; op_count is the graph's
     * operations, 0 when it has more than SUNSTONE_NPU_OP_TIMING. */
    uint32_t op_end[SUNSTONE_NPU_OP_TIMING], op_count;
#endif
};
struct npu_runtime {
    struct npu_runtime_slot *slot;   /* slots entries, in the reservation */
    /* Per-graph tables, count entries each, placed at the start of the runtime's reservation (npu_runtime_tables_bytes):
     * the catalogue and the plan of each graph. */
    struct npu_runtime_model *catalogue;
    struct nbg_assembly_layout *plans;
    struct npu_meta *meta;           /* the EL1-private allocator: it holds the kernel copy of each registered graph */
    struct a733_npu_buffer *buffers; /* the registered NPU buffers (1 + 4 * slots), built by prepare */
    struct npu_runtime_span *spans;  /* the worker's spans of one step: as many as the largest slot has tensors */
    void *scratch; size_t scratch_bytes; /* work memory of linking and registration (one largest layout, twice) */
    void *queue_tables; size_t queue_bytes; size_t queue_tensors; /* the ring's tables (pool) */
    void *queue_meta; size_t queue_meta_bytes;                     /* the adapter's edge tables and command records (metadata) */
     unsigned queue_links, queue_image_links, queue_depth; /* the queue's reservation */
    void *memory_tables, *service_tables; /* the memory layer's and the service's tables, carved at prepare */
    size_t later_graph_bytes, later_command_bytes; /* declared limits for graphs registered after prepare */
    unsigned later_entries;          /* table entries of a graph registered after prepare */
    atomic_uint count;   /* catalogue entries in use; register publishes the next one with release order */
    unsigned capacity, slots;
    unsigned register_refusal;   /* why the last npu_runtime_register returned 0: an NPU_REGISTER_* value */
    uint64_t (*now_us)(void *);
    void *now_cookie;
    struct npu_runtime_prepare_parts parts;
    size_t command_bytes, constant_bytes, read_bytes, write_bytes;
    uintptr_t parent_cpu;
    size_t parent_bytes;
    size_t placed_bytes;   /* the end of the placement in the parent, a multiple of NPU_RUNTIME_GROUP_BYTES: what prepare used */
    struct a733_npu_buffer bootstrap;
    uint32_t table_crc, bootstrap_crc;
    struct a733_npu_native native;
    struct a733_npu_command *commands; /* slots + 1 + sequences, in the reservation: the bootstrap, each slot's, each sequence's */
    struct npu_runtime_sequence *sequence; /* sequences entries, in the metadata */
    unsigned sequences;
    /* The work list of a build: one part for each slot, the most a sequence of distinct slots has (metadata; none without
     * sequences). */
    struct a733_npu_sequence_part *sequence_parts;
    struct npu_service service;
    struct a733_npu_startup *startup;
    /* Worker-private LOAD state: one load runs at a time. */
    struct nbg_model view;
    struct nbg_assembly_cursor cursor;
    unsigned loading, checking, last_started;
    uint64_t finishes;
    /* Diagnostic timestamp after the fetch doorbell and its DSB complete.
     * Updated only when SUNSTONE_NPU_QUEUE_TIMING is enabled. */
#ifdef SUNSTONE_NPU_QUEUE_TIMING
    uint64_t doorbell_ticks;
#endif
    struct npu_runtime_counters counters;
    /* The runtime's failure is service.signals->runtime_failed (struct npu_service_signals in npu_service.h). */
    unsigned prepared, bound, resident, tensor_links;
    /* npu_runtime_restart_poll: its stage (0 none, 1 the startup, 2 the service's resume; bootstrap task only) and the
     * restarts completed. */
    unsigned restarting;
    uint64_t restarts;
    enum npu_declaration_result refusal; /* why prepare refused: the resource that did not fit */
};

/* Size of the parent allocation for slots slots and these catalogue models,
 * or 0 when a model is absent from the build-time catalogue or refused by the
 * decoder or assembler. Every slot gets the largest read-only region,
 * read window and write window of any model, so any slot can load any model.
 * Reads the models; no other effect. */
/* The memory a declaration of slots reserves for these graphs: 0 with the result NPU_DECLARATION_OK and the size in
 * *bytes, or the resource that does not fit (a graph that is not admissible, the NPU's 32-bit address space, the
 * pool). Hashes each model, so it is a start-up call. */
enum npu_declaration_result npu_runtime_reservation_with(const struct npu_runtime_model *models, unsigned count,
                                                        unsigned slots, size_t pool_bytes, size_t *bytes,
                                                        const struct npu_runtime_bounds *);
/* Add a graph after preparation: any task that owns the runtime, one at a time. The model must stay alive and unchanged;
 * it is admitted like the linked ones (structure and addresses), must fit the bounds the reservation was made for, and
 * its SHA-256 taken here is the reference for LOAD's copy. Returns 1 and its catalogue index, or 0. */
int npu_runtime_register(struct npu_runtime *, const void *model, size_t bytes, unsigned *index);
enum npu_declaration_result npu_runtime_reservation(const struct npu_runtime_model *models, unsigned count, unsigned slots, size_t pool_bytes,
                            size_t *bytes);
/* The work memory a sizing call needs for these models: one layout of the largest graph and a record of each graph's regions
 * (0 when a model is not admissible). */
size_t npu_runtime_scratch_bytes(const struct npu_runtime_model *models, unsigned count);
/* The bytes at the start of a reservation for the fixed tables of count graphs and slots slots: the catalogue, the plans and
 * digests, the slot records (a multiple of 64). The variable tables (layouts, tensors, service, buffers) follow them and
 * are sized by the graphs. */
size_t npu_runtime_tables_bytes(unsigned count, unsigned slots);
/* The bytes of EL1-private metadata prepare takes from config.meta for the same arguments (0 when a graph is refused). */
size_t npu_runtime_meta_bytes_with(const struct npu_runtime_model *, unsigned count, unsigned slots,
                                   const struct npu_runtime_bounds *);
size_t npu_runtime_requirements_with(const struct npu_runtime_model *, unsigned count, unsigned slots,
                                    const struct npu_runtime_bounds *);
size_t npu_runtime_requirements(const struct npu_runtime_model *, unsigned count, unsigned slots);

/* EL1, before scheduling, zero storage once. Authenticates and plans every
 * catalogue model, places the three groups (read-only regions with the NPU
 * table arena, bootstrap stream and load staging; read windows; write
 * windows), each starting and ending on a 2 MiB boundary, builds the NPU page
 * tables with 4 KiB entries and one unmapped page after every allocation,
 * fills every command allocation with END pairs and records the table and
 * bootstrap checksums. Refuses a DCZID_EL0 that prohibits DC ZVA or reports
 * a block other than 64 bytes. Slots start EMPTY. Any failure after
 * admission is terminal and retains the parent allocation. */
int npu_runtime_prepare(struct npu_runtime *, const struct npu_runtime_config *);
/* Pre-scheduler. clients[i] is the only task that may use slot i; tasks are
 * distinct and none is the startup task. Constructs the deferred service in
 * runtime mode with one command per slot. */
int npu_runtime_bind(struct npu_runtime *, struct a733_npu_startup *, const TaskHandle_t clients[],
                     UBaseType_t priority, UBaseType_t affinity);
/* Optional resident loader: pre-scheduler, after prepare and before bind.
 * Assemble each selected model into a separate slot once. Empty slots only;
 * no device operation. The resident bind gives one trusted caller all slots'
 * tensor windows and queue commands; ordinary requests use slot zero only.
 * One OPEN/CLOSE owns this resident set. This keeps network interpretation
 * in the loader while the queue accepts generic prepared command handles. */
int npu_runtime_preload(struct npu_runtime *, unsigned slot, unsigned model);
/* The resident client hands the load to the worker, which notifies the client after publishing completion.
 * wait blocks on that notification until the caller's deadline. It returns zero on expiry or failure.
 * A refused wait leaves the slot and its storage with the runtime. Results are 1 loaded, 0 startup pending and -1 refused. */
int npu_runtime_load_resident(struct npu_runtime *, unsigned slot, unsigned model, int (*wait)(void));
/* Slow, pre-bind device-only edge between two preloaded slots. Tensor shape,
 * representation and allocation size must agree. Reassembles the consumer's
 * resident addresses once; no copy or cache operation is needed between jobs.
 * Linked runtimes require bind_resident and refuse subsequent LOAD operations.
 * Submit the consumer after the producer's fence, or prepare one stream that
 * preserves their flush/stall boundary. CPU access waits for the final user. */
int npu_runtime_link_tensor(struct npu_runtime *, unsigned producer, unsigned output,
                            unsigned consumer, unsigned input);
/* The same link after the scheduler has started, from the resident client task while every slot is loaded and idle and
 * before the direct queue is claimed (a queue open links, then claims). It re-assembles the consumer and cleans its caches. */
int npu_runtime_link_tensor_running(struct npu_runtime *, unsigned producer, unsigned output,
                                    unsigned consumer, unsigned input);
int npu_runtime_bind_resident(struct npu_runtime *, struct a733_npu_startup *, TaskHandle_t,
                              UBaseType_t priority, UBaseType_t affinity);
/* Required, after bind and before scheduling: interrupt completion through
 * npu_service_bind_irq on the embedded service. Activation is refused
 * without it. idle_hint 1 keeps the idle-register hint until board evidence
 * qualifies INTID 97 delivery. */
int npu_runtime_bind_irq(struct npu_runtime *, const struct npu_service_irq_ops *, void *cookie,
                         UBaseType_t route, unsigned idle_hint);
/* Designated EL1 startup task only, as npu_session_startup_poll and
 * npu_session_stop_poll. The stop poll requires every slot's successful CLOSE. */
enum a733_npu_platform_result npu_runtime_startup_poll(struct npu_runtime *);
enum a733_npu_platform_result npu_runtime_stop_poll(struct npu_runtime *);
/* Start the stopped NPU again in the same lifetime (docs/designs/npu-lifecycle.md). Enable once, after the interrupt's
 * bind and before scheduling, with the interrupt's restart callback (npu_application_irq_restart's contract); the worker
 * then parks after a final CLOSE instead of ending, and an interrupt while parked retains the service. The poll is the
 * startup task's, after npu_runtime_stop_poll returned READY: it prepares the parked worker, runs the startup's restart
 * (npu_runtime_startup_poll's waits apply: PENDING until the next step), gives each slot back the state it closed from
 * (a loaded graph stays loaded), clears its client's open and close marks and resumes the worker. READY once the client
 * may OPEN again; RETAINED, with every resource kept, after any failure. */
int npu_runtime_restart_enable(struct npu_runtime *, int (*irq)(void *));
enum a733_npu_platform_result npu_runtime_restart_poll(struct npu_runtime *);

/* Slot client only. OPEN joins the shared controller (timeout required);
 * LOAD replaces the slot's model with catalogue entry model and replies once
 * the slot is READY or the load is refused, which leaves it EMPTY; SUBMIT
 * (timeout required, the job deadline) runs the loaded model on the inputs
 * already written in place and replies once the job is DONE and its check
 * passed, or FAULT; CLOSE leaves the controller and ends the slot. Between
 * SUBMIT and its reply the read and write windows belong to the device. One
 * request may be pending; waits must be finite. A FAULT reply, a mismatch in
 * an interim integrity check or a controller fault retains every slot. */
int npu_runtime_send(struct npu_runtime *, unsigned slot, enum npu_service_operation, unsigned model,
                     uint64_t timeout_us, TickType_t wait, uint64_t *ticket);
/* SUBMIT also expires at the given absolute time in the runtime's checked A733 counter clock. */
int npu_runtime_submit_until(struct npu_runtime *, unsigned slot, uint64_t timeout_us, uint64_t until_us,
                             TickType_t wait, uint64_t *ticket);
int npu_runtime_collect(struct npu_runtime *, unsigned slot, uint64_t ticket,
                        struct npu_service_reply *, TickType_t wait);
/* Slot client only, while the slot is READY and no request is pending:
 * section is NBG_INPUT or NBG_OUTPUT. Returns 1 on success. */
int npu_runtime_tensor(const struct npu_runtime *, unsigned slot, enum nbg_section_id, unsigned index,
                       struct npu_runtime_tensor *);

/* Join the streams of resident slots into sequence index (one of the declared sequences, not yet built), in execution order:
 * each part keeps its final flush and stall, and only the last part raises the completion event (a733_npu_sequence.h). The
 * owner of the resident runtime only, while every part is READY and no job runs. Each part's stream is checked intact before
 * it is read; the parts are not changed and stay usable. The sequence reads and writes the parts' own buffers, through the
 * mappings the parts already have. Returns 1 built and cleaned to memory, 0 refused with nothing changed (a part that is not
 * a distinct READY slot, a sequence already built, a stream longer than one fetch), -1 a part whose stream changed. */
int npu_runtime_sequence_build(struct npu_runtime *, unsigned index, const unsigned *slots, size_t count);
/* Whether c is the command of a READY slot or of a built sequence, and its bytes are those that were admitted: the slot's
 * address-bearing bytes or the sequence's stream, and END pairs to the end of the fetch. The direct queue's registration check. */
int npu_runtime_command_admitted(struct npu_runtime *, const struct a733_npu_command *c);

/* Interim integrity checks, in drivers/npu/a733_npu_runtime_interim.c until
 * the fixed read-only mappings exist. Worker or preparation only. */
uint32_t npu_runtime_crc32c(uint32_t crc, const void *, size_t);
/* T: every NPU table word against the checksum recorded at preparation. */
int npu_runtime_tables_intact(struct npu_runtime *);
/* A, before each trigger: the slot's address-bearing bytes (NN descriptors
 * and command stream) and every END pair after the stream up to the fetch end. */
int npu_runtime_stream_intact(struct npu_runtime *, struct npu_runtime_slot *);
/* LOAD: one step of the CRC references for A and H, over the bytes the load
 * wrote; the caller starts the slot's cursor with crc UINT32_MAX. Returns 1
 * once both are recorded. */
int npu_runtime_reference_step(struct npu_runtime *, struct npu_runtime_slot *);
/* H, after each job: one step over the slot's read-only bytes with the same
 * cursor rule. Returns 0 while bytes remain, then 1 on a match, -1 otherwise. */
int npu_runtime_check_step(struct npu_runtime *, struct npu_runtime_slot *);
/* After a successful prepare: the part of the parent beyond placed_bytes is not used and the owner may give it back; this
 * makes parent_bytes the placed bytes (nothing may lie beyond them afterwards). Returns the new parent_bytes, or 0 when the
 * runtime is not prepared. */
size_t npu_runtime_trim_parent(struct npu_runtime *);
#endif
