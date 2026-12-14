/* Known answers on the Crypto Engine through the OS service (include/sunstone_ce.h). Every expected value is
 * published (FIPS 180-4 "abc" digests, RFC 4231 HMAC-SHA-256 cases 2 and 6, FIPS-197 appendix C, SP 800-38A F.2.1 and
 * F.5.1) or, for the multi-task cases, computed on the host with Python hashlib and OpenSSL over the same generated
 * input. Each case records the call's status and whether its output matched; the report also times the long cases. */
#include "sunstone_app.h"
#include "sunstone_ce.h"
#include <string.h>

void ce_vectors_main(void);
void ce_vectors_init(void);

enum { CASES = 16 };
struct record { int32_t status; uint32_t match; uint64_t ticks; };
struct report { uint64_t magic; struct record record[CASES]; };   /* magic "CE_VECTS" */
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);
static uint8_t data[5000], plain[4096], cipher[4096];

static void hex(const char *s,uint8_t *o){
    for(size_t i=0;s[2*i];++i){
        unsigned v=0;
        for(unsigned j=0;j<2;++j){char c=s[2*i+j];v=v*16u+(unsigned)(c<='9'?c-'0':c-'a'+10);}
        o[i]=(uint8_t)v;
    }
}
static unsigned n;
static void record(int status,const uint8_t *got,const char *want,uint64_t start)
{
    uint8_t w[64];hex(want,w);
    report.record[n++]=(struct record){status,status==1&&!memcmp(got,w,strlen(want)/2),ss_counter_ticks()-start};
    ss_progress();
}
static void hash(unsigned method,const char *key,const void *msg,size_t bytes,size_t size,const char *want)
{
    uint8_t d[64];const uint64_t t=ss_counter_ticks();
    record(ss_ce_hash(method,key,key?strlen(key):0,msg,bytes,d,size),d,want,t);
}
static void aes(unsigned mode,const char *key,const char *iv,const char *in,const char *want)
{
    uint8_t k[32],v[16],x[32],y[32];const uint64_t t=ss_counter_ticks();
    hex(key,k);if(iv)hex(iv,v);hex(in,x);
    record(ss_ce_cipher(mode,0,k,strlen(key)/2,iv?v:NULL,x,y,strlen(in)/2),y,want,t);
}
void ce_vectors_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    ss_progress_window(10000000);
}
void ce_vectors_main(void)
{
    report.magic=UINT64_C(0x5354434556455f45);
    for(unsigned i=0;i<sizeof data;++i)data[i]=(uint8_t)(i*7u+(i>>8));
    for(unsigned i=0;i<sizeof plain;++i)plain[i]=(uint8_t)(i*13u+1u);
    hash(SS_CE_MD5,NULL,"abc",3,16,"900150983cd24fb0d6963f7d28e17f72");
    hash(SS_CE_SHA1,NULL,"abc",3,20,"a9993e364706816aba3e25717850c26c9cd0d89d");
    hash(SS_CE_SHA224,NULL,"abc",3,28,"23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7");
    hash(SS_CE_SHA256,NULL,"abc",3,32,"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    hash(SS_CE_SHA384,NULL,"abc",3,48,"cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    hash(SS_CE_SHA512,NULL,"abc",3,64,"ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    hash(SS_CE_SM3,NULL,"abc",3,32,"66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0");
    hash(SS_CE_SHA256,NULL,data,5000,32,"1b5c855ff1052578ee7d262a7a7b784281ff77178d83435e3fc858874e8a5b10");
    hash(SS_CE_SHA384,NULL,data,3000,48,"182ed25d809e1fa8272618edf8d446efc633b82d52bf38030c5e6bc4b6dd4815d2d064fd0d5de200f11ad203e91fcf19");
    hash(SS_CE_SHA256,"Jefe","what do ya want for nothing?",28,32,"5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    {   /* RFC 4231 case 6: a 131-byte key, hashed first. */
        static char key[132];memset(key,0xaa,131);
        static const char msg[]="Test Using Larger Than Block-Size Key - Hash Key First";
        hash(SS_CE_SHA256,key,msg,sizeof msg-1,32,"60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
    }
    aes(SS_CE_ECB,"000102030405060708090a0b0c0d0e0f",NULL,"00112233445566778899aabbccddeeff","69c4e0d86a7b0430d8cdb78070b4c55a");
    aes(SS_CE_ECB,"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",NULL,
        "00112233445566778899aabbccddeeff","8ea2b7ca516745bfeafc49904b496089");
    aes(SS_CE_CBC,"2b7e151628aed2a6abf7158809cf4f3c","000102030405060708090a0b0c0d0e0f",
        "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51",
        "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2");
    aes(SS_CE_CTR,"2b7e151628aed2a6abf7158809cf4f3c","f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",
        "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51",
        "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff");
    {   /* AES-256-CBC over 4096 bytes (four engine tasks): the ciphertext's SHA-256, then the decryption in place. */
        uint8_t k[32],v[16],d[32];
        hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",k);
        hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",v);
        const uint64_t t=ss_counter_ticks();
        int s=ss_ce_cipher(SS_CE_CBC,0,k,32,v,plain,cipher,sizeof cipher);
        if(s==1)s=ss_ce_hash(SS_CE_SHA256,NULL,0,cipher,sizeof cipher,d,32);
        hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff",v);
        if(s==1)s=ss_ce_cipher(SS_CE_CBC,1,k,32,v,cipher,cipher,sizeof cipher);
        if(s==1&&memcmp(cipher,plain,sizeof plain))s=0;
        record(s,d,"c21dfebc3b45a0b9c681ae4b2ef1ef2d9c18191cfe98aa07c4115529a095de7e",t);
    }
    ss_finish(&report,sizeof(report));
}
