/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The encoder's stream path on the actual binding and executor (docs/designs/video-encode.md, "Stage 2 so far").
 *
 * A picture after the first starts with one batch of the words that carry the job and the trigger, and finishes under one
 * hold; nothing else is written. This model proves that against the full sequence, on the model of checks/a733-video-encode-cold.c:
 *   - the register file after "full sequence on job 1, then the stream start on job 2" equals the one after the full sequence
 *     on job 2 alone, register for register (the quantiser, resets and every constant word included), and the same for a third
 *     job after that, so that no address is stale;
 *   - the offsets the stream start writes are exactly the offsets whose values differ between the full sequences of two jobs
 *     (derived here, not listed) plus the trigger, and the finish writes only the acknowledgment;
 *   - the stream start is one batch under one hold and the finish one hold. */
#define main cold_model_main
#include "a733-video-encode-cold.c"
#undef main
struct run_log {uint32_t ve[1024];unsigned n;struct ev log[256];};
/* The full sequence on a job, as the executor makes it, to its copy callback. */
static void full(struct ctx *x,struct cold *c,const struct a733_jpeg_encode_job *job)
{
    (void)c;
    struct a733_jpeg_encode_run run={0};
    assert(a733_jpeg_encode_begin(&run,a733_encode_platform_jpeg_ops(),&x->p,job,2000000));
    int r=0;unsigned n=0;
    while(!r&&run.state!=A733_JPEG_ENCODE_COPIED&&++n<5000)r=a733_jpeg_encode_poll(&run);
    assert(r==1&&run.state==A733_JPEG_ENCODE_COPIED);
}
/* The stream start and finish on a job. Returns the offsets written, in order, through the log. */
static unsigned fast(struct ctx *x,struct cold *c,const struct a733_jpeg_encode_job *job,struct ev *out)
{
    uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS][2];
    a733_jpeg_encode_frame_pairs(job,pairs);
    c->trig=c->acked=c->status_polls=0;
    const unsigned from=c->jpeg_log_n,batches_before=batches,enters=c->enters;
    const struct a733_jpeg_encode_ops *ops=a733_encode_platform_jpeg_ops();
    assert(ops->write_many(&x->p,42,pairs,A733_JPEG_ENCODE_FRAME_PAIRS,2000000)==1&&c->trig);
    assert(batches==batches_before+1&&c->enters==enters+1); /* one batch, one hold */
    uint32_t status=0,bits=0;int f;unsigned polls=0;
    const unsigned enters2=c->enters;
    while((f=ops->finish(&x->p,42,&status,&bits,2000000))==0&&++polls<10){}
    assert(f==1&&c->acked&&bits==(623u+6000u)*8u);
    assert(c->enters==enters2+polls+1); /* each finish call is one hold */
    unsigned n=0;
    for(unsigned i=from;i<c->jpeg_log_n;++i)out[n++]=c->jpeg_log[i];
    return n;
}
static struct a733_jpeg_encode_job make_job(uint64_t in,uint64_t out,uint32_t cap)
{
    static uint8_t frame[A733_JPEG_ENCODE_DMA_INPUT_BYTES];
    return (struct a733_jpeg_encode_job){frame,A733_JPEG_ENCODE_RAW_BYTES,in,out,A733_JPEG_ENCODE_DMA_INPUT_BYTES,cap};
}
/* The last value written to each offset by the programming of a job: the final values of one full sequence. */
static void final_values(const struct cold *c,uint32_t value[0x1000/4],uint8_t seen[0x1000/4])
{
    memset(seen,0,0x1000/4);
    for(unsigned i=0;i<c->jpeg_log_n;++i){value[c->jpeg_log[i].address/4]=c->jpeg_log[i].value;seen[c->jpeg_log[i].address/4]=1;}
}
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(rom_image,1,sizeof(rom_image),f)>0);fclose(f);
    const struct a733_jpeg_encode_job j1=make_job(0x10001000,0x10100000,A733_JPEG_ENCODE_CAPACITY),
        j2=make_job(0x10200000,0x10300000,262144),j3=make_job(0x10500000,0x10600000,65536);
    struct ctx x;struct cold c;static uint32_t ra[1024],rc[1024],rb2[1024],rb3[1024];
    /* The full sequences of jobs 2 and 3, each on its own lifetime. */
    static uint32_t v1[0x1000/4],v2[0x1000/4];static uint8_t s1[0x1000/4],s2[0x1000/4];
    start(&x,&c,0,0,10,0);assert(run_open(&x,900000)==1);full(&x,&c,&j2);memcpy(ra,c.ve,sizeof(ra));final_values(&c,v2,s2);
    start(&x,&c,0,0,10,0);assert(run_open(&x,900000)==1);full(&x,&c,&j3);memcpy(rc,c.ve,sizeof(rc));
    start(&x,&c,0,0,10,0);assert(run_open(&x,900000)==1);full(&x,&c,&j1);final_values(&c,v1,s1);
    /* The offsets whose final values differ between the full sequences of jobs 1 and 2: the words that carry a job. */
    unsigned derived[32],nd=0;
    for(unsigned o=0;o<0x1000/4;++o)if((s1[o]||s2[o])&&(s1[o]!=s2[o]||v1[o]!=v2[o]))derived[nd++]=o*4;
    assert(nd==6);
    /* The part also advances 0xb88, the output bit position, through a picture (the first board stream: with it left out the
     * files grew by a picture each); no model of storage can show that, so the stream start is required to restart it. */
    derived[nd++]=0xb88;
    /* Stream starts on the same lifetime, after job 1's full sequence. */
    struct ev log2[64],log3[64];
    const unsigned n2=fast(&x,&c,&j2,log2);memcpy(rb2,c.ve,sizeof(rb2));
    const unsigned n3=fast(&x,&c,&j3,log3);memcpy(rb3,c.ve,sizeof(rb3));
    assert(!memcmp(ra,rb2,sizeof(ra))&&"register file after the stream start equals the full sequence's on job 2");
    assert(!memcmp(rc,rb3,sizeof(rc))&&"and on job 3 after job 2: no address is stale");
    /* What the stream start wrote: the derived offsets and the trigger, then the acknowledgment. */
    for(unsigned k=0;k<2;++k) {
        const struct ev *l=k?log3:log2;const unsigned n=k?n3:n2;
        assert(n==nd+1+1&&l[nd].address==0xb18&&l[nd].value==0x10008&&l[nd+1].address==0xb1c&&l[nd+1].value==1);
        for(unsigned i=0;i<nd;++i){
            unsigned found=0;
            for(unsigned d=0;d<nd;++d)found|=l[i].address==derived[d];
            assert(found&&"a word the job does not change was written");
        }
        for(unsigned d=0;d<nd;++d){
            unsigned found=0;
            for(unsigned i=0;i<nd;++i)found|=l[i].address==derived[d];
            assert(found&&"a word the job changes was not written");
        }
        for(unsigned i=0;i<n;++i)assert(l[i].address!=0xbe4&&l[i].address!=0x800&&l[i].address!=0x804);
    }
    puts("stream: later pictures write the 6 job words, the output bit position, the trigger and the acknowledgment; register file equals the full sequence's; no quantiser, reset or enable");
    puts("PASS: encoder stream path equals the full sequence on the actual binding, in one batch hold and one finish hold per picture");
    return 0;
}
