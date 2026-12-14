/* Actual capture implementation; only the clock, application liveness and the memory service are modeled. No capture
 * device is compiled into this fixture: the I2S stream entries stop the check if a replay reaches them. The
 * application hands replay its recorded PCM directly (ss_capture_replay_open), for example the bytes of a file under
 * /input/ after its container header. */
#include "../apps/os/capture.c"
#ifdef AUDIO_REPLAY_HOST
#include <stdlib.h>
#endif
volatile unsigned audio_replay_result;
/* The format of the next open. */
static struct ss_audio_format format;
static uint64_t counter;
static int active=1,refuse_memory;
static uint8_t input[8192];
/* The memory service holds the headroom and max_frames of PCM for any admitted format. */
static uint8_t capture_storage[SS_CAPTURE_HEADROOM+8192];
static unsigned held;
int os_application_live(void){return active?1:-1;}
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
    if(refuse_memory)return SS_MEMORY_FAILED;
    held=1;*base=capture_storage;return SS_MEMORY_OK;
}
int os_memory_held_release(void *base){(void)base;check(0,97);return SS_MEMORY_FAILED;}
int os_audio_capture_open(const struct ss_audio_format *f,uint8_t *pcm,size_t capacity)
{(void)f;(void)pcm;(void)capacity;check(0,98);return -1;}
int os_audio_capture_read(uint32_t seq,void **pcm,size_t *bytes){(void)seq;(void)pcm;(void)bytes;check(0,93);return -1;}
int os_audio_stream_open(const struct os_audio_stream_config *c){(void)c;check(0,92);return 0;}
static size_t frame_bytes(void){return (size_t)format.channels*(format.bits/8);}
/* A recording of frames frames after a header of header bytes; the replay is given the PCM after the header. */
static unsigned recorded,header_bytes;
static void reset(unsigned frames,unsigned channels,unsigned bits,unsigned header)
{
    memset(&replay,0,sizeof(replay));memset(&opened,0,sizeof(opened));held=0;refuse_memory=0;
    for(size_t i=0;i<sizeof(input);++i)input[i]=(uint8_t)(i*17+7);
    memset(capture_storage,0xa5,sizeof(capture_storage));
    format=(struct ss_audio_format){16000,channels,bits,1,1024};
    recorded=frames;header_bytes=header;
    counter=0;active=1;
}
static int open_replay(uint32_t frames,uint32_t paced)
{return ss_capture_replay_open(&format,input+header_bytes,(size_t)recorded*frame_bytes(),frames,paced);}
static void payload(uint32_t sequence,unsigned first,unsigned frames)
{
    void *pcm=NULL;size_t bytes=0;
    check(ss_capture(sequence,&pcm,&bytes)==1,10);
    check(pcm==capture_storage+SS_CAPTURE_HEADROOM&&bytes==frames*frame_bytes(),11);
    check(!memcmp(pcm,input+header_bytes+first*frame_bytes(),bytes),12);
    for(unsigned i=0;i<SS_CAPTURE_HEADROOM;++i)check(capture_storage[i]==0xa5,13);
    for(size_t i=0;i<sizeof(input);++i)check(input[i]==(uint8_t)(i*17+7),14);
}
void audio_replay_run(unsigned selected)
{
    void *pcm=(void *)(uintptr_t)1;size_t bytes=123;
    reset(320,1,16,44);
    if(selected==0){
        /* The open takes the buffer for max_frames itself; no capture open comes first. */
        check(open_replay(128,0)==1&&held&&opened.buffer==capture_storage&&opened.capacity==1024*frame_bytes(),20);
        payload(1,0,128);payload(1,0,128);payload(2,128,128);payload(3,256,64);
        check(ss_capture(4,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,21);
    }else if(selected==1){
        reset(320,1,16,0);check(open_replay(160,1),30);
        check(ss_capture(1,&pcm,&bytes)==0&&pcm==(void *)(uintptr_t)1&&bytes==123,31);
        counter=A733_SMP_COUNTER_HZ/100-1;check(ss_capture(1,&pcm,&bytes)==0,32);
        counter++;payload(1,0,160);
        check(ss_capture(2,&pcm,&bytes)==0&&ss_capture(1,&pcm,&bytes)==-1&&ss_capture(3,&pcm,&bytes)==-1,33);
        counter=2*A733_SMP_COUNTER_HZ/100;payload(2,160,160);
    }else if(selected==2){
        reset(200,1,16,0);format.min_frames=100;
        check(open_replay(128,0),40);payload(1,0,128);
        check(ss_capture(2,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,41);
    }else if(selected==3){
        const size_t all=(size_t)recorded*frame_bytes();
        check(!ss_capture_replay_open(NULL,input+44,all,128,0),50);
        check(!open_replay(128,2)&&!open_replay(0,0),51);
        check(!open_replay(1025,0),52);
        format.min_frames=200;check(!open_replay(128,0),53);format.min_frames=1;
        check(!ss_capture_replay_open(&format,NULL,all,128,0),54);
        /* A length that is not whole frames, and a window longer than the recording, are refused. */
        check(!ss_capture_replay_open(&format,input+44,all-1,128,0),55);
        check(!ss_capture_replay_open(&format,input+44,127*frame_bytes(),128,0),56);
        format.rate_hz=7999;check(!open_replay(128,0),57);format.rate_hz=16000;
        format.bits=8;check(!open_replay(128,0),58);format.bits=16;
        /* Memory the service refuses leaves replay closed; nothing was held. */
        refuse_memory=1;check(!open_replay(128,0)&&!replay.opened&&!held,59);refuse_memory=0;
        active=0;check(!open_replay(128,0)&&!held,61);active=1;
        /* One source per boot: a second replay open and a device open are refused. */
        check(open_replay(128,0)&&!open_replay(128,0),62);
        check(ss_capture(0,&pcm,&bytes)==-1&&ss_capture(1,NULL,&bytes)==-1&&ss_capture(1,&pcm,NULL)==-1,63);
        check(ss_capture_open(&format)==-1,64);
    }else if(selected==4){
        const unsigned bits[]={16,24,32};
        for(unsigned i=0;i<3;++i)for(unsigned channels=1;channels<=2;++channels){
            reset(320,channels,bits[i],44);check(open_replay(128,0),70);
            payload(1,0,128);payload(2,128,128);payload(3,256,64);
        }
    }else if(selected==5){
        check(open_replay(128,1),80);counter=100;
        check(ss_capture(1,&pcm,&bytes)==0,81);counter=99;
        check(ss_capture(1,&pcm,&bytes)==-1,82);counter=A733_SMP_COUNTER_HZ;
        check(ss_capture(1,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,83);
    }else if(selected==6){
        check(ss_capture(1,&pcm,&bytes)==-1,90);
        check(open_replay(128,0),91);active=0;
        check(ss_capture(1,&pcm,&bytes)==-1&&pcm==(void *)(uintptr_t)1&&bytes==123,92);
    }else if(selected==7){
        reset(51,1,16,0);format.rate_hz=44100;
        check(open_replay(17,1),100);check(ss_capture(1,&pcm,&bytes)==0,101);
        counter=(17*(uint64_t)A733_SMP_COUNTER_HZ+44099)/44100-1;
        check(ss_capture(1,&pcm,&bytes)==0,102);counter++;payload(1,0,17);
        /* A late consumer catches up to the original recording clock. */
        counter=(51*(uint64_t)A733_SMP_COUNTER_HZ+44099)/44100;
        payload(2,17,17);payload(3,34,17);
    }else check(0,200);
    audio_replay_result=1;
}
#ifdef AUDIO_REPLAY_HOST
int main(void){for(unsigned i=0;i<8;++i){audio_replay_run(i);check(audio_replay_result==1,201);}return 0;}
#endif
