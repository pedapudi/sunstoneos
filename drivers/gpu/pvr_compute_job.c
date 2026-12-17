/*
 * Copyright © 2022, 2025 Imagination Technologies Ltd.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#include "sunstone_stack_callbacks.h"
#include "pvr_compute_job.h"
#include "pvr_internal.h"
#include "gpu_queue.h"
#include "a733_range.h"
#include <string.h>
static uint64_t get64(const void *p,size_t off) { return pvr_get64((const unsigned char *)p + off); }
static void put32(void *p,size_t off,uint32_t v) { pvr_put32((unsigned char *)p + off, v); }
static void put64(void *p,size_t off,uint64_t v) { pvr_put64((unsigned char *)p + off, v); }
/* A 64-bit DOUTW constant: DOUTW writes data word 0 to the even destination
 * register and word 1 to the odd one, as Mesa's end-of-tile and clear-colour
 * DOUTWs use it (pvr_pds.c:570-573 and 3238-3247), and the USC programs take
 * the low half from the even register. Port 3-1 showed the opposite order
 * fault: with the high word first, the probe read GPU address 0x80, the high
 * half of its input pointer (board-session-20261025-22, s22-gfj-postmortem).
 * Mesa's save-restore generator stores the high word first
 * (pvr_pds.c:3664-3667) while its shader reads the low half from register 0;
 * that path is likely wrong in Mesa and is not the reference. */
static void doutw_pair(void *p,size_t off,uint64_t v) { put64(p,off,v); }
static void words(void *p,size_t off,const uint32_t *w,size_t count)
{
    /* A loop keeps constant tables in .rodata; unrolled stores take more .text. */
#pragma clang loop unroll(disable)
    for(size_t i=0;i<count;++i)put32(p,off+4*i,w[i]);
}
/* Writes only the fields it names; the caller zeroes the command first. */
void pvr_compute_job_command_flags(unsigned char compute[96],uint64_t border,uint64_t cdm,uint64_t resume,uint32_t flags)
{
    put64(compute,8,border>>2);
    put64(compute,40,cdm);
    put64(compute,48,resume);
    /* Resume unified four, shared allocation, four 16-byte PDS data units. */
    put32(compute,60,(4u<<21)|(1u<<20)|(4u<<1));
    put32(compute,80,flags);
}
void pvr_compute_job_fence_pds(void *fence)
{
    static const uint32_t code[]={0xc2c00002u,0xd3000000u,0x80000010u,0xf0000005u,0xd3000000u};
    words(fence,16,code,5);
}
static __attribute__((always_inline)) void grid_pds(void *pds,uint64_t task,const uint32_t groups[3],uint64_t input,uint64_t output)
{
    /* Pinned compute PDS: coefficient task [0,10), ordinary task [10,13).
     * Insert pointer writes at the ordinary entry. The relative branch10
     * still enters that prefix; coefficient tasks halt before it. */
    static const uint32_t data[]={0,0,0x10000002u,0x10004001u,0x10008002u,0x1000c000u,
        0x90008000u,0x80008000u,0,0,0,0,0,0,0,0,0,0};
    static const uint32_t code[]={0xc2c0000au,0x90022000u,0x90026041u,0x9002a0c3u,
        0xf0024001u,0xf0034101u,0xf0040601u,0xf0050701u,0xf0060800u,0xd3000000u,
        0xf0160a01u,0xf01a0c01u,0xf0074001u,0xfc000002u,0xd3000000u};
    words(pds,0,data,18);words(pds,128,code,15);
    put64(pds,0,task);
    for(unsigned i=0;i<3;++i)put32(pds,48+4*i,groups[i]);
    /* Pointer constants, low word first (doutw_pair). Their control words
     * omit LAST; the ordinary local-index write ends it. */
    doutw_pair(pds,80,input);put32(pds,88,2);
    doutw_pair(pds,96,output);put32(pds,104,0x4002);
}
__attribute__((always_inline)) void pvr_compute_job_grid_pds_abi(void *pds,unsigned abi,uint64_t task,const uint32_t groups[3],uint64_t input,uint64_t output)
{
    grid_pds(pds,task,groups,input,output);
    if(abi!=GPU_QUEUE_ABI_GRID_INLINE)return;
    /* A third ordinary-task DOUTW, before the local-index write: data pair
     * 14 (byte 112, block bytes 8-15) under control word 30 (byte 120,
     * unified, AO 4, both halves). The local index moves to AO 6 (control
     * word 7: LAST, unified, AO 6, lower half). The code ends at byte 191. */
    static const uint32_t code[]={0xf01e0e01u,0xf0074001u,0xfc000002u,0xd3000000u};
    words(pds,128+4*12,code,4);
    put32(pds,28,0x8000c000u);
    put64(pds,112,0);put32(pds,120,0x8002u);put32(pds,124,0);
}
int pvr_compute_job_grid_inline(void *pds,const struct gpu_queue_lease_info *lease,const struct gpu_queue_job *job)
{
    if(!job->bindings||!gpu_queue_job_has_bindings(job)||!gpu_queue_job_has_arguments(job)||
       8u*(job->bindings-1u)+job->argument_bytes>GPU_QUEUE_INLINE_BYTES)return 0;
    /* The argument block as the GRID ABI lays it out at byte 320, zero-filled. */
    unsigned char b[GPU_QUEUE_INLINE_BYTES]={0};
    const struct gpu_queue_binding *bindings = gpu_queue_job_bindings(job);
    for(unsigned i=1;i<job->bindings;++i)
        put64(b,8*(i-1),lease[bindings[i].lease].address+bindings[i].address);
    memcpy(b+8*(job->bindings-1),gpu_queue_job_arguments(job),job->argument_bytes);
    doutw_pair(pds,80,get64(b,0));doutw_pair(pds,112,get64(b,8));
    return 1;
}
unsigned pvr_compute_job_pds_data_units(unsigned abi)
{ return abi==GPU_QUEUE_ABI_GRID_INLINE?8u:7u; }
unsigned pvr_compute_job_common_words(const struct gpu_queue_program *p)
{
    if(!p||(p->coefficients!=3&&p->coefficients!=7))return 0;
    if(p->abi==GPU_QUEUE_ABI_GRID||p->abi==GPU_QUEUE_ABI_GRID_INLINE)
        return p->local_words||p->barriers?0:p->coefficients;
    if(p->abi!=GPU_QUEUE_ABI_LOCAL||!p->local_words||
       p->local_words>GPU_QUEUE_COMMON_WORDS-p->coefficients||
       p->barriers>GPU_QUEUE_BARRIER_TASK||p->local_size[2]!=1||
       !p->local_size[0]||p->local_size[0]>32||!p->local_size[1]||p->local_size[1]>32||
       p->local_size[0]*p->local_size[1]!=32)return 0;
    return p->coefficients+p->local_words;
}
int pvr_compute_job_grid_cdm_data(void *cdm,uint32_t pds,uint32_t fence,const uint32_t groups[3],unsigned common_words,
                                  unsigned data_units)
{
    if(!common_words||common_words>GPU_QUEUE_COMMON_WORDS||data_units<7||data_units>8)return 0;
    /* Five unified regs (seven inline) ->2x16B; coefficients are allocated
     * per workgroup. Three PDS temps ->1x16B; 112 data bytes ->7x16B, 128
     * inline ->8x16B. */
    put32(cdm,0,(((common_words+15)/16)<<18)|(2u<<12)|(1u<<8)|(data_units<<2)|(1u<<1));
    put32(cdm,4,pds);put32(cdm,8,pds+128);
    for(unsigned i=0;i<3;++i)put32(cdm,12+4*i,groups[i]-1);
    put32(cdm,24,31u<<18); /* One 32-lane hardware task per workgroup. */
    put32(cdm,28,(1u<<2)|(1u<<1)|1u);put32(cdm,32,fence|(1u<<2)|(1u<<1));
    put32(cdm,36,fence+16);put32(cdm,40,0);put32(cdm,44,0);put32(cdm,48,0);
    put32(cdm,52,8u<<27);put32(cdm,56,2u<<30);
    return 1;
}
void pvr_compute_job_grid_cdm_link(void *cdm,uint64_t next_cdm_gpu)
{
    put32(cdm,28,(1u<<30)|(uint32_t)((next_cdm_gpu>>32)&0xffu));
    put32(cdm,32,(uint32_t)(next_cdm_gpu&~UINT64_C(3)));
}
int pvr_compute_job_grid_cdm_resources(void *cdm,uint32_t pds,uint32_t fence,const uint32_t groups[3],unsigned common_words)
{
    return pvr_compute_job_grid_cdm_data(cdm,pds,fence,groups,common_words,7);
}
