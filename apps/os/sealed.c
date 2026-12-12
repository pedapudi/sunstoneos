/* EL3 authenticates and copies the staged session into the image's read-only
 * data block. Flush the Secure alias before writing and after publication.
 * Each core flushes the Nonsecure alias before enabling EL1 translation. */
#include "session.h"
#include "boot.h"
#include "a733_cpu_coherence.h"
#include "a733_storage_digest.h"
#include "sealed-lifetime.h"
#include <string.h>
#ifndef __aarch64__
/* Host fixtures supply the cache-maintenance boundary. */
int a733_cpu_coherence_flush(uint64_t,uint64_t,uint64_t);
#endif
/* The lifetime word has an alias for code that may read it without the session. */
struct os_sealed {
    uint64_t bytes;
    unsigned ready,lifetime;
} os_sealed __attribute__((section(".bss.os_sealed"),aligned(64)));
#define sealed os_sealed
_Static_assert(offsetof(struct os_sealed,bytes)==0,"EL1 entry reads the sealed byte count");
_Static_assert(offsetof(struct os_sealed,lifetime)==OS_SEALED_LIFETIME_OFFSET,"breadcrumb lifetime offset");
_Static_assert(A733_LIFETIME_RETURN==OS_LIFETIME_RETURN_WORD,"the vectors' returning lifetime value");
#define STRING_(x) #x
#define STRING(x) STRING_(x)
__asm__(".globl os_crumb_lifetime\n.set os_crumb_lifetime, os_sealed+" STRING(OS_SEALED_LIFETIME_OFFSET)
        "\n.size os_crumb_lifetime,4");

extern uint8_t __os_sealed_payload[],__os_sealed_end[];
/* The staging reservation and the linked read-only block both have to fit. */
size_t os_session_storage_bytes(void)
{
    size_t capacity=(uintptr_t)__os_sealed_end-(uintptr_t)__os_sealed_payload;
    return capacity<A733_BOARD_SESSION_STAGING_BYTES?capacity:A733_BOARD_SESSION_STAGING_BYTES;
}
/* The monitor clears this word before admission. */
static unsigned attempted __attribute__((section(".bss.a733_smp_monitor")));
int board_session_prepare(const struct a733_smp_contract *c)
{
    if(attempted)return 0;
    attempted=1;
    if(!c||c->reserved[0]!=A733_BOARD_SESSION_ADDRESS||
       c->reserved[1]<sizeof(struct a733_board_session)||
       c->reserved[1]>os_session_storage_bytes())return 0;
    const size_t bytes=c->reserved[1];
    const size_t span=(uintptr_t)__os_sealed_payload-(uintptr_t)&sealed+bytes;
    if(a733_cpu_coherence_flush((uintptr_t)&sealed,span,c->startup_deadline)!=1)return 0;
    /* DRAM retains old boot data. Clear the private metadata before publishing the new copy. */
    *(volatile unsigned *)&sealed.ready=0;
    *(volatile unsigned *)&sealed.lifetime=0;
    *(volatile uint64_t *)&sealed.bytes=0;
    const volatile uint8_t *source=(const void *)A733_BOARD_SESSION_ADDRESS;
    for(size_t i=0;i<bytes;++i)__os_sealed_payload[i]=source[i];
    uint8_t hash[32];storage_digest_bytes(__os_sealed_payload,bytes,hash);
    const struct a733_board_session *s=(const void *)__os_sealed_payload;
    if(memcmp(hash,&c->reserved[2],32)||!a733_board_session_valid(s,a733_smp_counter())||
       s->epoch!=c->epoch||s->generation!=c->generation||s->lease!=c->lease||
       memcmp(s->image,c->build_id,32)||!a733_smp_lifetime)return 0;
    *(volatile uint64_t *)&sealed.bytes=bytes;
    *(volatile unsigned *)&sealed.lifetime=a733_smp_lifetime;
#ifdef __aarch64__
    __asm__ volatile("dsb sy":::"memory");
#endif
    *(volatile unsigned *)&sealed.ready=1;
    if(a733_cpu_coherence_flush((uintptr_t)&sealed,span,c->startup_deadline)==1)return 1;
    *(volatile unsigned *)&sealed.ready=0;return 0;
}
const struct a733_board_session *board_session_snapshot(void)
{return sealed.ready?(const void *)__os_sealed_payload:NULL;}
const void *board_session_sealed(void)
{return sealed.ready?__os_sealed_payload:NULL;}
size_t os_session_sealed_bytes(void)
{return sealed.ready?sealed.bytes:0;}
unsigned board_session_lifetime(void)
{return sealed.ready?sealed.lifetime:0;}
