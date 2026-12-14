/* The radio profile the OS image builds from /sunstone/firmware/radio-profile.bin (apps/os/radio_profile.c), on the
 * host: the unit is included unchanged and the boot record is modeled. */
#include "../apps/os/radio_profile.c"
#include <assert.h>
#include <stdio.h>

static struct os_boot record={.boot_source=A733_BOOT_SOURCE_BENCH,.epoch=0x1101,.generation=0x2202,.ready=1};
const struct os_boot *os_boot(void){return &record;}

/* A version-8 upload whose network fields agree with the stage it runs to. */
static struct board_radio_profile upload(unsigned stage)
{
    struct board_radio_profile p;
    memset(&p,0x5a,sizeof(p));
    p.magic=BOARD_RADIO_PROFILE_MAGIC;p.version=BOARD_RADIO_PROFILE_SCAN_SUPERVISED_VERSION;p.bytes=sizeof(p);
    p.tcp_mode=0;
    p.network_reserved[0]=(uint8_t)stage;
    p.network_reserved[1]=(uint8_t)(board_radio_stage_associates(stage)?1:0);
    p.network_reserved[2]=0;
    p.network_dhcp=(uint8_t)(board_radio_stage_addresses(stage)?1:0);
    p.address_timeout_ticks=p.lease_cap_ticks=p.network_dhcp?1000u:0u;
    return p;
}
int main(void)
{
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    const uint64_t now=5000000;
    for(unsigned stage=BOARD_RADIO_STAGE_FIRMWARE;stage<=BOARD_RADIO_STAGE_SERVE;++stage){
        if(stage==4)continue;
        struct board_radio_profile raw=upload(stage),out;
        assert(board_radio_profile_network_valid(&raw));
        /* Words that name this board and this boot come from the board file and the boot record, whatever the file
         * holds; a file's nonzero record words are kept. */
        assert(os_radio_profile_runtime(&out,&raw,now));
        assert(out.version==BOARD_RADIO_PROFILE_SCAN_VERSION&&out.network_reserved[0]==stage);
        assert(out.platform.owner==OS_RADIO_PLATFORM_OWNER&&out.session_owner==OS_RADIO_SESSION_OWNER);
        assert(out.platform.owner!=A733_BOARD_THERMAL_OWNER&&out.platform.owner!=A733_BOARD_AUDIO_OWNER);
        assert(out.platform.handoff==record.generation&&out.ce.handoff==record.generation);
        assert(out.platform.topology.identity==A733_BOARD_TOPOLOGY);
        assert(!memcmp(out.platform.fabric,fabric,sizeof(fabric))&&!memcmp(out.platform.fabric_hz,fabric_hz,sizeof(fabric_hz)));
        assert(!memcmp(out.ce.fabric,fabric,sizeof(fabric))&&!memcmp(out.ce.fabric_hz,fabric_hz,sizeof(fabric_hz)));
        assert(out.platform_authority==raw.platform_authority);
        assert(!memcmp(out.platform_evidence,raw.platform_evidence,sizeof(raw.platform_evidence)));
        /* The OS runs until stopped: the radio, the station's startup and traffic (apps/os/board-radio.c traffic_bound) and
         * the client have no end; the firmware bootstrap keeps its configured 120 s from the build. */
        assert(out.bootstrap_deadline_us==now+120000000u&&out.platform.deadline_us==now+120000000u&&
               out.ce.deadline_us==now+120000000u);
        assert(out.platform.lifetime_deadline_us==OS_NO_DEADLINE_US&&out.client_deadline_us==OS_NO_DEADLINE_US&&
               out.startup_deadline_us==OS_NO_DEADLINE_US);
    }
    /* A file without record words takes this boot's generation for both. */
    struct board_radio_profile raw=upload(BOARD_RADIO_STAGE_FIRMWARE),out;
    raw.platform_authority=0;memset(raw.platform_evidence,0,sizeof(raw.platform_evidence));
    assert(os_radio_profile_runtime(&out,&raw,now));
    assert(out.platform_authority==record.generation&&!memcmp(out.platform_evidence,&record.generation,sizeof(record.generation)));
    for(unsigned i=sizeof(record.generation);i<sizeof(out.platform_evidence);++i)assert(!out.platform_evidence[i]);
    /* What the radio code cannot run with is refused: another layout, a stage and network fields that disagree, the
     * file read into its own output, and a time so late that the bootstrap bound would wrap. */
    struct board_radio_profile bad;
    bad=upload(BOARD_RADIO_STAGE_FIRMWARE);bad.magic^=1;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_FIRMWARE);bad.version=BOARD_RADIO_PROFILE_SCAN_VERSION;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_FIRMWARE);bad.bytes-=8;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_ASSOCIATE);bad.network_reserved[1]=0;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_FIRMWARE);bad.network_reserved[0]=4;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_ADDRESS);bad.network_dhcp=0;assert(!os_radio_profile_runtime(&out,&bad,now));
    bad=upload(BOARD_RADIO_STAGE_FIRMWARE);bad.tcp_mode=1;assert(!os_radio_profile_runtime(&out,&bad,now));
    raw=upload(BOARD_RADIO_STAGE_FIRMWARE);assert(!os_radio_profile_runtime(&raw,&raw,now));
    assert(!os_radio_profile_runtime(&out,&raw,OS_NO_DEADLINE_US-120000000u+1));
    assert(os_radio_profile_runtime(&out,&raw,OS_NO_DEADLINE_US-120000000u));
    puts("PASS OS radio profile: board and boot words written over the file's, record words kept or taken from the boot, "
         "no end for the radio and its client, a 120 s bootstrap, and the refused layouts and network fields");
    return 0;
}
