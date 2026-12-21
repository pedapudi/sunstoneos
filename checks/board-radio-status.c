/* Exercise the OS radio owner's status transitions with a modeled Wi-Fi link and IPv4 lease. */
#include "../apps/os/board-radio.c"
#include <assert.h>
#include <stdio.h>

static struct board_radio radio;
static struct os_wifi_status snapshot;
static uint32_t lease;
static uint64_t clock_us=100;
static unsigned publications,credentials,gateway_reads,dns_reads,rate_reads;

void os_wifi_status_publish(const struct os_wifi_status *s){snapshot=*s;++publications;}
int os_wifi_card_profiles(void){return 1;}
int os_wifi_card_idle(void){return 0;}
int os_wifi_card_loading(void){return 0;}
int ss_wifi_credential(const uint8_t **ssid,size_t *ssid_bytes,const uint8_t **pmk,const uint8_t **password,
    size_t *password_bytes)
{
    static const uint8_t network[]="lab";
    *ssid=network;*ssid_bytes=sizeof network-1;*pmk=*password=NULL;*password_bytes=0;++credentials;
    return 0;
}
uint32_t net_address(const struct net *n){assert(n==radio.station.netdev.net);return lease;}
uint32_t net_gateway(const struct net *n){assert(n==radio.station.netdev.net);++gateway_reads;return 0xc0000201;}
uint32_t net_dns_server(const struct net *n){assert(n==radio.station.netdev.net);++dns_reads;return 0xc0000202;}
void net_stats(const struct net *n,struct net_stats *out){assert(n==radio.station.netdev.net);*out=(struct net_stats){0};}
uint64_t sunstone_deadline_now_us(void){return clock_us;}
uint32_t aic8800_wifi_rate_kbit(uint32_t rate){assert(rate==1u);++rate_reads;return 150000;}

int main(void)
{
    radio.stage=ONLINE;
    radio.station.netdev.initialized=1;
    radio.station.netdev.net=(struct net *)&radio;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ADDRESSING&&!snapshot.address&&!snapshot.online_since_us);

    lease=0xc0000214;clock_us=500;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ONLINE&&snapshot.address==lease&&snapshot.online_since_us==500);
    assert(snapshot.ssid_bytes==3&&snapshot.dns==0xc0000202);
    const unsigned before=credentials;
    for(unsigned i=0;i<10;++i)publish_status(&radio,WIFI_STATE);
    assert(publications==2&&credentials==before&&gateway_reads==1&&dns_reads==1);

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

    assert(snapshot.disconnect_reason==4&&!snapshot.dns&&!snapshot.gateway);

    radio.station.wifi.station_event.kind=AIC8800_WIFI_ASSOCIATION;
    radio.station.wifi.station_event.status=0;
    radio.station.netdev.link_lost=0;
    lease=0;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ADDRESSING&&snapshot.disconnect_reason==4);
    lease=0xc0000220;clock_us=900;
    publish_status(&radio,WIFI_STATE);
    assert(snapshot.phase==OS_WIFI_ONLINE&&snapshot.address==lease&&snapshot.online_since_us==900);
    assert(snapshot.disconnect_reason==4);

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
    puts("PASS board radio status: lease, live sample, link loss, clean stop and fault");
    return 0;
}
