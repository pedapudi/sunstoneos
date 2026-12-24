/* Exercise the OS radio owner's status transitions with a modeled Wi-Fi link and IPv4 lease. */
#include "../apps/os/board-radio.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct board_radio radio;
static struct os_wifi_status snapshot;
static uint32_t lease;
static uint64_t clock_us=100;
static unsigned publications,gateway_reads,dns_reads,rate_reads;

void os_wifi_status_publish(const struct os_wifi_status *s){snapshot=*s;++publications;}
void vPortEnterCritical(void){}
void vPortExitCritical(void){}
void *sunstone_net_memory(size_t bytes){return calloc(1,bytes);}
void sunstone_net_memory_release(void *p){free(p);}
static unsigned replacements;
static int refuse;
static uint8_t saved[OS_LAST_JOIN_BYTES];
int os_storage_file_replace_detached(const char *path,const char *temp,const void *data,size_t bytes)
{
    assert(!strcmp(path,OS_LAST_JOIN_PATH)&&!strcmp(temp,OS_LAST_JOIN_TEMP)&&bytes==sizeof saved);
    ++replacements;
    if(refuse)return -1;
    memcpy(saved,data,bytes);
    return 0;
}
uint32_t net_address(const struct net *n){assert(n==radio.station.netdev.net);return lease;}
uint32_t net_gateway(const struct net *n){assert(n==radio.station.netdev.net);++gateway_reads;return 0xc0000201;}
uint32_t net_dns_server(const struct net *n){assert(n==radio.station.netdev.net);++dns_reads;return 0xc0000202;}
void net_stats(const struct net *n,struct net_stats *out){assert(n==radio.station.netdev.net);*out=(struct net_stats){0};}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
uint32_t aic8800_wifi_rate_kbit(uint32_t rate){assert(rate==1u);++rate_reads;return 150000;}

/* The owner encodes the hint for the next boot. The storage stub captures its requests in RAM. */
static void check_join(void)
{
    radio.config.network.network.dhcp=1;
    radio.config.station.wifi.channel_count=2;
    radio.config.station.wifi.channels[0].frequency=2412;
    radio.config.station.wifi.channels[1].frequency=2437;
    radio.cand_frequency=2412;radio.seen_card=os_wifi_card_selected();radio.seen_full=1;radio.seen_mask=1;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==1&&last_join_channels(&radio)==1);

    /* The next full scan heard the network only on channel 6. Wait for DHCP even on a short flap. */
    const uint32_t prior=lease;
    radio.join_saved=0;lease=0;radio.cand_frequency=2437;radio.seen_mask=2;
    last_join_save(&radio);
    assert(!radio.join_saved&&replacements==1&&last_join_channels(&radio)==1);
    lease=prior;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==2&&last_join_channels(&radio)==2);

    /* Direct reconnect with the same channel and lease, then with a new lease. */
    radio.join_saved=0;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==2);
    radio.join_saved=0;++lease;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==3);
    os_last_join_load(saved,sizeof saved);
    assert(last_join_hint(&radio)==lease&&last_join_channels(&radio)==2);

    /* An active survey delays the switch to a new profile. Keep the current lease out of that profile. */
    static struct os_wifi_scan survey;
    live_survey=&survey;radio.wifi_changed=1;radio.join_saved=0;++lease;
    last_join_save(&radio);
    assert(!radio.join_saved&&replacements==3);
    live_survey=NULL;radio.wifi_changed=0;

    /* A refused submission still updates the in-memory hint. An identical join does not submit again. */
    refuse=1;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==4&&last_join_hint(&radio)==lease);
    radio.join_saved=0;refuse=0;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==4);
    os_last_join_load(saved,sizeof saved);
    assert(last_join_hint(&radio)!=lease);

    /* A change in catalogue order leaves the set of observed frequencies intact. */
    radio.join_saved=0;radio.seen_mask=3;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==5);
    radio.config.station.wifi.channels[0].frequency=2437;
    radio.config.station.wifi.channels[1].frequency=2412;
    radio.join_saved=0;
    last_join_save(&radio);
    assert(radio.join_saved&&replacements==5&&last_join_channels(&radio)==3);
}

/* Both networks stay visible. The preferred profile fails, then the alternative fails a second later. */
static void check_retry(void)
{
    const uint8_t lab[]="lab",alt[]="alt";
    int rank;
    radio.station.deadline=radio.config.startup_deadline_us=UINT64_MAX;
    assert(os_wifi_card_match(alt,3,&rank)==1&&rank<0);
    recover_failed(&radio,RETRY_AUTH);
    recover_schedule_backoff(&radio,clock_us);
    assert(radio.recover_backoff_until==clock_us&&os_wifi_card_match(lab,3,&rank)<0);
    assert(os_wifi_card_match(alt,3,&rank)==1&&os_wifi_card_select(1));
    recover_failed(&radio,RETRY_AUTH);
    recover_schedule_backoff(&radio,clock_us+1000000);
    assert(radio.auth_failures==1&&radio.recover_backoff_until==clock_us+10000000);
    assert(os_wifi_card_match(alt,3,&rank)<0);
    clock_us=radio.recover_backoff_until;
    assert(os_wifi_card_ready(clock_us)==clock_us&&os_wifi_card_match(alt,3,&rank)<0);
    assert(os_wifi_card_match(lab,3,&rank)==0&&os_wifi_card_select(0));
    recover_failed(&radio,RETRY_AUTH);
    recover_schedule_backoff(&radio,clock_us);
    assert(os_wifi_card_retry()->until_us==clock_us+20000000&&radio.recover_backoff_until==clock_us+1000000);
}

int main(void)
{
    uint8_t profile[OS_WIFI_CARD_BYTES]="SSWIFIC1";
    profile[8]=profile[16]=1;profile[20]=3;memcpy(profile+32,"lab",3);
    assert(os_wifi_card_load("test",profile));
    memcpy(profile+32,"alt",3);
    assert(os_wifi_card_load("z",profile));
    os_wifi_card_loaded();assert(os_wifi_card_select(0));
    radio.cand_found=1;radio.cand_frequency=2412;
    radio.stage=ONLINE;
    radio.station.netdev.initialized=1;
    radio.station.netdev.net=(struct net *)&radio;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ADDRESSING&&!snapshot.address&&!snapshot.online_since_us);

    lease=0xc0000214;clock_us=500;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ONLINE&&snapshot.address==lease&&snapshot.online_since_us==500);
    assert(snapshot.ssid_bytes==3&&!memcmp(snapshot.ssid,"lab",3)&&snapshot.dns==0xc0000202&&snapshot.frequency_mhz==2412);
    for(unsigned i=0;i<10;++i)publish_status(&radio,WIFI_STATE);
    assert(publications==2&&gateway_reads==1&&dns_reads==1);

    radio.station.wifi.answers=1;
    radio.station.wifi.answer[0].rate=1;
    radio.station.wifi.answer[0].rssi=-61;
    clock_us=550;
    publish_status(&radio,WIFI_MEASURED);
    ++radio.recover_count;
    publish_status(&radio,WIFI_STATE);
    assert(rate_reads==1&&snapshot.rate_kbit==150000&&snapshot.measured_us==550&&snapshot.signal_dbm==-61);

    radio.station.wifi.disconnect_reason=3; /* Local request, not the firmware indication. */
    radio.station.wifi.station_event.kind=AIC8800_WIFI_DISCONNECTION;
    radio.station.wifi.station_event.status=4;
    radio.station.netdev.link_lost=1;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_WAITING&&snapshot.cause==OS_WIFI_LINK_LOST);
    assert(!snapshot.address&&!snapshot.online_since_us&&!snapshot.measured_us);

    assert(snapshot.disconnect_reason==4&&!snapshot.dns&&!snapshot.gateway&&!snapshot.frequency_mhz);

    radio.recover=RECOVER_SCAN;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_SEARCHING&&!snapshot.frequency_mhz&&!snapshot.address);
    radio.recover=RECOVER_CONNECT;
    radio.cand_frequency=2437;radio.cand_rssi=-41;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_JOINING&&snapshot.frequency_mhz==2437&&!snapshot.address);
    radio.recover=RECOVER_NONE;

    radio.station.wifi.station_event.kind=AIC8800_WIFI_ASSOCIATION;
    radio.station.wifi.station_event.status=0;
    radio.station.netdev.link_lost=0;
    lease=0;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ADDRESSING&&snapshot.disconnect_reason==4);
    lease=0xc0000220;clock_us=900;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ONLINE&&snapshot.address==lease&&snapshot.online_since_us==900);
    assert(snapshot.disconnect_reason==4&&snapshot.frequency_mhz==2437&&snapshot.signal_dbm==-41);

    check_join();

    /* A beacon loss carries no reason code. */
    radio.station.wifi.station_event.kind=AIC8800_WIFI_DISCONNECTION;
    radio.station.netdev.link_lost=1;
    publish_status(&radio,WIFI_STATE);
    assert(!snapshot.disconnect_reason&&!snapshot.address);

    radio.recover=RECOVER_PARK;
    radio.station.stop_requested=1;
    radio.station.netdev.failed=1;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_STOPPED&&snapshot.cause==OS_WIFI_NO_CAUSE&&!snapshot.address);
    radio.stage=DOWN;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_STOPPED&&snapshot.cause==OS_WIFI_NO_CAUSE);
    publish_status(&radio,WIFI_FAILED);
    assert(snapshot.phase==OS_WIFI_STOPPED&&snapshot.cause==OS_WIFI_RADIO_FAILED);
    radio.station.fault=1;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.cause==OS_WIFI_RADIO_FAILED);

    radio.stage=ONLINE;
    radio.station.fault=0;
    radio.station.stop_requested=0;
    radio.recover=RECOVER_NONE;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_STOPPED&&snapshot.cause==OS_WIFI_RADIO_FAILED&&!snapshot.address);
    check_retry();
    os_wifi_card_release();
    puts("PASS board radio status: lease, live sample, channel move, remembered join, profile backoff, clean stop and fault");
    return 0;
}
