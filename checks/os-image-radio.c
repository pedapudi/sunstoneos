/* The integrated OS image's radio entry (apps/os/radio.c) and its radio
 * profile bounds in each lifetime (apps/os/radio_profile.c, with the
 * supervised bounds of apps/board/radio_profile.c), against a modeled sealed
 * session, radio profile span and translation. The sources run unchanged;
 * the runner (checks/os-image-radio.py) executes them under unicorn. Each
 * failed expectation stops with its own code. */
#include "../apps/os/radio.c"
#include "../apps/os/radio_profile.c"
#include "../apps/os/radio_profile_supervised.c"
/* The admitted lifetime of the modeled session (enum a733_lifetime). */
static unsigned model_lifetime=A733_LIFETIME_RESIDENT;
unsigned board_session_lifetime(void){return model_lifetime;}
/* A returning session's return cutoff (apps/os/cpu-return.c), in counter ticks. */
static uint64_t return_cutoff_ticks;
uint64_t os_cpu_return_cutoff(void){return return_cutoff_ticks;}
/* This fixture covers admission and startup, without running a return. */
int os_quiesce_register(struct os_quiesce *q){(void)q;return 1;}
int os_quiesce_requested(const struct os_quiesce *q){(void)q;return 0;}
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q){(void)q;return OS_QUIESCE_PENDING;}
void os_quiesce_complete(struct os_quiesce *q){(void)q;}
int os_quiesce_fault(struct os_quiesce *q,uint32_t site,uint32_t value,const void *caller)
{(void)q;(void)site;(void)value;(void)caller;return 0;}
void board_fail_at(uint32_t site,uint32_t value,const void *caller){(void)site;(void)value;(void)caller;}
BaseType_t xTaskGenericNotify(TaskHandle_t task,UBaseType_t index,uint32_t value,eNotifyAction action,uint32_t *previous)
{(void)task;(void)index;(void)value;(void)action;(void)previous;return pdPASS;}
int board_radio_shutdown(struct board_radio *r,uint64_t deadline){(void)r;(void)deadline;return 0;}
uint64_t a733_smp_counter(void){return 0;}
void os_wifi_credential_poll(void){}
int os_wifi_credential_wiped(void){return 1;}
struct board_application board;
volatile unsigned os_check_result;
static struct os_session session;
static unsigned attributes=0xff;
/* The sealed session header's device grant (apps/os/session.c): the radio device, the Wi-Fi station, by default. */
static uint32_t devices=SS_DEVICE_RADIO;
uint32_t os_session_devices(void){return devices;}
#define PROFILE ((struct board_radio_profile *)(uintptr_t)UINT64_C(0x43000000))
const struct os_session *os_session_admitted(void){return &session;}
int aarch64_device_translate(uintptr_t address,int write,struct aarch64_translation *t)
{
    if(write||address<UINT64_C(0x43000000)||address>=UINT64_C(0x43100000))return 0;
    *t=(struct aarch64_translation){address,attributes,3};return 1;
}
static void check(int ok,unsigned code){if(!ok){os_check_result=code;__asm__ volatile("brk #0");for(;;){}}}
/* A profile with distinct radio and crypto engine owners, sealed into the session. */
static void nominal(void)
{
    memset(&session,0,sizeof(session));memset(PROFILE,0,sizeof(*PROFILE));
    PROFILE->magic=BOARD_RADIO_PROFILE_MAGIC;PROFILE->version=BOARD_RADIO_PROFILE_SCAN_SUPERVISED_VERSION;
    PROFILE->bytes=sizeof(*PROFILE);PROFILE->platform.owner=31;PROFILE->ce.owner=32;
    session.board.workload=1;session.board.generation=9;session.granted=OS_GRANT_RADIO;
    session.board.radio_profile_address=UINT64_C(0x43000000);session.board.radio_profile_bytes=sizeof(*PROFILE);
    session.thermal_owner=15;session.audio.dma.owner=17;
    storage_digest_bytes(PROFILE,sizeof(*PROFILE),session.board.radio_profile_digest);
    attributes=0xff;devices=SS_DEVICE_RADIO;
}
static void reseal(void){storage_digest_bytes(PROFILE,sizeof(*PROFILE),session.board.radio_profile_digest);}
void os_check_run(void)
{
    struct a733_pin_handoff pins;memset(&pins,0,sizeof(pins));
    nominal();check(os_radio_pins(&pins)==1,10);
    check(!os_radio_pins(NULL),11);
    /* The authenticated profile, not a changed one, names the owners. */
    nominal();PROFILE->ce.owner=33;check(!os_radio_pins(&pins),12);
    nominal();PROFILE->platform.owner=session.thermal_owner;reseal();check(!os_radio_pins(&pins),13);
    nominal();PROFILE->ce.owner=session.thermal_owner;reseal();check(!os_radio_pins(&pins),14);
    /* With the I2S service granted, its DMA owner is refused too; without the grant its record is not read. */
    nominal();PROFILE->platform.owner=session.audio.dma.owner;reseal();check(os_radio_pins(&pins)==1,39);
    nominal();session.granted|=OS_GRANT_AUDIO;PROFILE->platform.owner=session.audio.dma.owner;reseal();
    check(!os_radio_pins(&pins),15);
    nominal();session.granted|=OS_GRANT_AUDIO;PROFILE->ce.owner=session.audio.dma.owner;reseal();
    check(!os_radio_pins(&pins),16);
    nominal();session.board.workload=4;check(!os_radio_pins(&pins),17);
    /* The bluetooth device without the radio device: the radio owner serves the controller and the station stays off,
     * so the radio runs to the firmware stage whatever stage the profile names; with the radio device it runs to the
     * profile's stage. */
    for(unsigned stage=0;stage<=BOARD_RADIO_STAGE_SERVE;++stage){
        nominal();devices=SS_DEVICE_BLUETOOTH;PROFILE->network_reserved[0]=(uint8_t)stage;reseal();
        check(os_radio_pins(&pins)==1&&!board_radio_station()&&board_radio_stage(os_radio_profile())==BOARD_RADIO_STAGE_FIRMWARE,40);
        devices=SS_DEVICE_RADIO|SS_DEVICE_BLUETOOTH;
        check(os_radio_pins(&pins)==1&&board_radio_station()&&board_radio_stage(os_radio_profile())==stage,41);
    }
    nominal();session.board.radio_profile_bytes=sizeof(*PROFILE)-8;check(!os_radio_pins(&pins),18);
    nominal();session.board.radio_profile_address=UINT64_C(0x43001000);check(!os_radio_pins(&pins),19);
    /* An uncached or otherwise different mapping of the profile is refused. */
    nominal();attributes=0x44;check(!os_radio_pins(&pins),20);
    /* Start requires main.c's radio owner and network client. */
    nominal();check(!os_radio_start(),21);
    board.handles[5]=(TaskHandle_t)&board.tasks[5];check(!os_radio_start(),22);
    board.handles[6]=(TaskHandle_t)&board.tasks[6];check(os_radio_start()==1,23);
    session.board.workload=0;check(!os_radio_start(),24);
    /* A session that does not grant the radio: no pin is authorized, no profile byte is read (a changed profile and an
     * unreadable translation do not matter) and the start entry has nothing to do. */
    for(unsigned w=1;w<=3;w+=2){   /* both radio workloads (1 and 3) */
        nominal();session.board.workload=w;session.granted=0;attributes=0x44;PROFILE->ce.owner=33;
        check(os_radio_pins(&pins)==1&&!pins.authorized[A733_PIN_B]&&os_radio_start()==1,25);
    }
    /* Resident bounds: a fixed bootstrap offset from the session start, and the session's unbounded lifetime for the
     * radio, its station (the startup deadline) and the client. */
    static struct board_radio_profile out;uint8_t digest[32],expected[32];
    struct a733_board_session *b=&session.board;
    nominal();b->session_start_ticks=24*UINT64_C(5000000);b->deadline_us=UINT64_MAX/24;
    check(board_radio_profile_runtime(&out,PROFILE,b,digest)==1,30);
    check(out.version==BOARD_RADIO_PROFILE_SCAN_VERSION&&out.platform.handoff==9&&out.ce.handoff==9,31);
    check(out.bootstrap_deadline_us==5000000+OS_RADIO_BOOTSTRAP_US&&out.platform.deadline_us==out.bootstrap_deadline_us&&
        out.ce.deadline_us==out.bootstrap_deadline_us&&out.startup_deadline_us==out.platform.lifetime_deadline_us,32);
    check(out.platform.lifetime_deadline_us==UINT64_MAX/24-10000&&out.client_deadline_us==out.platform.lifetime_deadline_us,33);
    storage_digest_bytes(&out,sizeof(out),expected);check(!memcmp(digest,expected,32),34);
    /* A 60-second session, a profile that already carries a deadline and a
     * changed profile are refused. */
    b->deadline_us=5000000+60000000;check(!board_radio_profile_runtime(&out,PROFILE,b,digest),35);
    b->deadline_us=UINT64_MAX/24;PROFILE->client_deadline_us=1;check(!board_radio_profile_runtime(&out,PROFILE,b,digest),36);
    reseal();check(!board_radio_profile_runtime(&out,PROFILE,b,digest),37);
    /* Every version but the supervised scan upload is refused, the full-station versions 3 to 6 among them, and the
     * unsupervised scan version 7 is not an upload. */
    for(unsigned v=3;v<=7;++v){
        nominal();b->deadline_us=UINT64_MAX/24;PROFILE->version=v;
        if(v==BOARD_RADIO_PROFILE_LISTENER_VERSION||v==BOARD_RADIO_PROFILE_LISTENER_SUPERVISED_VERSION){PROFILE->tcp_mode=1;PROFILE->peer_address[0]=10;}
        reseal();check(!board_radio_profile_runtime(&out,PROFILE,b,digest),38);
    }
    /* A supervised session takes the board's bounds: a session that ends its lifetime (60 s in the board prefix) after it
     * starts gets the board's offsets, where they fit before the session's end, and an unbounded session is refused. */
    model_lifetime=A733_LIFETIME_SUPERVISED;
    nominal();b->lifetime_seconds=60;
    const int fits=BOARD_RADIO_STARTUP_US<BOARD_RADIO_SESSION_US(b)-BOARD_RADIO_CLIENT_MARGIN_US;
    b->session_start_ticks=24*UINT64_C(5000000);b->deadline_us=5000000+BOARD_RADIO_SESSION_US(b);
    check(board_radio_profile_runtime(&out,PROFILE,b,digest)==fits,40);
    check(!fits||(out.version==BOARD_RADIO_PROFILE_SCAN_VERSION&&out.bootstrap_deadline_us==5000000+BOARD_RADIO_BOOTSTRAP_US&&
        out.startup_deadline_us==5000000+BOARD_RADIO_STARTUP_US&&
        out.client_deadline_us==b->deadline_us-BOARD_RADIO_CLIENT_MARGIN_US),41);
    b->deadline_us=UINT64_MAX/24;check(!board_radio_profile_runtime(&out,PROFILE,b,digest),42);
    /* The station's traffic (apps/board/radio.c traffic_bound) follows the session where the OS stops the station:
     * a returning session's ends at its return cutoff, a resident session's at the radio's lifetime bound. A supervised
     * session keeps the startup deadline. Station run 1797209369332460136-9bd97cba ended a 600 s returning session's
     * exchange at its startup deadline, 50 s in. */
    model_lifetime=A733_LIFETIME_RETURN;
    nominal();b->lifetime_seconds=600;
    b->session_start_ticks=24*UINT64_C(5000000);b->deadline_us=5000000+BOARD_RADIO_SESSION_US(b);
    check(board_radio_profile_runtime(&out,PROFILE,b,digest),43);
    return_cutoff_ticks=(b->deadline_us-OS_CPU_RETURN_RESERVE_US)*24;
    const uint64_t end=os_radio_traffic_end_us(out.startup_deadline_us,out.platform.lifetime_deadline_us);
    check(end==b->deadline_us-OS_CPU_RETURN_RESERVE_US&&end>out.startup_deadline_us+500000000u,44);
    return_cutoff_ticks=UINT64_MAX;
    check(os_radio_traffic_end_us(out.startup_deadline_us,out.platform.lifetime_deadline_us)==out.platform.lifetime_deadline_us,45);
    model_lifetime=A733_LIFETIME_SUPERVISED;return_cutoff_ticks=0;
    check(os_radio_traffic_end_us(out.startup_deadline_us,out.platform.lifetime_deadline_us)==out.startup_deadline_us,46);
    model_lifetime=A733_LIFETIME_RESIDENT;check(os_radio_traffic_end_us(1,UINT64_MAX/24-10000)==UINT64_MAX/24-10000,47);
    os_check_result=1;
}
