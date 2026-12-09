/* SPDX-License-Identifier: MIT */
#include "peer.h"
/* The primary manifest declares no regions: the peer repeats that, and reaches the owner's GPU memory through the leases
 * that gpu_queue_context_join returns. Admission compares every byte of the records with the owner before startup. */
__attribute__((used,retain,section("sunstone_gpu_peer_manifest"),aligned(8)))
const struct ss_manifest gpu_queue_peer_manifest = {
    .magic=SS_MANIFEST_MAGIC,.version=SS_MANIFEST_VERSION,.bytes=SS_MANIFEST_HEAD_BYTES,
    .name="gpu-queue-peer",.devices_required=SS_DEVICE_GPU,.cluster=SS_CLUSTER_A55,
    .priority=2,.stack_bytes=4096
};
