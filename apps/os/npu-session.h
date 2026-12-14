#ifndef SUNSTONE_OS_NPU_SESSION_H
#define SUNSTONE_OS_NPU_SESSION_H
#include <stdint.h>
#define OS_NPU_SESSION_MAGIC UINT64_C(0x415337334f4e5031)
#define OS_NPU_SESSION_BYTES 264u
/* Version 2 added the application's declaration of NPU resources, four full-width fields (docs/designs/npu-resources.md);
 * version 3 adds the bounds of the graphs it loads at run time; version 4 drops the digest of the image's model catalogue:
 * a graph runs as compiled, admitted by its structure and isolated by the page tables and the NPU MMU, so the session
 * names no list of models. The last reserved word is now graph_region; the version stays 4, because an image without the field
 * refuses a nonzero word. The word that named the image's client model is now flags; the version stays 4 for the same reason
 * (the model was always zero, and zero flags is the session without them). Earlier versions are no longer admitted. */
#define OS_NPU_SESSION_VERSION 4u
/* Fixed optional profile; the supervisor grants this exact private interval.
 * Evidence hashes bind external facts, never manufacture those facts. */
struct os_npu_session {
    /* reserved_identities: once the command-admission and supervisor identities of the standalone NPU composition
     * (apps/npu-board), where EL3 admitted commands for a separate supervisor. In the OS the EL1 NPU service admits the
     * commands and the OS supervisor supervises, both fixed by the image, so no session word names them. The words are
     * kept, and ignored, so recorded sessions keep version 4 and their bytes. */
    uint64_t magic,version,bytes,owner,reserved_identities[2];
    /* sequences: the most joined command sequences the application may ask for at ss_npu_queue_open and register on its ring
     * (ss_npu_queue_register_sequence); each reserves one command allocation. Only a queued session declares any. The word was
     * reserved (zero, read by nothing), so the version stays 4: a session without sequences is the same bytes. The session
     * sets no job count: an application runs the jobs it submits, and its receipt checks their count
     * (docs/designs/npu-resources.md). */
    /* graph_region: the place plus one, among the run's inputs (graph_input of tools/session.py --npu), of the input that holds its compiled graphs behind
     * an index (apps/os/npu-graph-index.h), or zero when the application registers its graphs at run time. Admission copies the
     * graphs out of that region and sizes the pool from them. */
    /* flags: OS_NPU_OBSERVE, observe of the session's NPU bounds (tools/session.py --npu); no other bit is admitted. */
    uint32_t pck_client,flags,sequences,graph_region;
    /* A placement request for the NPU's reservation: its base and size, both zero when the allocator chooses (the normal case).
     * Any image accepts a request; the ledger reserves exactly that extent and refuses it unless it is free DRAM above the image
     * that stays inside one 4 GiB window. Only an explicit request sets these words: tools/session.py --npu-pool and the runner's
     * --npu-pool option write them, and the session preparation zeroes them otherwise (apps/os/host.py set_npu_pool_request). */
    uint64_t pool_request[2];
    /* reserved_digests: once five digests (admission, clock, power, supervision, DDR) copied from a reviewed session. Admission
     * tested only that each was nonzero, and nothing compared them with anything, so they carried no fact the NPU uses: the
     * service's clock, power and DDR state come from its startup (drivers/npu/a733_npu_startup.c) and the owners it takes.
     * The 160 bytes are kept, and ignored, for the same reason as reserved_identities. */
    uint8_t reserved_digests[160];
    /* What the application declares: concurrent graphs (slots), jobs kept in flight, graphs kept resident and tensor
     * links. All must be declared; none has a width limit below the memory they need. */
    uint32_t slots,in_flight,graphs,links;
    /* Graphs beyond those the image links are loaded at run time (npu_runtime_register): each is at most graph_bytes
     * long and has no tensor larger than tensor_bytes. The reservation is made for these bounds; both zero means the
     * application loads no graph at run time. */
    uint32_t graph_bytes,tensor_bytes;
};
_Static_assert(sizeof(struct os_npu_session)==OS_NPU_SESSION_BYTES,"OS NPU session geometry");
/* The declaration chooses how the application submits (docs/designs/npu-resources.md): one job in flight is the synchronous
 * service, with one client task and one slot; more is the EL0 ring, which keeps graph i resident in slot i and runs on the NPU
 * interrupt's core. EL3 admission, the EL1 service and the host pre-flight read the same rule. */
static inline int os_npu_session_queued(const struct os_npu_session *n){return n->in_flight>1;}
/* The application observes its jobs (ss_npu_observe): a diagnostic, admitted only in the returning lifetime. */
#define OS_NPU_OBSERVE 1u
static inline int os_npu_session_flags_admitted(const struct os_npu_session *n,int returning)
{return !(n->flags&~OS_NPU_OBSERVE)&&(returning||!(n->flags&OS_NPU_OBSERVE));}
#endif
