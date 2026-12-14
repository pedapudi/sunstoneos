#!/usr/bin/env python3
"""Build the indexed-texture device input of the GPU render profiles 2, 3 and 4.

These builders came from the retired standalone gpu-render image; tools/gpu-conformance.py still builds its scenes
with them. CHUNK is the 64 KiB transfer piece that tool's USB time model counts.
"""
import math
import struct

CHUNK=65536
TEXTURE_SIZE=1<<14  # Rogue sampled extent, rogue_hw_utils.h:276-281.
MAX_STRIDE=1<<15     # STRIDE_IMAGE_WORD1.stride, rogue/texstate.xml:465.

def input_bytes(vertices,indices,width,height,pixels,*,profile=2,state=0,batches=(),stride=None):
    """Build position/UV vertices, uint16 indices, profile-4 batch records and
    padded linear RGBA8 texels."""
    if not 1<=len(vertices)<=65536 or not 3<=len(indices)<=65535 or len(indices)%3:
        raise ValueError('GPU indexed geometry bounds')
    if stride is None:stride=(width+1)&~1
    if not 0<width<=TEXTURE_SIZE or not 0<height<=TEXTURE_SIZE or not width<=stride<=MAX_STRIDE:
        raise ValueError('GPU texture bounds')
    if not state_valid(profile,state):raise ValueError('GPU graphics state')
    if (profile==4)!=bool(batches) or (profile==4 and len(batches)!=batch_count(state)):raise ValueError('GPU batch count')
    if len(pixels)!=width*height*4:raise ValueError('GPU RGBA8 texture length')
    result=bytearray()
    for row in vertices:
        if len(row)!=6 or not all(math.isfinite(x) for x in row):raise ValueError('GPU position/UV vertex')
        packed=struct.pack('<6f',*row)
        if profile==4:
            # Same binary32 view-volume bounds as the native validator.
            x,y,z,w,u,v=struct.unpack('<6I',packed)
            if not 0x37800000<=w<=0x47800000 or x&0x7fffffff>w or y&0x7fffffff>w or z&0x7fffffff>w or \
                    (z&0x80000000 and z&0x7fffffff) or u&0x7fffffff>0x47800000 or v&0x7fffffff>0x47800000:
                raise ValueError('GPU perspective vertex')
        elif not all(-1<=x<=1 for x in row[:2]) or not ((row[2]==0 if profile==2 else 0<=row[2]<=1) and row[3]==1) or not all(0<=x<=1 for x in row[4:]):
            raise ValueError('GPU position/UV vertex')
        result.extend(packed)
    for index in indices:
        if type(index) is not int or not 0<=index<len(vertices):raise ValueError('GPU vertex index')
        result.extend(struct.pack('<H',index))
    for batch in batches:
        if len(batch)!=4 or not batch_valid(*batch,len(indices)):raise ValueError('GPU batch record')
        result.extend(struct.pack('<4I',*batch))
    for y in range(height):
        result.extend(pixels[y*width*4:(y+1)*width*4]);result.extend(bytes((stride-width)*4))
    shape=(width,height,stride,len(vertices),len(indices))
    return (shape,bytes(result),state) if profile>=3 else (shape,bytes(result))

def batch_count(state):
    return (state&31)|((state>>13)<<5)

def batch_frame(count,flags=0):
    """Encode the split count field while keeping the original sampler bits."""
    if type(count) is not int or count<=0 or flags&~0x1fe0:raise ValueError('GPU batch state')
    state=(count&31)|((count>>5)<<13)|flags
    if not state_valid(4,state):raise ValueError('GPU batch state')
    return state

def state_valid(profile,state):
    """Profile 3 takes depth/blend bits; profile 4 takes the frame state:
    batch count, linear filtering, U/V VkSamplerAddressMode and sRGB."""
    if type(state) is not int:return False
    if profile==2:return state==0
    if profile==3:return 0<=state<16 and bool(state&3 or not state&4)
    # VDM stream through the border-color table in GENERAL, matching the native encoder.
    capacity=(0x16000-0x11000-20-4)//(20+26*4)
    return profile==4 and 0<=state<1<<32 and 1<=batch_count(state)<=capacity and (state>>6)&7<=4 and (state>>9)&7<=4

def batch_valid(first,count,state,stencil,index_count):
    """One record: index range, depth/cull/blend/color/stencil state and the
    stencil reference/compare-mask/write-mask word."""
    if not all(type(x) is int and 0<=x<2**32 for x in (first,count,state,stencil)):return False
    if count<3 or count%3 or first>index_count or count>index_count-first or state>>23 or (state>>4)&3==3:return False
    if (state>>6)&7>4 or (state&(1<<9) and (state>>6)&7) or stencil>>24:return False
    return bool(state&(1<<10)) or (not state&(0xfff<<11) and not stencil)
