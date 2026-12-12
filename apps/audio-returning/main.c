/* Measure the integrated OS capture path on an empty I2S0 header. */
#include "sunstone_app.h"
#include "audio-return.h"

#define RATE_HZ 16000u
#define USEC_TO_TICKS 24u

__attribute__((used,retain)) const uint64_t os_audio_return_profile[]={
    OS_AUDIO_RETURN_MAGIC, OS_AUDIO_RETURN_OWNER, OS_AUDIO_RETURN_FRAMES};

struct audio_return_result {
    uint64_t open_ticks, capture_ticks;
    uint32_t rate_hz, frames, nonzero, wakes;
};
_Static_assert(sizeof(struct audio_return_result)==32,"audio result wire size");

void audio_returning_init(void)
{
    ss_main_task(2,4096,SS_CORE(2));
}

void audio_returning_main(const struct ss_grant *grant)
{
    const struct ss_audio_format format={RATE_HZ,1,16,OS_AUDIO_RETURN_FRAMES,OS_AUDIO_RETURN_FRAMES};
    if(grant->devices!=SS_DEVICE_AUDIO_I2S||grant->capture_frames!=OS_AUDIO_RETURN_FRAMES)ss_fail(1);
    const uint64_t started=ss_counter_ticks();
    if(ss_capture_open(&format)!=1)ss_fail(2);
    const uint64_t opened=ss_counter_ticks();
    /* One second is the capture owner's existing minimum progress window.
     * Allow one window for stream setup and one for transfer and stop. */
    const uint64_t deadline=opened/USEC_TO_TICKS+2000000u;
    void *pcm=NULL;
    size_t bytes=0;
    struct audio_return_result result={.open_ticks=opened-started,.rate_hz=RATE_HZ};
    for(;;){
        const int r=ss_capture(1,&pcm,&bytes);
        if(r==1)break;
        if(r<0||ss_counter_ticks()/USEC_TO_TICKS>=deadline)ss_fail(3);
        ss_wait_until(deadline);
        ++result.wakes;
    }
    result.capture_ticks=ss_counter_ticks()-opened;
    if(bytes!=OS_AUDIO_RETURN_FRAMES*sizeof(int16_t))ss_fail(4);
    result.frames=bytes/sizeof(int16_t);
    const int16_t *samples=pcm;
    for(unsigned i=0;i<result.frames;++i)result.nonzero+=samples[i]!=0;
    ss_finish(&result,sizeof(result));
}
