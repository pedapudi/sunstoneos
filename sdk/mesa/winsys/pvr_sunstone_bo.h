/* SPDX-License-Identifier: MIT */
#ifndef PVR_SUNSTONE_BO_H
#define PVR_SUNSTONE_BO_H

#include "pvr_sunstone.h"
#include "util/list.h"

enum heap_index { GENERAL, PDS, USC, RGNHDR, VIS_TEST, TRANSFER_FRAG, HEAP_COUNT };

struct ss_block {
   struct list_head link;
   void *base;
   uint64_t size;
   uint64_t used_end;
   struct util_vma_heap free_space;
   bool release_failed;
};

struct ss_bo {
   struct pvr_winsys_bo base;
   struct ss_block *block;
   uint64_t addr;
   uint64_t pm_id; /* Private service backing, with no CPU address. */
   uint32_t flags;
   int refs;
};

struct ss_vma {
   struct pvr_winsys_vma base;
   struct list_head retained;
};

struct pvr_ss_memory {
   pthread_mutex_t lock;
   struct list_head blocks;
   struct list_head retained;
   struct pvr_winsys_heap heaps[HEAP_COUNT];
   unsigned initialized;
   struct pvr_winsys_vma *general, *pds, *usc;
};

#endif
