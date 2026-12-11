/* Capture in the format the application gives at open (ss_capture_open), one sequence at a time. The I2S stream writes
 * directly into the buffer after the application's 64-byte container headroom; replay copies into the same place. */
#include "os.h"
#include "application.h"
#include "capture.h"
#include "boot.h"
#include "owner-memory.h"
#include <string.h>
/* The headset library's capture: absent (null) in an image that does not link it. */
extern int os_headset_capture(unsigned,const uint8_t **,size_t *) __attribute__((weak));
/* The open's format, and the buffer it took: the headroom and declared PCM capacity,
 * held for the application's tasks to read and, in replay, write until the session ends. The headset
 * delivers its own WAV and takes no buffer. Only the application task that owns capture changes it. */
static struct {struct ss_audio_format format;uint8_t *buffer;size_t capacity;} opened;
/* Recorded input uses the same copied output and caller headroom as device
 * capture. Only the application task accesses this state. Input authentication
 * belongs to application startup; replay preserves those input bytes. */
static struct {
    const uint8_t *input;
    uint64_t frames,cursor,start,last;
    uint32_t window,frame_bytes,rate,sequence,pending,ready_frames;
    unsigned opened,paced,started,failed;
} replay;
int ss_capture_replay_open(uint32_t region,uint64_t offset,uint32_t frames,uint32_t paced)
{
    const struct ss_grant *g=ss_grant();
    const struct ss_audio_format *f=&opened.format;
    unsigned inputs=0;(void)os_session_inputs(&inputs);
    /* The replay reads an input of the session: the grant's first spans. */
    if(!g||ss_live()!=1||!opened.buffer||replay.opened||paced>1||
       (g->devices&(SS_DEVICE_AUDIO_I2S|SS_DEVICE_AUDIO_HEADSET))||
       region>=g->region_count||region>=inputs||
       !frames||frames<f->min_frames||frames>f->max_frames)return 0;
    const struct ss_span *s=&g->regions[region];
    uint32_t frame=f->channels*(f->bits/8);
    uint64_t bytes=(uint64_t)frames*frame;
    uintptr_t address=(uintptr_t)s->base,output=(uintptr_t)opened.buffer;
    if(!s->base||s->bytes>UINTPTR_MAX-address||offset>s->bytes||
       (s->bytes-offset)%frame||bytes>s->bytes-offset||bytes>opened.capacity||
       opened.capacity>UINTPTR_MAX-output-SS_CAPTURE_HEADROOM)return 0;
    /* A caller may overwrite output headroom; input must remain disjoint. */
    if(address<output+SS_CAPTURE_HEADROOM+opened.capacity&&output<address+s->bytes)return 0;
    uint64_t source_frames=(s->bytes-offset)/frame;
    if(source_frames>UINT64_MAX/A733_SMP_COUNTER_HZ)return 0;
    replay.input=(const uint8_t *)s->base+(size_t)offset;
    replay.frames=source_frames;replay.window=frames;replay.frame_bytes=frame;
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
        if(ss_live()!=1){replay.failed=1;return -1;}
        replay.cursor+=frames;replay.sequence=sequence;replay.ready_frames=frames;replay.pending=0;
    }
    *pcm=opened.buffer+SS_CAPTURE_HEADROOM;*bytes=(size_t)replay.ready_frames*replay.frame_bytes;return 1;
}
/* I2S: bound is set once os_capture_start has bound the stream, total once the open has given it its format and buffer. */
static struct {unsigned bound,stage,sequence,requested;size_t bytes,total;uint32_t periods;struct os_audio_stream_config config;} capture;
int os_capture_start(void)
{
    /* Admission granted the I2S service with the I2S device and its record; without them no pin, clock, DMA channel or
     * interrupt is touched. */
    if(!os_granted(OS_GRANT_AUDIO))return 1;
    if(capture.bound||!os_session_admitted())return 0;
    /* The DMA pool session and the stream's DMA binding exist only before the scheduler (platform/a733/dma_pool_session.c,
     * dma_startup.c), and the binding fixes the DMA access width, the sample container, in the descriptors. The stream is
     * bound for 16-bit samples in whole-page periods; the rate and channels here are placeholders that a733_i2s_plan
     * accepts, and ss_capture_open gives the stream the application's rate, channels and buffer before the first run. */
    static const struct os_audio_stream_config binding={.format={16000,1,16,{0}},.period_bytes=OS_AUDIO_CAPTURE_PERIOD_BYTES};
    capture.bound=1;
    return os_audio_stream_open(&binding);
}
static int same(const struct ss_audio_format *a,const struct ss_audio_format *b)
{
    return a->rate_hz==b->rate_hz&&a->channels==b->channels&&a->bits==b->bits&&a->min_frames==b->min_frames&&
        a->max_frames==b->max_frames;
}
int ss_capture_open(const struct ss_audio_format *f)
{
    const struct ss_grant *g=ss_grant();
    if(!g||!f||ss_live()!=1)return -1;
    if(opened.format.rate_hz)return same(f,&opened.format)?1:-1;
    if(f->rate_hz<8000||f->rate_hz>192000||!f->channels||f->channels>2||(f->bits!=16&&f->bits!=24&&f->bits!=32)||
       !f->min_frames||f->min_frames>f->max_frames)return -1;
    if(g->devices&SS_DEVICE_AUDIO_HEADSET){
        /* The headset delivers 16 kHz mono 16-bit samples, at most capture_frames of them, inside its own WAV. */
        if(f->rate_hz!=16000||f->channels!=1||f->bits!=16||g->capture_frames>f->max_frames)return -1;
        opened.format=*f;return 1;
    }
    const uint32_t frame=f->channels*(f->bits/8);
    const uint64_t requested=(uint64_t)f->max_frames*frame;
    if(requested>SIZE_MAX)return -1;
    size_t pcm=(size_t)requested,total=0,bytes=pcm;
    uint32_t periods=0;
    if(g->devices&SS_DEVICE_AUDIO_I2S){
        /* The session's exact frame count determines how many complete DMA
         * periods the stream must retain before the capture is returned. */
        const struct os_session *s=os_session_admitted();
        if(f->bits!=16||!s||s->audio.capture_samples<f->min_frames||s->audio.capture_samples>f->max_frames)return -1;
        total=(size_t)s->audio.capture_samples*frame;
        periods=(uint32_t)(total/OS_AUDIO_CAPTURE_PERIOD_BYTES+(total%OS_AUDIO_CAPTURE_PERIOD_BYTES!=0));
        size_t completed;
        if(__builtin_mul_overflow((size_t)periods,OS_AUDIO_CAPTURE_PERIOD_BYTES,&completed))return -1;
        if(pcm<completed)pcm=completed;
        bytes=os_audio_stream_buffer_bytes(pcm,periods);
        if(!bytes)return -1;
    }
    void *base;
    if(bytes>SIZE_MAX-SS_CAPTURE_HEADROOM||
       os_memory_held_acquire(SS_CAPTURE_HEADROOM+bytes,SS_MEMORY_READ|SS_MEMORY_WRITE,&base)!=SS_MEMORY_OK)return -1;
    if(total){
        const struct os_audio_stream_config c={
            .format={f->rate_hz,(uint8_t)f->channels,16,{0}},.period_bytes=OS_AUDIO_CAPTURE_PERIOD_BYTES,
            .periods=periods,.buffer=(uint8_t *)base+SS_CAPTURE_HEADROOM,.buffer_bytes=bytes};
        if(!os_audio_stream_configure(&c)){(void)os_memory_held_release(base);return -1;}
        capture.config=c;capture.total=total;
    }
    opened.buffer=base;opened.capacity=(size_t)pcm;opened.format=*f;
    return 1;
}
static int capture_step(void)
{
    int r;
    if(capture.stage==0||capture.stage==3){
        if(capture.requested==capture.sequence)return os_audio_stream_stop()<0?-1:0;
        r=os_audio_stream_start();if(r<=0)return r;
        capture.sequence=capture.requested;capture.bytes=capture.periods=0;capture.stage=1;
    }
    if(capture.stage==1){
        struct os_audio_period p;
        while((r=os_audio_stream_read(&p))==1){
            uint32_t frame_bytes=capture.config.format.channels*(capture.config.format.bits/8);
            const uint32_t period_bytes=capture.config.period_bytes;
            if(p.data!=opened.buffer+SS_CAPTURE_HEADROOM+(size_t)capture.periods*period_bytes||
               p.bytes!=period_bytes||p.frames!=p.bytes/frame_bytes||
               p.first_frame!=(uint64_t)capture.periods*(period_bytes/frame_bytes))return -1;
            size_t n=capture.total-capture.bytes;if(n>p.bytes)n=p.bytes;
            capture.bytes+=n;++capture.periods;
            if(capture.bytes==capture.total){capture.stage=2;break;}
        }
        if(r<0)return -1;
    }
    if(capture.stage==2){r=os_audio_stream_stop();if(r<0)return -1;if(r==1)capture.stage=3;}
    return 0;
}
int ss_capture(uint32_t sequence,void **pcm,size_t *bytes)
{
    const struct ss_grant *g=ss_grant();
    if(!g||!sequence||!pcm||!bytes||ss_live()!=1)return -1;
    if(replay.opened)return replay_read(sequence,pcm,bytes);
    if(g->devices&SS_DEVICE_AUDIO_I2S){
        if(capture.stage==4||!capture.total||sequence<capture.requested)return -1;
        capture.requested=sequence;if(capture_step()<0){capture.stage=4;return -1;}
        if(capture.stage!=3||capture.sequence!=sequence)return 0;
        *pcm=opened.buffer+SS_CAPTURE_HEADROOM;*bytes=capture.total;return 1;
    }
    if(g->devices&SS_DEVICE_AUDIO_HEADSET){
        if(!opened.format.rate_hz)return -1;
        const uint8_t *wav;size_t n;int r=os_headset_capture?os_headset_capture(sequence,&wav,&n):-1;
        if(r!=1)return r;if(n<44||!(n-44)||n%2||n-44>(size_t)g->capture_frames*2)return -1;
        *pcm=(void *)(wav+44);*bytes=n-44;return 1;
    }
    return -1;
}
