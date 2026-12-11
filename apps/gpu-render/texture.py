#!/usr/bin/env python3
"""Upload indexed textured triangles and copy frames from an owned GPU session."""
import math
import struct
import time

STATUS,BEGIN,WRITE,SUBMIT,READ_FRAME,CLOSE=range(6)
CHUNK=65536
SCREEN_SIZE=1<<13  # BXM screen_size8K, rogue_hw_utils.h:249-255.
TEXTURE_SIZE=1<<14  # Rogue sampled extent, rogue_hw_utils.h:276-281.
MAX_STRIDE=1<<15     # STRIDE_IMAGE_WORD1.stride, rogue/texstate.xml:465.
VERSIONS={2:4,3:5,4:6}

def session(base,width=1920,height=1080,profile=2,*,sample_stride=None,sample_height=None):
    """Declare output geometry and the sampled RGBA8 capacity (pitch in pixels)."""
    if sample_stride is None:sample_stride=(width+1)&~1
    if sample_height is None:sample_height=height
    if (profile not in (2,3,4) or len(base)!=592 or not 0<width<=SCREEN_SIZE or not 0<height<=SCREEN_SIZE or
            not 0<sample_stride<=MAX_STRIDE or not 0<sample_height<=TEXTURE_SIZE):
        raise ValueError('GPU texture session geometry')
    return base+struct.pack('<5Q',0x4153373347545831,profile+2,632,
                            width|(sample_stride<<32),height|(sample_height<<32))

def session_geometry(raw):
    """Decode each 632-byte wire version into profile, target and source capacity."""
    magic,version,size,width,height=struct.unpack_from('<5Q',raw,592)
    if magic!=0x4153373347545831 or not 1<=version<=6 or size!=len(raw) or size!=632:
        raise ValueError('Invalid GPU texture session envelope')
    if version<=3:
        if not 0<width<=1920 or not 0<height<=1080:raise ValueError('Invalid legacy GPU output')
        return version+1,width,height,1920,1080
    pitch,rows=width>>32,height>>32
    width,height=width&0xffffffff,height&0xffffffff
    if not 0<width<=SCREEN_SIZE or not 0<height<=SCREEN_SIZE or not 0<pitch<=MAX_STRIDE or not 0<rows<=TEXTURE_SIZE:
        raise ValueError('Invalid GPU texture session geometry')
    return version-2,width,height,pitch,rows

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

def request(operation,frame,epoch,generation=0,offset=0,payload=b'',shape=(0,0,0,0,0),state=0,profile=2):
    if len(payload)>CHUNK:raise ValueError('GPU copied chunk bound')
    return struct.pack('<4I2Q8I',0x49585047,VERSIONS[profile],operation,frame,epoch,generation,offset,len(payload),*shape,state)+payload

def frames(write,read,epoch,inputs,timeout=50,*,profile=2):
    """Use supplied bounded transport functions; stream each frame before reuse.

    write(bytes, remaining_seconds) sends one request. read(maximum_bytes,
    remaining_seconds) returns a nonempty prefix. Neither function opens a device.
    """
    if profile not in (2,3,4) or not 0<epoch<2**64 or not 0<timeout<60:raise ValueError('GPU session deadline')
    end=time.monotonic()+timeout
    def remaining():
        n=end-time.monotonic()
        if n<=0:raise TimeoutError('GPU texture operation deadline')
        return n
    def exact(n):
        out=bytearray();boundary=False
        while len(out)<n:
            part=bytes(read(min(CHUNK,n-len(out)),remaining()))
            if not part:
                # TinyUSB's FIFO path emits one automatic ZLP after a
                # packet-aligned burst. It may delimit consecutive chunks or
                # remain pending before the next response header.
                if boundary:raise ValueError('Repeated empty GPU transfer')
                boundary=True;continue
            if len(part)>n-len(out):raise ValueError('GPU output stream length')
            boundary=False
            out.extend(part)
        remaining();return bytes(out)
    def exchange(operation,frame,generation=0,offset=0,payload=b'',shape=(0,0,0,0,0),state=0):
        raw=request(operation,frame,epoch,generation,offset,payload,shape,state,profile)
        if write(raw,remaining())!=len(raw):raise ValueError('Short GPU texture request')
        # Ask for one byte beyond the fixed header: at full speed its 64-byte
        # packet must terminate with TinyUSB's ZLP. At high speed the same
        # header is already a short packet. Native code publishes body chunks
        # only after this header transfer completes.
        header=bytes(read(65,remaining()))
        if not header:header=bytes(read(65,remaining()))
        if len(header)!=64:raise ValueError('GPU response header transfer')
        h=struct.unpack('<12I2Q',header)
        if h[:2]!=(0x4f585047,VERSIONS[profile]) or h[3]!=operation or h[12]!=epoch or h[9]:
            raise ValueError('GPU texture response identity')
        return h
    h=exchange(STATUS,0)
    if h[2]!=0 or h[4]!=0:raise ValueError('GPU texture session already used')
    outputs=[];current=0
    for item in inputs:
        shape,data=item[:2];state=item[2] if len(item)==3 else 0
        if not state_valid(profile,state):raise ValueError('GPU graphics state')
        if current>=(2**32-1)//2:raise ValueError('GPU frame sequence exhausted')
        h=exchange(BEGIN,current,shape=shape,state=state)
        if h[2]!=1 or h[4]!=current:raise ValueError('GPU input draft refused')
        generation=h[13]
        for offset in range(0,len(data),CHUNK):
            h=exchange(WRITE,current,generation,offset,data[offset:offset+CHUNK])
            if h[2]!=1 or h[13]!=generation:raise ValueError('GPU upload refused')
        h=exchange(SUBMIT,current,generation)
        current+=1
        if h[2]!=1 or h[4]!=current:raise ValueError('GPU draw incomplete')
        h=exchange(READ_FRAME,current)
        width,height,stride,total=h[5:9]
        if h[2]!=1 or h[4]!=current or not 0<width<=SCREEN_SIZE or not 0<height<=SCREEN_SIZE or stride!=(width+1)&~1 or total!=stride*height*4 or h[10]!=total:
            raise ValueError('GPU framebuffer geometry')
        outputs.append({'width':width,'height':height,'stride':stride,'pixels':exact(total)})
    h=exchange(CLOSE,current)
    if h[2]!=1 or h[4]!=current or h[11]!=1:raise ValueError('GPU shutdown incomplete')
    return outputs

def capture_frames(device,epoch,inputs,timeout=50,*,profile=2):
    """Use the coordinator's identity-validated, locked, already running handle."""
    def write(data,remaining):return device.write(0x02,data,timeout=max(1,int(remaining*1000)))
    def read(n,remaining):return device.read(0x81,n,timeout=max(1,int(remaining*1000)))
    return frames(write,read,epoch,inputs,timeout,profile=profile)
