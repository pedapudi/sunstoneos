/* Exercise the applications' hash and cipher calls (apps/os/ce-app.c) against a model of the Crypto Engine's task
 * interface (include/a733_ce.h): one task at a time, armed before submission, at most 2048 hash or 1024 AES bytes,
 * the key lines cleared before the next task. The model's SHA-256 compression is SHA-256 itself, so the digests are
 * the FIPS 180-4 and RFC 4231 answers and every message length is compared with a whole-message reference; for the
 * other methods the check reads the padding the service adds. The model's block cipher is a toy invertible permutation, against which the
 * CBC and CTR chaining across tasks must equal the single-pass result. The owner's calls run in line. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "../apps/os/ce-app.c"

/* --- the owner ------------------------------------------------------------------------------------------------------ */
static uint64_t now_us;
struct os_owner os_ce_app_calls={.task=(void *)1};
static int usable=1, opened, fail_at_task=-1;
static unsigned close_at_task, wait_busy, polls;
int os_ce_app_open(void){opened=1;return 1;}
int os_ce_engine_usable(void){return usable;}
static unsigned tasks;
int os_ce_closing(void){return close_at_task&&tasks>=close_at_task;}
uint64_t os_owner_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us){now_us+=us;}
/* The owner's queue holds the one call, which the service's own dispatch runs in line. */
struct os_owner_call { unsigned op; void *arg; int result; };
static struct os_owner_call *queued;
struct os_owner_call *os_owner_take(struct os_owner *o){assert(o==&os_ce_app_calls);struct os_owner_call *c=queued;queued=NULL;return c;}
unsigned os_owner_call_op(const struct os_owner_call *c){return c->op;}
void *os_owner_call_arg(const struct os_owner_call *c){return c->arg;}
void os_owner_finish(struct os_owner_call *c,int result){c->result=result;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg)
{
    assert(o==&os_ce_app_calls&&!queued);
    struct os_owner_call c={op,arg,-2};
    queued=&c;
    assert(os_ce_app_serve_one()==1&&!queued&&os_ce_app_serve_one()==0);
    return c.result;
}
uint64_t sunstone_deadline_now_us(void){return now_us;}

/* --- the engine ----------------------------------------------------------------------------------------------------- */
enum stage { IDLE, SUBMIT, WAIT, DONE, FAILED };
static struct a733_ce engine;
static struct a733_ce_events events;
static enum stage stage;
static unsigned operation, method, armed, key_dirty, busy_once, rwp_once, max_hash, max_cipher;
static uint8_t state[64], out[1024];
static size_t out_bytes;
struct a733_ce *os_ce_engine(void){return &engine;}
struct a733_ce_events *os_ce_events(void){return &events;}
int a733_ce_submitting(const struct a733_ce *p){assert(p==&engine);return stage==SUBMIT;}
int a733_ce_waiting(const struct a733_ce *p){assert(p==&engine);return stage==WAIT;}
int a733_ce_events_arm_before_submit(struct a733_ce_events *e)
{
    assert(e==&events&&stage==SUBMIT&&!armed);
    if(rwp_once){rwp_once=0;return 0;}
    armed=1;return 1;
}
int a733_ce_events_disarm(struct a733_ce_events *e){assert(e==&events);armed=0;return 1;}
/* The interrupt arrives within the wait's bound. */
int a733_ce_events_prepare(struct a733_ce_events *e,uint64_t *until)
{assert(e==&events&&stage==WAIT&&armed&&*until>now_us);if(now_us>=wait_busy)stage=DONE;return 1;}
int sunstone_deadline_wait_until(uint64_t until){now_us=until;return 1;}

static const uint32_t k256[64]={
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,
    0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
    0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,
    0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static uint32_t r32(uint32_t x,unsigned n){return x>>n|x<<(32-n);}
static void sha256_block(uint32_t h[8],const uint8_t *b)
{
    uint32_t w[64],v[8];
    for(unsigned i=0;i<16;++i)w[i]=(uint32_t)b[4*i]<<24|(uint32_t)b[4*i+1]<<16|(uint32_t)b[4*i+2]<<8|b[4*i+3];
    for(unsigned i=16;i<64;++i)
        w[i]=w[i-16]+(r32(w[i-15],7)^r32(w[i-15],18)^w[i-15]>>3)+w[i-7]+(r32(w[i-2],17)^r32(w[i-2],19)^w[i-2]>>10);
    memcpy(v,h,sizeof(v));
    for(unsigned i=0;i<64;++i){
        uint32_t t1=v[7]+(r32(v[4],6)^r32(v[4],11)^r32(v[4],25))+((v[4]&v[5])^(~v[4]&v[6]))+k256[i]+w[i];
        uint32_t t2=(r32(v[0],2)^r32(v[0],13)^r32(v[0],22))+((v[0]&v[1])^(v[0]&v[2])^(v[1]&v[2]));
        memmove(v+1,v,7*sizeof(*v));v[4]+=t1;v[0]=t1+t2;
    }
    for(unsigned i=0;i<8;++i)h[i]+=v[i];
}
/* The reference over a whole message: FIPS 180-4 padding written out here, independently of the service. */
static void sha256_whole(const uint8_t *m,size_t n,uint8_t d[32])
{
    uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    size_t at=0;
    for(;at+64<=n;at+=64)sha256_block(h,m+at);
    uint8_t tail[128]={0};
    memcpy(tail,m+at,n-at);tail[n-at]=0x80;
    const size_t end=n-at<56?64:128;
    for(unsigned i=0;i<8;++i)tail[end-1-i]=(uint8_t)((uint64_t)n*8u>>(8*i));
    for(size_t t=0;t<end;t+=64)sha256_block(h,tail+t);
    for(unsigned i=0;i<8;++i)for(unsigned j=0;j<4;++j)d[4*i+j]=(uint8_t)(h[i]>>(24-8*j));
}
static uint8_t last_block[128];
enum a733_ce_result a733_ce_digest_request(struct a733_ce *p,enum a733_ce_hash_method m,const uint8_t *in,size_t bytes,
    const uint8_t *iv,unsigned continuation,uint64_t total_bits,uint64_t deadline)
{
    assert(p==&engine&&(stage==IDLE||stage==DONE)&&!key_dirty&&deadline>now_us);
    if(busy_once){busy_once=0;return A733_CE_BUSY;}
    const unsigned block=a733_ce_digest_block(m);
    assert(bytes&&bytes<=2048&&bytes%block==0&&total_bits%(8u*block)==0);
    if(bytes>max_hash)max_hash=(unsigned)bytes;
    memcpy(last_block,in+bytes-block,block);
    method=m;operation=1;stage=SUBMIT;++tasks;
    if(m==A733_CE_SHA256){
        uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
        if(continuation)for(unsigned i=0;i<8;++i)h[i]=(uint32_t)iv[4*i]<<24|(uint32_t)iv[4*i+1]<<16|(uint32_t)iv[4*i+2]<<8|iv[4*i+3];
        for(size_t at=0;at<bytes;at+=64)sha256_block(h,in+at);
        for(unsigned i=0;i<8;++i)for(unsigned j=0;j<4;++j)state[4*i+j]=(uint8_t)(h[i]>>(24-8*j));
    }else{
        /* Other methods: a state that depends on the chained state and every input byte, so a lost task shows. */
        uint8_t x=continuation?iv[0]:0;
        for(size_t i=0;i<bytes;++i)x=(uint8_t)(x*31u+in[i]);
        memset(state,x,sizeof(state));
    }
    if(fail_at_task>=0&&tasks==(unsigned)fail_at_task)stage=FAILED;
    return A733_CE_PENDING;
}
enum a733_ce_result a733_ce_digest_poll(struct a733_ce *p,uint8_t *s,size_t bytes)
{
    assert(p==&engine&&operation==1&&bytes==a733_ce_digest_state(method));
    if(stage==FAILED)return A733_CE_RETAINED;
    if(stage==SUBMIT){assert(armed);stage=WAIT;return A733_CE_PENDING;}
    /* The completion interrupt has come while another task holds the register lock until wait_busy. */
    if(stage==WAIT&&now_us<wait_busy){assert(++polls<=10);return A733_CE_BUSY;}
    if(stage==WAIT)return A733_CE_PENDING;
    assert(stage==DONE);
    memcpy(s,state,bytes);stage=IDLE;return A733_CE_DIGEST;
}
/* The toy block cipher: a keyed byte permutation and rotation, invertible. */
static void toy(const uint8_t *key,size_t kb,unsigned decrypt,const uint8_t in[16],uint8_t o[16])
{
    uint8_t t[16];
    if(!decrypt){for(unsigned i=0;i<16;++i)t[(i+5)%16]=(uint8_t)((in[i]^key[i%kb])+key[(i+3)%kb]+i);}
    else{for(unsigned i=0;i<16;++i)t[i]=(uint8_t)((uint8_t)(in[(i+5)%16]-key[(i+3)%kb]-i)^key[i%kb]);}
    memcpy(o,t,16);
}
static void ctr_add(uint8_t c[16],unsigned n){for(unsigned i=16;i--&&n;){n+=c[i];c[i]=(uint8_t)n;n>>=8;}}
static void reference(unsigned mode,unsigned decrypt,const uint8_t *key,size_t kb,const uint8_t iv[16],const uint8_t *in,
    uint8_t *o,size_t bytes)
{
    uint8_t chain[16];if(iv)memcpy(chain,iv,16);
    for(size_t at=0;at<bytes;at+=16){
        uint8_t b[16],x[16];memcpy(b,in+at,16);
        if(mode==SS_CE_ECB)toy(key,kb,decrypt,b,o+at);
        else if(mode==SS_CE_CBC&&!decrypt){for(unsigned i=0;i<16;++i)x[i]=b[i]^chain[i];toy(key,kb,0,x,o+at);memcpy(chain,o+at,16);}
        else if(mode==SS_CE_CBC){toy(key,kb,1,b,x);for(unsigned i=0;i<16;++i)o[at+i]=x[i]^chain[i];memcpy(chain,b,16);}
        else{toy(key,kb,0,chain,x);for(unsigned i=0;i<16;++i)o[at+i]=b[i]^x[i];ctr_add(chain,1);}
    }
}
enum a733_ce_result a733_ce_symmetric_request(struct a733_ce *p,const struct a733_ce_symmetric *t,const uint8_t *in,
    size_t bytes,uint64_t deadline)
{
    assert(p==&engine&&(stage==IDLE||stage==DONE)&&!key_dirty&&deadline>now_us);
    if(busy_once){busy_once=0;return A733_CE_BUSY;}
    assert(bytes&&bytes<=1024&&bytes%16==0&&(t->mode==SS_CE_ECB)==!t->iv&&(t->mode!=SS_CE_CTR||(!t->decrypt&&t->counter_bits==128)));
    if(bytes>max_cipher)max_cipher=(unsigned)bytes;
    reference(t->mode,t->decrypt,t->key,t->key_bytes,t->iv,in,out,bytes);   /* the input is copied at request */
    out_bytes=bytes;operation=2;stage=SUBMIT;key_dirty=1;++tasks;
    if(fail_at_task>=0&&tasks==(unsigned)fail_at_task)stage=FAILED;
    return A733_CE_PENDING;
}
enum a733_ce_result a733_ce_cipher_task_poll(struct a733_ce *p,uint8_t *o,size_t bytes)
{
    assert(p==&engine&&operation==2&&bytes==out_bytes);
    if(stage==FAILED)return A733_CE_RETAINED;
    if(stage==SUBMIT){assert(armed);stage=WAIT;return A733_CE_PENDING;}
    if(stage==WAIT)return A733_CE_PENDING;
    memcpy(o,out,bytes);stage=IDLE;return A733_CE_CIPHER;
}
enum a733_ce_result a733_ce_cipher_clear_key(struct a733_ce *p)
{
    assert(p==&engine&&operation==2&&stage==IDLE&&!armed);
    if(busy_once){busy_once=0;return A733_CE_BUSY;}
    key_dirty=0;return A733_CE_KEY_CLEARED;
}

static void hex(const char *s,uint8_t *o){for(size_t i=0;s[2*i];++i){unsigned v;sscanf(s+2*i,"%2x",&v);o[i]=(uint8_t)v;}}
static void expect(const uint8_t *d,const char *want)
{
    uint8_t w[64];hex(want,w);
    if(memcmp(d,w,strlen(want)/2)){fprintf(stderr,"digest mismatch, want %s\n",want);abort();}
}
int main(void)
{
    uint8_t d[64];
    /* FIPS 180-4 "abc". */
    assert(ss_ce_hash(SS_CE_SHA256,NULL,0,"abc",3,d,32)==1&&opened);
    expect(d,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    assert(!armed&&!key_dirty);
    /* Messages that span several 2048-byte tasks, with a busy lock and a GIC write in progress on the way. */
    static uint8_t data[5000];
    for(unsigned i=0;i<sizeof data;++i)data[i]=(uint8_t)(i*7u+(i>>8));
    busy_once=1;rwp_once=1;
    assert(ss_ce_hash(SS_CE_SHA256,NULL,0,data,5000,d,32)==1&&max_hash==2048);
    expect(d,"1b5c855ff1052578ee7d262a7a7b784281ff77178d83435e3fc858874e8a5b10");
    for(size_t n=0;n<=4300;n+=(n<300||(n>1900&&n<2200)||n>4000)?1u:37u){   /* tails around every block and task boundary */
        uint8_t want[32];sha256_whole(data,n,want);
        assert(ss_ce_hash(SS_CE_SHA256,NULL,0,data,n,d,32)==1&&!memcmp(d,want,32));
    }
    /* HMAC-SHA-256: RFC 4231 test cases 2 and 6 (a key longer than the block is hashed first). */
    assert(ss_ce_hash(SS_CE_SHA256,"Jefe",4,"what do ya want for nothing?",28,d,32)==1);
    expect(d,"5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    uint8_t long_key[131];memset(long_key,0xaa,sizeof long_key);
    static const char msg6[]="Test Using Larger Than Block-Size Key - Hash Key First";
    assert(ss_ce_hash(SS_CE_SHA256,long_key,sizeof long_key,msg6,sizeof msg6-1,d,32)==1);
    expect(d,"60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    /* MD5 stores the bit length little endian in the last block. */
    assert(ss_ce_hash(SS_CE_MD5,NULL,0,"abc",3,d,16)==1);
    assert(!memcmp(last_block,"abc\x80",4)&&last_block[56]==24&&!last_block[63]);
    assert(ss_ce_hash(SS_CE_SHA1,NULL,0,"abc",3,d,20)==1&&last_block[63]==24&&!last_block[56]);
    /* SHA-512's 128-byte block: the length ends the block; 112 message bytes need a second block. */
    assert(ss_ce_hash(SS_CE_SHA512,NULL,0,data,112,d,64)==1&&last_block[127]==(uint8_t)(112*8)&&last_block[126]==(112*8)>>8);
    assert(ss_ce_hash(SS_CE_SHA384,NULL,0,data,3000,d,48)==1&&max_hash==2048);
    /* A busy register lock is polled again after the retry time, not at once, though the interrupt has come. */
    wait_busy=(unsigned)now_us+500u;polls=0;
    assert(ss_ce_hash(SS_CE_SHA256,NULL,0,"abc",3,d,32)==1&&polls);wait_busy=0;
    /* A stop during a long call ends it at the next engine task, with the engine idle and the key cleared. */
    tasks=0;close_at_task=2;
    assert(ss_ce_hash(SS_CE_SHA256,NULL,0,data,5000,d,32)==-1&&tasks==2&&!armed);
    {uint8_t k[16]={1},o[4096];tasks=0;
     assert(ss_ce_cipher(SS_CE_ECB,0,k,16,NULL,data,o,4096)==-1&&tasks==2&&!armed&&!key_dirty);}
    tasks=0;close_at_task=0;
    /* Refusals: digest size, method, key size, an engine the bring-up left unusable. */
    assert(ss_ce_hash(SS_CE_SHA256,NULL,0,"abc",3,d,20)==-1&&ss_ce_hash(7,NULL,0,"abc",3,d,32)==-1);
    assert(ss_ce_hash(SS_CE_SHA256,long_key,SS_CE_HMAC_KEY_MAX+1,"abc",3,d,32)==-1);
    usable=0;assert(ss_ce_hash(SS_CE_SHA256,NULL,0,"abc",3,d,32)==-1);usable=1;

    /* AES chaining across 1024-byte tasks equals the single pass, every mode and key size, both ways and in place. */
    static uint8_t plain[4096+16],c1[sizeof plain],c2[sizeof plain],back[sizeof plain];
    for(unsigned i=0;i<sizeof plain;++i)plain[i]=(uint8_t)(i*13u+1u);
    static const uint8_t key[32]={1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32};
    static const uint8_t iv0[16]={0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff};
    for(unsigned mode=0;mode<3;++mode)for(unsigned kb=16;kb<=32;kb+=8){
        const size_t n=sizeof plain;
        uint8_t iv[16];memcpy(iv,iv0,16);
        reference(mode,0,key,kb,mode?iv0:NULL,plain,c1,n);
        assert(ss_ce_cipher(mode,0,key,kb,mode?iv:NULL,plain,c2,n)==1&&!memcmp(c1,c2,n)&&!key_dirty&&max_cipher==1024);
        if(mode==SS_CE_CBC)assert(!memcmp(iv,c1+n-16,16));
        if(mode==SS_CE_CTR){uint8_t c[16];memcpy(c,iv0,16);ctr_add(c,(unsigned)(n/16));assert(!memcmp(iv,c,16));}
        memcpy(iv,iv0,16);memcpy(back,c2,n);
        assert(ss_ce_cipher(mode,1,key,kb,mode?iv:NULL,back,back,n)==1&&!memcmp(back,plain,n));
    }
    /* A stream continued from the returned IV equals one call over the whole. */
    {uint8_t iv[16];memcpy(iv,iv0,16);
     assert(ss_ce_cipher(SS_CE_CBC,0,key,16,iv,plain,c2,1040)==1&&ss_ce_cipher(SS_CE_CBC,0,key,16,iv,plain+1040,c2+1040,3072)==1);
     reference(SS_CE_CBC,0,key,16,iv0,plain,c1,4112);assert(!memcmp(c1,c2,4112));}
    /* CTR carries into the counter's upper bytes. */
    {uint8_t iv[16];memset(iv,0xff,16);uint8_t start[16];memcpy(start,iv,16);
     assert(ss_ce_cipher(SS_CE_CTR,0,key,16,iv,plain,c2,2048)==1);
     reference(SS_CE_CTR,0,key,16,start,plain,c1,2048);assert(!memcmp(c1,c2,2048));
     uint8_t want[16]={0};want[15]=127;assert(!memcmp(iv,want,16));}
    /* Refusals: length, key size, missing IV. */
    assert(ss_ce_cipher(SS_CE_ECB,0,key,16,NULL,plain,c2,15)==-1&&ss_ce_cipher(SS_CE_ECB,0,key,20,NULL,plain,c2,16)==-1);
    assert(ss_ce_cipher(SS_CE_CBC,0,key,16,NULL,plain,c2,16)==-1&&ss_ce_cipher(SS_CE_ECB,0,key,16,NULL,plain,c2,0)==-1);
    /* A task the engine fails: the call fails, the interrupt is disarmed. */
    fail_at_task=(int)tasks+2;
    assert(ss_ce_cipher(SS_CE_ECB,0,key,16,NULL,plain,c2,4096)==-1&&!armed);
    puts("PASS ce-app-service");
    return 0;
}
