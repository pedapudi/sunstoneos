/* The large-region-test application's control flow and result layout (apps/large-region-test/main.c, its read_input and
 * large_region_main): the file read, the memory acquisition and the SD owner's counters are modeled. This does not
 * measure native throughput.
 * Scenarios: 0 the read and the idle second; 1 the same with every wait returning early (the idle second must still be
 * whole); 2 the owner wakes during the idle second; 3 an interrupt recheck; 4 a read fails; 5 the owner's counters are
 * unavailable (a bench boot); 7 the file is absent; 8 the file is larger than the memory. 6 was a stop during the idle
 * second, which the application no longer polls (the OS's stop parks it). */
#include "../apps/large-region-test/sd-read.h"
#include "fat32_ro.h"
#include "sunstone_app.h"
#include "sunstone_storage.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
typedef void *TaskHandle_t;
typedef uint64_t StackType_t,UBaseType_t;
typedef uint64_t StaticTask_t;
#define pdTRUE 1
#define portMAX_DELAY UINT64_MAX
#define MIB (UINT64_C(1) << 20)
#define INPUT "/input/read-test"
#define MEMORY_BYTES (UINT64_C(1) << 30)
#define READ_BYTES (8u << 20)
#define FILE_BYTES (UINT64_C(512) << 20)
#define CONTROL_PASSES 10u
#define CONTROL_BYTES (UINT64_C(40)<<20)
#define FULL_PASSES 3u
#define SWITCH_ROUNDS 20000u
#define TAG_DONE UINT64_C(0x4c52544f4e45)
#define TAG_NOT_READY UINT64_C(0x4c52544e4f54)
enum { STATE_READ = 2, STATE_FAILED = 3 };
#define BASE ((void *)0x80000000)
static unsigned scenario,stats_calls,waits,rounds,reads,file_reads,terminal,open_files;
static uint64_t clock_us,file_at;
static uint8_t memory[16u << 20];
static unsigned requests, position;
static int physical(void) {return scenario >= 9;}
static jmp_buf ending;
static const char *destination;
static StaticTask_t peer_state;
static StackType_t peer_stack[512];
static TaskHandle_t main_handle,peer_handle;
static void peer(void *p){(void)p;assert(0);}
static TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
static TaskHandle_t xTaskCreateStaticAffinitySet(void (*f)(void *),const char *name,unsigned words,void *arg,unsigned priority,StackType_t *stack,StaticTask_t *state,UBaseType_t affinity)
{assert(f==peer&&name&&words==512&&!arg&&priority==3&&stack==peer_stack&&state==&peer_state&&affinity==64);return (void *)2;}
static void vTaskSetApplicationTaskTag(TaskHandle_t task,void *tag){assert(task==peer_handle&&!tag);}
static void vTaskDelay(uint64_t ticks){(void)ticks;assert(0);}
static uint64_t round_trips(void){++rounds;clock_us+=10;return 240;}
/* A full pass folds to the file's fold (the memory past the file is zero, tools/region_test_file.py EXPECTED_FOLD); a control
 * pass to any value, which the ten passes cancel. */
static uint64_t bw_read(const uint64_t *base,size_t bytes)
{
    assert(base==BASE&&(bytes==CONTROL_BYTES||bytes==MEMORY_BYTES));++reads;clock_us+=10;
    return bytes==MEMORY_BYTES?UINT64_C(0xdb08bd2169fa9ae6):UINT64_C(0x5a5a);
}
int ss_clock_ready(void){return 1;}
void ss_progress(void){}
uint64_t ss_counter_ticks(void){return clock_us*24;}
unsigned ss_main_core(void){return 6;}
void ss_large_attach(void *task){assert(task==peer_handle);}
int ss_memory_acquire(uint64_t bytes,unsigned flags,void **base)
{
    if (physical()) {
        assert(bytes == sizeof memory);
        *base = memory;
        return SS_MEMORY_OK;
    }
    assert(bytes==MEMORY_BYTES&&flags==(SS_MEMORY_READ|SS_MEMORY_WRITE|SS_MEMORY_CPU_ONLY));*base=BASE;return SS_MEMORY_OK;}
int ss_file_stat(const char *path,uint64_t *size,int *directory)
{
    if (!strcmp(path, SD_READ_INPUT)) {
        if (!physical()) return -2;
        *size = 32 + (8u << 20);
        return 0;
    }
    assert(!strcmp(path,INPUT));
    if(scenario==7)return -2;
    *size=scenario==8?MEMORY_BYTES+1:FILE_BYTES;*directory=0;return 0;
}
int ss_file_open(const char *path,unsigned flags){assert(!strcmp(path,physical()?SD_READ_INPUT:INPUT)&&flags==SS_FILE_READ&&!open_files);++open_files;return 3;}
int ss_file_close(int fd){assert(fd==3&&open_files==1);--open_files;return 0;}
/* The model writes nothing to the memory: it checks that the reads cover the file in order, within the memory. */
long ss_file_read(int fd,uint64_t offset,void *data,size_t bytes)
{
    if (physical()) {
        assert(fd == 3 && offset == file_at);
        if (!offset) assert(bytes == 32);
        else assert(data == memory + (offset - 32) && bytes == 32 + (8u << 20) - offset);
        if (bytes > (1u << 20)) bytes = 1u << 20;
        assert(fread(data, 1, bytes, stdin) == bytes);
        file_at += bytes;
        return (long)bytes;
    }
    assert(fd==3&&offset==file_at&&data==(uint8_t *)BASE+offset&&bytes&&bytes<=READ_BYTES&&offset+bytes<=FILE_BYTES);
    if(scenario==4&&++file_reads==3)return -5;
    file_at+=bytes;clock_us+=8000;return (long)bytes;
}
/* A wait ends at its time; in scenario 1 halfway, as a wake may end it early. */
void ss_wait_until(uint64_t until_us)
{
    ++waits;
    assert(until_us>clock_us);
    clock_us=scenario==1?clock_us+(until_us-clock_us+1)/2:until_us;
}
int ss_storage_owner_stats(struct ss_storage_owner_stats *out)
{
    ++stats_calls;
    if(scenario==5)return 0;
    *out=(struct ss_storage_owner_stats){.elapsed_us=clock_us+24386000,.asleep_us=clock_us+23000000,
        .wakes=4200,.irq_cores=1,.owner_cores=1,.caller_cores=1,.irq_entries={4098},.irq_recheck=scenario==3};
    out->irq_entries[0] += requests;
    if(scenario==2&&stats_calls>1)++out->wakes;
    return 1;
}
int ss_storage_mode(uint64_t out[5])
{
    const uint64_t flags = UINT64_C(1) | (3u << 4) | (1u << 8) | (1u << 12);
    const uint64_t tuning = UINT64_C(47) | (30u << 8) | (34u << 16) | (31u << 24) |
                            (UINT64_C(30) << 48) | (UINT64_C(34) << 56) | (UINT64_C(1) << 63);
    const uint64_t mode[5] = {flags, 200000000, tuning, 0, 0};
    memcpy(out, mode, sizeof mode);
    if (scenario == 13 && requests) out[0] |= UINT64_C(1) << 40;
    return 1;
}
int ss_storage_diagnostic(uint64_t out[4]) {memset(out, 0, 32); return 1;}

static int read_card(void *unused, uint64_t sector, uint32_t count, uint8_t *out)
{
    assert(!unused && sector == 2048 + position);
    unsigned limit = requests < 9 || requests >= 13 ? 2040 : 8192;
    assert(count == (limit < 16384 - position ? limit : 16384 - position));
    ++requests;
    if (scenario == 14) return 0;
    for (unsigned i = 0; i < count; ++i)
        memset(out + i * 512, (position + i) & 255, 512);
    if (scenario == 12 && requests == 11) out[count * 512 - 1] ^= 1;
    clock_us += 100 + count * 6;
    position = (position + count) % 16384;
    return 1;
}

int ss_card_open_read_only(struct fat32_device *card, uint32_t cid[4], uint32_t minimum, uint32_t *limit)
{
    assert(!open_files && file_at == 32 + (8u << 20));
    assert(minimum == 8192);
    *limit = scenario == 11 ? 2040 : 8192;
    if (*limit < minimum) return 0;
    *card = (struct fat32_device){.sectors=32768, .read=read_card};
    const uint32_t actual[] = {0x01020304, 0x05060708, 0x090a0b0c, 0x0d0e0f10};
    memcpy(cid, actual, sizeof actual);
    if (scenario == 10) ++cid[0];
    if (scenario == 15) ++card->sectors;
    return 1;
}

_Noreturn void ss_fail(uint32_t code){terminal=code;longjmp(ending,1);}
_Noreturn void ss_finish(const void *payload,size_t size)
{
    assert(size==512);
    FILE *file=fopen(destination,"wb");assert(file);assert(fwrite(payload,1,size,file)==size);assert(!fclose(file));
    terminal=1;longjmp(ending,1);
}
#include "event-sd-app-production.h"
int main(int argc,char **argv)
{
    assert(argc==3);scenario=(unsigned)atoi(argv[1]);destination=argv[2];
    if(!setjmp(ending))large_region_main();
    assert(!open_files);
    if(scenario==5)assert(terminal==0x1e02);
    else assert(terminal==1);
    if (physical()) {
        const unsigned expected[] = {22, 0, 0, 11, 1, 1, 0, 0};
        assert(requests == expected[scenario - 9]);
        return 0;
    }
    const int read=scenario!=4&&scenario<7;
    assert(read?file_at==FILE_BYTES&&rounds==3&&reads==13:reads==0);
    if(read&&scenario!=5)assert(clock_us>=1000000&&stats_calls==2&&waits>=1);
    puts("PASS region read, result and precise idle observation");
}
