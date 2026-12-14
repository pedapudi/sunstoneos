/* Capture in the format the application gives at open, one sequence at a time, from one of two sources that the open
 * names: the I2S microphone (ss_capture_open) or recorded PCM in the application's memory (ss_capture_replay_open).
 * Either open takes the PCM buffer from the ledger for the format's max_frames. The I2S stream writes directly into the
 * buffer after the application's 64-byte container headroom; replay copies into the same place. */
#include "os.h"
#include "application.h"
#include "capture.h"
#include "audio-stream.h"
#include "boot.h"
#include "owner-memory.h"
#include <string.h>
/* The open's format, and the buffer it took: the headroom and the PCM capacity, held for the application's tasks to
 * read and, in replay, write for as long as the OS runs. Only the application task that owns capture changes it. device
 * is set when the source is the I2S stream. */
static struct {struct ss_audio_format format;uint8_t *buffer;size_t capacity;unsigned device;} opened;
/* Recorded input uses the same copied output and caller headroom as device
 * capture. Only the application task accesses this state. */
static struct {
    const uint8_t *input;
    uint64_t frames,cursor,start,last;
    uint32_t window,frame_bytes,rate,sequence,pending,ready_frames;
    unsigned opened,paced,started,failed;
} replay;
static int valid(const struct ss_audio_format *f)
{
    return f&&f->rate_hz>=8000&&f->rate_hz<=192000&&f->channels&&f->channels<=2&&
        (f->bits==16||f->bits==24||f->bits==32)&&f->min_frames&&f->min_frames<=f->max_frames;
}
/* The PCM buffer for capacity bytes after the headroom, mapped for the application. */
static uint8_t *take(size_t capacity)
{
    void *base;
    if(capacity>SIZE_MAX-SS_CAPTURE_HEADROOM||
       os_memory_held_acquire(SS_CAPTURE_HEADROOM+capacity,SS_MEMORY_READ|SS_MEMORY_WRITE,&base)!=SS_MEMORY_OK)return NULL;
    return base;
}
int ss_capture_replay_open(const struct ss_audio_format *f,const void *pcm,size_t bytes,uint32_t frames,uint32_t paced)
{
    /* One source per boot: the buffer and the format belong to the first open. */
    if(os_application_live()!=1||opened.format.rate_hz||replay.opened||paced>1||!valid(f)||!pcm||
       !frames||frames<f->min_frames||frames>f->max_frames)return 0;
    const uint32_t frame=f->channels*(f->bits/8);
    const uint64_t window=(uint64_t)frames*frame,capacity=(uint64_t)f->max_frames*frame;
    if(bytes%frame||window>bytes||capacity>SIZE_MAX||bytes/frame>UINT64_MAX/A733_SMP_COUNTER_HZ)return 0;
    uint8_t *buffer=take((size_t)capacity);
    if(!buffer)return 0;
    opened.buffer=buffer;opened.capacity=(size_t)capacity;opened.format=*f;
    replay.input=pcm;
    replay.frames=bytes/frame;replay.window=frames;replay.frame_bytes=frame;
    replay.rate=f->rate_hz;replay.paced=paced;replay.opened=1;
    return 1;
}
static int replay_read(uint32_t sequence,void **pcm,size_t *bytes)
{
    if(replay.failed||(replay.pending&&sequence<replay.pending))return -1;
    if(sequence!=replay.sequence){
        if(replay.sequence==UINT32_MAX||sequence!=replay.sequence+1||
           (replay.pending&&replay.pending!=sequence))return -1;
        uint64_t remaining=replay.frames-replay.cursor;
        uint32_t frames=remaining<replay.window?(uint32_t)remaining:replay.window;
        if(!frames||frames<opened.format.min_frames)return -1;
        replay.pending=sequence;
        if(replay.paced){
            uint64_t now=a733_smp_counter();
            if(!replay.started){replay.start=replay.last=now;replay.started=1;}
            if(now<replay.last){replay.failed=1;return -1;}
            replay.last=now;
            uint64_t ticks=(replay.cursor+frames)*A733_SMP_COUNTER_HZ;
            uint64_t due=ticks/replay.rate+(ticks%replay.rate!=0);
            if(now-replay.start<due)return 0;
        }
        size_t n=(size_t)frames*replay.frame_bytes;
        memcpy(opened.buffer+SS_CAPTURE_HEADROOM,replay.input+(size_t)replay.cursor*replay.frame_bytes,n);
        if(os_application_live()!=1){replay.failed=1;return -1;}
        replay.cursor+=frames;replay.sequence=sequence;replay.ready_frames=frames;replay.pending=0;
    }
    *pcm=opened.buffer+SS_CAPTURE_HEADROOM;*bytes=(size_t)replay.ready_frames*replay.frame_bytes;return 1;
}
/* Bind the I2S stream once before scheduling: its state, its DMA0 pool and its tasks. No pin, clock or I2S register
 * is touched until the first ss_capture_open opens the service (apps/os/audio.c). */
static unsigned capture_bound;
int os_capture_start(void)
{
    if(capture_bound)return 0;
    /* The DMA pool session and the stream's DMA binding exist only before the scheduler (platform/a733/dma_pool_session.c,
     * dma_startup.c), and the binding fixes the DMA access width, the sample container, in the descriptors. The stream is
     * bound for 16-bit samples in whole-page periods; the rate and channels here are placeholders that a733_i2s_plan
     * accepts, and ss_capture_open gives the stream the application's rate, channels and buffer before the first run. */
    static const struct os_audio_stream_config binding={.format={16000,1,16,{0}},.period_bytes=OS_AUDIO_CAPTURE_PERIOD_BYTES};
    capture_bound=1;
    /* A stream that cannot be bound (no memory for its state) leaves the image without capture: the open then fails,
     * not the boot. */
    (void)os_audio_stream_open(&binding);
    return 1;
}
static int same(const struct ss_audio_format *a,const struct ss_audio_format *b)
{
    return a->rate_hz==b->rate_hz&&a->channels==b->channels&&a->bits==b->bits&&a->min_frames==b->min_frames&&
        a->max_frames==b->max_frames;
}
int ss_capture_open(const struct ss_audio_format *f)
{
    if(!f||os_application_live()!=1)return -1;
    if(opened.format.rate_hz)return opened.device&&same(f,&opened.format)?1:-1;
    /* The I2S stream is bound for 16-bit samples (os_capture_start). */
    if(!valid(f)||f->bits!=16)return -1;
    /* A capture is max_frames frames, in whole stream periods. */
    const size_t period=OS_AUDIO_CAPTURE_PERIOD_BYTES;
    const uint64_t pcm=(uint64_t)f->max_frames*f->channels*2;
    if(pcm>SIZE_MAX-period)return -1;
    const size_t capacity=((size_t)pcm+period-1)&~(period-1);
    uint8_t *buffer=take(capacity);
    if(!buffer)return -1;
    if(os_audio_capture_open(f,buffer+SS_CAPTURE_HEADROOM,capacity)!=1){(void)os_memory_held_release(buffer);return -1;}
    opened.buffer=buffer;opened.capacity=capacity;opened.format=*f;opened.device=1;
    return 1;
}
int ss_capture(uint32_t sequence,void **pcm,size_t *bytes)
{
    if(!sequence||!pcm||!bytes||os_application_live()!=1)return -1;
    if(replay.opened)return replay_read(sequence,pcm,bytes);
    if(opened.device)return os_audio_capture_read(sequence,pcm,bytes);
    return -1;
}
