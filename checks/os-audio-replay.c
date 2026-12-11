/* Actual capture implementation; only grants, clock, liveness and the memory service are modeled.
 * No headset feature is compiled into this fixture, and no grant names the I2S
 * device: the I2S stream entries stop the check if a replay reaches them. */
#include "../apps/os/capture.c"
#ifdef AUDIO_REPLAY_HOST
#include <stdlib.h>
#endif
volatile unsigned audio_replay_result;
/* The format of the next open. */
static struct ss_audio_format format;
/* The session's inputs: the grant's first spans (apps/os/capture.c); the model gives their number. */
static unsigned model_inputs;
const struct ss_input_fact *os_session_inputs(unsigned *count){if(count)*count=model_inputs;return NULL;}
static struct ss_span spans[1];
static struct ss_grant grant;
static uint64_t counter;
static int active=1,granted=1;
static uint8_t input[8192];
/* The model can grant headroom and the PCM span for any admitted format. */
static uint8_t capture_storage[SS_CAPTURE_HEADROOM+8192];
static unsigned held;
const struct ss_grant *ss_grant(void){return granted?&grant:NULL;}
int ss_live(void){return active?1:-1;}
uint64_t a733_smp_counter(void){return counter;}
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
int os_memory_held_acquire(uint64_t bytes,unsigned access,void **base)
{
    const size_t pcm=(size_t)format.max_frames*format.channels*(format.bits/8);
    check(bytes==SS_CAPTURE_HEADROOM+pcm&&bytes<=sizeof(capture_storage)&&
          access==(SS_MEMORY_READ|SS_MEMORY_WRITE)&&base&&!held,15);
    held=1;*base=capture_storage;return SS_MEMORY_OK;
}
int os_memory_held_release(void *base){(void)base;check(0,97);return SS_MEMORY_FAILED;}
int os_audio_capture_open(const struct ss_audio_format *f){(void)f;check(0,98);return -1;}
int os_audio_capture_read(uint32_t seq,void **pcm,size_t *bytes){(void)seq;(void)pcm;(void)bytes;check(0,93);return -1;}
const struct os_session *os_session_admitted(void){check(0,90);return NULL;}
int os_granted(unsigned mask){(void)mask;check(0,91);return 0;}
int os_audio_stream_open(const struct os_audio_stream_config *c){(void)c;check(0,92);return 0;}
int os_audio_stream_start(void){check(0,93);return -1;}
int os_audio_stream_read(struct os_audio_period *p){(void)p;check(0,94);return -1;}
int os_audio_stream_release(void){check(0,95);return -1;}
int os_audio_stream_stop(void){check(0,96);return -1;}
static void reset(unsigned frames,unsigned channels,unsigned bits,unsigned header)
{
    memset(&replay,0,sizeof(replay));memset(&opened,0,sizeof(opened));memset(&grant,0,sizeof(grant));
    grant.regions=spans;held=0;
    for(size_t i=0;i<sizeof(input);++i)input[i]=(uint8_t)(i*17+7);
    memset(capture_storage,0xa5,sizeof(capture_storage));
    format=(struct ss_audio_format){16000,channels,bits,1,1024};
    grant.region_count=model_inputs=1;
    spans[0]=(struct ss_span){input,header+(size_t)frames*channels*(bits/8)};
    counter=0;active=granted=1;
}
/* Open capture in the case's format: the buffer, which replay needs. */
static void open_format(void){check(ss_capture_open(&format)==1&&held&&opened.buffer==capture_storage&&opened.capacity==(size_t)format.max_frames*format.channels*(format.bits/8),16);}
static void payload(uint32_t sequence,unsigned first,unsigned frames,unsigned header)
{
    void *pcm=NULL;size_t bytes=0;
    check(ss_capture(sequence,&pcm,&bytes)==1,10);
    size_t frame=format.channels*(format.bits/8);
    check(pcm==capture_storage+SS_CAPTURE_HEADROOM&&bytes==frames*frame,11);
    check(!memcmp(pcm,input+header+first*frame,bytes),12);
    for(unsigned i=0;i<SS_CAPTURE_HEADROOM;++i)check(capture_storage[i]==0xa5,13);
    for(size_t i=0;i<sizeof(input);++i)check(input[i]==(uint8_t)(i*17+7),14);
}
void audio_replay_run(unsigned selected)
{
    void *pcm=(void *)(uintptr_t)1;size_t bytes=123;
    reset(320,1,16,44);
    /* Replay gives its format and buffer through the open, so it refuses before one. */
    check(!ss_capture_replay_open(0,44,128,0),17);
    if(selected!=6)open_format();
    if(selected==0){
        check(ss_capture_replay_open(0,44,128,0)==1,20);
        payload(1,0,128,44);payload(1,0,128,44);payload(2,128,128,44);payload(3,256,64,44);
        check(ss_capture(4,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,21);
    }else if(selected==1){
        reset(320,1,16,0);open_format();check(ss_capture_replay_open(0,0,160,1),30);
        check(ss_capture(1,&pcm,&bytes)==0&&pcm==(void *)(uintptr_t)1&&bytes==123,31);
        counter=A733_SMP_COUNTER_HZ/100-1;check(ss_capture(1,&pcm,&bytes)==0,32);
        counter++;payload(1,0,160,0);
        check(ss_capture(2,&pcm,&bytes)==0&&ss_capture(1,&pcm,&bytes)==-1&&ss_capture(3,&pcm,&bytes)==-1,33);
        counter=2*A733_SMP_COUNTER_HZ/100;payload(2,160,160,0);
    }else if(selected==2){
        reset(200,1,16,0);format.min_frames=100;open_format();
        check(ss_capture_replay_open(0,0,128,0),40);payload(1,0,128,0);
        check(ss_capture(2,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,41);
    }else if(selected==3){
        check(!ss_capture_replay_open(1,0,128,0),50);
        check(!ss_capture_replay_open(0,0,128,2)&&!ss_capture_replay_open(0,0,0,0),51);
        check(!ss_capture_replay_open(0,0,1025,0)&&!ss_capture_replay_open(0,0,1024,0),52);
        check(!ss_capture_replay_open(0,UINT64_MAX,128,0)&&!ss_capture_replay_open(0,1,128,0),53);
        grant.devices=SS_DEVICE_AUDIO_I2S;check(!ss_capture_replay_open(0,44,128,0),54);grant.devices=0;
        spans[0].base=capture_storage;check(!ss_capture_replay_open(0,44,128,0),55);
        spans[0].base=(void *)(UINTPTR_MAX-3);check(!ss_capture_replay_open(0,44,128,0),56);
        spans[0].base=NULL;check(!ss_capture_replay_open(0,44,128,0),57);
        /* A span that is not one of the session's inputs, such as an output, is refused. */
        spans[0].base=input;model_inputs=0;check(!ss_capture_replay_open(0,44,128,0),58);model_inputs=1;
        granted=0;check(!ss_capture_replay_open(0,44,128,0),60);granted=1;
        active=0;check(!ss_capture_replay_open(0,44,128,0),61);active=1;
        check(ss_capture_replay_open(0,44,128,0)&&!ss_capture_replay_open(0,44,128,0),62);
        check(ss_capture(0,&pcm,&bytes)==-1&&ss_capture(1,NULL,&bytes)==-1&&ss_capture(1,&pcm,NULL)==-1,63);
        /* A repeated open with the same format succeeds without more memory; another format is refused. */
        check(ss_capture_open(&format)==1,64);format.max_frames=1023;check(ss_capture_open(&format)==-1,65);
    }else if(selected==4){
        const unsigned bits[]={16,24,32};
        for(unsigned i=0;i<3;++i)for(unsigned channels=1;channels<=2;++channels){
            reset(320,channels,bits[i],44);open_format();check(ss_capture_replay_open(0,44,128,0),70);
            payload(1,0,128,44);payload(2,128,128,44);payload(3,256,64,44);
        }
    }else if(selected==5){
        check(ss_capture_replay_open(0,44,128,1),80);counter=100;
        check(ss_capture(1,&pcm,&bytes)==0,81);counter=99;
        check(ss_capture(1,&pcm,&bytes)==-1,82);counter=A733_SMP_COUNTER_HZ;
        check(ss_capture(1,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,83);
    }else if(selected==6){
        check(ss_capture(1,&pcm,&bytes)==-1,90);
        open_format();check(ss_capture_replay_open(0,44,128,0),91);active=0;
        check(ss_capture(1,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,92);
    }else if(selected==7){
        reset(51,1,16,0);format.rate_hz=44100;open_format();
        check(ss_capture_replay_open(0,0,17,1),100);check(ss_capture(1,&pcm,&bytes)==0,101);
        counter=(17*(uint64_t)A733_SMP_COUNTER_HZ+44099)/44100-1;
        check(ss_capture(1,&pcm,&bytes)==0,102);counter++;payload(1,0,17,0);
        /* A late consumer catches up to the original recording clock. */
        counter=(51*(uint64_t)A733_SMP_COUNTER_HZ+44099)/44100;
        payload(2,17,17,0);payload(3,34,17,0);
    }else check(0,200);
    audio_replay_result=1;
}
#ifdef AUDIO_REPLAY_HOST
int main(void){for(unsigned i=0;i<8;++i){audio_replay_run(i);check(audio_replay_result==1,201);}return 0;}
#endif
