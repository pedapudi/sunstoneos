/* Applications' hashes and ciphers on the Crypto Engine (include/sunstone_ce.h). The CE owner (apps/os/ce.c) serves
 * these calls between its entropy refills, on the same engine and with the same completion interrupt: one engine task
 * at a time, each armed before submission and completed from INTID 200.
 *
 * The engine runs one compression task of at most 2048 input bytes, or one AES task of at most 1024 bytes, at a time
 * (drivers/crypto/a733_ce.c). The service splits a call into such tasks and chains them in software, as the engine's
 * own hash stream does (drivers/crypto/a733_ce_hash.c): the hash state is carried from one compression to the next and
 * the method's padding is added before the last; HMAC is the inner and outer hash over the padded key (RFC 2104); CBC
 * continues from the last ciphertext block and CTR from the counter advanced by the blocks done. Each AES task's key,
 * IV and data lines are cleared before the next task (a733_ce_cipher_clear_key). */
#include "ce-app.h"
#include "sunstone_ce.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"
#include "a733_ce_digest_methods.h"
#include "a733_ce_probe.h"
#include <string.h>

/* Each task's bound is the one the reservoir's refills have (apps/os/ce.c, A733_CE_PROBE_STEP_LIMIT_US): a task that
 * outlives it fails, and the engine stays out of service. A GIC write still in progress (GICD_CTLR.RWP) or the register
 * lock held elsewhere raise no interrupt; the owner retries after 50 us, as ce.c does. */
#define TASK_US A733_CE_PROBE_STEP_LIMIT_US
#define RETRY_US 50u
#define CHUNK 2048u
#define CIPHER_CHUNK 1024u

static void wipe(void *p,size_t n){volatile uint8_t *b=p;while(n--)*b++=0;}

/* Complete the requested task: arm the interrupt before submission, poll at each wake, disarm at the end. 1 done. */
static int complete(unsigned cipher,uint8_t *out,size_t bytes,uint64_t deadline)
{
    struct a733_ce *e=os_ce_engine();
    struct a733_ce_events *ev=os_ce_events();
    for(;;){
        if(a733_ce_submitting(e)){
            const int armed=a733_ce_events_arm_before_submit(ev);
            if(armed<0)return 0;
            if(!armed){os_owner_sleep_us(RETRY_US);continue;}
        }
        const enum a733_ce_result r=cipher?a733_ce_cipher_task_poll(e,out,bytes):a733_ce_digest_poll(e,out,bytes);
        if(r==(cipher?A733_CE_CIPHER:A733_CE_DIGEST))return a733_ce_events_disarm(ev);
        if(r!=A733_CE_PENDING&&r!=A733_CE_BUSY){(void)a733_ce_events_disarm(ev);return 0;}
        /* The register lock was held elsewhere: poll again after it, also when the completion interrupt has come. */
        if(r==A733_CE_BUSY)os_owner_sleep_us(RETRY_US);
        else if(a733_ce_waiting(e)){
            uint64_t until=deadline;
            const int ready=a733_ce_events_prepare(ev,&until);
            if(ready<0){(void)a733_ce_events_disarm(ev);return 0;}
            if(!ready)(void)sunstone_deadline_wait_until(until);
        }
    }
}

/* --- hash ----------------------------------------------------------------------------------------------------------- */
/* One hash stream: queued bytes wait in buffer, state carries the compressions done. The owner runs one call at a time,
 * so one stream's storage serves every call and is wiped after each. */
static struct {
    unsigned method, block;
    uint64_t done, message;
    size_t queued;
    uint8_t state[64];
    uint8_t buffer[CHUNK+128];
} h;
static int compress(size_t take)
{
    const unsigned state=a733_ce_digest_state(h.method);
    for(;;){
        if(os_ce_closing())return 0;
        const uint64_t deadline=os_owner_now_us()+TASK_US;
        const enum a733_ce_result r=a733_ce_digest_request(os_ce_engine(),(enum a733_ce_hash_method)h.method,h.buffer,
            take,h.state,h.done!=0,(h.done+take)*8u,deadline);
        if(r==A733_CE_BUSY){os_owner_sleep_us(RETRY_US);continue;}
        if(r!=A733_CE_PENDING||!complete(0,h.state,state,deadline))return 0;
        break;
    }
    h.done+=take;h.queued-=take;
    memmove(h.buffer,h.buffer+take,h.queued);
    return 1;
}
static void begin(unsigned method)
{
    wipe(&h,sizeof(h));
    h.method=method;h.block=a733_ce_digest_block(method);
}
static int absorb(const uint8_t *in,size_t n)
{
    while(n){
        size_t take=CHUNK-h.queued;
        if(take>n)take=n;
        memcpy(h.buffer+h.queued,in,take);
        h.queued+=take;h.message+=take;in+=take;n-=take;
        if(h.queued==CHUNK&&!compress(CHUNK))return 0;
    }
    return 1;
}
/* The method's padding: 0x80, zeros, then the message length in bits, little endian for MD5 and big endian otherwise,
 * in the block's last 8 bytes (the upper half of SHA-384/512's 16-byte length field stays zero). */
static int finish(uint8_t *digest)
{
    const size_t padded=(h.queued+1u+h.block/8u+h.block-1u)&~(size_t)(h.block-1u);
    h.buffer[h.queued]=0x80;
    memset(h.buffer+h.queued+1,0,padded-h.queued-1);
    const uint64_t bits=h.message*8u;
    for(unsigned i=0;i<8;++i)h.buffer[h.method==A733_CE_MD5?padded-8+i:padded-1-i]=(uint8_t)(bits>>(8*i));
    h.queued=padded;
    while(h.queued)if(!compress(h.queued>CHUNK?CHUNK:h.queued))return 0;
    memcpy(digest,h.state,a733_ce_digest_size(h.method));
    return 1;
}
struct hash_args { unsigned method; const uint8_t *key; size_t key_bytes; const uint8_t *data; size_t bytes; uint8_t *digest; };
static int hash_op(const struct hash_args *x)
{
    if(!os_ce_engine_usable())return -1;
    const unsigned size=a733_ce_digest_size(x->method);
    uint8_t key[128]={0},inner[64];
    int ok=1;
    if(!x->key_bytes){begin(x->method);ok=absorb(x->data,x->bytes)&&finish(x->digest);}
    else{
        /* A key longer than the block is replaced by its hash; the block-sized key, XORed with 0x36 and 0x5c, leads
         * the inner and outer hashes. */
        if(x->key_bytes>a733_ce_digest_block(x->method)){
            begin(x->method);ok=absorb(x->key,x->key_bytes)&&finish(key);
        }else memcpy(key,x->key,x->key_bytes);
        const unsigned block=a733_ce_digest_block(x->method);
        uint8_t pad[128];
        for(unsigned i=0;i<block;++i)pad[i]=key[i]^0x36u;
        if(ok){begin(x->method);ok=absorb(pad,block)&&absorb(x->data,x->bytes)&&finish(inner);}
        for(unsigned i=0;i<block;++i)pad[i]=key[i]^0x5cu;
        if(ok){begin(x->method);ok=absorb(pad,block)&&absorb(inner,size)&&finish(x->digest);}
        wipe(pad,sizeof(pad));wipe(inner,sizeof(inner));wipe(key,sizeof(key));
    }
    wipe(&h,sizeof(h));
    return ok?1:-1;
}

/* --- AES ------------------------------------------------------------------------------------------------------------ */
struct cipher_args {
    unsigned mode, decrypt; const uint8_t *key; size_t key_bytes; uint8_t *iv; const uint8_t *input; uint8_t *output; size_t bytes;
};
static int clear_key(void)
{
    for(;;){
        const enum a733_ce_result r=a733_ce_cipher_clear_key(os_ce_engine());
        if(r==A733_CE_KEY_CLEARED)return 1;
        if(r!=A733_CE_BUSY)return 0;
        os_owner_sleep_us(RETRY_US);
    }
}
static int cipher_op(const struct cipher_args *x)
{
    if(!os_ce_engine_usable())return -1;
    uint8_t chain[16]={0},next[16];
    if(x->mode!=SS_CE_ECB)memcpy(chain,x->iv,16);
    int ok=1;
    for(size_t at=0;ok&&at<x->bytes;){
        const size_t take=x->bytes-at>CIPHER_CHUNK?CIPHER_CHUNK:x->bytes-at;
        /* CBC decryption continues from this task's last input block, read before the output may overwrite it. */
        if(x->mode==SS_CE_CBC&&x->decrypt)memcpy(next,x->input+at+take-16,16);
        const struct a733_ce_symmetric task={.key=x->key,.iv=x->mode!=SS_CE_ECB?chain:NULL,.key_bytes=x->key_bytes,
            .mode=x->mode,.decrypt=x->mode==SS_CE_CTR?0u:x->decrypt,.counter_bits=x->mode==SS_CE_CTR?128u:0u};
        const uint64_t deadline=os_owner_now_us()+TASK_US;
        enum a733_ce_result r;
        if(os_ce_closing()){ok=0;break;}
        while((r=a733_ce_symmetric_request(os_ce_engine(),&task,x->input+at,take,deadline))==A733_CE_BUSY)
            os_owner_sleep_us(RETRY_US);
        ok=r==A733_CE_PENDING&&complete(1,x->output+at,take,deadline)&&clear_key();
        if(!ok)break;
        if(x->mode==SS_CE_CBC&&!x->decrypt)memcpy(next,x->output+at+take-16,16);
        if(x->mode==SS_CE_CTR){
            memcpy(next,chain,16);
            uint64_t carry=take/16u;
            for(unsigned i=16;i--&&carry;){carry+=next[i];next[i]=(uint8_t)carry;carry>>=8;}
        }
        if(x->mode!=SS_CE_ECB)memcpy(chain,next,16);
        at+=take;
    }
    if(ok&&x->mode!=SS_CE_ECB)memcpy(x->iv,chain,16);
    wipe(chain,sizeof(chain));wipe(next,sizeof(next));
    return ok?1:-1;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
/* Dispatched by a direct call on their kind (apps/os/device-owner.h, os_owner_call). */
enum { CALL_HASH, CALL_CIPHER };
int os_ce_app_serve_one(void)
{
    struct os_owner_call *c=os_owner_take(&os_ce_app_calls);
    if(!c)return 0;
    void *const x=os_owner_call_arg(c);
    const unsigned op=os_owner_call_op(c);
    os_owner_finish(c,op==CALL_HASH?hash_op(x):op==CALL_CIPHER?cipher_op(x):-1);
    return 1;
}
int ss_ce_hash(unsigned method,const void *key,size_t key_bytes,const void *data,size_t bytes,uint8_t *digest,
    size_t digest_bytes)
{
    if(!a733_ce_digest_block(method)||!digest||digest_bytes!=a733_ce_digest_size(method)||(bytes&&!data)||
       (key_bytes&&!key)||key_bytes>SS_CE_HMAC_KEY_MAX||bytes>(UINT64_MAX>>3)-CHUNK-SS_CE_HMAC_KEY_MAX||!os_ce_app_open())
        return -1;
    struct hash_args x={method,key,key_bytes,data,bytes,digest};
    return os_owner_call(&os_ce_app_calls,CALL_HASH,&x);
}
int ss_ce_cipher(unsigned mode,unsigned decrypt,const uint8_t *key,size_t key_bytes,uint8_t iv[16],const void *input,
    void *output,size_t bytes)
{
    if(mode>SS_CE_CTR||decrypt>1||!key||(key_bytes!=16&&key_bytes!=24&&key_bytes!=32)||(mode!=SS_CE_ECB&&!iv)||
       !input||!output||!bytes||bytes%16u||!os_ce_app_open())return -1;
    struct cipher_args x={mode,decrypt,key,key_bytes,iv,input,output,bytes};
    return os_owner_call(&os_ce_app_calls,CALL_CIPHER,&x);
}
