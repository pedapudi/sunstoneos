/* The radio service of the OS image (docs/os-image.md): the AIC8800 module's one owner, for the Wi-Fi station and the
 * Bluetooth controller. It is an optional service. main.c creates the owner and network client tasks at boot, and
 * nothing of the module is touched until the service's first open: a network call or ss_radio_status
 * (os_radio_station_open), or the Bluetooth controller. The service is running once the module's firmware has started,
 * and absent (its open answers -1, "no device") when the files or the module are missing. The owner task then builds the radio here (os_radio_bring_up) from the files under
 * /sunstone/firmware/ on the volume, and stops it again when the OS stops (the quiesce step below). */
#include "os.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "radio-quiesce.h"
#include "board.h"
#include "a733_mapping_check.h"
#include "a733_storage_digest.h"
#include "sunstone_crumb.h"
#include "storage.h"
#include "ssh_files.h"
#include "wifi-card.h"
#include "owner-memory.h"
#include <string.h>
static enum os_quiesce_result radio_quiesce_step(struct os_quiesce *);
static void radio_quiesce_expired(struct os_quiesce *);
static struct os_quiesce radio_quiesce={
    .owner=OS_QUIESCE_RADIO,.order=OS_QUIESCE_DEVICES,.step=radio_quiesce_step,.expired=radio_quiesce_expired,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_RADIO)
};
static unsigned shutdown_started;
/* The Bluetooth controller service (apps/os/bluetooth.c): 1 closed, 0 open, -1 retained. Absent outside the radio station. */
extern int os_bluetooth_closed(void) __attribute__((weak));
/* The radio's construction: NONE until the first open, BUILDING while the owner task reads the files, BUILT once the
 * radio runs, CLOSED when the bring-up failed or a stop came first. Only a BUILT radio has anything to shut down. */
enum { RADIO_NONE, RADIO_BUILDING, RADIO_BUILT, RADIO_CLOSED };
static atomic_uint built;
static enum os_quiesce_result radio_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_DONE)return OS_QUIESCE_DONE;
    /* A radio that was never opened, or whose bring-up failed, holds no hardware: the stop closes it for good. */
    unsigned none=RADIO_NONE;
    if(atomic_compare_exchange_strong_explicit(&built,&none,RADIO_CLOSED,memory_order_acq_rel,memory_order_acquire)||
       none==RADIO_CLOSED){os_quiesce_complete(q);return os_quiesce_result(q);}
    if(board.handles[5])xTaskNotifyGive(board.handles[5]);
    if(board.handles[6])xTaskNotifyGive(board.handles[6]);
    return os_quiesce_result(q);
}
/* The radio has not stopped by the return's bound: its owner task no longer reaches its own deadlines. The record names
 * where the stage stood when the client and the owner last ran (board_radio_trail); code 0x90b. */
extern struct board_radio *os_board_radio(void);
static void radio_quiesce_expired(struct os_quiesce *q)
{(void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x90bu,board_radio_trail(os_board_radio()),SUNSTONE_CRUMB_HERE());}
/* The CPU0 supervisor's call (os_cpu_return_supervise): the radio's stall watch. */
int os_radio_quiesce_requested(void)
{return os_quiesce_requested(&radio_quiesce);}
int os_radio_quiesce_parked(void)
{return os_radio_quiesce_requested()&&os_quiesce_result(&radio_quiesce)!=OS_QUIESCE_PENDING;}
int os_radio_quiesce_fault(uint32_t value,const void *caller)
{return os_quiesce_fault(&radio_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x901u,value,caller);}
static void radio_quiesce_refuse(uint32_t value)
{
    if(!os_radio_quiesce_fault(value,SUNSTONE_CRUMB_HERE()))
        board_fail_at(SUNSTONE_CRUMB_FAIL_BOARD<<12|0x901u,value,SUNSTONE_CRUMB_HERE());
}
static enum board_radio_result radio_terminal_result(struct board_radio *r,enum a733_radio_state result)
{
    enum board_radio_result terminal=board_radio_stop_result(r,result);
    os_radio_scan_step(r,(int)terminal);
    return terminal;
}
/* The owner bypasses ordinary board polling as soon as return is
 * requested. The accepted SDIO transfer drains while Bluetooth closes; only
 * its protocol release authorizes the shared module's physical shutdown. */
/* docs/designs/failure-return-audit.md, "A faulted device service closes before it reports". The failure shutdown
 * that retain() runs on this task is the vendor-order close (docs/designs/radio-vendor-power-sequence.md); a step
 * that fails leaves the platform unclean, and the fault then stays. */
int os_radio_failure_closed(const struct board_radio *r)
{return r->config.scan_only&&a733_radio_platform_clean(&r->platform);}
int os_radio_quiesce_poll(struct board_radio *r,int result)
{
    (void)result;
    if(!os_radio_quiesce_requested())return 0;
    if(os_quiesce_result(&radio_quiesce)!=OS_QUIESCE_PENDING){
        if(os_quiesce_result(&radio_quiesce)==OS_QUIESCE_FAULT)
            (void)radio_terminal_result(r,A733_STATION_FAILED);
        return 2;
    }
    if(!shutdown_started){
        uint64_t deadline=os_stop_deadline_us();
        if(!deadline)return 1;
        if(r->config.scan_only&&atomic_load_explicit(&r->failed,memory_order_acquire)){
            /* A failed station has nothing left to stop. Its failure shutdown continues on this task; once it has
             * read back every step the fault is in the record and the return completes, otherwise it stays FAULT. */
            if(r->platform.aborting&&!r->platform.abort_done){(void)board_radio_external_failure(r);return 1;}
            if(!os_radio_failure_closed(r)){
                radio_quiesce_refuse(r->platform.fail_line?r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu):
                    r->station.fail_line<<16|0x100u|(r->station.fail_stage&0xfeffu));
                (void)radio_terminal_result(r,A733_STATION_FAILED);return 2;
            }
            /* The module is off: the networks read from the volume leave memory with it. */
            os_wifi_card_release();os_quiesce_complete(&radio_quiesce);return 2;
        }
        /* Bluetooth's UART1 closes before the module loses power; a retained port leaves its own fault record. */
        if(os_bluetooth_closed&&!os_bluetooth_closed())return 1;
        if(!a733_radio_stop(&r->station,deadline)){
            radio_quiesce_refuse(0x904u);(void)radio_terminal_result(r,A733_STATION_FAILED);return 2;
        }
        shutdown_started=1;
    }
    enum a733_radio_state stopped=a733_radio_poll(&r->station);
    if(stopped==A733_STATION_FAILED||stopped==A733_STATION_INVALID){
        radio_quiesce_refuse(r->platform.fail_line?r->platform.fail_line<<16|(r->platform.fail_stage&0xffffu):
            r->station.fail_line<<16|0x100u|(r->station.fail_stage&0xfeffu));
        (void)radio_terminal_result(r,stopped);return 2;
    }
    if(stopped==A733_STATION_DOWN){
        if(radio_terminal_result(r,stopped)!=BOARD_RADIO_DOWN){
            radio_quiesce_refuse(0x908u);return 2;
        }
        os_wifi_card_release();os_quiesce_complete(&radio_quiesce);return 2;
    }
    return 1;
}
static unsigned radio_wait_registered[2];
void os_radio_irq(void){board_radio_irq(os_board_radio());}
static int radio_blocked_until(unsigned service,unsigned index,uint64_t until)
{
    if(xTaskGetCurrentTaskHandle()!=board.handles[index]||!board.handles[index])return 0;
    if(!radio_wait_registered[index-5]){
        if(!board_service_deadline_register(service))return 0;
        radio_wait_registered[index-5]=1;
    }
    /* The owner's own bounds are inside until already. */
    return board_service_blocked_wait(service,until,UINT64_MAX);
}
int os_radio_owner_blocked_until(uint64_t until)
{return radio_blocked_until(OS_TASK_RADIO,5,until);}
int os_radio_client_blocked_until(uint64_t until)
{return radio_blocked_until(OS_TASK_NETWORK,6,until);}
/* The CPU0 supervisor samples the upload (board_radio_watch); outside the owner and quiesce code the checks extract. */
void os_radio_watch(void){board_radio_watch(os_board_radio(),a733_smp_counter()/24u);}
/* Capture the radio platform, station and recovery state in the RTC first-failure
 * record before a733_clock_retain() marks the shared clock registry failed. */
void a733_radio_platform_retained_note(const struct a733_radio_platform *p,unsigned line,const void *here)
{
    const struct board_radio *r=os_board_radio();
    if(!r||p!=&r->platform)return;
    const unsigned fail_line=(p->fail_line?p->fail_line:line)&0xfffu;
    const uint32_t aux=(p->stage&0x3fu)|((uint32_t)(r->recover&0xfu)<<6)|
        ((uint32_t)(r->stage&0x7u)<<10)|(p->stop_requested?1u<<13:0u)|
        (p->deadline&&p->last_now>=p->deadline?1u<<14:0u);
    const uint32_t low=r->station.fail_line?
        ((r->station.fail_line&0xfffu)|((uint32_t)(r->station.fail_stage&0xfu)<<12)):
        (((uint32_t)p->host.state&0xfu)|
         (((uint32_t)p->host.prepare_fail&0xfu)<<4)|
         (((uint32_t)p->host.result.error&0xfu)<<8)|
         (0xfu<<12));
    const uint32_t value=low|
        (((uint32_t)r->station.transport.error&0xfu)<<16)|
        (((uint32_t)r->station.wifi.error&0x7u)<<20)|
        (((uint32_t)r->station.wifi.link&0x7u)<<23)|
        ((uint32_t)(p->abort_flags&0x1fu)<<26)|
        (atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)?1u<<31:0u);
    /* In fault order: on 3-3 this note, a knock-on of the SD fault, took the first record from it. */
    os_quiesce_record(&radio_quiesce,p->fault_order,SUNSTONE_CRUMB_FAIL_RADIO<<12|fail_line|aux<<16,value,here);
}
/* The board's own radio tasks are privileged by main.c; the network runs in the radio owner, so the service adds none. */
/* The start entry runs at boot in every image. main.c declares the module's pins (banks G and M) with the board's
 * other pins; nothing here reads the profile or touches the module. */
int os_radio_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_radio_start(void)
{
    if(!board.handles[5]||!board.handles[6])return 0;
    return os_quiesce_register(&radio_quiesce);
}
/* The Wi-Fi station and the Bluetooth controller share the module, and the radio always runs the station to the stage
 * the profile names, whichever client opened the service first: a Bluetooth-first boot keeps Wi-Fi for a later network
 * call, as the board image always did (apps/os/board-radio.c board_radio_station's default). A station with no network
 * configured on the volume scans once and parks (station_configured). A network call or ss_radio_status opens it. */
int os_radio_station_open(void){return os_service_open(OS_SERVICE_RADIO);}
/* The files of the radio, on the volume (the card's FAT32 partition, or the bench volume):
 *   /sunstone/firmware/radio-profile.bin   the 1,872-byte profile (apps/os/radio_profile.c)
 * and the module's four firmware images under their upstream names, in the order of the firmware engine's roles
 * (drivers/net/aic8800_firmware.c), which checks each image's length and SHA-256 against its catalogue before use. */
#define RADIO_PROFILE_FILE "/sunstone/firmware/radio-profile.bin"
static const char *const firmware_file[4]={
    "/sunstone/firmware/fw_adid_8800d80_u02.bin","/sunstone/firmware/fw_patch_8800d80_u02.bin",
    "/sunstone/firmware/fw_patch_table_8800d80_u02.bin","/sunstone/firmware/fmacfw_8800d80_u02.bin"};
static struct board_radio_profile raw_profile,profile;
static uint8_t profile_digest[32];
static void *firmware[4];
static uint64_t firmware_bytes[4];
/* The optional time server file (os_time_server), read with the radio's files; time_bytes is 0 without one. */
#define TIME_SERVER_FILE "/sunstone/time"
static char time_line[32];
static uint64_t time_bytes;
/* The size of a file of the OS's own on the volume; 0 when it is absent or empty. */
static uint64_t file_size(const struct ssh_fs *fs,const char *path)
{
    struct ssh_fs_stat st;
    return !fs->stat(fs->ctx,path,&st)&&!st.directory?st.size:0;
}
/* Read exactly bytes of the file into out. 1 when every byte was read. */
static int file_read(const struct ssh_fs *fs,const char *path,void *out,uint64_t bytes)
{
    const int fd=fs->open(fs->ctx,path,SSH_FS_READ);
    if(fd<0)return 0;
    uint64_t done=0;
    while(done<bytes){
        const long n=fs->read(fs->ctx,fd,done,(uint8_t *)out+done,(size_t)(bytes-done));
        if(n<=0)break;
        done+=(uint64_t)n;
    }
    (void)fs->close(fs->ctx,fd);
    return done==bytes;
}
/* Every file of the bring-up, in one turn of the storage worker. The worker serves its queue in order, and the
 * application reads its own files from the same queue at the same time (mimus loads two models, a megabyte a request),
 * so each request of the bring-up would wait for one of the application's reads, and its twenty or so requests (a stat,
 * an open, a read and a close for each file) would end only with the application's load. One turn waits for at most the
 * read in progress. */
static int read_files(struct ssh_files *files,void *unused)
{
    (void)unused;
    const struct ssh_fs *fs=&files->fs;
    int ok=file_size(fs,RADIO_PROFILE_FILE)==sizeof(raw_profile)&&file_read(fs,RADIO_PROFILE_FILE,&raw_profile,sizeof(raw_profile));
    for(unsigned i=0;ok&&i<4;++i){
        /* Each image in memory of its own from the ledger, which only EL1 maps; the radio keeps it for its lifetime. */
        firmware_bytes[i]=file_size(fs,firmware_file[i]);
        firmware[i]=firmware_bytes[i]?os_owner_memory(firmware_bytes[i],0,OS_MEMORY_CACHED):NULL;
        ok=firmware[i]&&file_read(fs,firmware_file[i],firmware[i],firmware_bytes[i]);
    }
    time_bytes=file_size(fs,TIME_SERVER_FILE);
    if(time_bytes>=sizeof(time_line)||!file_read(fs,TIME_SERVER_FILE,time_line,time_bytes))time_bytes=0;
    return ok;
}
/* The bring-up's one request to the card. It waits for the startup mount and the card's other work, and the supervisor
 * counts the radio's two tasks from the open on: the owner reports for itself and for the network client, which waits
 * for this bring-up. */
static int card(void)
{
    const int result=os_storage_exclusive(read_files,NULL);
    BOARD_PROGRESS(OS_TASK_RADIO);BOARD_PROGRESS(OS_TASK_NETWORK);
    return result==1;
}
/* The firmware images lie where this unit read them (board_radio_startup asks through this). */
int board_radio_firmware_placed(uint64_t address,uint64_t bytes)
{
    for(unsigned i=0;i<4;++i)if(firmware[i]&&address==(uintptr_t)firmware[i]&&bytes==firmware_bytes[i])return 1;
    return 0;
}
static void firmware_release(void)
{
    for(unsigned i=0;i<4;++i){if(firmware[i])(void)os_owner_private_memory_release(firmware[i]);firmware[i]=NULL;firmware_bytes[i]=0;}
}
int os_radio_profile_runtime(struct board_radio_profile *,const struct board_radio_profile *,uint64_t now_us);
/* The time client's declared server, tried after the servers DHCP option 42 lists (network/sntp.h): the optional file
 * /sunstone/time on the volume, one line "a.b.c.d port" (the port may also follow a colon; without one it is 123, the
 * NTP port). 1 with the address, most significant byte first, and the port; 0 without a well-formed file. The radio
 * owner reads it with the radio's files (read_files) and asks for it while it builds the radio. */
int os_time_server(uint8_t address[4],uint16_t *port)
{
    char line[sizeof(time_line)+1]={0};
    if(!time_bytes)return 0;
    memcpy(line,time_line,(size_t)time_bytes);
    const char *p=line;
    unsigned value[5]={0,0,0,0,123};
    for(unsigned field=0;field<5;++field){
        if(field==4){
            if(*p=='\0'||*p=='\r'||*p=='\n')break;
            if(*p!=' '&&*p!=':')return 0;
            while(*p==' '||*p==':')++p;
            value[4]=0;
        }else if(field&&*p++!='.')return 0;
        if(*p<'0'||*p>'9')return 0;
        unsigned v=0;
        while(*p>='0'&&*p<='9'){v=v*10u+(unsigned)(*p++-'0');if(v>65535u)return 0;}
        if(field<4&&v>255u)return 0;
        value[field]=v;
    }
    while(*p=='\r'||*p=='\n'||*p==' ')++p;
    /* A unicast server: not the zero network, multicast or the reserved top class, and a port. */
    if(*p||!value[0]||value[0]>=224u||!value[4])return 0;
    for(unsigned i=0;i<4;++i)address[i]=(uint8_t)value[i];
    *port=(uint16_t)value[4];
    return 1;
}
/* Radio owner task, once the radio service is opened (apps/os/main.c). */
int os_radio_bring_up(struct board_radio *r,TaskHandle_t owner,TaskHandle_t client,atomic_uint *watchdog_state)
{
    unsigned none=RADIO_NONE;
    /* A stop that found the radio unopened closed it; one that runs now leaves nothing to build. */
    if(!atomic_compare_exchange_strong_explicit(&built,&none,RADIO_BUILDING,memory_order_acq_rel,memory_order_acquire))return 0;
    int ok=r&&owner==xTaskGetCurrentTaskHandle()&&client&&watchdog_state&&board_radio_chip_id()&&!os_stop_requested();
    ok=ok&&card()&&os_radio_profile_runtime(&profile,&raw_profile,a733_smp_counter()/24);
    for(unsigned i=0;ok&&i<4;++i){profile.firmware_address[i]=(uintptr_t)firmware[i];profile.firmware_bytes[i]=firmware_bytes[i];}
    if(ok){
        storage_digest_bytes(&profile,sizeof(profile),profile_digest);
        ok=!os_stop_requested()&&board_radio_startup(r,&providers.shared,&providers.ce,&providers,sizeof(providers),&profile,
            profile_digest,board_radio_chip_id(),owner,client,watchdog_state);
    }
    if(!ok){
        firmware_release();
        atomic_store_explicit(&built,RADIO_CLOSED,memory_order_release);
        board_radio_refuse_calls();
        return 0;
    }
    /* The LAN measurement's exchange carries this boot's identity, so a board pairs only with its own peer. */
    r->config.lan_run=os_boot()->epoch;
    atomic_store_explicit(&built,RADIO_BUILT,memory_order_release);
    return 1;
}
/* The profile the radio runs with; NULL until it is built. */
const struct board_radio_profile *os_radio_profile(void)
{return atomic_load_explicit(&built,memory_order_acquire)==RADIO_BUILT?&profile:NULL;}
