#include "os.h"
#include "application.h"
#include "capture.h"
#include "audio-stream.h"
#include "owner-memory.h"

/* One application task owns the I2S format and the buffer until close. */
static struct {struct ss_audio_format format;uint8_t *buffer;} opened;
/* The PCM buffer for capacity bytes after the headroom, mapped for the application. */
static uint8_t *take(size_t capacity)
{
    void *base;
    if(capacity>SIZE_MAX-SS_CAPTURE_HEADROOM||
       os_memory_held_acquire(SS_CAPTURE_HEADROOM+capacity,SS_MEMORY_READ|SS_MEMORY_WRITE,&base)!=SS_MEMORY_OK)return NULL;
    return base;
}
/* Bind the I2S stream once before scheduling: its state and default 16-bit period size. No pin, clock, DMA0 or I2S
 * register is touched until the first ss_capture_open opens the service (apps/os/audio.c). */
static unsigned capture_bound;
int os_capture_start(void)
{
    if(capture_bound)return 0;
    /* Bind for 16-bit samples in whole-page periods; ss_capture_open supplies the application's rate, channels and
     * buffer on the first open. */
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
    if(opened.buffer)return same(f,&opened.format)?1:-1;
    /* The I2S stream is bound for 16-bit samples (os_capture_start). */
    if(f->bits!=16||f->rate_hz<8000||f->rate_hz>192000||!f->channels||f->channels>2||
       !f->min_frames||f->min_frames>f->max_frames)return -1;
    /* A capture is max_frames frames, in whole stream periods. */
    const size_t period=OS_AUDIO_CAPTURE_PERIOD_BYTES;
    const uint64_t pcm=(uint64_t)f->max_frames*f->channels*2;
    if(pcm>SIZE_MAX-period)return -1;
    const size_t capacity=((size_t)pcm+period-1)&~(period-1);
    uint8_t *buffer=take(capacity);
    if(!buffer)return -1;
    if(os_audio_capture_open(f,buffer+SS_CAPTURE_HEADROOM,capacity)!=1){(void)os_memory_held_release(buffer);return -1;}
    opened.buffer=buffer;opened.format=*f;
    return 1;
}
int ss_capture_close(void)
{
    if(os_application_live()!=1)return -1;
    if(!opened.buffer)return 1;
    const int result=os_audio_capture_close(opened.buffer);
    if(result==1)opened.buffer=NULL;
    return result;
}
int ss_capture(uint32_t sequence,void **pcm,size_t *bytes)
{
    if(!sequence||!pcm||!bytes||os_application_live()!=1)return -1;
    return opened.buffer?os_audio_capture_read(sequence,pcm,bytes):-1;
}
