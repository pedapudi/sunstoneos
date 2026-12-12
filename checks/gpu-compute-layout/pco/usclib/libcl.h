/* SPDX-License-Identifier: MIT
 * Host OpenCL C 2.0 execution adapter for unchanged shaders/gpu_layout_*.cl.
 * Clang -x cl -cl-std=CL2.0 supplies opencl-c-base.h vector types and
 * __builtin_astype casts; this header routes workgroup/PCO intrinsics to C. */
#ifndef HOST_GPU_LAYOUT_LIBCL_H
#define HOST_GPU_LAYOUT_LIBCL_H

#define KERNEL2D(x, y) __kernel void

uint host_get_group_id(uint dim);
uint host_get_local_id(uint dim);
void host_barrier(uint flags);
float host_fmaf(float a, float b, float c);
int4 host_convert_int4_rte(float4 v);
float2 nir_unpack_half_2x16(uint x);
uint host_load_vtxin(uint offset);
uint2 nir_uadd64_32(uint lo, uint hi, uint offset);
uint2 host_dma_ld_2(uint2 addr);
uint4 host_dma_ld_4(uint2 addr);
uint16 host_dma_ld_16(uint2 addr);
void host_dma_st_1(uint flags, uint2 addr, uint v0);
void host_dma_st_2(uint flags, uint2 addr, uint v0, uint v1);

static inline uint host_min_u32(uint a, uint b) { return a < b ? a : b; }
static inline int4 host_convert_int4(float4 v)
{
    return (int4)((int)v.x, (int)v.y, (int)v.z, (int)v.w);
}

#define get_group_id(d) host_get_group_id(d)
#define get_local_id(d) host_get_local_id(d)
#define barrier(f) host_barrier(f)
#define fma(a, b, c) host_fmaf((a), (b), (c))
#define min(a, b) host_min_u32((a), (b))
#define convert_int4(v) host_convert_int4(v)
#define convert_int4_rte(v) host_convert_int4_rte(v)

#define nir_load_vtxin_pco(n, offset) host_load_vtxin(offset)
#define nir_dma_ld_pco(n, addr) host_dma_ld_##n(addr)
#define HOST_ST_SELECT(_1, _2, NAME, ...) NAME
#define nir_dma_st_pco(flags, addr, ...) \
    HOST_ST_SELECT(__VA_ARGS__, host_dma_st_2, host_dma_st_1)(flags, addr, __VA_ARGS__)

#endif /* HOST_GPU_LAYOUT_LIBCL_H */
