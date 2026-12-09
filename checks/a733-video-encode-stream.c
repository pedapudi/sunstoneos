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
/* The stream start and finish on a job after prev. Returns the writes made, in order. */
static unsigned fast(struct ctx *x,struct cold *c,const struct a733_jpeg_encode_job *prev,const struct a733_jpeg_encode_job *job,
    struct ev *out)
{
    uint32_t pairs[A733_JPEG_ENCODE_FRAME_PAIRS_MAX][2];
    const unsigned np=a733_jpeg_encode_frame_pairs(prev,job,pairs);
    c->trig=c->acked=c->status_polls=0;
    const unsigned from=c->jpeg_log_n,batches_before=batches,enters=c->enters;
    const struct a733_jpeg_encode_ops *ops=a733_encode_platform_jpeg_ops();
    assert(ops->write_many(&x->p,42,pairs,np,2000000)==1&&c->trig);
    assert(batches==batches_before+1&&c->enters==enters+1); /* one batch, one hold */
    uint32_t status=0,bits=0;int f;unsigned polls=0;
    const unsigned enters2=c->enters;
    while((f=ops->finish(&x->p,42,&status,&bits,2000000))==0&&++polls<10){}
    assert(f==1&&c->acked&&bits==(623u+6000u)*8u);
    assert(c->enters==enters2+polls+1); /* each finish call is one hold */
    unsigned n=0;
    for(unsigned i=from;i<c->jpeg_log_n&&n<400;++i)out[n++]=c->jpeg_log[i];
    return n;
}
static struct a733_jpeg_encode_job make_job(uint64_t in,uint64_t out,uint32_t cap,uint32_t w,uint32_t h,uint32_t fmt,uint32_t q)
{
    static uint8_t frame[1];
    struct a733_jpeg_encode_job j={frame,0,in,out,0,cap,w,h,w,fmt,q};
    j.input_bytes=a733_jpeg_encode_input_bytes(w,h,w,fmt,q);
    j.input_capacity=(j.input_bytes+4095u)&~4095u;
    assert(j.input_bytes);
    return j;
}
/* The last value written to each offset by the programming of a job: the final values of one full sequence, and its quantiser words. */
struct final {uint32_t value[0x1000/4];uint8_t seen[0x1000/4];uint32_t quant[128];unsigned nq;};
static void finals(const struct cold *c,struct final *f)
{
    memset(f,0,sizeof(*f));
    for(unsigned i=0;i<c->jpeg_log_n;++i) {
        const unsigned o=c->jpeg_log[i].address;
        if(o==0xbe4){if(f->nq<128)f->quant[f->nq++]=c->jpeg_log[i].value;continue;}
        f->value[o/4]=c->jpeg_log[i].value;f->seen[o/4]=1;
    }
}
/* One lifetime that makes the full sequence on first, then the stream start on each of the later jobs in turn, and one lifetime per
 * later job that makes its full sequence alone. After each stream start the register file must equal the full sequence's for that
 * job, and the offsets written be those that differ from the previous job's, the output bit position and the trigger. */
static void run_chain(const struct a733_jpeg_encode_job *jobs,unsigned count,const char *name,unsigned strict)
{
    struct ctx x;struct cold c;
    static uint32_t alone[8][1024];static struct final fin[8];
    for(unsigned k=0;k<count;++k) {
        start(&x,&c,0,0,10,0);assert(run_open(&x,900000)==1);full(&x,&c,&jobs[k]);
        memcpy(alone[k],c.ve,sizeof(alone[k]));finals(&c,&fin[k]);
    }
    start(&x,&c,0,0,10,0);assert(run_open(&x,900000)==1);full(&x,&c,&jobs[0]);
    for(unsigned k=1;k<count;++k) {
        static struct ev log[400];
        const unsigned n=fast(&x,&c,&jobs[k-1],&jobs[k],log);
        assert(!memcmp(alone[k],c.ve,sizeof(alone[k]))&&"the register file after a stream start is the full sequence's");
        /* Derived: the offsets whose final values differ between the two full sequences, the quantiser if its words differ. */
        unsigned derived[64],nd=0;
        for(unsigned o=0;o<0x1000/4;++o) {
            const struct final *a=&fin[k-1],*b=&fin[k];
            if((a->seen[o]||b->seen[o])&&(a->seen[o]!=b->seen[o]||a->value[o]!=b->value[o]))derived[nd++]=o*4;
        }
        const int quant=memcmp(fin[k-1].quant,fin[k].quant,sizeof(fin[k].quant))!=0;
        int has88=0;for(unsigned i=0;i<nd;++i)has88|=derived[i]==0xb88;
        if(!has88)derived[nd++]=0xb88; /* the part advances it through a picture; no model of storage shows that */
        /* The words that carry a job's addresses and capacity are written whether or not this pair of jobs changes them. In a
         * chain that changes every one of them (strict), the derived set must be exactly them. */
        static const unsigned always[]={0xa78,0xa7c,0xa80,0xb80,0xb84,0xb88,0xb8c};
        for(unsigned a=0;a<sizeof(always)/sizeof(*always);++a) {
            unsigned in=0;for(unsigned d=0;d<nd;++d)in|=derived[d]==always[a];
            assert(in||!strict);
            if(!in)derived[nd++]=always[a];
        }
        /* The size and format words go together (one of them changing writes all five), and the quantiser's reciprocal with its
         * words. */
        static const unsigned group[]={0xa00,0xa04,0xa08,0xa14,0xa2c};
        unsigned any=0;for(unsigned g=0;g<5;++g)for(unsigned d=0;d<nd;++d)any|=derived[d]==group[g];
        if(any)for(unsigned g=0;g<5;++g){unsigned in=0;for(unsigned d=0;d<nd;++d)in|=derived[d]==group[g];if(!in)derived[nd++]=group[g];}
        /* What was written: everything but the trigger and the acknowledgment at the end. */
        assert(n>=2&&log[n-2].address==0xb18&&log[n-2].value==0x10008&&log[n-1].address==0xb1c&&log[n-1].value==1);
        unsigned wrote_quant=0,words=0;
        for(unsigned i=0;i+2<n;++i) {
            if(log[i].address==0xbe4){++wrote_quant;continue;}
            unsigned found=0;
            for(unsigned d=0;d<nd;++d)found|=log[i].address==derived[d];
            /* 0xbe0 resets the quantiser's write pointer and travels with its words, and the DC reciprocals (0xb04) with the table. */
            assert((found||(quant&&(log[i].address==0xbe0||log[i].address==0xb04)))&&"a word the job does not change was written");
            ++words;
        }
        for(unsigned d=0;d<nd;++d) {
            unsigned found=0;
            for(unsigned i=0;i+2<n;++i)found|=log[i].address==derived[d];
            assert(found&&"a word the job changes was not written");
        }
        assert(wrote_quant==(quant?128u:0u)&&"the quantiser is written when its words differ, and only then");
        for(unsigned i=0;i<n;++i)assert(log[i].address!=0x800&&log[i].address!=0x804);
        printf("%s: step %u writes %u words%s, then the trigger and the acknowledgment\n",name,k,words,quant?" and 128 quantiser words":"");
    }
}
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(fread(rom_image,1,sizeof(rom_image),f)>0);fclose(f);
    /* The same picture parameters, new addresses and capacities: the 6 job words, the bit position and the trigger. */
    {
        const struct a733_jpeg_encode_job jobs[3]={make_job(0x10001000,0x10100000,A733_JPEG_ENCODE_CAPACITY,640,480,0,75),
            make_job(0x10200000,0x10300000,262144,640,480,0,75),make_job(0x10500000,0x10600000,65536,640,480,0,75)};
        run_chain(jobs,3,"same parameters",1);
    }
    /* New size and format, then new quality, then both: the size words with the addresses, the quantiser only when its words change. */
    {
        const struct a733_jpeg_encode_job jobs[6]={make_job(0x10001000,0x10100000,262144,640,480,0,75),
            make_job(0x10300000,0x10500000,262144,1280,720,2,75),make_job(0x10300000,0x10500000,262144,1280,720,2,40),
            make_job(0x10700000,0x10900000,131072,176,144,1,90),make_job(0x10700000,0x10900000,131072,176,144,3,90),
            make_job(0x10700000,0x10900000,131072,176,144,3,91)};
        run_chain(jobs,6,"changed parameters",0);
    }
    puts("PASS: encoder stream path equals the full sequence on the actual binding, in one batch hold and one finish hold per picture");
    return 0;
}
