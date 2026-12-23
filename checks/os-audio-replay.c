/* Real capture and replay APIs with modeled clock, storage and I2S. */
#include "../apps/os/capture.c"
#include "sunstone_replay.h"
#ifdef AUDIO_REPLAY_HOST
#include <stdlib.h>
#endif

volatile unsigned audio_replay_result;
static void check(int ok,unsigned code)
{
    if(ok)return;
    audio_replay_result=code;
#ifdef AUDIO_REPLAY_HOST
    abort();
#else
    __asm__ volatile("brk #0");
#endif
}

static uint64_t now,deadline;
uint64_t ss_counter_ticks(void){return now;}
int ss_sleep_until(uint64_t us)
{
    deadline=us;
    if(us>=UINT64_MAX/24)return 0;
    if(now<us*24)now=us*24;
    return 1;
}
static uint8_t storage[SS_CAPTURE_HEADROOM+OS_AUDIO_CAPTURE_PERIOD_BYTES];
static unsigned allocations;
int os_audio_stream_open(const struct os_audio_stream_config *c){(void)c;return 1;}
int os_application_live(void){return 1;}
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    check(bytes==sizeof(storage)&&access==(SS_MEMORY_READ|SS_MEMORY_WRITE)&&!allocations++,10);
    *base=storage;return SS_MEMORY_OK;
}
int os_memory_held_release(void *base){(void)base;check(0,11);return SS_MEMORY_FAILED;}
int os_audio_capture_open(const struct ss_audio_format *f,uint8_t *pcm,size_t capacity)
{
    check(f->bits==16&&pcm==storage+SS_CAPTURE_HEADROOM&&capacity==OS_AUDIO_CAPTURE_PERIOD_BYTES,12);
    return 1;
}
int os_audio_capture_close(uint8_t *base){return os_memory_held_release(base)==SS_MEMORY_OK?1:-1;}
int os_audio_capture_read(uint32_t seq,void **pcm,size_t *bytes)
{
    if(seq!=1)return -1;
    *pcm=storage+SS_CAPTURE_HEADROOM;*bytes=2048;return 1;
}

void audio_replay_run(unsigned selected)
{
    static const uint8_t input[44+320*8];
    const uint8_t *samples=input+44;
    const void *pcm=NULL;
    size_t bytes=0;
    struct ss_audio_format format={16000,1,16,1,1024, 0};
    struct ss_replay reader={0};
    now=deadline=0;
    if(selected==0){
        struct ss_replay other;
        void *live;
        check(ss_replay_open(&reader,&format,samples,640,128,0)&&!allocations,20);
        check(ss_capture_open(&format)==1&&allocations==1,21);
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&pcm==samples&&bytes==256,22);
        check(ss_replay_open(&other,&format,samples,640,160,1),23);
        check(ss_replay_next(&other,&pcm,&bytes)==1&&pcm==samples&&bytes==320&&deadline==10000,24);
        check(ss_capture(1,&live,&bytes)==1&&live==storage+SS_CAPTURE_HEADROOM&&bytes==2048,25);
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&pcm==samples+256&&bytes==256,26);
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&pcm==samples+512&&bytes==128,27);
        check(ss_replay_next(&reader,&pcm,&bytes)==0&&pcm==samples+512&&bytes==128,28);
    }else if(selected==1){
        format.rate_hz=44100;
        check(ss_replay_open(&reader,&format,samples,102,17,1),30);
        now=23;
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&deadline==387,31);
        now=240000; /* Consumer is late. The next two deadlines still refer to tick 23. */
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&deadline==772&&now==240000,32);
        check(ss_replay_next(&reader,&pcm,&bytes)==1&&deadline==1158&&now==240000,33);
    }else if(selected==2){
        format.min_frames=100;
        for(unsigned bits=16;bits<=32;bits+=8)for(unsigned channels=1;channels<=2;++channels){
            format.bits=bits;format.channels=channels;
            size_t width=channels*(bits/8);
            check(ss_replay_open(&reader,&format,samples,200*width,128,0),40);
            check(ss_replay_next(&reader,&pcm,&bytes)==1&&pcm==samples&&bytes==128*width,41);
            check(ss_replay_next(&reader,&pcm,&bytes)==0&&!deadline,42);
        }
    }else if(selected==3){
        check(ss_replay_next(&reader,&pcm,&bytes)==-1,50);
        check(!ss_replay_open(&reader,&format,samples,639,128,0),51);
        check(!ss_replay_open(&reader,&format,samples,254,128,0),52);
        check(!ss_replay_open(&reader,&format,samples,SIZE_MAX-1,128,1),53);
        check(ss_replay_open(&reader,&format,samples,640,128,1),54);
        now=UINT64_MAX-1;
        check(ss_replay_next(&reader,&pcm,&bytes)==-1&&!deadline&&!pcm&&!bytes,55);
        now=UINT64_MAX-128*1500;
        check(ss_replay_next(&reader,&pcm,&bytes)==-1&&deadline&&!pcm&&!bytes,56);
    }else check(0,200);
    audio_replay_result=1;
}
#ifdef AUDIO_REPLAY_HOST
int main(void){for(unsigned i=0;i<4;++i){audio_replay_run(i);check(audio_replay_result==1,201);}return 0;}
#endif
