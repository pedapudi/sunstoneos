/* A sparse in-memory FAT32 partition. No fixture file or diagnostic contains credential bytes. */
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "app_large.h"

static volatile uint8_t buffer[256];
#define SS_WIFI_CREDENTIAL_BASE buffer
#include "../apps/os/wifi_credential.c"

enum { DATA = 514, SECTORS = DATA + 65525 };
static size_t allocation;
static unsigned data_reads;
static int fail_data;
void deadline_host_enter(void) {}
void deadline_host_exit(void) {}
void *sunstone_net_memory(size_t bytes)
{
    assert(!allocation);
    allocation = bytes;
    return calloc(1, bytes);
}
void sunstone_net_memory_release(void *p)
{
    for (size_t i = 0; i < allocation; ++i) assert(((uint8_t *)p)[i] == 0);
    free(p);
    allocation = 0;
}
static void put32(uint8_t *p, uint32_t x)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(x >> (8*i));
}
static void entry(uint8_t *p, const char *name, unsigned cluster, unsigned size)
{
    memset(p, ' ', 11);
    memcpy(p, name, strlen(name));
    p[11] = size ? 0x20 : FAT32_ATTR_DIRECTORY;
    p[26] = cluster;
    put32(p + 28, size);
}
static int dirty_volume;
static int read_sector(void *ctx, uint64_t sector, uint32_t count, uint8_t *out)
{
    (void)ctx;
    assert(count == 1);
    memset(out, 0, 512);
    if (!sector) {
        out[510] = 0x55; out[511] = 0xaa; out[12] = 2; out[13] = 1; out[14] = 2; out[16] = 1;
        put32(out+32, SECTORS); put32(out+36, 512); put32(out+44, 2);
    } else if (sector == 2) {
        for (int i = 1; i <= 10; ++i) put32(out+i*4, 0x0fffffff);
        if (dirty_volume) put32(out+4, 0x07ffffff);
    } else if (sector == DATA) entry(out, "SUNSTONE", 3, 0);
    else if (sector == DATA+1) entry(out, "WIFI", 4, 0);
    else if (sector == DATA+2) {
        entry(out, "Z", 5, 260); entry(out+32, "Y", 6, 260); entry(out+64, "A", 7, 260);
        entry(out+96, "BAD", 8, 260); entry(out+128, "SHORT", 9, 256);
    } else if (sector >= DATA+3 && sector <= DATA+6) {
        unsigned id = sector - DATA;
        ++data_reads;
        if (fail_data && id == 4) return 0;
        memcpy(out,"SSWIFIC1",8); out[8]=1; out[16]=1; out[20]=1;
        out[32] = (uint8_t)id; out[64] = (uint8_t)(id * 2);
        put32(out+256,id == 3 ? INT32_MIN : INT32_MAX);
        if (id == 6) out[255] = 1;
    } else abort();
    return 1;
}
static int complete(void *ctx) { (void)ctx; return 1; }
int main(void)
{
    uint8_t dma[512];
    struct os_large_device sd = {.buffers=dma, .async={NULL,read_sector,complete}};
    buffer[0] = 1;
    assert(!os_wifi_card_begin());  /* corrupt uploaded record is never replaced */
    memcpy((void *)buffer,"SSWIFIC1",8); buffer[8]=1; buffer[16]=1; buffer[20]=1;
    assert(!os_wifi_card_begin() && !data_reads); /* valid upload also wins */
    memset((void *)buffer,0,sizeof buffer);
    struct fat32_device d = { NULL, read_sector, SECTORS };
    struct fat32 v;
    dirty_volume=1;
    assert(fat32_mount(&v, &d, 0, SECTORS) == FAT32_BAD_BOOT);
    dirty_volume=0;
    assert(fat32_mount(&v, &d, 0, SECTORS) == FAT32_OK);
    fail_data=1;
    assert(os_wifi_card_begin()); os_wifi_card_load(&v,&sd);
    assert(os_wifi_card_active() && !allocation && os_wifi_credential_empty());
    os_wifi_card_release(); fail_data=0;

    assert(os_wifi_card_begin() && os_wifi_card_loading());
    os_wifi_card_load(&v,&sd);
    assert(os_wifi_card_active() && !os_wifi_card_loading());
    for (size_t i=0; i<sizeof dma; ++i) assert(!dma[i]);
    int rank=0;
    for (uint8_t id=3; id<=5; ++id) {
        int idx=os_wifi_card_match(&id,1,&rank);
        assert(idx>=0 && rank>0 && os_wifi_card_select(idx));
        const uint8_t *s,*k,*p; size_t n,pn;
        assert(!ss_wifi_credential(&s,&n,&k,&p,&pn) && n==1 && s[0]==id && k[0]==2*id);
        assert(os_wifi_card_match(&id,1,&rank)==idx && rank==0);
    }
    uint8_t id=3;
    assert(os_wifi_card_match(&id,1,&rank)>=0 && rank<0); /* higher-priority winner survives a later scan result */
    id=6; assert(os_wifi_card_match(&id,1,&rank)<0); /* invalid file never selected */
    uint8_t replacement[OS_WIFI_CARD_BYTES] = {0};
    memcpy(replacement, (const void *)buffer, sizeof buffer);
    put32(replacement + sizeof buffer, 0);
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="a", .record=replacement}));
    assert(!os_wifi_card_update(&(struct os_wifi_update){.name="A"}));
    assert(os_wifi_credential_empty());
    id=5; assert(os_wifi_card_match(&id,1,&rank)<0);
    os_wifi_credential_wipe();
    assert(!os_wifi_card_select(0)); /* fault handler can stop use before the owner gets CPU time */
    os_wifi_card_release();
    assert(!allocation && !os_wifi_card_begin() && !os_wifi_card_select(0));
    for (size_t i=0; i<sizeof buffer; ++i) assert(!buffer[i]);
    return 0;
}
